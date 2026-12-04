#!/usr/bin/env bash
#
# obs_soak_smoke.sh -- sustained-load soak test of the SmartCam relay inside
# a REAL OBS process.
#
# Stage/launch identical in spirit to tests/obs_e2e_smoke.sh: throwaway HOME,
# staged user plugin, headless (QT_QPA_PLATFORM=offscreen) OBS, and a hard
# rule that this harness NEVER frees ports itself. tests/obs_soak_peer.py then
# drives two concurrent workloads through the real 11000 relay for the whole
# duration:
#
#   * 2 long-lived cam+smart pairs relaying small 202 frames continuously at
#     ~10 frames/s each (alternating direction),
#   * a transient cam+smart pair every ~2 s: 105 handshake, one 101 state
#     envelope (~70 KB componentsMap every 10th pair), one 202, disconnect.
#
# While the peers run, OBS RSS, open fd count and thread count are sampled
# from /proc/<pid> every 10 s and tabulated with the peer ok/fail counters.
# The run fails on: OBS exit, crash/sanitizer signature, any peer phase
# failure, RSS growth > 64 MB after warmup, thread growth > 20 after warmup,
# or fd growth > 50 with a strictly rising tail (no plateau).
#
# Preconditions
#   * Plugin built first (default: build/obs-lovense-endpoint.so, or pass the
#     .so path as argument 1). CTest does not build tests.
#   * Ports 127.0.0.1:11000 and 127.0.0.1:20010 must be free; the plugin binds
#     11000 exactly. If they are held this script exits 77 (CTest skip) and
#     prints the holders plus the re-run command. It never stops the holder.
#   * Python 3 with websocket-client + pycryptodome (same deps as
#     tests/smart_transport.py).
#   * Linux with OBS Studio on PATH (/usr/bin/obs by default, override
#     OBS_BIN).
#
# Exit codes
#   0  soak passed
#   1  soak failed (assertion, crash, leak/hang, or peer failure)
#   2  usage / setup error (missing .so, missing metadata, bad duration)
#   77 CTest skip: ports busy, OBS missing, or missing Python dependencies
#
# Usage
#   tests/obs_soak_smoke.sh [path/to/obs-lovense-endpoint.so] [duration-s]
#
# Environment overrides
#   OBS_BIN                OBS executable (default /usr/bin/obs)
#   OBS_SOAK_STARTUP_WAIT  seconds to wait for plugin readiness (default 20)
#   OBS_SOAK_TERM_WAIT     seconds to wait after SIGTERM (default 5)
#   PYTHON_BIN             python interpreter (default python3)

set -u -o pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/.." && pwd)
PLUGIN_SO=${1:-"$REPO_ROOT/build/obs-lovense-endpoint.so"}
DURATION=${2:-900}
OBS_BIN=${OBS_BIN:-/usr/bin/obs}
STARTUP_WAIT=${OBS_SOAK_STARTUP_WAIT:-20}
TERM_WAIT=${OBS_SOAK_TERM_WAIT:-5}
PYTHON_BIN=${PYTHON_BIN:-python3}

RELAY_PORT=11000
PORTS=("$RELAY_PORT" 20010)
TMP_HOME=
OBS_PID=
PEER_PID=
LOG_FILE=
PEER_LOG=
STATS_FILE=
CSV_FILE=
SAVED_LOG=
SAVED_CSV=
SAVED_PEER_LOG=
FAILED=0
CRASH=no
PEER_OK=0
PEER_FAIL=0

log()  { printf '%s\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; FAILED=1; }

is_listening() {
	local port=$1
	if command -v ss >/dev/null 2>&1; then
		ss -H -ltn "sport = :$port" 2>/dev/null | grep -q .
	else
		(exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null
	fi
}

port_holders() {
	# Human-readable holder evidence; empty when not visible (needs the
	# process to belong to us or root privileges).
	local port=$1 line
	line=$(ss -ltnp "sport = :$port" 2>/dev/null | tail -n +2 | head -1)
	[[ -n "$line" ]] && printf '%s\n' "$line"
}

cleanup() {
	if [[ -n "$PEER_PID" ]] && kill -0 "$PEER_PID" 2>/dev/null; then
		kill -TERM "$PEER_PID" 2>/dev/null
		for _ in 1 2 3; do
			sleep 1
			kill -0 "$PEER_PID" 2>/dev/null || break
		done
		kill -KILL "$PEER_PID" 2>/dev/null
		wait "$PEER_PID" 2>/dev/null
	fi
	PEER_PID=
	if [[ -n "$OBS_PID" ]] && kill -0 "$OBS_PID" 2>/dev/null; then
		kill -TERM "$OBS_PID" 2>/dev/null
		for _ in $(seq 1 "$TERM_WAIT"); do
			sleep 1
			kill -0 "$OBS_PID" 2>/dev/null || break
		done
		kill -KILL "$OBS_PID" 2>/dev/null
		wait "$OBS_PID" 2>/dev/null
	fi
	OBS_PID=
	# Keep the log, the sample table and the peer log (cheap) so a failure
	# path stays inspectable after the throwaway HOME is removed. Stable
	# per-duration names so a short pass is not clobbered by a long one.
	local tmpdir=${TMPDIR:-/tmp}
	if [[ -n "$LOG_FILE" && -r "$LOG_FILE" ]]; then
		SAVED_LOG="$tmpdir/obs-lovense-soak-${DURATION}s-last.log"
		cp -- "$LOG_FILE" "$SAVED_LOG" 2>/dev/null || SAVED_LOG=
	fi
	if [[ -n "$CSV_FILE" && -r "$CSV_FILE" ]]; then
		SAVED_CSV="$tmpdir/obs-lovense-soak-${DURATION}s-last.csv"
		cp -- "$CSV_FILE" "$SAVED_CSV" 2>/dev/null || SAVED_CSV=
	fi
	if [[ -n "$PEER_LOG" && -r "$PEER_LOG" ]]; then
		SAVED_PEER_LOG="$tmpdir/obs-lovense-soak-${DURATION}s-peer-last.log"
		cp -- "$PEER_LOG" "$SAVED_PEER_LOG" 2>/dev/null || SAVED_PEER_LOG=
	fi
	[[ -n "$TMP_HOME" && -d "$TMP_HOME" ]] && rm -rf -- "$TMP_HOME"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# ---- preconditions -------------------------------------------------------
if [[ ! "$DURATION" =~ ^[0-9]+$ ]] || ((DURATION <= 0)); then
	log "ERROR: duration must be a positive integer (seconds), got: $DURATION"
	exit 2
fi

if [[ ! -x "$OBS_BIN" ]]; then
	log "SKIP: OBS executable not found: $OBS_BIN"
	exit 77
fi

if ! "$PYTHON_BIN" -c 'import websocket, Crypto' 2>/dev/null; then
	log "SKIP: $PYTHON_BIN lacks websocket-client / pycryptodome"
	log "      install with: $PYTHON_BIN -m pip install --user websocket-client pycryptodome"
	exit 77
fi

BUSY=()
for p in "${PORTS[@]}"; do
	is_listening "$p" && BUSY+=("$p")
done
if ((${#BUSY[@]})); then
	log "SKIP: port(s) ${BUSY[*]} already listening; not touching them."
	log "      The plugin binds 127.0.0.1:11000 exactly; this harness never"
	log "      stops whatever holds the ports. Holder(s):"
	for p in "${BUSY[@]}"; do
		port_holders "$p" | sed 's/^/        /'
	done
	if command -v ss >/dev/null 2>&1; then
		log "      Listening sockets:"
		ss -ltnp 2>/dev/null | awk 'NR == 1 || /:11000 |:20010 /' | sed 's/^/        /'
	fi
	log "      Free those ports, then run:"
	log "        $0 ${PLUGIN_SO#"$REPO_ROOT"/} $DURATION"
	exit 77
fi

if [[ ! -r "$PLUGIN_SO" ]]; then
	log "ERROR: plugin .so not found: $PLUGIN_SO"
	log "Build it first: cmake --build build --target obs-lovense-endpoint"
	exit 2
fi
for f in "$REPO_ROOT/obs.json" "$REPO_ROOT/data/locale/en-US.ini" \
	"$SCRIPT_DIR/obs_soak_peer.py" "$SCRIPT_DIR/smart_transport.py"; do
	if [[ ! -r "$f" ]]; then
		log "ERROR: required file missing: $f"
		exit 2
	fi
done

# ---- isolated HOME + staged plugin --------------------------------------
TMP_HOME=$(mktemp -d "${TMPDIR:-/tmp}/obs-lovense-soak.XXXXXX") || exit 2
OBS_CFG="$TMP_HOME/.config/obs-studio"
PLUGIN_DIR="$OBS_CFG/plugins/obs-lovense-endpoint"
mkdir -p "$PLUGIN_DIR/bin/64bit" "$PLUGIN_DIR/data/locale" "$OBS_CFG" || exit 2
cp -- "$PLUGIN_SO" "$PLUGIN_DIR/bin/64bit/obs-lovense-endpoint.so" || exit 2
cp -- "$REPO_ROOT/obs.json" "$PLUGIN_DIR/obs.json" || exit 2
cp -- "$REPO_ROOT/data/locale/en-US.ini" "$PLUGIN_DIR/data/locale/en-US.ini" || exit 2
# Suppress first-run wizard / exit confirmation in the throwaway profile.
printf '[General]\nFirstRun=false\nConfirmOnExit=false\n' >"$OBS_CFG/user.ini"

LOG_FILE="$TMP_HOME/obs-soak.log"
PEER_LOG="$TMP_HOME/peer.log"
STATS_FILE="$TMP_HOME/stats.json"
CSV_FILE="$TMP_HOME/samples.csv"
printf 'time,rss_kb,fds,threads,ok,fail\n' >"$CSV_FILE"

log "== OBS relay soak =="
log "plugin   : $PLUGIN_SO"
log "obs      : $OBS_BIN ($("$OBS_BIN" --version 2>/dev/null | head -1))"
log "duration : ${DURATION}s (sampling every 10s)"
log "home     : $TMP_HOME"

# ---- launch OBS offscreen ------------------------------------------------
env HOME="$TMP_HOME" QT_QPA_PLATFORM=offscreen \
	"$OBS_BIN" --multi --disable-missing-files-check \
	--minimize-to-tray --verbose >"$LOG_FILE" 2>&1 &
OBS_PID=$!

DEADLINE=$((SECONDS + STARTUP_WAIT))
while ((SECONDS < DEADLINE)); do
	kill -0 "$OBS_PID" 2>/dev/null || break
	grep -q '\[Lovense endpoint\] listening on 127\.0\.0\.1:11000' "$LOG_FILE" 2>/dev/null && break
	grep -qE '\[Lovense endpoint\] (start failed|module startup failed)' "$LOG_FILE" 2>/dev/null && break
	sleep 1
done

# ---- readiness assertions -----------------------------------------------
MODULE_LOG=no
grep -q 'Loading module: obs-lovense-endpoint\.so' "$LOG_FILE" 2>/dev/null && MODULE_LOG=yes
[[ "$MODULE_LOG" == yes ]] || fail "plugin module did not load (no 'Loading module' line)"

LISTEN_LOG=no
grep -q '\[Lovense endpoint\] listening on 127\.0\.0\.1:11000' "$LOG_FILE" 2>/dev/null && LISTEN_LOG=yes
RELAY_SOCKET=no
is_listening "$RELAY_PORT" && RELAY_SOCKET=yes
if [[ "$LISTEN_LOG" != yes && "$RELAY_SOCKET" != yes ]]; then
	fail "11000 relay not listening (no log line, socket closed)"
fi

START_FAILED=no
grep -q '\[Lovense endpoint\] start failed' "$LOG_FILE" 2>/dev/null && START_FAILED=yes
grep -q '\[Lovense endpoint\] module startup failed' "$LOG_FILE" 2>/dev/null && START_FAILED=yes
[[ "$START_FAILED" == no ]] || fail "plugin logged a startup/bind failure"

if [[ "$FAILED" -ne 0 ]]; then
	log "----- OBS log tail -----"
	tail -n 40 "$LOG_FILE" 2>/dev/null
	log ""
	log "RESULT: FAIL (plugin never became ready)"
	exit 1
fi

# ---- helpers -------------------------------------------------------------
obs_metric() { # <pid> <VmRSS|Threads> -> value or 0
	local pid=$1 key=$2
	awk -v k="$key:" '$1==k {print $2; found=1} END {if (!found) print 0}' \
		"/proc/$pid/status" 2>/dev/null || echo 0
}

peer_stats() { # sets PEER_OK / PEER_FAIL from the peer's stats file
	local out
	out=$("$PYTHON_BIN" - "$STATS_FILE" 2>/dev/null <<'PY'
import json
import sys
try:
    with open(sys.argv[1], encoding="utf-8") as fh:
        data = json.load(fh)
    print(int(data.get("ok", 0)), int(data.get("fail", 0)))
except Exception:
    print(0, 0)
PY
)
	read -r PEER_OK PEER_FAIL <<<"$out"
	PEER_OK=${PEER_OK:-0}
	PEER_FAIL=${PEER_FAIL:-0}
}

print_table_header() {
	printf '%-6s %9s %5s %8s %8s %6s\n' time rss_mb fds threads ok fail
}

# ---- run the soak peer ---------------------------------------------------
log "-- starting soak peers (${DURATION}s) --"
SOAK_START=$SECONDS
PYTHONUNBUFFERED=1 PYTHONDONTWRITEBYTECODE=1 \
	"$PYTHON_BIN" "$SCRIPT_DIR/obs_soak_peer.py" "$RELAY_PORT" "$DURATION" \
	"$STATS_FILE" >"$PEER_LOG" 2>&1 &
PEER_PID=$!

# ---- sample loop ---------------------------------------------------------
SAMPLE_COUNT=0
PEER_DIED_EARLY=no
OBS_EXIT_STATUS=
for ((target = 0; target <= DURATION; target += 10)); do
	while :; do
		now=$((SECONDS - SOAK_START))
		rem=$((target - now))
		((rem <= 0)) && break
		sleep "$rem"
	done

	if ! kill -0 "$OBS_PID" 2>/dev/null; then
		wait "$OBS_PID" 2>/dev/null
		OBS_EXIT_STATUS=$?
		OBS_PID=
		fail "OBS process exited during soak (status ${OBS_EXIT_STATUS:-unknown})"
		break
	fi
	if ((target < DURATION - 5)) && ! kill -0 "$PEER_PID" 2>/dev/null; then
		PEER_DIED_EARLY=yes
		fail "soak peer exited early at t=${target}s"
		break
	fi

	local_rss_kb=$(obs_metric "$OBS_PID" VmRSS)
	local_fds=$(find /proc/"$OBS_PID"/fd -mindepth 1 -maxdepth 1 2>/dev/null | wc -l)
	local_threads=$(obs_metric "$OBS_PID" Threads)
	peer_stats
	local_rss_mb=$(awk -v kb="$local_rss_kb" 'BEGIN {printf "%.1f", kb / 1024}')
	print_table_header
	printf '%-6s %9s %5s %8s %8s %6s\n' \
		"${target}s" "$local_rss_mb" "$local_fds" "$local_threads" \
		"$PEER_OK" "$PEER_FAIL"
	printf '%s,%s,%s,%s,%s,%s\n' \
		"$target" "$local_rss_kb" "$local_fds" "$local_threads" \
		"$PEER_OK" "$PEER_FAIL" >>"$CSV_FILE"
	SAMPLE_COUNT=$((SAMPLE_COUNT + 1))
	if ((PEER_FAIL > 0)); then
		fail "peer reported ${PEER_FAIL} failure(s) by t=${target}s"
	fi
done
unset local_rss_kb local_fds local_threads local_rss_mb

# ---- collect peer result -------------------------------------------------
PEER_RC=
if ((SAMPLE_COUNT < 2)); then
	fail "not enough samples collected (${SAMPLE_COUNT})"
fi
if [[ "$PEER_DIED_EARLY" == no && -n "$PEER_PID" ]]; then
	# The peer stops itself at the end of the duration; only force it after
	# a grace period so a wedged peer is reported, not mistaken for a pass.
	for _ in $(seq 1 30); do
		kill -0 "$PEER_PID" 2>/dev/null || break
		sleep 1
	done
	if kill -0 "$PEER_PID" 2>/dev/null; then
		kill -TERM "$PEER_PID" 2>/dev/null
		sleep 2
		kill -KILL "$PEER_PID" 2>/dev/null
	fi
fi
if [[ -n "$PEER_PID" ]]; then
	wait "$PEER_PID" 2>/dev/null
	PEER_RC=$?
	PEER_PID=
	peer_stats
	if [[ "$PEER_RC" -eq 77 ]]; then
		log "SKIP: soak peer reports missing Python dependencies"
		exit 77
	elif [[ "$PEER_RC" -ne 0 ]]; then
		fail "soak peer failed (rc=$PEER_RC)"
	fi
fi

# ---- crash signature -----------------------------------------------------
CRASH_RE='Segmentation fault|AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:.*sanitiz|[Aa]borted \(core dumped\)|core dumped'
if grep -Eq "$CRASH_RE" "$LOG_FILE" 2>/dev/null; then
	CRASH=yes
	fail "crash/sanitizer signature in OBS log"
fi

# ---- resource growth analysis -------------------------------------------
ANALYSIS_RC=0
"$PYTHON_BIN" - "$CSV_FILE" "$DURATION" <<'PY' || ANALYSIS_RC=$?
import csv
import sys


def slope_per_minute(points, key):
    xs = [p["t"] for p in points]
    ys = [p[key] for p in points]
    n = len(points)
    if n < 2:
        return 0.0
    mx = sum(xs) / n
    my = sum(ys) / n
    denom = sum((x - mx) ** 2 for x in xs)
    if denom == 0:
        return 0.0
    return sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / denom * 60.0


def load(path):
    rows = []
    with open(path, newline="", encoding="utf-8") as fh:
        for record in csv.DictReader(fh):
            try:
                rows.append(
                    {
                        "t": int(record["time"]),
                        "rss": int(record["rss_kb"]) / 1024.0,
                        "fds": int(record["fds"]),
                        "threads": int(record["threads"]),
                        "ok": int(record["ok"]),
                        "fail": int(record["fail"]),
                    }
                )
            except (KeyError, TypeError, ValueError):
                continue
    return rows


def main():
    path, duration = sys.argv[1], int(sys.argv[2])
    rows = load(path)
    if len(rows) < 2:
        print(f"ANALYSIS: only {len(rows)} usable sample(s); cannot fit a slope")
        return 1

    cutoff = 60 if duration >= 180 else max(30, duration // 3)
    warmup = [r for r in rows if r["t"] <= cutoff] or rows[:1]
    post = [r for r in rows if r["t"] > cutoff]
    if len(post) < 2:
        post = rows[len(rows) // 2:] or rows[-2:]

    base = warmup[-1]
    base_rss, base_fds, base_threads = base["rss"], base["fds"], base["threads"]
    max_rss = max(r["rss"] for r in post)
    max_fds = max(r["fds"] for r in post)
    max_threads = max(r["threads"] for r in post)
    rss_growth = max_rss - base_rss
    fd_growth = max_fds - base_fds
    thread_growth = max_threads - base_threads

    print(
        "ANALYSIS: samples=%d warmup<=%ds post=%d "
        "slope rss=%+.2f MB/min fd=%+.2f/min threads=%+.2f/min"
        % (
            len(rows),
            cutoff,
            len(post),
            slope_per_minute(post, "rss"),
            slope_per_minute(post, "fds"),
            slope_per_minute(post, "threads"),
        )
    )
    print(
        "ANALYSIS: rss %.1f -> %.1f MB (growth %+.1f, limit +64)"
        % (base_rss, max_rss, rss_growth)
    )
    print(
        "ANALYSIS: fds %d -> %d (growth %+d, limit +50 without plateau)"
        % (base_fds, max_fds, fd_growth)
    )
    print(
        "ANALYSIS: threads %d -> %d (growth %+d, limit +20)"
        % (base_threads, max_threads, thread_growth)
    )

    failures = []
    if rss_growth > 64.0:
        failures.append(
            "RSS grew %.1f MB after warmup (limit +64 MB)" % rss_growth
        )
    fd_tail = [r["fds"] for r in post][-3:]
    monotonic_tail = len(fd_tail) == 3 and fd_tail[0] < fd_tail[1] < fd_tail[2]
    if fd_growth > 50 and monotonic_tail:
        failures.append(
            "fd count grew %d (limit +50) with a strictly rising tail %s"
            % (fd_growth, fd_tail)
        )
    elif fd_growth > 50:
        print(
            "ANALYSIS: note: fd growth %d > +50 but the tail plateaus/falls %s"
            % (fd_growth, fd_tail)
        )
    if thread_growth > 20:
        failures.append(
            "thread count grew %d after warmup (limit +20)" % thread_growth
        )

    for reason in failures:
        print(f"ANALYSIS: FAIL: {reason}")
    return 1 if failures else 0


sys.exit(main())
PY

if [[ "$ANALYSIS_RC" -ne 0 ]]; then
	fail "resource growth limits exceeded (see ANALYSIS lines above)"
fi

# ---- stop OBS ------------------------------------------------------------
STOP_MODE="not running"
if [[ -n "$OBS_PID" ]] && kill -0 "$OBS_PID" 2>/dev/null; then
	kill -TERM "$OBS_PID" 2>/dev/null
	TERMINATED=no
	for _ in $(seq 1 "$TERM_WAIT"); do
		sleep 1
		if ! kill -0 "$OBS_PID" 2>/dev/null; then
			TERMINATED=yes
			break
		fi
	done
	if [[ "$TERMINATED" == yes ]]; then
		wait "$OBS_PID" 2>/dev/null
		STOP_MODE="SIGTERM, exited"
	else
		kill -KILL "$OBS_PID" 2>/dev/null
		wait "$OBS_PID" 2>/dev/null
		STOP_MODE="SIGTERM ignored for ${TERM_WAIT}s, then SIGKILL"
	fi
	OBS_PID=
elif [[ -n "$OBS_EXIT_STATUS" ]]; then
	STOP_MODE="exited on its own (status $OBS_EXIT_STATUS)"
fi

# ---- summary -------------------------------------------------------------
log ""
log "duration        : ${DURATION}s"
log "samples         : $SAMPLE_COUNT"
log "peer rc         : ${PEER_RC:-not-run} (ok=${PEER_OK} fail=${PEER_FAIL})"
log "crash signature : $CRASH"
log "termination     : $STOP_MODE"
log "obs log         : ${SAVED_LOG:-not saved}"
log "samples csv     : ${SAVED_CSV:-not saved}"
log "peer log        : ${SAVED_PEER_LOG:-not saved}"

if [[ "$FAILED" -ne 0 ]]; then
	log ""
	log "RESULT: FAIL"
	log "----- OBS log tail -----"
	tail -n 40 "$LOG_FILE" 2>/dev/null
	log "----- peer output tail -----"
	tail -n 20 "$PEER_LOG" 2>/dev/null
	log "----- samples -----"
	cat "$CSV_FILE" 2>/dev/null
	exit 1
fi
log ""
log "RESULT: PASS"
exit 0
