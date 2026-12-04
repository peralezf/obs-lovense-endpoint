#!/usr/bin/env python3
"""Sustained-load synthetic peers for the REAL OBS SmartCam relay (11000).

Launched by tests/obs_soak_smoke.sh after a live offscreen OBS has the plugin
listening. Two workloads run concurrently for DURATION seconds:

  * 2 long-lived cam+smart pairs relaying 202 frames continuously at about
    10 frames/s per pair (small frames, direction alternating),
  * a transient pair every ~2 s: connect, exchange 105, relay one 101 state
    envelope (a ~70 KB componentsMap every 10th pair, a small tagged 101
    otherwise), relay one 202, disconnect.

The relay broadcasts 101 to every smart client and 202 to every opposite-side
client (src/smart_server.cpp SendMessageToClient), so every expected frame
carries a unique soakNonce and is matched by the receiving connection's
reader thread; unrelated broadcast traffic is drained and ignored. Any
undecryptable frame, unparsable JSON, handshake error or missing expected
frame is recorded as a failure.

Stats are written atomically to STATS_PATH once per second so the shell
harness can sample ok/fail progress. Exit 0 when no phase failed, 1 on any
failure, 77 when Python deps are missing (inherited from smart_transport),
2 on usage error.

Usage: obs_soak_peer.py PORT DURATION_SECONDS STATS_PATH
"""

import json
import os
import signal
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# Reuses encrypt/decrypt/connect_client/compact_json/build_components_map_frame
# and assert_105_hello. Importing exits 77 when websocket-client or
# pycryptodome are missing, which the smoke harness treats as a skip.
import smart_transport as st  # noqa: E402

try:
    import websocket
except ImportError:  # smart_transport already exits 77; keep this defensive
    sys.exit(77)

LONG_LIVED_PAIRS = 2
TRANSIENT_INTERVAL = 2.0  # seconds between new transient pairs
LONG_LIVED_INTERVAL = 0.1  # ~10 relayed frames/s per long-lived pair
HANDSHAKE_TIMEOUT = 5.0
RELAY_TIMEOUT = 3.0
LARGE_101_TIMEOUT = 8.0
FAIL_CIRCUIT_BREAKER = 100


class Stats:
    """Thread-safe counters plus the atomically written stats file."""

    def __init__(self):
        self.lock = threading.Lock()
        self.cv = threading.Condition(self.lock)
        self.start = time.monotonic()
        self.ok = 0
        self.fail = 0
        self.frames = 0
        self.frames_by_type = {}
        self.large_101 = 0
        self.phases = {}
        self.fail_phases = {}
        self.errors = []
        self.circuit_broken = False

    def ok_phase(self, phase):
        with self.lock:
            self.ok += 1
            self.phases[phase] = self.phases.get(phase, 0) + 1

    def fail_phase(self, phase, message):
        with self.lock:
            self.fail += 1
            self.fail_phases[phase] = self.fail_phases.get(phase, 0) + 1
            if len(self.errors) < 25:
                self.errors.append(f"{phase}: {message}")
            if self.fail >= FAIL_CIRCUIT_BREAKER:
                self.circuit_broken = True
            self.cv.notify_all()

    def note_frame(self, frame_type):
        with self.lock:
            self.frames += 1
            key = str(frame_type)
            self.frames_by_type[key] = self.frames_by_type.get(key, 0) + 1

    def note_large_101(self):
        with self.lock:
            self.large_101 += 1
            self.ok += 1
            self.phases["101_large"] = self.phases.get("101_large", 0) + 1
            self.cv.notify_all()

    def wait_large_101(self, baseline, timeout):
        deadline = time.monotonic() + timeout
        with self.cv:
            while self.large_101 <= baseline:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    return False
                self.cv.wait(remaining)
            return True

    def total_fail(self):
        with self.lock:
            return self.fail

    def snapshot(self):
        with self.lock:
            return {
                "elapsed": round(time.monotonic() - self.start, 2),
                "ok": self.ok,
                "fail": self.fail,
                "frames": self.frames,
                "frames_by_type": dict(self.frames_by_type),
                "large_101": self.large_101,
                "phases": dict(self.phases),
                "fail_phases": dict(self.fail_phases),
                "errors": list(self.errors),
                "circuit_broken": self.circuit_broken,
            }

    def write(self, path):
        data = self.snapshot()
        tmp = f"{path}.tmp"
        try:
            with open(tmp, "w", encoding="utf-8") as fh:
                json.dump(data, fh, sort_keys=True)
                fh.write("\n")
            os.replace(tmp, path)
        except OSError:
            pass


class Reader(threading.Thread):
    """Drains one relay connection, decrypts every frame, and trips the
    per-soakNonce events registered for it. It never sends, so concurrent
    websocket-client sends from the owning worker stay receive-safe."""

    def __init__(self, ws, name, stats):
        super().__init__(name=f"reader-{name}", daemon=True)
        self.ws = ws
        self.stats = stats
        self._stop = threading.Event()
        self._interest = {}
        self._interest_lock = threading.Lock()

    def expect(self, nonce):
        event = threading.Event()
        with self._interest_lock:
            self._interest[nonce] = event
        return event

    def forget(self, nonce):
        with self._interest_lock:
            self._interest.pop(nonce, None)

    def stop(self):
        self._stop.set()

    def run(self):
        while not self._stop.is_set():
            try:
                raw = self.ws.recv()
            except websocket.WebSocketTimeoutException:
                continue
            except (websocket.WebSocketConnectionClosedException, OSError):
                break
            except Exception as exc:  # noqa: BLE001 - reported, then drained
                if not self._stop.is_set():
                    self.stats.fail_phase("recv", f"{type(exc).__name__}: {exc}")
                break
            if not raw:
                break
            try:
                plain = st.decrypt(raw)
            except Exception as exc:  # noqa: BLE001
                self.stats.fail_phase("decrypt", str(exc))
                continue
            try:
                message = json.loads(plain)
            except Exception:  # noqa: BLE001
                self.stats.fail_phase("json", "relay frame is not JSON")
                continue
            if not isinstance(message, dict):
                self.stats.fail_phase("json", "relay frame is not a JSON object")
                continue
            frame_type = message.get("type")
            self.stats.note_frame(frame_type)
            nonce = None
            if frame_type == "202":
                data = message.get("data")
                if isinstance(data, dict):
                    nonce = data.get("soakNonce")
            elif frame_type == "101":
                inner = message.get("data")
                if isinstance(inner, dict):
                    payload = inner.get("data")
                    if isinstance(payload, dict):
                        nonce = payload.get("soakNonce")
                        components = payload.get("components")
                        if isinstance(components, dict) and components:
                            self.stats.note_large_101()
            if nonce:
                with self._interest_lock:
                    event = self._interest.get(nonce)
                if event is not None:
                    event.set()


def recv_hello(client, side):
    """Read until this connection's own 105 hello, skipping broadcast frames
    that may already be queued for the new client."""
    deadline = time.monotonic() + HANDSHAKE_TIMEOUT
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise AssertionError(
                f"no 105 hello for {side} within {HANDSHAKE_TIMEOUT:.0f}s"
            )
        client.settimeout(remaining)
        raw = client.recv()
        if not raw:
            raise AssertionError("relay closed the connection during handshake")
        message = json.loads(st.decrypt(raw))
        if isinstance(message, dict) and message.get("type") == "105":
            return st.assert_105_hello(message, side)


def open_pair(port, stats):
    """Connect a cam and a smart client, completing the 105 handshake."""
    cam = st.connect_client(port, "cam")
    cam_id = recv_hello(cam, "cam")
    cam.send(
        st.encrypt(st.compact_json({"type": "105", "from": "cam", "to": "server"}))
    )
    ack_id = recv_hello(cam, "cam")
    if ack_id != cam_id:
        raise AssertionError("105 acknowledgement changed the cam client id")
    stats.ok_phase("105_cam")

    smart = st.connect_client(port, "smart")
    recv_hello(smart, "smart")
    stats.ok_phase("105_smart")
    return cam, smart


def close_pair(readers, cam, smart):
    for reader in readers:
        reader.stop()
    for client in (smart, cam):
        if client is not None:
            try:
                client.close()
            except Exception:  # noqa: BLE001
                pass
    for reader in readers:
        reader.join(timeout=1.0)


def run_transient_pair(port, index, stats):
    """One short-lived cam+smart pair: 105, 101 (large every 10th), 202."""
    cam = smart = None
    readers = []
    try:
        cam, smart = open_pair(port, stats)
        cam_reader = Reader(cam, f"t{index}-cam", stats)
        cam_reader.start()
        readers.append(cam_reader)
        smart_reader = Reader(smart, f"t{index}-smart", stats)
        smart_reader.start()
        readers.append(smart_reader)

        if index % 10 == 0:
            baseline = stats.snapshot()["large_101"]
            _outer, plain = st.build_components_map_frame()
            cam.send(st.encrypt(plain))
            if not stats.wait_large_101(baseline, LARGE_101_TIMEOUT):
                raise AssertionError("large componentsMap 101 was not relayed")
        else:
            nonce = f"t{index}-101"
            event = smart_reader.expect(nonce)
            inner = {
                "id": "",
                "scale": 1,
                "algin": "left",
                "platform": "chaturbate",
                "v": 1,
                "type": "soak",
                "data": {"soakNonce": nonce, "seq": index},
            }
            cam.send(st.encrypt(st.compact_json({"type": "101", "data": inner})))
            relayed = event.wait(LARGE_101_TIMEOUT)
            smart_reader.forget(nonce)
            if not relayed:
                raise AssertionError("101 state envelope was not relayed")
            stats.ok_phase("101")

        nonce = f"t{index}-202"
        event = smart_reader.expect(nonce)
        cam.send(
            st.encrypt(
                st.compact_json(
                    {
                        "type": "202",
                        "from": "cam",
                        "to": "smart",
                        "data": {"soakNonce": nonce, "seq": index},
                    }
                )
            )
        )
        relayed = event.wait(RELAY_TIMEOUT)
        smart_reader.forget(nonce)
        if not relayed:
            raise AssertionError("202 was not relayed")
        stats.ok_phase("202")
    except Exception as exc:  # noqa: BLE001 - every failure is reported
        stats.fail_phase("transient", f"pair {index}: {type(exc).__name__}: {exc}")
    finally:
        close_pair(readers, cam, smart)


def transient_loop(port, stats, stop):
    index = 0
    next_at = time.monotonic()
    while not stop.is_set() and stats.total_fail() < FAIL_CIRCUIT_BREAKER:
        index += 1
        run_transient_pair(port, index, stats)
        next_at += TRANSIENT_INTERVAL
        remaining = next_at - time.monotonic()
        if remaining > 0:
            stop.wait(remaining)


def send_202(client, nonce, seq, side):
    client.send(
        st.encrypt(
            st.compact_json(
                {
                    "type": "202",
                    "from": side,
                    "to": "smart" if side == "cam" else "cam",
                    "data": {"soakNonce": nonce, "seq": seq},
                }
            )
        )
    )


def long_lived_loop(port, pair_id, stats, stop):
    """A cam+smart pair relaying small 202s at ~10 frames/s."""
    cam = smart = None
    readers = []
    try:
        cam, smart = open_pair(port, stats)
        cam_reader = Reader(cam, f"p{pair_id}-cam", stats)
        cam_reader.start()
        readers.append(cam_reader)
        smart_reader = Reader(smart, f"p{pair_id}-smart", stats)
        smart_reader.start()
        readers.append(smart_reader)

        seq = 0
        next_at = time.monotonic()
        while not stop.is_set() and stats.total_fail() < FAIL_CIRCUIT_BREAKER:
            seq += 1
            if seq % 2 == 1:  # cam -> smart
                nonce = f"p{pair_id}c{seq}"
                event = smart_reader.expect(nonce)
                send_202(cam, nonce, seq, "cam")
                relayed = event.wait(RELAY_TIMEOUT)
                smart_reader.forget(nonce)
                if relayed:
                    stats.ok_phase("relay202")
                else:
                    stats.fail_phase(
                        "relay202",
                        f"pair {pair_id} cam->smart seq {seq} timed out",
                    )
            else:  # smart -> cam
                nonce = f"p{pair_id}s{seq}"
                event = cam_reader.expect(nonce)
                send_202(smart, nonce, seq, "smart")
                relayed = event.wait(RELAY_TIMEOUT)
                cam_reader.forget(nonce)
                if relayed:
                    stats.ok_phase("relay202")
                else:
                    stats.fail_phase(
                        "relay202",
                        f"pair {pair_id} smart->cam seq {seq} timed out",
                    )
            next_at += LONG_LIVED_INTERVAL
            remaining = next_at - time.monotonic()
            if remaining > 0:
                stop.wait(remaining)
    except Exception as exc:  # noqa: BLE001
        stats.fail_phase("long_lived", f"pair {pair_id}: {type(exc).__name__}: {exc}")
    finally:
        close_pair(readers, cam, smart)


def stats_writer(stats, path, stop):
    while not stop.wait(1.0):
        stats.write(path)


def main():
    if len(sys.argv) != 4:
        print(
            f"usage: {sys.argv[0]} PORT DURATION_SECONDS STATS_PATH",
            file=sys.stderr,
        )
        return 2
    try:
        port = int(sys.argv[1])
        duration = float(sys.argv[2])
    except ValueError:
        print(
            f"invalid port/duration: {sys.argv[1]!r} {sys.argv[2]!r}",
            file=sys.stderr,
        )
        return 2
    if duration <= 0:
        print("duration must be positive", file=sys.stderr)
        return 2
    stats_path = sys.argv[3]

    stop = threading.Event()

    def on_signal(_signum, _frame):
        stop.set()

    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, on_signal)

    stats = Stats()
    stats.write(stats_path)

    writer_stop = threading.Event()
    writer = threading.Thread(
        target=stats_writer,
        args=(stats, stats_path, writer_stop),
        name="stats-writer",
        daemon=True,
    )
    writer.start()

    workers = [
        threading.Thread(
            target=long_lived_loop,
            args=(port, pair_id, stats, stop),
            name=f"long-lived-{pair_id}",
            daemon=True,
        )
        for pair_id in range(1, LONG_LIVED_PAIRS + 1)
    ]
    workers.append(
        threading.Thread(
            target=transient_loop,
            args=(port, stats, stop),
            name="transient-pairs",
            daemon=True,
        )
    )
    for worker in workers:
        worker.start()

    end = time.monotonic() + duration
    try:
        while time.monotonic() < end and not stop.is_set():
            time.sleep(0.2)
            if stats.total_fail() >= FAIL_CIRCUIT_BREAKER:
                stop.set()
    finally:
        stop.set()
        for worker in workers:
            worker.join(timeout=15.0)
        writer_stop.set()
        writer.join(timeout=5.0)
        stats.write(stats_path)

    snapshot = stats.snapshot()
    print(
        f"soak peer done: elapsed={snapshot['elapsed']}s "
        f"ok={snapshot['ok']} fail={snapshot['fail']} "
        f"frames={snapshot['frames']} large_101={snapshot['large_101']}",
        flush=True,
    )
    for error in snapshot["errors"]:
        print(f"  {error}", flush=True)
    if snapshot["circuit_broken"]:
        print("circuit breaker tripped: too many failures", flush=True)
    return 0 if snapshot["fail"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
