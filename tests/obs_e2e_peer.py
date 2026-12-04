#!/usr/bin/env python3
"""Synthetic SmartCam peers driving the REAL OBS relay (11000) end to end.

Launched by tests/obs_e2e_smoke.sh once a live offscreen OBS process has the
plugin listening; the same protocol helpers as tests/smart_transport.py are
reused (import), so every frame here is byte-compatible with the captured
SmartCam wire (AES-128-CBC, fixed key/iv, PKCS#7, base64 text frames).

Steps (PASS prints a line per step; any assertion aborts with FAIL):
  a  cam peer (?from=cam): 105 hello, 105 reply, rich 105 acknowledgement
  b  smart peer (?from=smart): 105 hello (the "video-feedback renderer")
  c  101 state envelope cam->smart carrying a ~71.7 KB componentsMap; smart
     receives it wrapped {type:"101",to:<smart-id>,data:<inner>} intact with
     the payload byte length preserved exactly
  d  202 from smart relays verbatim (same ciphertext bytes) to cam
  e  spoofed 202 (from:"smart") sent by the cam-registered peer relays by
     REGISTERED side: smart receives it verbatim, cam does NOT echo it back
  f  garbage frames from a third (smart-side) client are dropped silently:
     nobody is disconnected and the healthy relay still works afterwards

Exit codes: 0 all steps passed, 1 protocol assertion failure, 77 missing
Python dependencies (inherited from smart_transport), 2 usage error.

Usage: obs_e2e_peer.py PORT
"""

import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

# Reuses encrypt/decrypt/connect_client/recv_json/recv_raw/assert_105_hello/
# assert_no_application_message/build_components_map_frame/compact_json/
# canonical_json. Importing exits 77 when websocket-client or pycryptodome
# are missing, which the smoke harness treats as a skip.
import smart_transport as st  # noqa: E402


def step(msg):
    print(f"== {msg}", flush=True)


def check(cond, msg):
    if not cond:
        raise AssertionError(msg)


def run(port):
    # ---- a: cam peer, 105 hello completed -----------------------------------
    step("a: cam peer: connect, 105 hello, 105 reply, rich 105 acknowledgement")
    cam = st.connect_client(port, "cam")
    try:
        hello, _ = st.recv_json(cam, "105", timeout=10)
        cam_id = st.assert_105_hello(hello, "cam")
        cam.send(
            st.encrypt(st.compact_json({"type": "105", "from": "cam", "to": "server"}))
        )
        ack, _ = st.recv_json(cam, "105", timeout=10)
        check(
            st.assert_105_hello(ack, "cam") == cam_id,
            "105 acknowledgement changed the client id",
        )
        print(f"   cam id {cam_id}: OK", flush=True)

        # ---- b: smart peer, 105 hello ----------------------------------------
        step("b: smart peer (video-feedback renderer): connect, 105 hello")
        smart = st.connect_client(port, "smart")
        try:
            smart_hello, _ = st.recv_json(smart, "105", timeout=10)
            smart_id = st.assert_105_hello(smart_hello, "smart")
            print(f"   smart id {smart_id}: OK", flush=True)

            # ---- c: large 101 state envelope, intact + exact byte length ------
            step("c: 101 state envelope cam->smart (~71.7 KB componentsMap)")
            large_outer, large_plain = st.build_components_map_frame()
            sent_len = len(large_plain.encode("utf-8"))
            sent_filler = len(
                large_outer["data"]["data"]["components"]["component-000"]
            )
            cam.send(st.encrypt(large_plain))
            wrapped, _ = st.recv_json(smart, "101", timeout=10)
            check(
                wrapped.get("to") == smart_id,
                f"101 envelope addressed to {wrapped.get('to')!r}, "
                f"not the renderer {smart_id!r}",
            )
            inner = wrapped.get("data")
            check(isinstance(inner, dict), "101 relay did not carry a data object")
            check(
                st.canonical_json(inner) == st.canonical_json(large_outer["data"]),
                "101 inner payload changed in transit",
            )
            got_filler = len(
                inner.get("data", {}).get("components", {}).get("component-000", "")
            )
            check(
                got_filler == sent_filler,
                f"componentsMap filler is {got_filler} bytes, sent {sent_filler}",
            )
            got_len = len(st.canonical_json(inner).encode("utf-8"))
            sent_canon_len = len(st.canonical_json(large_outer["data"]).encode("utf-8"))
            check(
                got_len == sent_canon_len,
                f"inner payload is {got_len} bytes, sent {sent_canon_len}",
            )
            print(
                f"   {sent_len}-byte state envelope relayed intact "
                f"(payload {sent_canon_len} bytes): OK",
                flush=True,
            )

            # ---- d: 202 smart -> cam, verbatim --------------------------------
            step("d: 202 from smart relays verbatim to cam")
            smart_202_plain = st.compact_json(
                {
                    "type": "202",
                    "from": "smart",
                    "to": "cam",
                    "data": {"opaque": "smart-to-cam", "sequence": 2},
                }
            )
            smart_202_cipher = st.encrypt(smart_202_plain)
            smart.send(smart_202_cipher)
            relayed = st.recv_raw(cam, timeout=10)
            check(
                relayed == smart_202_cipher, "smart 202 ciphertext changed in transit"
            )
            check(
                st.decrypt(relayed) == smart_202_plain,
                "smart 202 plaintext changed in transit",
            )
            print("   same payload, byte-identical ciphertext: OK", flush=True)

            # ---- e: spoofed 202 must not echo back to cam ----------------------
            step('e: spoofed 202 (from:"smart" sent by the cam-registered peer)')
            spoof_plain = st.compact_json(
                {
                    "type": "202",
                    "from": "smart",
                    "to": "cam",
                    "data": {"spoofed": True},
                }
            )
            spoof_cipher = st.encrypt(spoof_plain)
            cam.send(spoof_cipher)
            relayed = st.recv_raw(smart, timeout=10)
            check(
                relayed == spoof_cipher,
                "spoofed-from 202 did not relay verbatim by registered side",
            )
            st.assert_no_application_message(cam, timeout=1.0)
            print(
                "   routed to smart by registered side, no self-echo at cam: OK",
                flush=True,
            )

            # ---- f: garbage from a third client harms nobody -------------------
            step("f: garbage frames from a third client leave healthy peers alone")
            noisy = st.connect_client(port, "smart")
            try:
                noisy_hello, _ = st.recv_json(noisy, "105", timeout=10)
                st.assert_105_hello(noisy_hello, "smart")
                for frame in ("garbage", "YWJj", st.encrypt("not-json")):
                    noisy.send(frame)
                    time.sleep(0.02)
                check(
                    noisy.connected,
                    "server closed the garbage-sending client "
                    "(unexpected; it should be dropped silently)",
                )
                check(
                    cam.connected and smart.connected,
                    "garbage frames disconnected a healthy client",
                )
                # The healthy relay must still work after the garbage.
                health_plain = st.compact_json(
                    {
                        "type": "202",
                        "from": "cam",
                        "to": "smart",
                        "data": {"healthy": True},
                    }
                )
                health_cipher = st.encrypt(health_plain)
                cam.send(health_cipher)
                health_raw = st.recv_raw(smart, timeout=10)
                check(
                    health_raw == health_cipher
                    and st.decrypt(health_raw) == health_plain,
                    "healthy relay broken after garbage frames",
                )
                print(
                    "   third client survived, healthy 202 still verbatim: OK",
                    flush=True,
                )
            finally:
                try:
                    noisy.close()
                except Exception:
                    pass
        finally:
            try:
                smart.close()
            except Exception:
                pass
    finally:
        try:
            cam.close()
        except Exception:
            pass


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} PORT", file=sys.stderr)
        return 2
    try:
        port = int(sys.argv[1])
    except ValueError:
        print(f"invalid port: {sys.argv[1]!r}", file=sys.stderr)
        return 2
    try:
        run(port)
    except AssertionError as exc:
        print(f"FAIL: {exc}", file=sys.stderr, flush=True)
        raise
    except Exception as exc:
        print(f"FAIL: {type(exc).__name__}: {exc}", file=sys.stderr, flush=True)
        raise
    print("all obs e2e peer steps passed", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
