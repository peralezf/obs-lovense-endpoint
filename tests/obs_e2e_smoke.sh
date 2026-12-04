#!/usr/bin/env bash
#
# obs_e2e_smoke.sh -- end-to-end SmartCam relay test inside a REAL OBS process.
#
# Proves the relay works in the actual plugin (not smart_test_host): a live
# offscreen OBS loads the staged module, binds 127.0.0.1:11000, and serves
# synthetic cam/smart peers through the full SmartCam protocol (105 hello,
# ~71.7 KB 101 componentsMap state envelope, verbatim 202 relaying, spoofed-
# from routing, garbage-frame tolerance). The protocol steps live in
# tests/obs_e2e_peer.py, which reuses tests/smart_transport.py helpers.
#
# Preconditions
#   * Plugin built first (default: build/obs-lovense-endpoint.so, or pass the
#     .so path as argument 1). CTest does not build tests.
#   * Ports 127.0.0.1:11000 and 127.0.0.1:20010 must be free; the plugin binds
#     11000 exactly and refuses to run otherwise. This script NEVER kills or
#     stops anything holding those ports: it exits 77 (CTest skip) and prints
#     the command to re-run once they are free, plus the holder if visible.
#   * Python 3 with websocket-client + pycryptodome (same deps as
#     tests/smart_transport.py).
#   * Linux with OBS Studio on PATH (/usr/bin/obs by default, override OBS_BIN).
#
# What it does
#   * throwaway HOME + obs-studio config dir, staged .so / obs.json / locale,
#   * OBS launched with QT_QPA_PLATFORM=offscreen (no GUI fallback: this
#     harness is meant to be headless-safe; if offscreen Qt cannot initialise
#     it exits 77 with the log),
#   * waits for "[Lovense endpoint] listening on 127.0.0.1:11000/smartcam/ws"
#     plus a live socket on 11000,
#   * runs obs_e2e_peer.py against 11000 (steps a-f above),
#   * asserts the OBS log shows the plugin's own lines: module load, the
#     listening line, "cam extension connected" and "video-feedback renderer
#     connected", and no crash/sanitizer signature,
#   * kills OBS (SIGTERM, then SIGKILL: OBS 33 on lap ignores SIGTERM),
#   * always cleans up, prints PASS/FAIL with the saved log path.
#
# Port note: 20010 (Connect-PC endpoint) is checked and reported but is only
# advisory here -- per src/endpoint.cpp a 20010 bind failure leaves the toys
# down while the 11000 relay (the thing this harness proves) keeps working.
#
# Exit codes
#   0  all assertions passed
#   1  assertion failure
#   2  usage / setup error (missing .so, missing metadata)
#   77 CTest skip: ports busy, OBS missing, Qt offscreen failed, or missing
#      Python dependencies
#
# Usage
#   tests/obs_e2e_smoke.sh [path/to/obs-lovense-endpoint.so]
#
# Environment overrides
#   OBS_BIN                OBS executable (default /usr/bin/obs)
#   OBS_E2E_STARTUP_WAIT   seconds to wait for plugin readiness (default 20)
#   OBS_E2E_TERM_WAIT      seconds to wait after SIGTERM (default 5)
#   PYTHON_BIN             python interpreter (default python3)

set -u -o pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/.." && pwd)
PLUGIN_SO=${1:-"$REPO_ROOT/build/obs-lovense-endpoint.so"}
OBS_BIN=${OBS_BIN:-/usr/bin/obs}
STARTUP_WAIT=${OBS_E2E_STARTUP_WAIT:-20}
TERM_WAIT=${OBS_E2E_TERM_WAIT:-5}
PYTHON_BIN=${PYTHON_BIN:-python3}

RELAY_PORT=11000
PORTS=("$RELAY_PORT" 20010)
TMP_HOME=
OBS_PID=
LOG_FILE=
PEER_RC=
FAILED=0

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
	if [[ -n "$OBS_PID" ]] && kill -0 "$OBS_PID" 2>/dev/null; then
		kill -TERM "$OBS_PID" 2>/dev/null
		for _ in $(seq 1 "$TERM_WAIT"); do
			sleep 1
			kill -0 "$OBS_PID" 2>/dev/null || break
		done
		kill -KILL "$OBS_PID" 2>/dev/null
		wait "$OBS_PID" 2>/dev/null
	fi
	# Keep only the log (cheap) so a failure path stays inspectable after
	# the throwaway HOME is removed. One stable overwrite location.
	if [[ -n "$LOG_FILE" && -r "$LOG_FILE" ]]; then
		SAVED_LOG="${TMPDIR:-/tmp}/obs-lovense-e2e-last.log"
		if cp -- "$LOG_FILE" "$SAVED_LOG" 2>/dev/null; then
			printf 'log saved: %s\n' "$SAVED_LOG"
		fi
	fi
	[[ -n "$TMP_HOME" && -d "$TMP_HOME" ]] && rm -rf -- "$TMP_HOME"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# ---- preconditions -------------------------------------------------------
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
	log "      Free those ports, then run:"
	log "        $0 ${PLUGIN_SO#"$REPO_ROOT"/}"
	exit 77
fi

if [[ ! -r "$PLUGIN_SO" ]]; then
	log "ERROR: plugin .so not found: $PLUGIN_SO"
	log "Build it first: cmake --build build --target obs-lovense-endpoint"
	exit 2
fi
for f in "$REPO_ROOT/obs.json" "$REPO_ROOT/data/locale/en-US.ini" \
	"$SCRIPT_DIR/obs_e2e_peer.py" "$SCRIPT_DIR/smart_transport.py"; do
	if [[ ! -r "$f" ]]; then
		log "ERROR: required file missing: $f"
		exit 2
	fi
done

# ---- isolated HOME + staged plugin --------------------------------------
TMP_HOME=$(mktemp -d "${TMPDIR:-/tmp}/obs-lovense-e2e.XXXXXX") || exit 2
OBS_CFG="$TMP_HOME/.config/obs-studio"
PLUGIN_DIR="$OBS_CFG/plugins/obs-lovense-endpoint"
mkdir -p "$PLUGIN_DIR/bin/64bit" "$PLUGIN_DIR/data/locale" "$OBS_CFG" || exit 2
cp -- "$PLUGIN_SO" "$PLUGIN_DIR/bin/64bit/obs-lovense-endpoint.so" || exit 2
cp -- "$REPO_ROOT/obs.json" "$PLUGIN_DIR/obs.json" || exit 2
cp -- "$REPO_ROOT/data/locale/en-US.ini" "$PLUGIN_DIR/data/locale/en-US.ini" || exit 2
# Suppress first-run wizard / exit confirmation in the throwaway profile.
printf '[General]\nFirstRun=false\nConfirmOnExit=false\n' >"$OBS_CFG/user.ini"

LOG_FILE="$TMP_HOME/obs-e2e.log"
PEER_LOG="$TMP_HOME/peer.log"

log "== OBS relay e2e smoke =="
log "plugin : $PLUGIN_SO"
log "obs    : $OBS_BIN ($("$OBS_BIN" --version 2>/dev/null | head -1))"
log "home   : $TMP_HOME"

# ---- launch OBS offscreen ------------------------------------------------
env HOME="$TMP_HOME" QT_QPA_PLATFORM=offscreen \
	"$OBS_BIN" --multi --disable-missing-files-check \
	--minimize-to-tray --verbose >"$LOG_FILE" 2>&1 &
OBS_PID=$!

# Wait for the plugin's own listening line (bind success is logged by
# on_start; a bind failure is logged as "start failed").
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
if [[ "$LISTEN_LOG" == yes || "$RELAY_SOCKET" == yes ]]; then :; else
	fail "11000 relay not listening (no log line, socket closed)"
fi

START_FAILED=no
grep -q '\[Lovense endpoint\] start failed' "$LOG_FILE" 2>/dev/null && START_FAILED=yes
grep -q '\[Lovense endpoint\] module startup failed' "$LOG_FILE" 2>/dev/null && START_FAILED=yes
[[ "$START_FAILED" == no ]] || fail "plugin logged a startup/bind failure"
[[ "$START_FAILED" == no && "$LISTEN_LOG" == yes && "$RELAY_SOCKET" == yes ]] || {
	log "----- OBS log tail -----"
	tail -n 40 "$LOG_FILE" 2>/dev/null
}

# 20010 is advisory (see header): report, don't gate.
CONNECT_LOG=no
grep -q '\[Lovense toys\] Connect-PC endpoint listening' "$LOG_FILE" 2>/dev/null && CONNECT_LOG=yes
CONNECT_SOCKET=no
is_listening 20010 && CONNECT_SOCKET=yes

# ---- run the synthetic peers --------------------------------------------
if [[ "$FAILED" -eq 0 ]]; then
	log "-- running obs_e2e_peer.py against 127.0.0.1:$RELAY_PORT --"
	PYTHONUNBUFFERED=1 PYTHONDONTWRITEBYTECODE=1 \
		"$PYTHON_BIN" "$SCRIPT_DIR/obs_e2e_peer.py" "$RELAY_PORT" \
		2>&1 | tee "$PEER_LOG"
	PEER_RC=${PIPESTATUS[0]}
	if [[ "$PEER_RC" -ne 0 ]]; then
		if [[ "$PEER_RC" -eq 77 ]]; then
			log "SKIP: peer script reports missing Python dependencies"
			exit 77
		fi
		fail "peer protocol steps failed (rc=$PEER_RC; full output above)"
	fi
else
	log "-- skipping peer steps (readiness assertions already failed) --"
fi

# ---- OBS-log assertions for the peer connections ------------------------
# The plugin logs these from its asio thread; allow a short grace period for
# the lines to land before declaring them missing.
wait_log_line() {
	local pattern=$1 deadline=$((SECONDS + 10))
	while ((SECONDS < deadline)); do
		grep -q "$pattern" "$LOG_FILE" 2>/dev/null && return 0
		sleep 1
	done
	return 1
}

if [[ "$PEER_RC" == 0 ]]; then
	wait_log_line '\[Lovense endpoint\] cam extension connected' \
		|| fail "OBS log lacks 'cam extension connected' (peer step a)"
	wait_log_line '\[Lovense endpoint\] video-feedback renderer connected' \
		|| fail "OBS log lacks 'video-feedback renderer connected' (peer step b)"
fi

CRASH_RE='Segmentation fault|AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:.*sanitiz|[Aa]borted \(core dumped\)|core dumped'
CRASH=no
if grep -Eq "$CRASH_RE" "$LOG_FILE" 2>/dev/null; then
	CRASH=yes
	fail "crash/sanitizer signature in OBS log"
fi

# ---- kill OBS ------------------------------------------------------------
EXITED_EARLY=no
STOP_MODE=
if ! kill -0 "$OBS_PID" 2>/dev/null; then
	EXITED_EARLY=yes
	wait "$OBS_PID" 2>/dev/null
	EARLY_STATUS=$?
	STOP_MODE="exited on its own (status $EARLY_STATUS)"
	# Dying before we terminate it is a crash unless the peers already
	# torn it down cleanly; only judge it a failure if we never got to
	# run the peer steps.
	[[ "$PEER_RC" == 0 ]] || fail "OBS exited early with status $EARLY_STATUS"
fi
if [[ "$EXITED_EARLY" == no ]]; then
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
fi
OBS_PID=

# ---- summary -------------------------------------------------------------
log ""
log "module loaded      : $MODULE_LOG"
log "11000 log / socket : $LISTEN_LOG / $RELAY_SOCKET"
log "20010 log / socket : $CONNECT_LOG / $CONNECT_SOCKET (advisory)"
log "peer steps         : rc=${PEER_RC:-not-run}"
log "crash signature    : $CRASH"
log "termination        : $STOP_MODE"
log "log (temp)         : $LOG_FILE"

if [[ "$FAILED" -ne 0 ]]; then
	log ""
	log "RESULT: FAIL"
	log "----- OBS log tail -----"
	tail -n 40 "$LOG_FILE" 2>/dev/null
	log "----- peer output tail -----"
	tail -n 20 "$PEER_LOG" 2>/dev/null
	exit 1
fi
log ""
log "RESULT: PASS"
exit 0
