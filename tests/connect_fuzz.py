#!/usr/bin/env python3
"""Fuzz the Connect-PC HTTP + control-websocket transport.

Usage: connect_fuzz.py <connect_test_host binary>

Launches tests/connect_test_host (real ConnectServer on 127.0.0.1:0, counting
fake ToyControl), then drives it through five phases. Every phase ends with a
liveness check: /GetToys must answer 200 and a fresh /ws handshake must be
accepted. The host prints one "SET <level>" line per ToyControl::set_level_for
call, so a level outside 0..20 fails the run even if the server itself lives.

Requires: python3 stdlib + websocket-client. Exit 77 (CTest skip) without it.
"""

import base64
import json
import os
import random
import socket
import struct
import subprocess
import sys
import threading
import time

try:
    import websocket  # websocket-client
except ImportError:  # pragma: no cover - dependency probe
    print("SKIP: python websocket-client is not installed")
    sys.exit(77)

HOST_BIN = sys.argv[1] if len(sys.argv) > 1 else "./connect_test_host"
ALLOWED_ORIGIN = "chrome-extension://abcdefghijklmnop"
EXT_ORIGIN = "https://extension.lovense.com"

FAILS = []
CHECKS = 0


class Crash(Exception):
    pass


def fail(message):
    FAILS.append(message)
    print("FAIL: " + message)


def check(condition, message):
    global CHECKS
    CHECKS += 1
    if not condition:
        fail(message)
    return condition


# ---------------------------------------------------------------- HTTP client


def http_request(method, path, headers=None, body=b"", version="HTTP/1.1"):
    lines = ["%s %s %s" % (method, path, version)]
    for name, value in headers or []:
        lines.append("%s: %s" % (name, value))
    raw = ("\r\n".join(lines) + "\r\n\r\n").encode("latin-1") + body
    return raw


def http_exchange(port, raw, timeout=5.0):
    """Send raw bytes, read until EOF/timeout, return (bytes, timed_out)."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    sock.settimeout(timeout)
    timed_out = False
    data = b""
    try:
        sock.sendall(raw)
        try:
            while True:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
        except socket.timeout:
            timed_out = True
    finally:
        try:
            sock.close()
        except OSError:
            pass
    return data, timed_out


def status_of(data):
    if not data:
        return -1
    first = data.split(b"\r\n", 1)[0].split()
    if len(first) < 2 or not first[0].startswith(b"HTTP/"):
        return -1
    try:
        return int(first[1])
    except ValueError:
        return -1


def split_response(data):
    head, _, body = data.partition(b"\r\n\r\n")
    headers = {}
    for line in head.split(b"\r\n")[1:]:
        name, _, value = line.partition(b":")
        headers[name.strip().lower()] = value.strip()
    return headers, body


def http_status(
    port, path, origin=None, referer=None, extra=None, method="GET", body=b""
):
    headers = [("Host", "127.0.0.1:%d" % port), ("Connection", "close")]
    if origin is not None:
        headers.append(("Origin", origin))
    if referer is not None:
        headers.append(("Referer", referer))
    headers.extend(extra or [])
    data, _ = http_exchange(port, http_request(method, path, headers, body))
    return status_of(data)


# ------------------------------------------------------------ websocket bits


def ws_raw_handshake(port, extra_headers, timeout=3.0):
    """Raw upgrade request; returns (socket, status). Caller closes."""
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    lines = [
        "GET /ws HTTP/1.1",
        "Host: 127.0.0.1:%d" % port,
        "Upgrade: websocket",
        "Connection: Upgrade",
        "Sec-WebSocket-Key: " + key,
        "Sec-WebSocket-Version: 13",
    ]
    lines.extend(extra_headers)
    raw = ("\r\n".join(lines) + "\r\n\r\n").encode("latin-1")
    sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    sock.settimeout(timeout)
    sock.sendall(raw)
    buf = b""
    try:
        while b"\r\n\r\n" not in buf:
            chunk = sock.recv(4096)
            if not chunk:
                break
            buf += chunk
    except socket.timeout:
        pass
    status = status_of(buf)
    return sock, status


def ws_send_frame(sock, opcode, payload):
    """One masked, final client frame (FIN|opcode)."""
    header = bytes([0x80 | opcode])
    length = len(payload)
    if length < 126:
        header += bytes([0x80 | length])
    elif length < 65536:
        header += bytes([0x80 | 126]) + struct.pack(">H", length)
    else:
        header += bytes([0x80 | 127]) + struct.pack(">Q", length)
    mask = os.urandom(4)
    masked = bytes(byte ^ mask[index % 4] for index, byte in enumerate(payload))
    sock.sendall(header + mask + masked)


def ws_connect(port, origin=ALLOWED_ORIGIN, timeout=3.0):
    url = "ws://127.0.0.1:%d/ws" % port
    options = {"timeout": timeout}
    if origin is not None:
        options["origin"] = origin
    return websocket.create_connection(url, **options)


def ws_close_quietly(ws):
    try:
        ws.close(timeout=1)
    except Exception:
        pass


def ws_command(value_json, toy_id='"toy1"'):
    inner = '{"version":4,"cate":"id","id":{%s:{"v":%s}}}' % (toy_id, value_json)
    return json.dumps(
        {
            "type": "101",
            "from": "system",
            "data": {"type": "command", "data": inner},
        }
    )


# --------------------------------------------------------------- the server


class Server:
    def __init__(self, binary):
        self.proc = subprocess.Popen(
            [binary],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self._stdout_lines = []
        self._stderr_lines = []
        # blog() writes its "info:" line to stdout before PORT; a reader
        # thread avoids select() losing lines to the text wrapper's readahead.
        self._port_ready = threading.Event()
        self._port = None
        self._threads = [
            threading.Thread(target=self._pump, args=("out",), daemon=True),
            threading.Thread(target=self._pump, args=("err",), daemon=True),
        ]
        for thread in self._threads:
            thread.start()
        self.port = self._read_port()
        print("host pid=%d port=%d" % (self.proc.pid, self.port))
        self.stdout = ""
        self.stderr = ""

    def _pump(self, which):
        stream = self.proc.stdout if which == "out" else self.proc.stderr
        sink = self._stdout_lines if which == "out" else self._stderr_lines
        for line in iter(stream.readline, ""):
            line = line.rstrip("\n")
            sink.append(line)
            if which == "out" and line.startswith("PORT="):
                try:
                    self._port = int(line.split("=", 1)[1])
                except ValueError:
                    self._port = None
                self._port_ready.set()
        if which == "out":
            # Unblock a waiter if the host died before PORT.
            self._port_ready.set()

    def _read_port(self):
        if not self._port_ready.wait(10):
            raise Crash("host did not print PORT within 10s")
        if self._port is None:
            raise Crash("host exited before printing PORT")
        return self._port

    def alive(self):
        return self.proc.poll() is None

    def finish(self):
        if self.proc.poll() is None:
            self.proc.terminate()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        for thread in self._threads:
            thread.join(timeout=5)
        self.stdout = "\n".join(self._stdout_lines)
        self.stderr = "\n".join(self._stderr_lines)
        return self.proc.returncode


def ensure_alive(server, where):
    if not server.alive():
        raise Crash("server died after %s (rc=%s)" % (where, server.proc.poll()))


def phase_end(server, name):
    ensure_alive(server, name)
    data, _ = http_exchange(
        server.port,
        http_request(
            "GET",
            "/GetToys",
            [
                ("Host", "127.0.0.1:%d" % server.port),
                ("Origin", ALLOWED_ORIGIN),
                ("Connection", "close"),
            ],
        ),
    )
    status = status_of(data)
    check(
        status == 200, "%s: /GetToys after phase returned %s, not 200" % (name, status)
    )
    check(b'"code":200' in data, "%s: /GetToys body is not code 200" % name)
    sock, ws_status = ws_raw_handshake(server.port, ["Origin: " + ALLOWED_ORIGIN])
    try:
        check(
            ws_status == 101,
            "%s: fresh /ws handshake returned %s, not 101" % (name, ws_status),
        )
    finally:
        try:
            sock.close()
        except OSError:
            pass
    print("phase %s: alive" % name)


# ------------------------------------------------------------------ phases


def phase_http_zoo(server):
    port = server.port
    paths = [
        "/",
        "/GetToys",
        "/usbList",
        "/Vibrate?v=1&t=toy1",
        "/../../../../etc/passwd",
        "/%2e%2e/%2e%2e/etc/passwd",
        "/GetToys?x=" + "A" * 8000,
        "/ws",
        "/GetToys/../Stop",
        "/" + "B" * 8000,
        "/GetToys%00",
        "/%00/GetToys",
        "/GetToys?x=%00",
        "http://evil.example/GetToys",
        "*",
        "/GetToys?&&&=&==",
    ]
    methods = [
        "GET",
        "POST",
        "PUT",
        "DELETE",
        "PATCH",
        "OPTIONS",
        "HEAD",
        "TRACE",
        "CONNECT",
        "FOOBAR",
        "get",
    ]
    rng = random.Random(20010)
    for _ in range(300):
        method = rng.choice(methods)
        path = rng.choice(paths)
        try:
            http_status(port, path, method=method)
        except Exception as exc:  # noqa: BLE001 - fuzz loop
            fail("http zoo %s %s raised %s" % (method, path, exc))
            break
    ensure_alive(server, "method/path zoo")

    # 10k query strings over keep-alive, reconnecting when the server drops.
    bases = [
        "/GetToys",
        "/usbList",
        "/Vibrate",
        "/Stop",
        "/Command",
        "/rotate",
        "/air",
        "/preset",
        "/position",
        "/nope",
        "/",
    ]
    alphabet = "abcdefghijklmnopqrstuvwxyz0123456789%&=?#+-_.~[]{}'\"<>\\|^ `"
    sock = None
    stream = None
    for index in range(10000):
        if sock is None:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            sock.settimeout(5)
            stream = sock.makefile("rwb")
        length = rng.randrange(0, 48)
        query = "".join(rng.choice(alphabet) for _ in range(length))
        path = rng.choice(bases) + "?" + query
        try:
            stream.write(
                http_request("GET", path, [("Host", "127.0.0.1:%d" % port)]).encode(
                    "latin-1"
                )
            )
            stream.flush()
            line = stream.readline()
            if not line:
                raise ConnectionError("eof")
            parts = line.split()
            if len(parts) < 2:
                raise ConnectionError("bad status line")
            status = int(parts[1])
            clen = 0
            while True:
                header = stream.readline()
                if header in (b"\r\n", b"\n", b""):
                    break
                name, _, value = header.partition(b":")
                if name.strip().lower() == b"content-length":
                    clen = int(value.strip() or 0)
            if clen:
                stream.read(clen)
            if status not in (200, 404):
                fail("query flood: unexpected status %d for %r" % (status, path[:80]))
                break
        except Exception:  # noqa: BLE001 - reconnect on any drop
            try:
                sock.close()
            except OSError:
                pass
            sock = None
            stream = None
    if sock is not None:
        try:
            sock.close()
        except OSError:
            pass
    ensure_alive(server, "10k query flood")

    # Missing Host, duplicate Host/Origin/Content-Length, TE, CL lies.
    odd = [
        b"GET /GetToys HTTP/1.1\r\n\r\n",
        b"GET /GetToys HTTP/1.1\r\nHost: a\r\nHost: b\r\nConnection: close\r\n\r\n",
        b"GET /GetToys HTTP/1.1\r\nHost: a\r\nOrigin: "
        + ALLOWED_ORIGIN.encode()
        + b"\r\nOrigin: https://evil.example\r\nConnection: close\r\n\r\n",
        b"GET /GetToys HTTP/1.1\r\nHost: a\r\nOrigin: https://evil.example\r\nOrigin: "
        + ALLOWED_ORIGIN.encode()
        + b"\r\nConnection: close\r\n\r\n",
        b"POST /Command HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\nContent-Length: 6\r\nConnection: close\r\n\r\nhello!",
        b"POST /Command HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
        b"POST /Command HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip\r\nConnection: close\r\n\r\nxxxxx",
        b"GET /GetToys HTTP/1.0\r\n\r\n",
        b"OPTIONS * HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n",
        b"GET /GetToys HTTP/9.9\r\nHost: a\r\nConnection: close\r\n\r\n",
        b"GET /GetToys HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n\r\nab",
        b"GET /GetToys HTTP/1.1\r\nHost: a\r\nContent-Length: 999999999999999999999999\r\n\r\n",
        b"GET /GetToys HTTP/1.1\r\nHost: a\r\nContent-Length: -5\r\n\r\n",
    ]
    for index, raw in enumerate(odd):
        try:
            http_exchange(port, raw)
        except Exception as exc:  # noqa: BLE001
            fail("odd request %d raised %s" % (index, exc))
    ensure_alive(server, "header zoo")

    # 0-length and 5 MB bodies.
    http_exchange(
        port,
        http_request(
            "POST",
            "/Command",
            [("Host", "a"), ("Content-Length", "0"), ("Connection", "close")],
        ),
    )
    big = b"x" * (5 * 1024 * 1024)
    http_exchange(
        port,
        http_request(
            "POST",
            "/Command",
            [("Host", "a"), ("Content-Length", str(len(big))), ("Connection", "close")],
            big,
        ),
        timeout=15,
    )
    ensure_alive(server, "5 MB body")

    # Three pipelined requests on one connection.
    raw = b"".join(
        [
            http_request("GET", "/GetToys", [("Host", "a")]),
            http_request("GET", "/usbList", [("Host", "a")]),
            http_request("GET", "/Stop", [("Host", "a"), ("Connection", "close")]),
        ]
    )
    data, _ = http_exchange(port, raw)
    count = data.count(b"HTTP/1.1 200")
    # websocketpp answers the first request and drops the rest; the point
    # of the probe is that the endpoint survives a pipelined burst.
    check(count >= 1, "pipelined requests: no 200 response")
    if count != 3:
        print("note: pipelined burst answered %d/3" % count)
    ensure_alive(server, "pipelining")


def phase_vibrate_abuse(server):
    port = server.port
    values = [
        "",
        "-5",
        "21",
        "999999999999999999999999999",
        "1e9",
        "20.5",
        "NaN",
        "inf",
        "-inf",
        "2.5",
        "0x10",
        " 5",
        "5x",
        "%20",
        "[]",
        "{}",
        '"20"',
        "00020",
        "9" * 10000,
        "-0",
        "+5",
        "%EF%BC%92%EF%BC%90",
        "5\n20",
    ]
    for value in values:
        path = "/Vibrate?v=" + value + "&t=toy1"
        try:
            http_status(port, path)
        except Exception as exc:  # noqa: BLE001
            fail("vibrate value %r raised %s" % (value[:20], exc))
    for target in ["", "toy1", "TOY1", "../", "toy1&v=20", "x" * 10000, "toy1%00"]:
        path = "/Vibrate?v=20&t=" + target
        try:
            http_status(port, path)
        except Exception as exc:  # noqa: BLE001
            fail("vibrate target %r raised %s" % (target[:20], exc))
    ensure_alive(server, "http vibrate abuse")

    # Control-link values: negative, huge, floats, NaN/Infinity literals,
    # non-numbers, overflow, too-large integers.
    ws = ws_connect(port)
    try:
        payloads = [
            "-1",
            "-5",
            "21",
            "999",
            "-999",
            "20.5",
            "20.9",
            "5.5",
            "0.0001",
            "-0.5",
            "-1.5",
            "1e300",
            "-1e300",
            "1e400",
            "123456789012345678901234567890",
            "NaN",
            "Infinity",
            "-Infinity",
            '"20"',
            "null",
            "true",
            "false",
            "[]",
            "{}",
            '{"v":20}',
        ]
        for value in payloads:
            try:
                ws.send(ws_command(value))
            except Exception:
                try:
                    ws = ws_connect(port)
                except Exception as exc:  # noqa: BLE001
                    fail("ws reconnect after %r failed: %s" % (value, exc))
                    break
        # data.data double-encoding traps / malformed inner documents.
        inner_ok = '{"version":4,"cate":"id","id":{"toy1":{"v":20}}}'
        traps = [
            {"type": "101", "data": {"type": "command", "data": json.dumps(inner_ok)}},
            {
                "type": "101",
                "data": {"type": "command", "data": {"id": {"toy1": {"v": 20}}}},
            },
            {"type": "101", "data": {"type": "command", "data": '{"id":["toy1"]}'}},
            {
                "type": "101",
                "data": {
                    "type": "command",
                    "data": '{"id":{"toy1":{"v":20}},"id":{"toy1":{"v":5}}}',
                },
            },
            {
                "type": "101",
                "data": {
                    "type": "command",
                    "data": '{"id":{"toy1":{"v":20},"toy2":{"v":-3}}}',
                },
            },
            {"type": "101", "data": {"type": "command", "data": "x" * 30000}},
            {"type": "101", "data": {"type": "command"}},
            {"type": "101", "data": "command"},
        ]
        for trap in traps:
            try:
                ws.send(json.dumps(trap))
            except Exception:
                try:
                    ws = ws_connect(port)
                except Exception as exc:  # noqa: BLE001
                    fail("ws reconnect after trap failed: %s" % exc)
                    break
        # Huge toy id (message stays under the 64 KiB cap).
        try:
            ws.send(ws_command("20", toy_id=json.dumps("t" * 20000)))
        except Exception:
            pass
        # 500 ids in one command.
        ids = ",".join('"toy%d":{"v":%d}' % (i, i % 21) for i in range(500))
        try:
            ws.send(
                json.dumps(
                    {
                        "type": "101",
                        "data": {"type": "command", "data": '{"id":{%s}}' % ids},
                    }
                )
            )
        except Exception:
            pass
    finally:
        ws_close_quietly(ws)
    ensure_alive(server, "control-link abuse")


def phase_origin_matrix(server):
    port = server.port

    def expect_http(name, origin, referer, expected, extra=None):
        status = http_status(
            port, "/GetToys", origin=origin, referer=referer, extra=extra
        )
        check(
            status == expected,
            "origin HTTP %s: %s (want %s)" % (name, status, expected),
        )

    expect_http("absent", None, None, 200)
    expect_http("null", "null", None, 403)
    expect_http("bare host", "127.0.0.1", None, 403)
    expect_http("bare host:port", "127.0.0.1:20010", None, 403)
    expect_http("data:", "data:text/html,x", None, 403)
    expect_http("evil", "https://evil.example", None, 403)
    expect_http("extension", EXT_ORIGIN, None, 200)
    expect_http("extension slash", EXT_ORIGIN + "/", None, 200)
    expect_http("extension :443", EXT_ORIGIN + ":443", None, 200)
    expect_http("mixed case", "HTTPS://EXTENSION.LOVENSE.COM", None, 200)
    expect_http("chrome-extension", "chrome-extension://abcdef", None, 200)
    expect_http("chrome-ext mixed", "Chrome-Extension://ABC", None, 200)
    expect_http("suffix evil", EXT_ORIGIN + ".evil.example", None, 403)
    expect_http("embedded", "https://evil.example/" + EXT_ORIGIN, None, 403)
    expect_http("allowed+evil referer", EXT_ORIGIN, "https://evil.example/page", 403)
    expect_http("absent+allowed referer", None, EXT_ORIGIN, 200)
    expect_http("absent+evil referer", None, "https://evil.example/page", 403)
    expect_http(
        "duplicate allowed evil",
        None,
        None,
        403,
        extra=[("Origin", EXT_ORIGIN), ("Origin", "https://evil.example")],
    )
    expect_http(
        "duplicate evil allowed",
        None,
        None,
        403,
        extra=[("Origin", "https://evil.example"), ("Origin", EXT_ORIGIN)],
    )
    expect_http(
        "duplicate allowed twice",
        None,
        None,
        403,
        extra=[("Origin", EXT_ORIGIN), ("Origin", EXT_ORIGIN)],
    )
    expect_http("padded", "  " + EXT_ORIGIN + "  ", None, 200)
    expect_http("uppercase evil", "HTTPS://EVIL.EXAMPLE", None, 403)
    expect_http("file:", "file:///tmp/x.html", None, 403)
    expect_http("about:blank", "about:blank", None, 403)

    def expect_ws(name, headers, expected):
        sock, status = ws_raw_handshake(port, headers)
        try:
            check(
                status == expected,
                "origin WS %s: %s (want %s)" % (name, status, expected),
            )
        finally:
            try:
                sock.close()
            except OSError:
                pass

    expect_ws("absent", [], 101)
    expect_ws("null", ["Origin: null"], 403)
    expect_ws("bare host", ["Origin: 127.0.0.1"], 403)
    expect_ws("data:", ["Origin: data:text/html,x"], 403)
    expect_ws("evil", ["Origin: https://evil.example"], 403)
    expect_ws("extension", ["Origin: " + EXT_ORIGIN], 101)
    expect_ws("extension :443", ["Origin: " + EXT_ORIGIN + ":443"], 101)
    expect_ws("mixed case", ["Origin: HTTPS://EXTENSION.LOVENSE.COM"], 101)
    expect_ws("chrome-extension", ["Origin: chrome-extension://abcdef"], 101)
    expect_ws("suffix evil", ["Origin: " + EXT_ORIGIN + ".evil.example"], 403)
    expect_ws(
        "allowed+evil referer",
        ["Origin: " + EXT_ORIGIN, "Referer: https://evil.example/page"],
        403,
    )
    expect_ws("absent+evil referer", ["Referer: https://evil.example/page"], 403)
    expect_ws("absent+allowed referer", ["Referer: " + EXT_ORIGIN + "/page"], 101)
    expect_ws(
        "duplicate allowed evil",
        ["Origin: " + EXT_ORIGIN, "Origin: https://evil.example"],
        403,
    )
    expect_ws(
        "duplicate evil allowed",
        ["Origin: https://evil.example", "Origin: " + EXT_ORIGIN],
        403,
    )
    expect_ws(
        "duplicate allowed twice",
        ["Origin: " + EXT_ORIGIN, "Origin: " + EXT_ORIGIN],
        403,
    )


def phase_ws_abuse(server):
    port = server.port

    # Invalid UTF-8 in a text frame (raw: websocket-client only encodes str).
    sock, status = ws_raw_handshake(port, ["Origin: " + ALLOWED_ORIGIN])
    try:
        check(status == 101, "ws abuse: handshake %s" % status)
        ws_send_frame(sock, 0x1, b"\xff\xfe\xfd\x80\x81")
        ws_send_frame(sock, 0x1, b'{"type":"101"}')
        time.sleep(0.05)
    finally:
        try:
            sock.close()
        except OSError:
            pass
    ensure_alive(server, "invalid UTF-8 text frame")

    # Binary frames, then a valid text command on the same socket.
    ws = ws_connect(port)
    try:
        for _ in range(5):
            ws.send_binary(b"\x00\xff\xfe" * 100)
        ws.send(ws_command("20"))
        time.sleep(0.1)
    finally:
        ws_close_quietly(ws)
    ensure_alive(server, "binary frames")

    # Oversized text frame: over the 64 KiB cap; connection must fail, the
    # server must not.
    ws = ws_connect(port, timeout=5)
    rejected = False
    try:
        try:
            ws.send("x" * (70 * 1024))
            ws.settimeout(3)
            while True:
                opcode, data = ws.recv_data()
                if opcode == websocket.ABNF.OPCODE_CLOSE:
                    rejected = True
                    break
        except Exception:  # noqa: BLE001 - close/timeout are both fine
            rejected = True
    finally:
        ws_close_quietly(ws)
    check(rejected, "oversized 70 KiB frame was not closed")
    ensure_alive(server, "oversized frame")

    # 100 rapid connect/disconnect cycles (half of them without a close
    # frame, to stress teardown).
    rapid_failures = 0
    for index in range(100):
        try:
            ws = ws_connect(port, timeout=3)
            if index % 2:
                try:
                    ws.sock.close()
                except OSError:
                    pass
            else:
                ws_close_quietly(ws)
        except Exception:  # noqa: BLE001
            rapid_failures += 1
    check(rapid_failures <= 10, "rapid connect: %d/100 failed" % rapid_failures)
    ensure_alive(server, "rapid connects")

    # Plain TCP connects that never send anything, then vanish.
    for _ in range(100):
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=2)
            sock.close()
        except OSError:
            pass
    ensure_alive(server, "bare TCP churn")


def analyse_host_output(server, returncode):
    print("--- host stderr (tail) ---")
    lines = server.stderr.splitlines()
    for line in lines[-20:]:
        print("  " + line[:200])
    levels = []
    for line in lines:
        if line.startswith("SET "):
            try:
                levels.append(int(line.split()[1]))
            except (IndexError, ValueError):
                pass
        elif line.startswith("OOB "):
            fail("fake toy received out-of-range level: " + line)
    bad = [level for level in levels if level < 0 or level > 20]
    if bad:
        fail("out-of-range levels delivered to ToyControl: %r" % bad[:20])
    print(
        "levels delivered: %d, range [%s..%s]"
        % (len(levels), min(levels) if levels else "-", max(levels) if levels else "-")
    )
    counts = None
    for line in server.stdout.splitlines():
        if line.startswith("COUNTS "):
            counts = line
    print(counts or "COUNTS line missing")
    if counts:
        for token in counts.split()[1:]:
            name, _, value = token.partition("=")
            if name == "oob" and value != "0":
                fail("host reports oob=%s" % value)
    if returncode != 0:
        fail("host exited with code %s" % returncode)


def main():
    server = None
    try:
        server = Server(HOST_BIN)
        run = [
            ("http_zoo", phase_http_zoo),
            ("vibrate_abuse", phase_vibrate_abuse),
            ("origin_matrix", phase_origin_matrix),
            ("ws_abuse", phase_ws_abuse),
        ]
        for name, fn in run:
            try:
                fn(server)
            except Crash:
                raise
            except Exception as exc:  # noqa: BLE001 - report, keep going
                fail("%s raised %s: %s" % (name, type(exc).__name__, exc))
            phase_end(server, name)
    except Crash as exc:
        fail(str(exc))
    except Exception as exc:  # noqa: BLE001
        fail("harness error: %s: %s" % (type(exc).__name__, exc))
    finally:
        if server is not None:
            returncode = server.finish()
            analyse_host_output(server, returncode)

    print("checks=%d failures=%d" % (CHECKS, len(FAILS)))
    if FAILS:
        print("connect fuzz: FAILED")
        return 1
    print("connect fuzz: PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
