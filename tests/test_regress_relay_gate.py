#!/usr/bin/env python3
"""Regression test: relay depth-gate false positives + 202 routing (v1.2.9).

Drives the real WsServer (tests/smart_test_host) over loopback.

Part A — depth gate (kMaxJsonDepth=128, json_depth_within) must not reject
frames the real extension sends:
  - legit nesting at the boundary (depth 128) is still parsed/relayed;
  - brackets/escaped quotes/\\uXXXX escapes INSIDE strings never count as
    nesting (a string of 200 '{' must not trip the scanner);
  - CRLF whitespace is survived; a UTF-8 BOM is reported either way
    (nlohmann parse acceptance decides, not the gate).
  (Over-deep frames being dropped is the fix working; fuzz_relay.py covers
  the 1e5-depth crash class. Here we guard the false-positive side.)

Part B — 202 routing by REGISTERED side (smart_server.cpp): the envelope's
"from" field must not influence routing. A cam-registered client's 202 is
relayed to the smart side whether from is "cam", absent, unknown, or a
spoofed "smart" (the pre-fix code echoed the spoofed case back to the cam
side).

Usage: python3 tests/test_regress_relay_gate.py <smart_test_host binary>
"""

import base64
import json
import socket
import subprocess
import sys
import time

try:
    import websocket
    from Crypto.Cipher import AES
except ImportError as exc:
    print(f"test_regress_relay_gate: missing dependency: {exc}", file=sys.stderr)
    sys.exit(77)

AES_KEY = b"3d4ab4b0bb42dd54"
AES_IV = b"262ef81aafa7a095"
HOST_WAIT = 5.0
RELAY_WAIT = 1.5


def encrypt(plaintext):
    raw = plaintext.encode("utf-8") if isinstance(plaintext, str) else bytes(plaintext)
    padding = 16 - (len(raw) % 16)
    raw += bytes([padding]) * padding
    cipher = AES.new(AES_KEY, AES.MODE_CBC, AES_IV).encrypt(raw)
    return base64.b64encode(cipher).decode("ascii")


def decrypt(ciphertext):
    raw = base64.b64decode(ciphertext, validate=True)
    if not raw or len(raw) % 16 != 0:
        raise AssertionError("invalid encrypted frame length")
    plain = AES.new(AES_KEY, AES.MODE_CBC, AES_IV).decrypt(raw)
    padding = plain[-1]
    if padding < 1 or padding > 16 or plain[-padding:] != bytes([padding]) * padding:
        raise AssertionError("invalid PKCS#7 padding")
    return plain[:-padding].decode("utf-8")


def connect_client(port, side):
    ws = websocket.create_connection(
        "ws://127.0.0.1:%d/smartcam/ws?from=%s" % (port, side), timeout=HOST_WAIT
    )
    hello = json.loads(decrypt(ws.recv()))
    assert hello.get("type") == "105", "expected 105 hello, got %r" % hello
    return ws


def recv_typed(ws, want_type, timeout=RELAY_WAIT):
    """Next decrypted frame of the wanted type, or None on timeout."""
    ws.settimeout(timeout)
    try:
        while True:
            # utf-8-sig: a verbatim-relayed frame may carry a leading BOM.
            text = decrypt(ws.recv()).lstrip("﻿")
            frame = json.loads(text)
            if frame.get("type") == want_type:
                return frame
    except (websocket.WebSocketTimeoutException, socket.timeout):
        return None


def blast(marker):
    """A minimal 101-object state blast; dispatched cam->smart as a 101."""
    return json.dumps(
        {
            "type": "101",
            "data": {"id": "", "type": "blast", "data": marker},
        }
    )


def part_a_depth_gate(port):
    failures = []
    cam = connect_client(port, "cam")
    smart = connect_client(port, "smart")

    # Boundary: the 101-object wrapper itself is 3 levels deep, so 125
    # nested arrays inside it is exactly 128 total — must relay.
    deep_ok = (
        '{"type":"101","data":{"id":"","type":"blast","data":'
        + "[" * 125
        + "]" * 125
        + "}}"
    )
    cam.send(encrypt(deep_ok))
    if recv_typed(smart, "101") is None:
        failures.append("depth-128 frame was dropped (gate over-reaches)")
    else:
        print("depth-128 (125 inside the 101 wrapper) relayed: OK")

    # Strings must never count as nesting: 200 '{' inside one string. A
    # string-blind scanner would see depth 200 and drop this frame.
    braces = '{"type":"202","from":"cam","data":"' + "{" * 200 + '"}'
    cam.send(encrypt(braces))
    if recv_typed(smart, "202") is None:
        failures.append(
            "200 '{' inside a string dropped (scanner counts string brackets)"
        )
    else:
        print("brackets-in-string 202 relayed verbatim: OK")

    # Escaped quotes + \uXXXX escapes around real structure.
    torture = (
        '{"type":"202","from":"cam","data":"' + '\\"' * 100 + "\\u005b\\u007b" + '"}'
    )
    cam.send(encrypt(torture))
    if recv_typed(smart, "202") is None:
        failures.append("escaped-quote/\\uXXXX torture 202 dropped")
    else:
        print("escaped-quote torture 202 relayed verbatim: OK")

    # CRLF whitespace between tokens (valid JSON).
    crlf = '{"type":\r\n"202",\r\n"from":\r\n"cam",\r\n"data":42}'
    cam.send(encrypt(crlf))
    if recv_typed(smart, "202") is None:
        failures.append("CRLF-whitespace 202 dropped")
    else:
        print("CRLF-whitespace 202 relayed verbatim: OK")

    # UTF-8 BOM prefix: nlohmann::json::parse skips a leading BOM, so the
    # verbatim 202 relay must carry it through; only the gate (or parse)
    # could kill it.
    bom = b"\xef\xbb\xbf" + '{"type":"202","from":"cam","data":42}'.encode("utf-8")
    cam.send(encrypt(bom))
    if recv_typed(smart, "202") is not None:
        print("BOM 202 relayed verbatim: OK")
    else:
        failures.append(
            "BOM 202 dropped (nlohmann skips a leading BOM, so a "
            "parseable frame was eaten — investigate)"
        )
    cam.close()
    smart.close()
    return failures


def over_deep_check(port):
    failures = []
    cam = connect_client(port, "cam")
    smart = connect_client(port, "smart")
    deep_bad = '{"type":"202","from":"cam","data":' + "[" * 129 + "]" * 129 + "}"
    cam.send(encrypt(deep_bad))
    if recv_typed(smart, "202", timeout=0.6) is not None:
        failures.append("depth-129 frame was relayed (gate not enforced)")
    else:
        print("depth-129 dropped: OK")
    cam.send(encrypt(blast("alive-after-deep")))
    if recv_typed(smart, "101") is None:
        failures.append("connection dead after an over-deep frame")
    else:
        print("lanes alive after over-deep frame: OK")
    cam.close()
    smart.close()
    return failures


def part_b_202_routing(port):
    failures = []

    def one_case(side, label, from_value):
        sender = connect_client(port, side)
        other_side = "smart" if side == "cam" else "cam"
        receiver = connect_client(port, other_side)
        frame = {"type": "202", "data": {"n": label}}
        if from_value is not None:
            frame["from"] = from_value
        sender.send(encrypt(json.dumps(frame)))
        on_other = recv_typed(receiver, "202")
        if on_other is None:
            failures.append("202 (%s) never reached the %s side" % (label, other_side))
        elif on_other.get("data", {}).get("n") != label:
            failures.append("202 (%s) relayed with altered payload" % label)
        else:
            print("202 %s -> %s side: OK" % (label, other_side))
        echo = recv_typed(sender, "202", timeout=0.6)
        if echo is not None:
            failures.append("202 (%s) echoed back to the %s side" % (label, side))
        else:
            print("202 %s not echoed to %s side: OK" % (label, side))
        sender.close()
        receiver.close()

    for label, from_value in (
        ("cam matched from:cam", "cam"),
        ("cam absent from", None),
        ("cam unknown from string", "system"),
        ("cam spoofed from:smart", "smart"),
    ):
        one_case("cam", label, from_value)
    # Smart-registered sender spoofing the opposite label: routing must
    # still follow registration (the injection concern from the commit).
    one_case("smart", "smart spoofed from:cam", "cam")
    return failures


def main():
    if len(sys.argv) != 2:
        print("usage: test_regress_relay_gate.py <smart_test_host>")
        return 2
    proc = subprocess.Popen(
        [sys.argv[1]],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        bufsize=1,
    )
    port = None
    deadline = time.time() + HOST_WAIT
    while port is None and time.time() < deadline:
        line = proc.stdout.readline()
        if line.startswith("PORT="):
            port = int(line.strip().split("=")[1])
    if port is None:
        print("FAIL: host did not report a port")
        return 1
    try:
        failures = part_a_depth_gate(port)
        failures += over_deep_check(port)
        failures += part_b_202_routing(port)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=HOST_WAIT)
        except subprocess.TimeoutExpired:
            proc.kill()
    if failures:
        for f in failures:
            print("FAIL: %s" % f)
        print("relay-gate regression: FAILED")
        return 1
    print("relay-gate regression: PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
