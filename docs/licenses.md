# License scoping

What license applies to what in this repository, and where Lovense-proprietary
material touches the code. Compiled 2026-12-22; relicensed MITNC-1.0 →
GPL-2.0-only the same day (rationale in §3).

## Summary

| Layer | License | Notes |
|---|---|---|
| All code, tests, scripts, docs in this repo | **GPL-2.0-only** | [LICENSE](../LICENSE) |
| Compiled plugin (`obs-lovense-endpoint.so`) | **GPL-2.0-only** | Consistent with source; forced by libobs (§3) |
| Lovense-derived protocol constants & wire formats | No code copied; provenance documented in §2 | Clean-room, verified |
| Build/runtime dependencies | Various OSS licenses (§4) | None vendored except SimpleBLE at build time |

## 1. Our code — GPL-2.0-only

Everything under `src/`, `tests/`, `docs/`, plus `CMakeLists.txt`, `install.sh`,
`obs.json`, and this documentation is original work, copyright (c) 2026 Farida,
released under the GNU General Public License Version 2 only.

Verification (2026-12-22): no line of source in `src/` is shared with the
proprietary Lovense Toolset sources or the `lovense-relay-server` tree —
a line-level comparison of all >60-char non-comment lines found zero overlap.
The "clean-room" claims in the file headers hold.

## 2. Lovense-derived material (provenance, no copied code)

This plugin interoperateates with Lovense products. The following are
**interfaces, wire formats, and constants** — facts about a protocol, not
copyrightable expression — reproduced from observation or reverse engineering.
No Lovense source file is included in this repository.

| Item | Where | Source of knowledge |
|---|---|---|
| SmartCam AES-128-CBC key/IV (`3d4ab4b0…` / `262ef81a…`) | `src/lovense_websocket_common.hpp` | Reverse engineering of the proprietary Lovense relay-server binary and the Lovense Cam extension JS. Fixed wire-compatibility constants required for the Cam extension to talk to us; not credentials. |
| Connect-PC HTTP/WS protocol (`/GetToys`, `/usbList`, `/Vibrate`, `/ws`, response shapes) | `src/connect_protocol.*`, `src/connect_server.*` | Traffic captured from the proprietary Lovense Cam extension v31.6.9 against a logging stub, then verified live. Independent implementation. |
| Lovense BLE GATT profile (service `52300001-…`, ASCII `;`-terminated commands) | `src/toy_ble.*` | Observed on-device; the UUIDs and commands are also documented in Lovense's own (unlicensed) SDK repositories. |
| `lovense::*` namespace and header names | `src/*.hpp` | Compatibility surface only: this repo reimplements the API surface the official Lovense Toolset code expected, written from scratch (see §1 verification). |

Context on the upstream material this repo deliberately does **not** contain:

- The **Lovense Toolset sources** (downloaded separately, used only as reference)
  are a mix: `lovense-video-freeback` and `lovense-obs-websocket` ship GPL-2.0
  license files; the `lovense-relay-server` tree ships **no license**
  (all rights reserved by default). Neither is vendored or quoted here.
- Lovense's GitHub repositories (`lovense/Cam-Solutions`,
  `lovense/Lovense-Android-SDK`, `hytto/sdk-android`, etc.) carry **no license
  file** (checked via GitHub API, 2026-12-22) — all rights reserved.
- "Lovense", "Cam", "LOFL" and related names are trademarks of HYTTO PTE. LTD.
  This project is unaffiliated with Lovense/Hytto and uses the names only
  nominatively (to describe what it inter-operates with).

GPLv2 does not grant any right in Lovense's trademarks, protocols'
expression, or binaries; it covers only this repo's own work.

## 3. Why GPL-2.0-only (relicensing history)

`obs-lovense-endpoint.so` links **libobs** and **obs-frontend-api**
(GPL-2.0-only, as shipped in the Arch `obs-studio` package) and Qt6. A binary
linking GPL code is a combined work, so distributing the compiled plugin
obligates GPLv2-only terms for the whole binary. The repo was briefly tagged
MITNC-1.0 (commit `be38b11`), but that left a source/binary mismatch and its
Excluded-Party clause would be an invalid "further restriction" under GPL §6
for any code that is a libobs derivative. The repo is therefore relicensed
**GPL-2.0-only in its entirety** (this commit). Consequences:

- Source and binaries carry one license: GPLv2-only.
- Binary redistribution (e.g. the release zip in this repo) should ship the
  GPL-2.0 text and a corresponding-source offer (this repo or a URL to it).
- Qt6 stays LGPL-3.0-compatible because it is dynamically linked (§4).
- Copyright remains (c) 2026 Farida; no CLA or contributor licenses apply.

## 4. Third-party dependencies

None are vendored into the repo tree. SimpleBLE is fetched at build time
(pinned `v1.4.0`); its BSD-3 notice must accompany any build tree that
redistributes it.

| Dependency | License | Used for |
|---|---|---|
| libobs / obs-frontend-api | GPL-2.0-only | OBS plugin ABI (§3) |
| Qt6 | LGPL-3.0 | Control dock (dynamically linked) |
| websocketpp | BSL-1.0 | WS/HTTP transport (`connect_server`) |
| Boost (system) | BSL-1.0 | websocketpp/asio backing |
| OpenSSL | Apache-2.0 | AES framing (`lovense_websocket_common`) |
| nlohmann/json | MIT | JSON parsing/serialization |
| SimpleBLE | BSD-3-Clause | BLE toys (`toy_ble`), build-time fetch |
| simde | MIT (assumed — pulled by libobs CMake on OBS 32+; CI installs it) | SIMD headers |
| Python test harness: bleak, websockets | MIT, BSD-3-Clause (assumed) | `tests/*.py` peers and fuzzers |

## 5. Bundled archives

- `lofl.zip` — this project's own v1.0.0 source snapshot (pre-split).
  Distributed under the repo license (GPL-2.0-only from this commit onward).
- `lofl-linux-x86_64-obs-33.0.1.zip` — this project's own binary release,
  predating the relicense; redistribute it only under GPLv2-only terms with a
  corresponding-source offer. Note: committing build artifacts to git is a
  hygiene issue independent of licensing.