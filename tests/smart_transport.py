#!/usr/bin/env python3
"""Transport-level regression tests for the SmartCam WebSocket relay."""

import base64
import json
import select
import subprocess
import sys
import time

try:
    import websocket
    from Crypto.Cipher import AES
except ImportError as exc:
    print(f"smart_transport: missing Python dependency: {exc}", file=sys.stderr)
    sys.exit(77)

AES_KEY = b"3d4ab4b0bb42dd54"
AES_IV = b"262ef81aafa7a095"
TARGET_LARGE_PLAIN_LENGTH = 71_704


def compact_json(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def canonical_json(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"), sort_keys=True)


def encrypt(plaintext):
    raw = plaintext.encode("utf-8")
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
    url = f"ws://127.0.0.1:{port}/smartcam/ws?from={side}"
    client = websocket.create_connection(url, timeout=2)
    client.settimeout(2)
    return client


def recv_raw(client, timeout=2):
    client.settimeout(timeout)
    raw = client.recv()
    if not raw:
        raise AssertionError("relay closed the connection unexpectedly")
    return raw


def recv_json(client, expected_type=None, timeout=2):
    raw = recv_raw(client, timeout)
    message = json.loads(decrypt(raw))
    if not isinstance(message, dict):
        raise AssertionError("relay frame is not a JSON object")
    if expected_type is not None and message.get("type") != expected_type:
        raise AssertionError(
            f"expected type {expected_type!r}, got {message.get('type')!r}"
        )
    return message, raw


def assert_no_application_message(client, timeout=0.4):
    client.settimeout(timeout)
    try:
        raw = client.recv()
    except websocket.WebSocketTimeoutException:
        return
    raise AssertionError(f"unexpected application frame: {raw!r}")


def assert_105_hello(message, side):
    if message.get("type") != "105":
        raise AssertionError("expected a 105 hello")
    client_id = message.get("to")
    if not isinstance(client_id, str) or not client_id.startswith(f"{side}-"):
        raise AssertionError(f"wrong 105 client id for {side}: {client_id!r}")
    data = message.get("data")
    if not isinstance(data, dict):
        raise AssertionError("105 hello is missing its data block")
    for key in ("version", "toolSetVersion", "smartOnline", "pcId"):
        if key not in data:
            raise AssertionError(f"105 hello is missing data.{key}")
    return client_id


def build_components_map_frame():
    inner = {
        "id": "",
        "scale": 1,
        "algin": "left",
        "platform": "chaturbate",
        "v": 1,
        "type": "componentsMap/items/start",
        "data": {"components": {"component-000": ""}},
    }
    outer = {"type": "101", "data": inner}
    filler_length = TARGET_LARGE_PLAIN_LENGTH - len(compact_json(outer))
    if filler_length <= 0:
        raise AssertionError("componentsMap fixture is unexpectedly large")
    inner["data"]["components"]["component-000"] = "x" * filler_length
    plaintext = compact_json(outer)
    if len(plaintext) != TARGET_LARGE_PLAIN_LENGTH:
        raise AssertionError(
            f"componentsMap fixture is {len(plaintext)} bytes, "
            f"expected {TARGET_LARGE_PLAIN_LENGTH}"
        )
    return outer, plaintext


def exercise_protocol(port):
    clients = []
    try:
        cam = connect_client(port, "cam")
        clients.append(cam)
        initial, _ = recv_json(cam, "105")
        cam_id = assert_105_hello(initial, "cam")

        cam.send(encrypt(compact_json({"type": "105", "from": "cam", "to": "server"})))
        ack, _ = recv_json(cam, "105")
        if assert_105_hello(ack, "cam") != cam_id:
            raise AssertionError("105 acknowledgement changed the client id")
        print("a: cam 105 hello acknowledged with a rich 105: OK")

        smart = connect_client(port, "smart")
        clients.append(smart)
        smart_hello, _ = recv_json(smart, "105")
        smart_id = assert_105_hello(smart_hello, "smart")

        inner_101 = {
            "id": "",
            "scale": 1,
            "algin": "left",
            "platform": "chaturbate",
            "v": 1,
            "type": "blast",
            "data": {"level": 42},
        }
        cam.send(encrypt(compact_json({"type": "101", "data": inner_101})))
        wrapped_101, _ = recv_json(smart, "101")
        if wrapped_101.get("to") != smart_id:
            raise AssertionError("101 envelope was addressed to the wrong client")
        if wrapped_101.get("data") != inner_101:
            raise AssertionError("101 payload was not wrapped intact")
        print("b: cam 101 reaches smart in the intended wrapper: OK")

        cam_202 = {
            "type": "202",
            "from": "cam",
            "to": "smart",
            "data": {"opaque": "cam-to-smart", "sequence": 1},
        }
        cam_202_plain = compact_json(cam_202)
        cam_202_cipher = encrypt(cam_202_plain)
        cam.send(cam_202_cipher)
        relayed_raw = recv_raw(smart)
        if relayed_raw != cam_202_cipher:
            raise AssertionError("cam 202 ciphertext changed in transit")
        if decrypt(relayed_raw) != cam_202_plain:
            raise AssertionError("cam 202 plaintext changed in transit")
        print("b: cam 202 relays verbatim to smart: OK")

        smart_202 = {
            "type": "202",
            "from": "smart",
            "to": "cam",
            "data": {"opaque": "smart-to-cam", "sequence": 2},
        }
        smart_202_plain = compact_json(smart_202)
        smart_202_cipher = encrypt(smart_202_plain)
        smart.send(smart_202_cipher)
        relayed_raw = recv_raw(cam)
        if relayed_raw != smart_202_cipher:
            raise AssertionError("smart 202 ciphertext changed in transit")
        if decrypt(relayed_raw) != smart_202_plain:
            raise AssertionError("smart 202 plaintext changed in transit")
        print("b: smart 202 relays verbatim to cam: OK")

        # 202 routing must use the connection's REGISTERED side, not the
        # envelope's from: a cam client spoofing from:"smart" used to have
        # its own frame echoed back to it (the old sender_side() routed by
        # the wire value, so the "opposite side" of smart was cam itself).
        spoof_202_plain = compact_json(
            {
                "type": "202",
                "from": "smart",
                "to": "cam",
                "data": {"spoofed": True},
            }
        )
        spoof_202_cipher = encrypt(spoof_202_plain)
        cam.send(spoof_202_cipher)
        spoof_raw = recv_raw(smart)
        if spoof_raw != spoof_202_cipher:
            raise AssertionError("spoofed-from 202 did not relay verbatim")
        if decrypt(spoof_raw) != spoof_202_plain:
            raise AssertionError("spoofed-from 202 plaintext changed")
        assert_no_application_message(cam)
        print(
            "b: cam 202 with a spoofed from relays by registered side (no self-echo): OK"
        )

        cam.send(encrypt(compact_json({"type": "103"})))
        cam.ping(b"smartcam-keepalive")
        assert_no_application_message(smart)
        assert_no_application_message(cam)
        print("c: application heartbeat and WebSocket ping create no echo: OK")

        for malformed in (
            "garbage",
            "YWJj",
            encrypt("not-json"),
            encrypt(""),
        ):
            cam.send(malformed)
            time.sleep(0.02)

        later = connect_client(port, "smart")
        clients.append(later)
        later_hello, _ = recv_json(later, "105")
        assert_105_hello(later_hello, "smart")
        later.close()
        clients.remove(later)
        if not cam.connected or not smart.connected:
            raise AssertionError("malformed frames disconnected a healthy client")
        print("d: malformed frames leave the server and healthy clients alive: OK")

        large_outer, large_plain = build_components_map_frame()
        large_cipher = encrypt(large_plain)
        if len(large_cipher.encode("ascii")) <= 64 * 1024:
            raise AssertionError("large fixture did not exceed the old 64 KiB cap")
        cam.send(large_cipher)
        large_received, _ = recv_json(smart, "101", timeout=3)
        if large_received.get("to") != smart_id:
            raise AssertionError("large 101 envelope was addressed incorrectly")
        if canonical_json(large_received.get("data")) != canonical_json(
            large_outer["data"]
        ):
            raise AssertionError("large 101 payload changed in transit")
        print(f"e: {len(large_plain)}-byte componentsMap 101 relays intact: OK")

        attacker = connect_client(port, "cam")
        clients.append(attacker)
        recv_json(attacker, "105")
        oversized = "x" * (1024 * 1024 + 1024)
        attacker_closed = False
        try:
            attacker.send(oversized)
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                try:
                    raw = attacker.recv()
                except websocket.WebSocketTimeoutException:
                    time.sleep(0.02)
                    continue
                except (
                    websocket.WebSocketConnectionClosedException,
                    BrokenPipeError,
                    ConnectionResetError,
                ):
                    attacker_closed = True
                    break
                if not raw:
                    attacker_closed = True
                    break
                raise AssertionError("oversized frame produced an application reply")
        except (
            websocket.WebSocketConnectionClosedException,
            BrokenPipeError,
            ConnectionResetError,
        ):
            attacker_closed = True
        if not attacker_closed:
            raise AssertionError("server did not reject the >1 MiB frame")
        if not cam.connected or not smart.connected:
            raise AssertionError("oversized frame disconnected an unrelated client")
        assert_no_application_message(smart, timeout=0.2)

        health_plain = compact_json(
            {
                "type": "202",
                "from": "cam",
                "to": "smart",
                "data": {"healthy": True},
            }
        )
        cam.send(encrypt(health_plain))
        health_raw = recv_raw(smart)
        if decrypt(health_raw) != health_plain:
            raise AssertionError("healthy relay failed after oversized frame")
        print("f: >1 MiB frame is rejected without harming healthy clients: OK")

        after_oversize = connect_client(port, "smart")
        clients.append(after_oversize)
        after_hello, _ = recv_json(after_oversize, "105")
        assert_105_hello(after_hello, "smart")
        after_oversize.close()
        clients.remove(after_oversize)
        print("f: server accepts new clients after the oversized frame: OK")
    finally:
        for client in reversed(clients):
            try:
                client.close()
            except Exception:
                pass


def read_host_port(host):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if host.poll() is not None:
            stderr = host.stderr.read() if host.stderr else ""
            raise RuntimeError(
                f"smart_test_host exited with {host.returncode}: {stderr.strip()}"
            )
        ready, _, _ = select.select([host.stdout], [], [], deadline - time.monotonic())
        if not ready:
            break
        line = host.stdout.readline()
        if not line:
            break
        if line.startswith("PORT="):
            return int(line.split("=", 1)[1].strip())
    raise RuntimeError("timed out waiting for smart_test_host port")


def stop_host(host):
    if host.poll() is None:
        host.terminate()
        try:
            host.wait(timeout=3)
        except subprocess.TimeoutExpired:
            host.kill()
            host.wait(timeout=3)
    stdout, stderr = host.communicate(timeout=3)
    if stderr:
        print(stderr, file=sys.stderr, end="")
    return stdout, stderr


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} SMART_TEST_HOST", file=sys.stderr)
        return 2

    host = subprocess.Popen(
        [sys.argv[1]],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    try:
        port = read_host_port(host)
        exercise_protocol(port)
    finally:
        stop_host(host)
    print("all SmartCam transport regression tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
