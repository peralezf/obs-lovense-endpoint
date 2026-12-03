#!/usr/bin/env bash
#
# obs_load_smoke.sh -- repeatable, side-effect-free OBS load smoke test.
#
# Preconditions
#   * You have built the plugin first (default: build/obs-lovense-endpoint.so).
#     CTest does not build tests, so run this after building the target
#     `obs-lovense-endpoint` (or pass the .so path as argument 1).
#   * Ports 127.0.0.1:11000 and 127.0.0.1:20010 must be free. The plugin binds
#     them exactly and refuses to run if they are taken. This script NEVER
#     kills or stops anything that holds those ports; it exits 77 (CTest skip)
#     and prints the command to run once they are free.
#   * Linux with OBS Studio on PATH (/usr/bin/obs by default, override OBS_BIN).
#
# What it does
#   * creates an isolated temporary HOME + obs-studio config dir,
#   * stages the built .so, obs.json and data/locale/en-US.ini as a user plugin,
#   * starts OBS with QT_QPA_PLATFORM=offscreen (falls back to the existing
#     native DISPLAY/WAYLAND_DISPLAY if offscreen cannot initialise Qt),
#   * asserts: module loaded, 11000 + 20010 listening (log and/or live socket),
#     no crash / sanitizer abort,
#   * sends SIGTERM, reports whether a module unload was logged, then SIGKILLs
#     if OBS did not exit (OBS 33 on lap ignores SIGTERM; this is reported, not
#     treated as a pass/fail criterion unless OBS_SMOKE_STRICT_UNLOAD=1).
#
# Exit codes
#   0  all required assertions passed
#   1  assertion failure
#   2  usage / setup error (missing .so, bad environment)
#   77 CTest skip: ports busy, OBS missing, or no usable Qt platform
#
# Usage
#   tests/obs_load_smoke.sh [path/to/obs-lovense-endpoint.so]
#
# Environment overrides
#   OBS_BIN                  OBS executable (default /usr/bin/obs)
#   OBS_SMOKE_STARTUP_WAIT   seconds to wait for plugin readiness (default 20)
#   OBS_SMOKE_TERM_WAIT      seconds to wait after SIGTERM (default 5)
#   OBS_SMOKE_STRICT_UNLOAD  set to 1 to fail when unload is not logged
#   OBS_PLATFORM             force a Qt platform (offscreen, wayland, xcb)

set -u -o pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/.." && pwd)
PLUGIN_SO=${1:-"$REPO_ROOT/build/obs-lovense-endpoint.so"}
OBS_BIN=${OBS_BIN:-/usr/bin/obs}
STARTUP_WAIT=${OBS_SMOKE_STARTUP_WAIT:-20}
TERM_WAIT=${OBS_SMOKE_TERM_WAIT:-5}
STRICT_UNLOAD=${OBS_SMOKE_STRICT_UNLOAD:-0}

PORTS=(11000 20010)
TMP_HOME=
OBS_PID=
LOG_FILE=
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

cleanup() {
	if [[ -n "$OBS_PID" ]] && kill -0 "$OBS_PID" 2>/dev/null; then
		kill -TERM "$OBS_PID" 2>/dev/null
		for _ in 1 2 3; do
			sleep 1
			kill -0 "$OBS_PID" 2>/dev/null || break
		done
		kill -KILL "$OBS_PID" 2>/dev/null
		wait "$OBS_PID" 2>/dev/null
	fi
	# Keep only the log (cheap) so a failure path stays inspectable after the
	# throwaway HOME is removed. One stable overwrite location.
	if [[ -n "$LOG_FILE" && -r "$LOG_FILE" ]]; then
		SAVED_LOG="${TMPDIR:-/tmp}/obs-lovense-smoke-last.log"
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

BUSY=()
for p in "${PORTS[@]}"; do
	is_listening "$p" && BUSY+=("$p")
done
if ((${#BUSY[@]})); then
	log "SKIP: port(s) ${BUSY[*]} already listening; not touching them."
	log "      The plugin binds 127.0.0.1:11000 and 127.0.0.1:20010 exactly."
	log "      Free those ports (this harness never stops anything), then run:"
	log "        $0 ${PLUGIN_SO#"$REPO_ROOT"/}"
	exit 77
fi

if [[ ! -r "$PLUGIN_SO" ]]; then
	log "ERROR: plugin .so not found: $PLUGIN_SO"
	log "Build it first: cmake --build build --target obs-lovense-endpoint"
	exit 2
fi
for f in "$REPO_ROOT/obs.json" "$REPO_ROOT/data/locale/en-US.ini"; do
	if [[ ! -r "$f" ]]; then
		log "ERROR: required plugin metadata missing: $f"
		exit 2
	fi
done

# ---- isolated HOME + staged plugin --------------------------------------
TMP_HOME=$(mktemp -d "${TMPDIR:-/tmp}/obs-lovense-smoke.XXXXXX") || exit 2
OBS_CFG="$TMP_HOME/.config/obs-studio"
PLUGIN_DIR="$OBS_CFG/plugins/obs-lovense-endpoint"
mkdir -p "$PLUGIN_DIR/bin/64bit" "$PLUGIN_DIR/data/locale" "$OBS_CFG" || exit 2
cp -- "$PLUGIN_SO" "$PLUGIN_DIR/bin/64bit/obs-lovense-endpoint.so" || exit 2
cp -- "$REPO_ROOT/obs.json" "$PLUGIN_DIR/obs.json" || exit 2
cp -- "$REPO_ROOT/data/locale/en-US.ini" "$PLUGIN_DIR/data/locale/en-US.ini" || exit 2
# Suppress first-run wizard / exit confirmation in the throwaway profile.
printf '[General]\nFirstRun=false\nConfirmOnExit=false\n' >"$OBS_CFG/user.ini"

log "== OBS load smoke =="
log "plugin : $PLUGIN_SO"
log "obs    : $OBS_BIN ($("$OBS_BIN" --version 2>/dev/null | head -1))"
log "home   : $TMP_HOME"

# ---- helper: one OBS launch attempt -------------------------------------
# attempt <platform-label> <offscreen:0|1>
# Sets ATTEMPT_LOG and leaves OBS running (or not). Returns 0 if the plugin
# module at least started to load, 1 if Qt failed before any plugin output.
attempt() {
	local label=$1 offscreen=$2
	local logf="$TMP_HOME/obs-$label.log"
	local qpa=()
	[[ "$offscreen" == 1 ]] && qpa=(QT_QPA_PLATFORM=offscreen)

	LOG_FILE="$logf"
	env HOME="$TMP_HOME" "${qpa[@]}" \
		"$OBS_BIN" --multi --disable-missing-files-check \
		--minimize-to-tray --verbose >"$logf" 2>&1 &
	OBS_PID=$!

	local deadline=$((SECONDS + STARTUP_WAIT))
	while ((SECONDS < deadline)); do
		if ! kill -0 "$OBS_PID" 2>/dev/null; then
			break
		fi
		if grep -q 'Loading module: obs-lovense-endpoint\.so' "$logf" 2>/dev/null ||
			grep -q '\[Lovense endpoint\]' "$logf" 2>/dev/null ||
			grep -q '\[Lovense toys\]' "$logf" 2>/dev/null; then
			return 0
		fi
		if grep -qi 'no Qt platform plugin\|could not connect to display\|qt\.qpa' "$logf" 2>/dev/null; then
			return 1
		fi
		sleep 1
	done

	if kill -0 "$OBS_PID" 2>/dev/null; then
		# Still running but no module line yet: give it the benefit of the
		# doubt and let the assertions judge the log.
		return 0
	fi
	grep -qi 'no Qt platform plugin\|could not connect to display\|qt\.qpa' "$logf" 2>/dev/null && return 1
	return 0
}

stop_running_obs() {
	if [[ -n "$OBS_PID" ]] && kill -0 "$OBS_PID" 2>/dev/null; then
		kill -TERM "$OBS_PID" 2>/dev/null
		for _ in $(seq 1 "$TERM_WAIT"); do
			sleep 1
			kill -0 "$OBS_PID" 2>/dev/null || break
		done
		kill -KILL "$OBS_PID" 2>/dev/null
	fi
	[[ -n "$OBS_PID" ]] && wait "$OBS_PID" 2>/dev/null
	OBS_PID=
}

PLATFORM_LABEL=offscreen
ATTEMPT_OK=1
if [[ -n "${OBS_PLATFORM:-}" ]]; then
	PLATFORM_LABEL=$OBS_PLATFORM
	if [[ "$OBS_PLATFORM" == offscreen ]]; then
		attempt offscreen 1 || ATTEMPT_OK=0
	else
		attempt "$OBS_PLATFORM" 0 && ATTEMPT_OK=1 || ATTEMPT_OK=0
	fi
else
	attempt offscreen 1 || ATTEMPT_OK=0
	if [[ $ATTEMPT_OK -eq 0 ]]; then
		stop_running_obs
		if [[ -n "${WAYLAND_DISPLAY:-}" || -n "${DISPLAY:-}" ]]; then
			log "offscreen Qt failed; retrying with native display (WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-unset} DISPLAY=${DISPLAY:-unset})"
			PLATFORM_LABEL=native
			attempt native 0 && ATTEMPT_OK=1 || ATTEMPT_OK=0
		else
			log "SKIP: offscreen Qt failed and no DISPLAY/WAYLAND_DISPLAY available"
			exit 77
		fi
	fi
fi

if [[ $ATTEMPT_OK -eq 0 ]]; then
	log "SKIP: OBS could not initialise a Qt platform (see $LOG_FILE)"
	exit 77
fi

# Allow the plugin a little more time to finish binding after load.
MODULE_DEADLINE=$((SECONDS + 8))
while ((SECONDS < MODULE_DEADLINE)); do
	grep -q '\[Lovense toys\] Connect-PC endpoint listening' "$LOG_FILE" 2>/dev/null &&
		grep -q '\[Lovense endpoint\] listening' "$LOG_FILE" 2>/dev/null && break
	grep -qE 'module startup failed|start failed' "$LOG_FILE" 2>/dev/null && break
	kill -0 "$OBS_PID" 2>/dev/null || break
	sleep 1
done

# ---- capture runtime state before terminating ---------------------------
RELAY_SOCKET=no
CONNECT_SOCKET=no
OBS_ALIVE=no
if kill -0 "$OBS_PID" 2>/dev/null; then
	OBS_ALIVE=yes
	is_listening 11000 && RELAY_SOCKET=yes
	is_listening 20010 && CONNECT_SOCKET=yes
fi

# ---- assertions ---------------------------------------------------------
if grep -q 'Loading module: obs-lovense-endpoint\.so' "$LOG_FILE" 2>/dev/null; then
	MODULE_LOG=yes
elif grep -q '\[Lovense endpoint\]' "$LOG_FILE" 2>/dev/null ||
	grep -q '\[Lovense toys\]' "$LOG_FILE" 2>/dev/null; then
	MODULE_LOG=yes
else
	MODULE_LOG=no
fi
[[ "$MODULE_LOG" == yes ]] || fail "plugin module did not load (no module/[Lovense ...] log line)"

RELAY_LOG=no
CONNECT_LOG=no
grep -q '\[Lovense endpoint\] listening on 127\.0\.0\.1:11000' "$LOG_FILE" 2>/dev/null && RELAY_LOG=yes
grep -q '\[Lovense toys\] Connect-PC endpoint listening on 127\.0\.0\.1:20010' "$LOG_FILE" 2>/dev/null && CONNECT_LOG=yes

if [[ "$RELAY_LOG" == yes || "$RELAY_SOCKET" == yes ]]; then :; else
	fail "11000 relay not listening (no log line, socket closed)"
fi
if [[ "$CONNECT_LOG" == yes || "$CONNECT_SOCKET" == yes ]]; then :; else
	fail "20010 Connect-PC endpoint not listening (no log line, socket closed)"
fi

CRASH_RE='Segmentation fault|AddressSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:.*sanitiz|[Aa]borted \(core dumped\)|core dumped'
CRASH=no
if grep -Eq "$CRASH_RE" "$LOG_FILE" 2>/dev/null; then
	CRASH=yes
	fail "crash/sanitizer signature in log"
fi

# If OBS died before we terminated it, that is a crash/failure.
EXITED_EARLY=no
if ! kill -0 "$OBS_PID" 2>/dev/null; then
	EXITED_EARLY=yes
	wait "$OBS_PID" 2>/dev/null
	EARLY_STATUS=$?
	if [[ "$EARLY_STATUS" -ne 0 ]]; then
		fail "OBS exited early with status $EARLY_STATUS"
	fi
fi

# ---- termination + unload report ---------------------------------------
UNLOAD=no
STOP_MODE=
if [[ "$EXITED_EARLY" == yes ]]; then
	STOP_MODE="already exited"
else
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
grep -Eq 'Unloading module: obs-lovense-endpoint|\[Lovense endpoint\] stopped|Unloaded module' "$LOG_FILE" 2>/dev/null && UNLOAD=yes

if [[ "$UNLOAD" != yes && "$STRICT_UNLOAD" == 1 ]]; then
	fail "module unload was not logged"
fi

# ---- summary ------------------------------------------------------------
log ""
log "module loaded      : $MODULE_LOG"
log "11000 log / socket : $RELAY_LOG / $RELAY_SOCKET"
log "20010 log / socket : $CONNECT_LOG / $CONNECT_SOCKET"
log "obs alive at check : $OBS_ALIVE"
log "crash signature    : $CRASH"
log "termination        : $STOP_MODE"
log "unload logged      : $UNLOAD$([[ "$UNLOAD" == no ]] && echo '  (advisory; OBS 33 ignores SIGTERM in this setup)')"
log "log (temp)         : $LOG_FILE"

if [[ "$FAILED" -ne 0 ]]; then
	log ""
	log "RESULT: FAIL"
	log "----- log tail -----"
	tail -n 40 "$LOG_FILE" 2>/dev/null
	exit 1
fi
log ""
log "RESULT: PASS"
exit 0
