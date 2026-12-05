#!/usr/bin/env python3
"""Hostile-traffic fuzz harness for the SmartCam WebSocket relay.

Mission: crash, hang or wedge a freshly started smart_test_host with hostile
traffic, and prove after every phase that the relay still routes a clean
202 across both lanes. Exits non-zero with a report on the FIRST surviving
failure; a clean run prints one OK line per phase.

Phases
  1. garbage zoo ........ random bytes, binary frames, truncated AES blocks,
                          bad base64, wrong-length ciphertext, nonsense JSON,
                          deeply nested JSON, 1-byte and empty frames
  2. frame-size cap ..... 1 MiB-4, exactly 1 MiB, 1 MiB+1, 2 MiB, plus a
                          repeated-oversize leak probe (host RSS)
  3. protocol abuse ..... 101/202 from-spoofing, 105 with missing/invalid
                          data, repeated side flips, huge id strings
  4. concurrency ........ 8 cam + 8 smart clients x 50 frames while extra
                          clients connect/disconnect in the background

Usage: fuzz_relay.py SMART_TEST_HOST
"""

import base64
import json
import os
import random
import signal
import subprocess
import sys
import threading
import time
import traceback

try:
    import websocket
    from Crypto.Cipher import AES
except ImportError as exc:
    print(f"fuzz_relay: missing Python dependency: {exc}", file=sys.stderr)
    sys.exit(77)

AES_KEY = b"3d4ab4b0bb42dd54"
AES_IV = b"262ef81aafa7a095"
CAP = 1024 * 1024  # server set_max_message_size (src/smart_server.cpp)
# The cap exists to turn a real wedge into a failure instead of a hung ctest,
# not to police performance: a loaded desktop doubles the nominal ~27 s, so
# leave plenty of headroom and let CTest's TIMEOUT be the outer bound.
RUN_CAP_SECONDS = float(os.environ.get("FUZZ_RUN_CAP", "150"))
DEADLINE = time.monotonic() + RUN_CAP_SECONDS
random.seed(0xF00D)


class FuzzFailure(Exception):
    """A hostile input survived as a crash/hang/leak/regression."""

    def __init__(self, phase, input_class, detail):
        super().__init__(f"[{phase}] {input_class}: {detail}")
        self.phase = phase
        self.input_class = input_class
        self.detail = detail


def compact(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def encrypt(plaintext):
    raw = plaintext.encode("utf-8") if isinstance(plaintext, str) else plaintext
    padding = 16 - (len(raw) % 16)
    raw += bytes([padding]) * padding
    return base64.b64encode(AES.new(AES_KEY, AES.MODE_CBC, AES_IV).encrypt(raw)).decode(
        "ascii"
    )


def decrypt(ciphertext):
    raw = base64.b64decode(ciphertext, validate=True)
    if not raw or len(raw) % 16 != 0:
        raise AssertionError("invalid encrypted frame length")
    plain = AES.new(AES_KEY, AES.MODE_CBC, AES_IV).decrypt(raw)
    padding = plain[-1]
    if padding < 1 or padding > 16 or plain[-padding:] != bytes([padding]) * padding:
        raise AssertionError("invalid PKCS#7 padding")
    return plain[:-padding].decode("utf-8")


def connect_client(port, side=None, timeout=3):
    url = f"ws://127.0.0.1:{port}/smartcam/ws"
    if side is not None:
        url += f"?from={side}"
    client = websocket.create_connection(url, timeout=timeout)
    client.settimeout(timeout)
    return client


def recv_raw(client, timeout=3):
    client.settimeout(timeout)
    raw = client.recv()
    if not raw:
        raise AssertionError("relay closed the connection unexpectedly")
    return raw


def recv_json(client, expected_type=None, timeout=3):
    message = json.loads(decrypt(recv_raw(client, timeout)))
    if not isinstance(message, dict):
        raise AssertionError("relay frame is not a JSON object")
    if expected_type is not None and message.get("type") != expected_type:
        raise AssertionError(
            f"expected type {expected_type!r}, got {message.get('type')!r}"
        )
    return message


def assert_quiet(client, timeout=0.3):
    client.settimeout(timeout)
    try:
        raw = client.recv()
    except websocket.WebSocketTimeoutException:
        return
    raise AssertionError(f"unexpected application frame: {raw!r}")


def expect_closed(client, timeout=3):
    """The server must drop this connection (frame-level rejection)."""
    deadline = time.monotonic() + timeout
    client.settimeout(0.2)
    while time.monotonic() < deadline:
        try:
            raw = client.recv()
        except websocket.WebSocketTimeoutException:
            continue
        except (
            websocket.WebSocketConnectionClosedException,
            BrokenPipeError,
            ConnectionResetError,
            OSError,
        ):
            return
        if not raw:
            return
        raise AssertionError(f"offender stayed open and produced a reply: {raw[:64]!r}")
    raise AssertionError("server kept the offending connection open")


def check_deadline(phase):
    if time.monotonic() > DEADLINE:
        raise FuzzFailure(
            phase,
            "fuzz deadline",
            f"{RUN_CAP_SECONDS:.0f} s runtime cap exceeded",
        )


def host_rss_kb(host):
    with open(f"/proc/{host.pid}/status", "r") as fh:
        for line in fh:
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    raise AssertionError("could not read host VmRSS")


# ---- per-phase health gate -------------------------------------------------


def health_check(host, port, phase):
    """Host must be alive and a NEW clean pair must 105 + relay a 202."""
    check_deadline(phase)
    if host.poll() is not None:
        raise FuzzFailure(
            phase,
            "host process died",
            f"smart_test_host exited with code {host.returncode}",
        )
    cam = connect_client(port, "cam")
    smart = connect_client(port, "smart")
    try:
        cam_hello = recv_json(cam, "105")
        smart_hello = recv_json(smart, "105")
        cam_id = cam_hello.get("to", "")
        smart_id = smart_hello.get("to", "")
        if not cam_id.startswith("cam-") or not smart_id.startswith("smart-"):
            raise AssertionError(f"wrong hello ids: {cam_id!r} / {smart_id!r}")

        # The spec recipe: the new client SENDS a 105 (re-register) first.
        cam.send(encrypt(compact({"type": "105", "from": "cam"})))
        if recv_json(cam, "105").get("to") != cam_id:
            raise AssertionError("105 re-register changed the client id")
        smart.send(encrypt(compact({"type": "105", "from": "smart"})))
        if recv_json(smart, "105").get("to") != smart_id:
            raise AssertionError("105 re-register changed the client id")

        for sender, receiver, tag in ((cam, smart, "c2s"), (smart, cam, "s2c")):
            plain = compact(
                {
                    "type": "202",
                    "from": "cam",
                    "to": "smart",
                    "data": {"fuzz-health": tag, "n": os.urandom(4).hex()},
                }
            )
            cipher = encrypt(plain)
            sender.send(cipher)
            if recv_raw(receiver) != cipher:
                raise AssertionError(f"health 202 {tag} did not relay verbatim")
            assert_quiet(sender)  # no self-echo
    finally:
        for client in (cam, smart):
            try:
                client.close()
            except Exception:
                pass


# ---- phase 1: garbage zoo ---------------------------------------------------


def send_deep_plain(client, depth, wrapper):
    """A plaintext whose JSON nests `depth` arrays, inside `wrapper`.

    Built by string concatenation: Python's own JSON decoder recurses too,
    so json.loads(depth-1000) would kill the harness before the relay even
    sees the frame.
    """
    deep = "[" * depth + "]" * depth
    if wrapper == "bare":
        plaintext = deep
    elif wrapper == "101-object":
        plaintext = '{"type":"101","data":{"id":"","type":"blast","data":' + deep + "}}"
    elif wrapper == "101-inner-string":
        plaintext = compact({"type": "101", "data": encrypt(deep)})
    elif wrapper == "dispatched-360":
        plaintext = '{"type":"360","data":' + deep + "}"
    elif wrapper == "202":
        plaintext = '{"type":"202","from":"cam","to":"smart","data":' + deep + "}"
    else:
        raise ValueError(wrapper)
    client.send(encrypt(plaintext))


def phase1_garbage(host, port):
    phase = "1-garbage"
    cam = connect_client(port, "cam")
    smart = connect_client(port, "smart")
    recv_json(cam, "105")
    recv_json(smart, "105")
    attacker = connect_client(port, "cam")
    recv_json(attacker, "105")
    try:
        steps = [
            (
                "random binary frames",
                lambda c: [
                    c.send_binary(os.urandom(n))
                    for n in (1, 7, 255, 65536, random.randint(2, 9999))
                ],
            ),
            (
                "1 MiB binary frame (accepted, ignored by opcode)",
                lambda c: c.send_binary(os.urandom(CAP)),
            ),
            (
                "truncated AES blocks (valid b64, raw len % 16 != 0)",
                lambda c: [
                    c.send(base64.b64encode(os.urandom(n)).decode())
                    for n in (1, 8, 15, 31)
                ],
            ),
            (
                "bad base64",
                lambda c: [
                    c.send(s)
                    for s in (
                        "!!!!",
                        "abcde",
                        "AAB=",
                        "====",
                        "eyJ0eXBl",
                        "\x00\xff\x00\xff",
                    )
                ],
            ),
            (
                "nonsense JSON after decrypt",
                lambda c: [
                    c.send(encrypt(s))
                    for s in (
                        "not json",
                        "[1,2,3]",
                        "3.14",
                        "null",
                        '"str"',
                        compact({"type": 123}),
                        compact(
                            {"type": "202", "from": None, "to": None, "data": None}
                        ),
                    )
                ],
            ),
            (
                "empty and 1-byte frames",
                lambda c: [c.send(""), c.send("x"), c.send(encrypt("x"))],
            ),
            (
                "heartbeat/ping lookalikes",
                lambda c: [
                    c.send(encrypt(compact({"type": "103", "data": "x" * 4096}))),
                    c.ping(b"fuzz"),
                ],
            ),
        ]
        for input_class, fire in steps:
            fire(attacker)
            time.sleep(0.02)
            if host.poll() is not None:
                raise FuzzFailure(
                    phase, input_class, f"host exited with code {host.returncode}"
                )
            check_deadline(phase)

        # Deeply nested JSON: the parser must survive; anything downstream
        # (dump/dispatch) must too. Escalating depth, poll between steps so
        # the report names the exact class that killed the host.
        for wrapper, depth in (
            ("bare", 300_000),
            ("101-object", 1_000),
            ("101-object", 50_000),
            ("101-object", 300_000),
            # inner-string b64-expands twice; 250k keeps the WIRE frame < CAP
            ("101-inner-string", 250_000),
            ("dispatched-360", 300_000),
            ("202", 300_000),
        ):
            try:
                send_deep_plain(attacker, depth, wrapper)
            except (
                BrokenPipeError,
                ConnectionResetError,
                websocket.WebSocketConnectionClosedException,
            ) as exc:
                raise FuzzFailure(
                    phase,
                    f"deeply nested JSON ({wrapper}, depth {depth})",
                    f"server closed a sub-cap connection: {exc!r}",
                )
            time.sleep(0.15)
            if host.poll() is not None:
                raise FuzzFailure(
                    phase,
                    f"deeply nested JSON ({wrapper}, depth {depth})",
                    f"host exited with code {host.returncode}",
                )
            check_deadline(phase)

        # Bystanders on both lanes must be untouched by all of the above.
        # The garbage intentionally produced two LEGIT relays on smart
        # ({"type":123} -> wrapped 101 via the dispatch hook; the null-from
        # 202 -> verbatim relay): drain and verify them, then the probe 202.
        plain = compact(
            {
                "type": "202",
                "from": "cam",
                "to": "smart",
                "data": {"post-garbage": True},
            }
        )
        cipher = encrypt(plain)
        cam.send(cipher)
        got_cipher = False
        for _ in range(5):
            raw = recv_raw(smart, timeout=2)
            if raw == cipher:
                got_cipher = True
                break
            leftover = json.loads(decrypt(raw))
            if leftover.get("type") == "101" and leftover.get("data") == {"type": 123}:
                continue  # the wrapped {"type":123} dispatch
            if leftover == {
                "type": "202",
                "from": None,
                "to": None,
                "data": None,
            }:
                continue  # the null-from 202, relayed verbatim
            raise AssertionError(
                f"unexpected bystander frame after garbage: {leftover!r}"
            )
        if not got_cipher:
            raise AssertionError("bystander relay broke after garbage phase")
    finally:
        for client in (attacker, smart, cam):
            try:
                client.close()
            except Exception:
                pass
    health_check(host, port, phase)
    print(f"phase 1/4 garbage zoo: OK (host alive, clean client relays 202)")


# ---- phase 2: frame-size cap ------------------------------------------------


def padded_202_plain(target_len):
    """A valid 202 whose encrypted+b64 frame is `frame_len` bytes."""
    base = {"type": "202", "from": "cam", "to": "smart", "data": {"n": 0, "f": ""}}
    filler = target_len - len(compact(base))
    if filler < 0:
        raise AssertionError("cap fixture base too large")
    base["data"]["f"] = "x" * filler
    plain = compact(base)
    if len(plain) != target_len:
        raise AssertionError(f"fixture is {len(plain)} B, want {target_len}")
    return plain


def phase2_cap(host, port):
    phase = "2-cap"
    cam = connect_client(port, "cam")
    smart = connect_client(port, "smart")
    recv_json(cam, "105")
    recv_json(smart, "105")
    try:
        # (1) Under the cap: largest b64-aligned frame < CAP, valid garbage
        # ('A' * n decodes fine but the ciphertext length is wrong) -> frame
        # accepted, connection must stay open, frame ignored by the app.
        under = connect_client(port, "cam")
        recv_json(under, "105")
        under.send("A" * (CAP - 4))
        time.sleep(0.1)
        if host.poll() is not None:
            raise FuzzFailure(phase, f"{CAP}-4 B frame", "host died")
        try:
            assert_quiet(smart, 0.3)
            plain = compact(
                {
                    "type": "202",
                    "from": "cam",
                    "to": "smart",
                    "data": {"still-here": True},
                }
            )
            cipher = encrypt(plain)
            under.send(cipher)
            if recv_raw(smart) != cipher:
                raise AssertionError("under-cap client lost the relay")
        except (websocket.WebSocketConnectionClosedException, OSError):
            raise FuzzFailure(
                phase,
                f"{CAP}-4 B frame",
                "server dropped a frame SMALLER than the 1 MiB cap",
            )
        finally:
            under.close()

        # (2) Exactly at the cap: a VALID 202 (frame == CAP bytes exactly:
        # cipher 786432 B, b64 1048576 B) must be accepted AND relayed.
        exact = connect_client(port, "cam")
        recv_json(exact, "105")
        plain = padded_202_plain(786_432 - 16)  # -> b64 frame of exactly CAP
        cipher = encrypt(plain)
        if len(cipher) != CAP:
            raise AssertionError(f"fixture frame is {len(cipher)} B")
        exact.send(cipher)
        try:
            if recv_raw(smart, timeout=6) != cipher:
                raise AssertionError("exactly-1 MiB 202 changed in transit")
        except (websocket.WebSocketConnectionClosedException, OSError) as exc:
            raise FuzzFailure(
                phase,
                "exactly 1 MiB frame",
                f"server dropped a frame AT the cap (len == set_max_message_size): {exc}",
            )
        finally:
            exact.close()

        # (3) Over the cap: offender dropped, bystanders + host unharmed.
        # The rejection races the upload: the server terminates at frame
        # header parse and RSTs, so the client's own send() often dies with
        # EPIPE/ECONNRESET. Either observation = the offender was dropped.
        for label, size in ((f"{CAP}+1 B", CAP + 1), ("2 MiB", 2 * CAP)):
            offender = connect_client(port, "cam")
            recv_json(offender, "105")
            try:
                try:
                    offender.send("A" * size)
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass  # RST mid-upload: rejected
                else:
                    expect_closed(offender)
            except AssertionError as exc:
                raise FuzzFailure(phase, f"oversized frame {label}", str(exc))
            finally:
                offender.close()
            if host.poll() is not None:
                raise FuzzFailure(phase, f"oversized frame {label}", "host died")
            plain = compact(
                {"type": "202", "from": "cam", "to": "smart", "data": {"after": label}}
            )
            cipher = encrypt(plain)
            cam.send(cipher)
            if recv_raw(smart) != cipher:
                raise AssertionError(f"bystander relay broke after {label}")
        print("phase 2/4 cap boundaries: OK (under/at accepted, over dropped)")

        # (4) Leak canary: 300 policy-failed connections must not grow the
        # host. Coarse by design — RSS rounds to allocator arenas, so only a
        # large per-connection leak (KB-scale+) can trip it. Peer-map hygiene
        # is covered separately: websocketpp routes post-open terminations
        # (tstat == closed) to the close handler, which erases the peer
        # (connection_impl.hpp terminate/handle_terminate), and the two-round
        # RSS experiment showed round-2 growth of +4 KB — flat.
        baseline = host_rss_kb(host)
        dropped = 0
        for i in range(300):
            offender = connect_client(port, "cam", timeout=3)
            try:
                recv_json(offender, "105", timeout=3)  # drain the hello
                try:
                    offender.send("A" * (2 * CAP))
                except (BrokenPipeError, ConnectionResetError, OSError):
                    dropped += 1  # RST mid-upload: rejected
                else:
                    expect_closed(offender, timeout=3)
                    dropped += 1
            except AssertionError as exc:
                raise FuzzFailure(
                    phase, "repeated oversize (leak probe)", f"offender {i}: {exc}"
                )
            finally:
                try:
                    offender.close()
                except Exception:
                    pass
            if host.poll() is not None:
                raise FuzzFailure(
                    phase,
                    "repeated oversize (leak probe)",
                    f"host died at offender {i}",
                )
        time.sleep(1.0)
        growth = host_rss_kb(host) - baseline
        if host.poll() is not None:
            raise FuzzFailure(phase, "repeated oversize (leak probe)", "host died")
        if dropped != 300:
            raise FuzzFailure(
                phase,
                "repeated oversize (leak probe)",
                f"only {dropped}/300 oversized connections were rejected",
            )
        if growth > 20 * 1024:
            raise FuzzFailure(
                phase,
                "connection leak on failed frames",
                f"host RSS grew {growth} KB (baseline {baseline} KB) after 300 "
                "frame-level rejections: terminated connections are never "
                "removed from the peer map",
            )
        print(f"phase 2/4 leak probe: OK (RSS +{growth} KB after 300 rejections)")
    finally:
        for client in (smart, cam):
            try:
                client.close()
            except Exception:
                pass
    health_check(host, port, phase)


# ---- phase 3: protocol abuse ------------------------------------------------


def phase3_protocol(host, port):
    phase = "3-protocol"
    l_cam = connect_client(port, "cam")
    l_smart = connect_client(port, "smart")
    cam_id = recv_json(l_cam, "105").get("to")
    smart_id = recv_json(l_smart, "105").get("to")
    flipper = connect_client(port, "cam")  # registered side: cam
    flipper_id = recv_json(flipper, "105").get("to")
    try:
        # (1) 101 with spoofed from: routing must use the REGISTERED side.
        inner = {"id": "", "scale": 1, "type": "blast", "data": {"s": 1}}
        l_cam.send(
            encrypt(
                compact(
                    {"type": "101", "from": "smart", "to": "someone", "data": inner}
                )
            )
        )
        wrapped = recv_json(l_smart, "101")
        if wrapped.get("to") != smart_id or wrapped.get("data") != inner:
            raise AssertionError("spoofed 101 was not routed by registered side")
        assert_quiet(l_cam)
        print("  101 from-spoofing routed by registered side: OK")

        # (2) 202 with missing / invalid / spoofed from.
        for label, envelope in (
            ("202 missing from", {"type": "202", "to": "smart", "data": {"n": 1}}),
            (
                "202 invalid from",
                {"type": "202", "from": 123, "to": "smart", "data": {"n": 2}},
            ),
            (
                "202 spoofed from",
                {"type": "202", "from": "smart", "to": "cam", "data": {"n": 3}},
            ),
            ("202 null from", {"type": "202", "from": None, "data": {"n": 4}}),
        ):
            l_cam.send(encrypt(compact(envelope)))
            relayed = json.loads(decrypt(recv_raw(l_smart)))
            if relayed != envelope:
                raise AssertionError(f"{label} did not relay verbatim")
            assert_quiet(l_cam)
        print("  202 missing/invalid/spoofed from relayed by registered side: OK")

        # (3) 105 with wrong/missing data: side must NOT change, hello re-sent.
        for label, msg in (
            ("105 no from", {"type": "105"}),
            ("105 numeric from", {"type": "105", "from": 123}),
            ("105 bogus from", {"type": "105", "from": "bogus"}),
            ("105 list from", {"type": "105", "from": ["cam"]}),
            ("105 huge from", {"type": "105", "from": "x" * 300_000}),
        ):
            flipper.send(encrypt(compact(msg)))
            hello = recv_json(flipper, "105")
            if hello.get("to") != flipper_id:
                raise AssertionError(f"{label} changed the client id")
        # side must still be cam: a 202 must reach the SMART listener only.
        flipper.send(encrypt(compact({"type": "202", "data": {"n": 5}})))
        json.loads(decrypt(recv_raw(l_smart)))
        assert_quiet(l_cam)
        print("  105 with wrong/missing data keeps the registered side: OK")

        # (4) Repeated 105 side changes: routing must follow every flip.
        for i in range(20):
            side = "smart" if i % 2 == 0 else "cam"
            flipper.send(encrypt(compact({"type": "105", "from": side})))
            if recv_json(flipper, "105").get("to") != flipper_id:
                raise AssertionError(f"flip {i} changed the client id")
            flipper.send(encrypt(compact({"type": "202", "data": {"n": i}})))
            target = l_cam if side == "smart" else l_smart
            json.loads(decrypt(recv_raw(target)))
            assert_quiet(flipper)
            # The listener on the SAME side must have gotten nothing.
            assert_quiet(l_smart if side == "smart" else l_cam, 0.2)
        print("  20 x 105 side flips route each 202 to the opposite side: OK")

        # (5) Huge id strings ride along verbatim. ~700k of id keeps the
        # encrypted+b64 frame under the 1 MiB wire cap (1.0 MiB of id would
        # b64-expand to ~1.33 MiB and get frame-rejected).
        huge = compact(
            {
                "type": "202",
                "from": "y" * 300_000,
                "to": "x" * 400_000,
                "data": {"n": 6},
            }
        )
        l_cam.send(encrypt(huge))
        if decrypt(recv_raw(l_smart, timeout=5)) != huge:
            raise AssertionError("huge-id 202 did not relay verbatim")
        print("  202 with huge to/from strings relays verbatim: OK")
    finally:
        for client in (flipper, l_smart, l_cam):
            try:
                client.close()
            except Exception:
                pass
    health_check(host, port, phase)
    print("phase 3/4 protocol abuse: OK")


# ---- phase 4: concurrency ---------------------------------------------------


def phase4_concurrency(host, port):
    phase = "4-concurrency"
    errors = []
    workers_done = threading.Event()

    def worker(index, side):
        try:
            client = connect_client(port, side, timeout=5)
            try:
                recv_json(client, "105", timeout=5)
                for i in range(50):
                    check_deadline(phase)
                    kind = i % 4
                    if kind == 0:
                        client.send(encrypt(compact({"type": "103"})))
                    elif kind == 1:
                        client.send(
                            encrypt(
                                compact(
                                    {
                                        "type": "202",
                                        "from": side,
                                        "to": "x",
                                        "data": {"w": index, "i": i},
                                    }
                                )
                            )
                        )
                    elif kind == 2:
                        client.send(
                            encrypt(
                                compact(
                                    {
                                        "type": "101",
                                        "data": {
                                            "id": "",
                                            "type": "blast",
                                            "data": {"w": index, "i": i},
                                        },
                                    }
                                )
                            )
                        )
                    else:
                        client.send(
                            encrypt(
                                compact(
                                    {
                                        "type": "202",
                                        "from": side,
                                        "to": "y" * 4096,
                                        "data": {"w": index, "i": i, "big": "z" * 4096},
                                    }
                                )
                            )
                        )
                    time.sleep(0.002)
                # Drain whatever the fan-in delivered; content is irrelevant.
                client.settimeout(0.4)
                for _ in range(64):
                    try:
                        client.recv()
                    except websocket.WebSocketTimeoutException:
                        break
                    except (websocket.WebSocketConnectionClosedException, OSError):
                        break
            finally:
                try:
                    client.close()
                except Exception:
                    pass
        except Exception as exc:  # noqa: BLE001 - reported verbatim below
            errors.append(f"worker {index} ({side}): {exc!r}")

    def churner():
        n = 0
        while not workers_done.is_set():
            try:
                side = "cam" if n % 2 == 0 else "smart"
                client = connect_client(port, side, timeout=2)
                try:
                    recv_json(client, "105", timeout=2)
                finally:
                    client.close()
            except Exception:
                pass  # churn failures only matter if a worker dies too
            n += 1
            time.sleep(0.01)

    workers = [
        threading.Thread(target=worker, args=(i, side), daemon=True)
        for i, side in enumerate(["cam"] * 8 + ["smart"] * 8)
    ]
    churn = threading.Thread(target=churner, daemon=True)
    started = time.monotonic()
    churn.start()
    for t in workers:
        t.start()
    for t in workers:
        # A fixed grace, not the global budget: by phase 4 the budget may be
        # nearly spent, and a worker finishing its 50 frames is not a hang.
        t.join(timeout=20)
        if t.is_alive():
            workers_done.set()
            raise FuzzFailure(
                phase,
                "hang",
                "a concurrency worker did not finish 50 frames within 20 s",
            )
    workers_done.set()
    churn.join(timeout=5)
    elapsed = time.monotonic() - started
    if errors:
        raise FuzzFailure(
            phase, "client-visible failure under concurrency", "; ".join(errors[:4])
        )
    if host.poll() is not None:
        raise FuzzFailure(
            phase, "host process died under concurrency", f"exit code {host.returncode}"
        )
    health_check(host, port, phase)
    print(f"phase 4/4 concurrency: OK (16x50 frames + churn in {elapsed:.1f}s)")


# ---- driver -----------------------------------------------------------------


def read_host_port(host):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if host.poll() is not None:
            raise RuntimeError(f"smart_test_host exited with {host.returncode}")
        ready, _, _ = __import__("select").select(
            [host.stdout], [], [], deadline - time.monotonic()
        )
        if not ready:
            break
        line = host.stdout.readline()
        if line.startswith("PORT="):
            return int(line.split("=", 1)[1].strip())
    raise RuntimeError("timed out waiting for smart_test_host PORT=")


def stop_host(host):
    if host.poll() is None:
        host.terminate()
        try:
            host.wait(timeout=3)
        except subprocess.TimeoutExpired:
            host.kill()
            host.wait(timeout=3)
    host.communicate(timeout=3)


def report_failure(host, failure):
    rc = host.returncode if host.poll() is not None else None
    stderr_tail = ""
    if rc is not None and host.stderr:
        try:
            stderr_tail = host.stderr.read()[-2000:]
        except Exception:
            stderr_tail = "<unreadable>"
    print("\n" + "=" * 70)
    print(f"FUZZ FAILURE — phase {failure.phase}")
    print(f"  input class : {failure.input_class}")
    print(f"  detail      : {failure.detail}")
    print(f"  host        : {'DEAD (rc=%s)' % rc if rc is not None else 'alive'}")
    if stderr_tail:
        print(f"  host stderr : {stderr_tail.strip()[-800:]}")
    print("=" * 70)


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} SMART_TEST_HOST", file=sys.stderr)
        return 2

    def on_alarm(_signum, _frame):
        raise FuzzFailure(
            "deadline",
            "fuzz 60 s cap exceeded",
            "aborted via SIGALRM; if nothing else failed this smells like a hang",
        )

    signal.signal(signal.SIGALRM, on_alarm)
    signal.alarm(int(RUN_CAP_SECONDS) + 15)

    host = subprocess.Popen(
        [sys.argv[1]],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    try:
        port = read_host_port(host)
        started = time.monotonic()
        phase1_garbage(host, port)
        phase2_cap(host, port)
        phase3_protocol(host, port)
        phase4_concurrency(host, port)
        if host.poll() is not None:
            raise FuzzFailure(
                "final", "host process died", f"exit code {host.returncode}"
            )
        print(
            f"fuzz_relay: 4/4 phases passed in "
            f"{time.monotonic() - started:.1f}s — no crash, hang or leak"
        )
        return 0
    except FuzzFailure as failure:
        report_failure(host, failure)
        return 1
    except Exception as exc:  # noqa: BLE001 - infra error is still a failure
        report_failure(
            host,
            FuzzFailure(
                "infra",
                type(exc).__name__,
                f"{exc}\n{traceback.format_exc(limit=8)}",
            ),
        )
        return 1
    finally:
        signal.alarm(0)
        try:
            stop_host(host)
        except Exception:
            host.kill()


if __name__ == "__main__":
    sys.exit(main())
