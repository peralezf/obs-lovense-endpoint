#!/usr/bin/env bash
set -Eeuo pipefail

readonly plugin_id="obs-lovense-endpoint"
readonly source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"

usage() {
	cat <<'EOF'
Build and install the OBS-local Lovense SmartCam endpoint for Linux.

Usage:
  ./install.sh

Optional environment variables:
  OBS_PLUGIN_DIR  Exact OBS plugin directory (default:
                  ~/.config/obs-studio/plugins/obs-lovense-endpoint)
  BUILD_JOBS      Parallel build jobs (default: detected CPU count)

The installer builds in a temporary directory and does not restart OBS or
change scenes, sources, browser URLs, OBS settings, or credentials.
EOF
}

if [[ "${1:-}" == "--help" || "${1:-}" == "-h" ]]; then
	usage
	exit 0
fi
if [[ $# -ne 0 ]]; then
	usage >&2
	exit 2
fi
if [[ "$(uname -s)" != "Linux" ]]; then
	printf 'Error: this plugin installer supports Linux only.\n' >&2
	exit 1
fi
case "$(uname -m)" in
	x86_64|aarch64|arm64) ;;
	*) printf 'Error: unsupported 64-bit architecture: %s\n' "$(uname -m)" >&2; exit 1 ;;
esac

for command_name in cmake c++ make git; do
	if ! command -v "$command_name" >/dev/null 2>&1; then
		printf 'Error: required build tool not found: %s\n' "$command_name" >&2
		printf 'Install a C++ compiler, CMake, and Make, then retry.\n' >&2
		exit 1
	fi
done

# Additional tools needed for post-install verification.
for command_name in ldd nm python3; do
	if ! command -v "$command_name" >/dev/null 2>&1; then
		printf 'Warning: optional verification tool not found: %s (checks will be skipped)\n' "$command_name" >&2
	fi
done

plugin_dir="${OBS_PLUGIN_DIR:-${HOME:?HOME must be set}/.config/obs-studio/plugins/${plugin_id}}"
case "$plugin_dir" in
	/*) ;;
	*)
		printf 'Error: OBS_PLUGIN_DIR must be an absolute path: %s\n' "$plugin_dir" >&2
		exit 2
		;;
esac
if [[ "$plugin_dir" == "/" ]]; then
	printf 'Error: refusing to install into /\n' >&2
	exit 2
fi

jobs="${BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || printf '2')}"
if [[ ! "$jobs" =~ ^[1-9][0-9]*$ ]]; then
	printf 'Error: BUILD_JOBS must be a positive integer.\n' >&2
	exit 2
fi

build_dir="$(mktemp -d "${TMPDIR:-/tmp}/${plugin_id}.build.XXXXXXXX")"
# The signal traps matter: an EXIT-only trap does not run on SIGTERM, which
# left a full build tree behind every time a CI/caller killed the build.
trap 'rm -rf -- "$build_dir"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

printf 'Configuring %s...\n' "$plugin_id"
cmake -S "$source_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release
printf 'Building %s...\n' "$plugin_id"
cmake --build "$build_dir" --target obs-lovense-endpoint --parallel "$jobs"

# Keep the previous module before overwriting it. cmake --install replaces
# the file in place, and this is the only copy the running OBS loaded.
previous_so="$plugin_dir/bin/64bit/obs-lovense-endpoint.so"
if [[ -s "$previous_so" ]]; then
	if cp -p -- "$previous_so" "$previous_so.bak"; then
		printf 'Backed up previous module to %s\n' "$previous_so.bak"
	else
		printf 'Error: could not back up %s\n' "$previous_so" >&2
		exit 1
	fi
fi

printf 'Installing to %s...\n' "$plugin_dir"
cmake --install "$build_dir" --prefix "$plugin_dir"

# Post-install verification.
plugin_so="$plugin_dir/bin/64bit/obs-lovense-endpoint.so"
plugin_json="$plugin_dir/obs.json"
plugin_locale="$plugin_dir/data/locale/en-US.ini"

failed=0

# 1. Required files exist and are non-empty.
for f in "$plugin_so" "$plugin_json" "$plugin_locale"; do
	if [[ ! -s "$f" ]]; then
		printf 'Error: missing or empty file: %s\n' "$f" >&2
		failed=1
	fi
done

# 2. obs.json is valid JSON and its version matches the CMake project version.
# CMakeLists.txt is authoritative so there is no second hardcoded copy.
if [[ -s "$plugin_json" ]] && command -v python3 >/dev/null 2>&1; then
	if ! python3 -m json.tool "$plugin_json" >/dev/null 2>&1; then
		printf 'Error: obs.json is not valid JSON\n' >&2
		failed=1
	else
		expected_version=$(sed -n \
			's/^project([^)]*VERSION \([0-9][0-9.]*\).*/\1/p' \
			"$source_dir/CMakeLists.txt" | head -n 1)
		if [[ -z "$expected_version" ]]; then
			printf 'Error: could not read project version from CMakeLists.txt\n' >&2
			failed=1
		else
			version=$(python3 -c 'import json,sys; print(json.load(sys.stdin).get("version",""))' < "$plugin_json" 2>/dev/null || echo "")
			if [[ "$version" != "$expected_version" ]]; then
				printf 'Error: obs.json version mismatch: got "%s", expected "%s"\n' \
					"$version" "$expected_version" >&2
				failed=1
			fi
		fi
	fi
fi

# 3. Shared library has no missing dynamic dependencies (ldd).
if [[ -s "$plugin_so" ]] && command -v ldd >/dev/null 2>&1; then
	if ! ldd "$plugin_so" 2>&1 | grep -q 'not found'; then
		: # OK
	else
		printf 'Error: plugin has missing dynamic dependencies:\n' >&2
		ldd "$plugin_so" 2>&1 | grep 'not found' >&2
		failed=1
	fi
fi

# 4. Required OBS module symbols are exported (nm -D).
if [[ -s "$plugin_so" ]] && command -v nm >/dev/null 2>&1; then
	# Avoid pipefail SIGPIPE: run nm once to a file inside the build dir
	# (removed by the EXIT trap), then grep it.
	nm_out="$build_dir/nm-symbols.txt"
	if ! nm -D --defined-only "$plugin_so" >"$nm_out" 2>/dev/null; then
		: >"$nm_out"
	fi
	for sym in obs_module_load obs_module_unload; do
		# Require an exported text symbol ("T obs_module_load"), so a
		# substring such as obs_module_load_locale or an undefined
		# reference cannot satisfy the check.
		if grep -qE "[[:space:]]T[[:space:]]+${sym}\$" "$nm_out"; then
			: # OK
		else
			printf 'Error: required symbol not exported: %s\n' "$sym" >&2
			failed=1
		fi
	done
fi

if [[ $failed -ne 0 ]]; then
	exit 1
fi

printf '\nInstalled successfully. Restart OBS to load the endpoint.\n'
printf 'The endpoint listens on 127.0.0.1:11000 and does not alter scenes or sources.\n'
