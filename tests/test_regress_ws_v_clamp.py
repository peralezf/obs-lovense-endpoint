#!/usr/bin/env python3
"""Regression test: control-link `v` clamp semantics (connect_protocol.cpp).

Drives the real ConnectServer (tests/connect_test_host) and asserts the exact
level each wire shape delivers, against the captured format in
connect_protocol.hpp (v numeric 0-20, release = operateType:2 + v:0):

  {"v":20}      -> 20                     (captured format, unchanged)
  {"v":0}       -> 0  (release delivered) (unchanged)
  {"v":10.9}    -> 10  (float truncation, unchanged)
  {"v":21}      -> 20  (clamp up, matches HTTP /Vibrate)
  {"v":1e300}   -> 20  (was UB/INT_MIN before the clamp fix; clamped)
  {"v":-5}      -> 0   (fail-safe stop, not skipped)
  {"v":"10"}    -> skipped (non-number; same as the pre-clamp parser)
  {"v":true}    -> skipped
  v missing     -> skipped

Skips must NOT deliver a level (old behavior: get<int>() threw -> continue).

Usage: python3 tests/test_regress_ws_v_clamp.py <connect_test_host binary>
"""

import json
import select
import subprocess
import sys
import time

import websocket

HOST_WAIT = 5.0
AFTER_COMMAND = 0.4


def ws_command(value_json, toy_id='"toy1"', extra=""):
    inner = '{"version":4,"cate":"id","id":{%s:{"v":%s}%s}}' % (
        toy_id,
        value_json,
        extra,
    )
    return json.dumps(
        {
            "type": "101",
            "from": "system",
            "data": {"type": "command", "data": inner},
        }
    )


class Host:
    def __init__(self, binary):
        self.proc = subprocess.Popen(
            [binary],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        port = None
        deadline = time.time() + HOST_WAIT
        while port is None and time.time() < deadline:
            line = self.proc.stdout.readline()
            if line.startswith("PORT="):
                port = int(line.strip().split("=")[1])
        if port is None:
            raise RuntimeError("harness: host did not report a port")
        self.port = port
        self.sets = []  # levels seen on stderr, in order

    def drain_stderr(self, wait):
        """Collect 'SET <n>' lines arriving within `wait` seconds."""
        end = time.time() + wait
        while True:
            remaining = end - time.time()
            if remaining <= 0:
                break
            ready, _, _ = select.select([self.proc.stderr], [], [], remaining)
            if not ready:
                break
            line = self.proc.stderr.readline()
            if line.startswith("SET "):
                self.sets.append(int(line.split()[1]))

    def send_ws(self, payload):
        # The control-link socket origin-gates its handshake
        # (ConnectServer::start validate handler); mirror the captured
        # extension origin, same as tests/connect_fuzz.py.
        ws = websocket.create_connection(
            "ws://127.0.0.1:%d/ws" % self.port,
            timeout=HOST_WAIT,
            origin="https://extension.lovense.com",
        )
        ws.send(payload)
        ws.close()

    def command(self, value_json, toy_id='"toy1"', extra=""):
        before = len(self.sets)
        self.send_ws(ws_command(value_json, toy_id, extra))
        self.drain_stderr(AFTER_COMMAND)
        return self.sets[before:]

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=HOST_WAIT)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def main():
    if len(sys.argv) != 2:
        print("usage: test_regress_ws_v_clamp.py <connect_test_host>")
        return 2
    failures = []
    host = Host(sys.argv[1])
    # Warm up the WS path: the first connection/handshake can outlast the
    # per-command drain window and would smear SET lines across checks.
    # Repeat until one SET is actually observed (bounded).
    for _ in range(5):
        if host.command("1"):
            break
    else:
        raise RuntimeError("harness: no SET line from the host")

    def check(name, value_json, expected, toy_id='"toy1"', extra=""):
        got = host.command(value_json, toy_id, extra)
        if got != expected:
            failures.append("%s: expected SET %s, got %s" % (name, expected, got))
        else:
            print("%s: OK" % name)

    # Captured wire format (unchanged baseline).
    check("numeric 20", "20", [20])
    check("numeric 0 (release)", "0", [0])
    # Clamp-up: matches the HTTP /Vibrate parser (parse_level clamps >20).
    check("numeric 21 clamps", "21", [20])
    # Floats: truncated toward zero (same as the old static_cast<int>).
    check("float 10.9 truncates", "10.9", [10])
    # Pathological float: clamped to max (was UB / INT_MIN before the fix).
    check("1e300 clamps", "1e300", [20])
    # Negative number: delivered as 0 (stop), not skipped.
    check("negative -5 -> 0", "-5", [0])
    # Release command exactly as captured: operateType:2 + v:0.
    check("release operateType:2", "0", [0], extra=',"operateType":2')
    # Non-numbers are skipped: no command at all (same as the old parser).
    check("string v skipped", '"10"', [])
    check("bool v skipped", "true", [])
    check("null v skipped", "null", [])
    # Missing v entirely: skipped (the contains("v") guard predates the fix).
    inner = '{"version":4,"cate":"id","id":{"toy1":{}}}'
    payload = json.dumps(
        {"type": "101", "from": "system", "data": {"type": "command", "data": inner}}
    )
    before = len(host.sets)
    host.send_ws(payload)
    host.drain_stderr(AFTER_COMMAND)
    if host.sets[before:] != []:
        failures.append("missing v: expected no SET, got %s" % host.sets[before:])
    else:
        print("missing v skipped: OK")
    # Second toy untouched by every skip: one more numeric command routes.
    check("toy routing still live", "5", [5])

    host.stop()
    if failures:
        for f in failures:
            print("FAIL: %s" % f)
        print("v-clamp regression: FAILED")
        return 1
    print("v-clamp regression: PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
