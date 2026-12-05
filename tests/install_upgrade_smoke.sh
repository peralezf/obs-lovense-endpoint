#!/usr/bin/env bash
#
# install_upgrade_smoke.sh -- prove that install.sh installs, upgrades and
# downgrades safely, and that OBS loads the INSTALLED copy.
#
# Mission
#   Drive ./install.sh three times inside a throwaway HOME (fresh install,
#   upgrade over a different .so, rerun over a corrupt .so), re-verify the
#   installer's own checks independently (ldd / nm -D / version), and finally
#   run tests/obs_load_smoke.sh against the INSTALLED .so (not the build tree).
#
# Preconditions
#   * Baseline plugin build exists (default build/obs-lovense-endpoint.so, or
#     argument 1). If missing, the script configures+builds it once (CTest
#     does not build tests; this is only a self-heal fallback).
#   * Ports 127.0.0.1:11000 / 127.0.0.1:20010 must be free for the OBS phase.
#     This script NEVER frees or stops anything holding them; it exits 77 and
#     prints holder evidence (pid + cmdline via ss/proc).
#
# Exit codes
#   0  all phases passed (or OBS phase delegated and passed)
#   1  first real failure in install / verify / upgrade / downgrade phases
#   2  usage / setup error (missing tool, missing baseline .so)
#   77 CTest skip: ports held, OBS missing, or no usable Qt platform
#
# Environment overrides
#   OBS_BIN        OBS executable (default /usr/bin/obs, passed through to
#                  tests/obs_load_smoke.sh)
#   BUILD_JOBS     parallel jobs for the fallback baseline build

set -Eeuo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd -- "$SCRIPT_DIR/.." && pwd)
BASELINE_SO=${1:-"$REPO_ROOT/build/obs-lovense-endpoint.so"}

PORTS=(11000 20010)
MARKER='LOFL-UPGRADE-OLD-MARKER'
WORK=$(mktemp -d "${TMPDIR:-/tmp}/opencode/lofl-install-upgrade.XXXXXX")
TMP_HOME=
PLUGIN_DIR=
INSTALLED_SO=
SHA_FRESH=
T0=

log()  { printf '%s\n' "$*"; }
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

dur() { # dur <label-started-at> -- prints elapsed seconds
	printf '%ss' "$(( SECONDS - T0 ))"
}

cleanup() {
	if [[ -n "$TMP_HOME" && -d "$TMP_HOME" ]]; then
		rm -rf -- "$TMP_HOME"
	fi
	log "evidence kept: $WORK"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# ---- preconditions --------------------------------------------------------
for t in cmake make git c++ ldd nm python3 ss sha256sum stat truncate; do
	command -v "$t" >/dev/null 2>&1 || fail "required tool missing: $t"
done

if [[ ! -r "$BASELINE_SO" ]]; then
	log "baseline .so missing; building once: $BASELINE_SO"
	cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build" >/dev/null
	cmake --build "$REPO_ROOT/build" --target obs-lovense-endpoint --parallel \
		"${BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" >/dev/null
fi
[[ -s "$BASELINE_SO" ]] || fail "baseline .so missing after build: $BASELINE_SO"
[[ "$(head -c4 "$BASELINE_SO")" == $'\x7fELF' ]] || fail "baseline .so is not an ELF: $BASELINE_SO"

# ---- port probe (informational here; gates phase E) -----------------------
PORTS_HELD=no
HOLDER_EVIDENCE=()
for p in "${PORTS[@]}"; do
	line=$(ss -H -ltnp "sport = :$p" 2>/dev/null | head -n1 || true)
	[[ -n "$line" ]] || line=$(ss -H -ltn "sport = :$p" 2>/dev/null | head -n1 || true)
	if [[ -n "$line" ]]; then
		PORTS_HELD=yes
		pid=$(printf '%s\n' "$line" | grep -oE 'pid=[0-9]+' | head -n1 | cut -d= -f2 || true)
		cmd=''
		if [[ -n "${pid:-}" && -r "/proc/$pid/cmdline" ]]; then
			cmd=$(tr '\0' ' ' <"/proc/$pid/cmdline" 2>/dev/null || true)
		fi
		HOLDER_EVIDENCE+=("port $p: $line  cmd: ${cmd:-unknown}")
	fi
done

# ---- install.sh runner ----------------------------------------------------
# run_install <label>  -- runs ./install.sh with the throwaway HOME, captures
# the log into $WORK, fails on non-zero exit.
run_install() {
	local label=$1 rc=0
	T0=$SECONDS
	(
		cd "$REPO_ROOT" &&
		env -u OBS_PLUGIN_DIR HOME="$TMP_HOME" \
			BUILD_JOBS="${BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" \
			./install.sh
	) >"$WORK/install-$label.log" 2>&1 || rc=$?
	log "install.sh [$label]: exit=$rc, took $(dur)"
	if [[ $rc -ne 0 ]]; then
		printf 'install.sh output (tail):\n' >&2
		tail -n 30 "$WORK/install-$label.log" >&2 || true
		fail "install.sh exited $rc in phase $label (log: $WORK/install-$label.log)"
	fi
}

# ---- verify_installed -----------------------------------------------------
# verify_installed -- independent re-implementation of install.sh's own
# post-install checks against the INSTALLED copy, plus ELF sanity.
verify_installed() {
	local syms_out="$WORK/nm-installed.txt" notfound

	[[ -s "$INSTALLED_SO" ]] || fail "installed .so missing or empty: $INSTALLED_SO"
	[[ "$(head -c4 "$INSTALLED_SO")" == $'\x7fELF' ]] || fail "installed .so lacks ELF magic"

	# 1. every non-system dependency resolves
	notfound=$(ldd "$INSTALLED_SO" 2>&1 | grep 'not found' || true)
	if [[ -n "$notfound" ]]; then
		fail "installed .so has unresolved dependencies: $notfound"
	fi

	# 2. required OBS module symbols exported as text symbols
	nm -D --defined-only "$INSTALLED_SO" >"$syms_out" 2>/dev/null || : >"$syms_out"
	for sym in obs_module_load obs_module_unload obs_module_ver; do
		grep -qE "[[:space:]]T[[:space:]]+${sym}\$" "$syms_out" ||
			fail "installed .so does not export $sym as a text symbol"
	done

	# 3. obs.json version matches the CMakeLists project version
	local expected version
	expected=$(python3 - "$REPO_ROOT/CMakeLists.txt" <<'PY'
import re, sys
text = open(sys.argv[1]).read()
m = re.search(r'project\([^)]*?VERSION\s+([0-9][0-9.]*)', text)
print(m.group(1) if m else "")
PY
)
	[[ -n "$expected" ]] || fail "could not parse project() VERSION from CMakeLists.txt"
	version=$(python3 -c 'import json,sys; print(json.load(sys.stdin).get("version",""))' \
		<"$PLUGIN_DIR/obs.json" 2>/dev/null || echo "")
	[[ "$version" == "$expected" ]] ||
		fail "installed obs.json version '$version' != CMake project version '$expected'"
	log "verify: ldd clean, symbols T(load/unload/ver), obs.json version $version == project $expected"
}

# ---- Phase A: fresh install into throwaway HOME ---------------------------
log "== Phase A: fresh install with throwaway HOME =="
TMP_HOME=$(mktemp -d "${TMPDIR:-/tmp}/opencode/lofl-home.XXXXXX")
PLUGIN_DIR="$TMP_HOME/.config/obs-studio/plugins/obs-lovense-endpoint"
INSTALLED_SO="$PLUGIN_DIR/bin/64bit/obs-lovense-endpoint.so"

run_install fresh
[[ -d "$PLUGIN_DIR" ]] || fail "install.sh did not create $PLUGIN_DIR"

log "wrote:"
find "$PLUGIN_DIR" -printf '  mode=%m size=%10s %p\n' | sort -k3 | tee "$WORK/phase-a-listing.txt"
for f in "$INSTALLED_SO" "$PLUGIN_DIR/obs.json" "$PLUGIN_DIR/data/locale/en-US.ini"; do
	[[ -s "$f" ]] || fail "install.sh did not write (or emptied) $f"
done
if compgen -G "$PLUGIN_DIR/bin/64bit/*.bak" >/dev/null; then
	log "record: fresh install left a .bak: $(compgen -G "$PLUGIN_DIR/bin/64bit/*.bak")"
else
	log "record: fresh install wrote no .so.bak (expected on first install)"
fi
SHA_FRESH=$(sha256sum "$INSTALLED_SO" | cut -d' ' -f1)
log "installed sha256: $SHA_FRESH"
verify_installed

# ---- Phase C: upgrade over a deliberately different .so -------------------
log "== Phase C: upgrade over a different installed .so =="
OLD_SO="$WORK/old-marker.so"
cp -- "$INSTALLED_SO" "$OLD_SO"
printf '\n%s\n' "$MARKER" >>"$OLD_SO"
cp -- "$OLD_SO" "$INSTALLED_SO"
SHA_OLD=$(sha256sum "$INSTALLED_SO" | cut -d' ' -f1)
[[ "$SHA_OLD" != "$SHA_FRESH" ]] || fail "marker copy did not change the .so (test bug)"

run_install upgrade

BAK="$INSTALLED_SO.bak"
SHA_UPG=$(sha256sum "$INSTALLED_SO" | cut -d' ' -f1)
if grep -qa "$MARKER" "$INSTALLED_SO" 2>/dev/null; then
	log "record: upgrade REFUSED/failed -- marker .so still installed (recoverable in place)"
	[[ -e "$BAK" ]] && log "record: .bak present after refusal: $BAK"
else
	log "record: upgrade REPLACED the installed .so (no refusal)"
	if [[ -e "$BAK" ]]; then
		log "record: .so.bak written: $BAK ($(stat -c %s "$BAK") bytes)"
		grep -qa "$MARKER" "$BAK" && log "record: .bak holds the old (marker) file -> recoverable"
	else
		log "record: NO .so.bak written by upgrade -> previous installed file NOT recoverable"
	fi
fi
[[ "$SHA_UPG" != "$SHA_OLD" ]] || fail "upgrade left the marker .so installed and .bak was not checked"
[[ "$(head -c4 "$INSTALLED_SO")" == $'\x7fELF' ]] || fail "post-upgrade .so is not a valid ELF"
if grep -qa "$MARKER" "$INSTALLED_SO" 2>/dev/null; then
	fail "post-upgrade .so still contains marker bytes"
fi
log "post-upgrade sha256: $SHA_UPG$([[ "$SHA_UPG" == "$SHA_FRESH" ]] && echo '  (byte-identical to fresh install)')"
verify_installed

# ---- Phase D: downgrade-safety (corrupt .so where the plugin lives) -------
log "== Phase D: corrupt/truncated .so, then rerun install.sh =="
CUR_SIZE=$(stat -c %s "$INSTALLED_SO")
truncate -s $((CUR_SIZE / 3)) "$INSTALLED_SO"
SHA_CORRUPT=$(sha256sum "$INSTALLED_SO" | cut -d' ' -f1)
log "planted corrupt .so: $CUR_SIZE -> $(stat -c %s "$INSTALLED_SO") bytes (sha $SHA_CORRUPT)"

run_install downgrade

SHA_DOWNG=$(sha256sum "$INSTALLED_SO" | cut -d' ' -f1)
CORRUPT_SIZE=$((CUR_SIZE / 3))
NOW_SIZE=$(stat -c %s "$INSTALLED_SO")
[[ "$NOW_SIZE" -gt "$CORRUPT_SIZE" ]] ||
	fail "install.sh left the truncated .so in place ($NOW_SIZE bytes)"
[[ "$SHA_DOWNG" != "$SHA_CORRUPT" ]] || fail "installed .so is still the corrupt file"
[[ "$(head -c4 "$INSTALLED_SO")" == $'\x7fELF' ]] || fail "post-downgrade .so is not a valid ELF"
verify_installed
log "record: corrupt .so was replaced by a valid build$([[ "$SHA_DOWNG" == "$SHA_FRESH" ]] && echo ' (byte-identical to fresh install)')"
if [[ -e "$BAK" ]]; then
	log "record: .bak present after downgrade rerun: $BAK ($(stat -c %s "$BAK") bytes)"
	grep -qa "$MARKER" "$BAK" 2>/dev/null && log "record: .bak holds the phase-C old file"
else
	log "record: no .bak after downgrade rerun"
fi

# ---- Phase E: OBS loads the INSTALLED copy --------------------------------
log "== Phase E: OBS loads the installed copy (isolated HOME recipe) =="
if [[ "$PORTS_HELD" == yes ]]; then
	log "SKIP 77: port(s) already listening; this harness never frees them. Holder evidence:"
	for l in "${HOLDER_EVIDENCE[@]}"; do log "  $l"; done
	log "phases A-D passed; rerun once 11000/20010 are free to also cover the OBS load."
	exit 77
fi
SHA_E=$(sha256sum "$INSTALLED_SO" | cut -d' ' -f1)
[[ "$SHA_E" == "$SHA_DOWNG" ]] || fail "installed .so changed between phase D and E (test bug)"
log "loading installed copy: $INSTALLED_SO (sha $SHA_E)"
set +e
bash "$SCRIPT_DIR/obs_load_smoke.sh" "$INSTALLED_SO"
OBS_RC=$?
set -e
if [[ $OBS_RC -eq 77 ]]; then
	log "SKIP 77: OBS phase skipped by obs_load_smoke.sh (see its output above)"
	exit 77
fi
[[ $OBS_RC -eq 0 ]] || fail "obs_load_smoke.sh failed against the installed copy (rc=$OBS_RC)"

# ---- destructive-behaviour audit (report only, no assertions) -------------
log "== Audit: install.sh destructive-behaviour review (report only) =="
grep -nE 'sudo|pkexec|\bsu -' "$REPO_ROOT/install.sh" || log "  no sudo/pkexec/su usage"
grep -nE 'rm -rf|rm -fr|rm -r[[:space:]]' "$REPO_ROOT/install.sh" || log "  no rm -rf usage"
grep -nE '\$\{?OBS_PLUGIN_DIR' "$REPO_ROOT/install.sh" || true
log "  review notes (manual, see report): rm -rf scope is the mktemp build_dir only;"
log "  OBS_PLUGIN_DIR is honoured verbatim with no root/emptiness sanity check."

log ""
log "RESULT: PASS (install / verify / upgrade / downgrade$([[ "$PORTS_HELD" == no ]] && echo ' / OBS load'))"
exit 0
