# OBS Lovense SmartCam Endpoint

An OBS plugin for Linux that hosts the local SmartCam WebSocket endpoint used by Lovense Cam's Video Feedback browser source. It connects the browser extension directly to OBS on loopback and relays SmartCam state to the Video Feedback renderer.

Since v1.1.0 it also hosts the **Lovense Connect-PC emulation** (`127.0.0.1:20010`) with a direct **BLE toy** connection through the system Bluetooth adapter — the same protocol the official Lovense Connect desktop app speaks. The Cam extension sees and controls a real toy (Toy Status card, tips, control link) with no Lovense dongle, app, or cloud.

The plugin does not include or replace Lovense's browser-source interface. It does not create OBS scenes or sources, connect to Lovense cloud services, or run a separate bridge process. Keep the existing Lovense Video Feedback browser source and extension; its local page URL must use port `11000`.

Free software (GPL-2.0-only) — use, modify, and share it freely, including commercially. Unofficial community tool: not affiliated with, endorsed by, or connected to Lovense / HYTTO PTE. LTD. or the OBS Project. "Lovense" and "OBS" are trademarks of their respective owners, used here descriptively only.

## What it hosts

| Port | Purpose |
|---|---|
| `127.0.0.1:11000/smartcam/ws` | SmartCam relay between the extension (cam side) and the Video Feedback renderer (smart side) |
| `127.0.0.1:20010` | Connect-PC emulation: `/GetToys`, `/usbList`, `/Vibrate`, `/Stop` (HTTP) + `/ws` (control-link commands) |
| BLE (BlueZ/SimpleBLE, e.g. `hci0`) | Lovense GATT profile: `DeviceType;`, `Battery;`, `Vibrate:0-20;` |

Toy behavior: discovery by advertised name prefix `LVS-`, one worker thread per toy (20 s battery keepalive, coalesced vibration writes), fixed-delay reconnect loop, and stale-link reclaim (`bluetoothctl disconnect` + rescan) when a toy is powered but not advertising — even while other toys stay connected. Two GATT generations are supported: legacy `5230xxxxx` (Diamo) and newer `5330xxxxx` (code comment cites Lush129); the BlueZ device object is removed (`bluetoothctl remove`) between connect cycles when a toy fails to expose its service. Control-link sliders emit bursts (~30 commands/s observed); writes are coalesced.

Only `Vibrate` is mapped (rotate/air/preset endpoints are acked and ignored). Multiple toys are supported at once; each is controlled by its own id.

## Dock

The plugin adds a **Docks → "Lovense Toys"** panel: endpoint status, one row per connected toy (model, id, live battery, 0–20 vibration slider), and a **Stop all toys** button.

OBS log lines to look for: `[Lovense endpoint] listening on 127.0.0.1:11000/...`, `[Lovense toys] Connect-PC endpoint listening on 127.0.0.1:20010`, `[Lovense toys] connected to LVS-<model> (<mac>) toy_id <id>`.

If port 20010 is taken (e.g. by the older `lovense-pc-connect.service`), the SmartCam endpoint still works and the toy module logs a bind failure and stays down.

> [!tldr]
> In human terms: the local endpoint Lovense could've provided years ago, with an installer that mostly works.
> If it doesn't, ask your *slop generator of choice*. I'm sure it'll figure something out.

## Install

The installer builds from source and installs to the current user's OBS plugin directory. It does not use `sudo`, change scenes or browser-source settings, or restart OBS.

On Arch Linux, install the build and development packages:

```sh
sudo pacman -S --needed base-devel cmake obs-studio openssl boost websocketpp nlohmann-json dbus git
```

SimpleBLE (BSD-3, pinned v1.4.0) is fetched automatically by CMake at configure time; the toy module additionally needs the `dbus` runtime package and a Bluetooth adapter (e.g. `hci0`).

> [!info]
> These packages provide the compiler, OBS development files, and protocol libraries needed to build the plugin.

Then, from this directory:

```sh
./install.sh
```

If you downloaded the source as an archive and `install.sh` is not executable, run `chmod +x install.sh` first.

The installer uses a temporary build directory and installs these files under `~/.config/obs-studio/plugins/obs-lovense-endpoint/`:

```text
obs.json
bin/64bit/obs-lovense-endpoint.so
data/locale/en-US.ini
```

Restart OBS to load the plugin. To use a different OBS plugin directory, set `OBS_PLUGIN_DIR` to the full path of the plugin directory before running the installer. Set `BUILD_JOBS` to change the parallel build count.

## Connect

The endpoint serves `ws://127.0.0.1:11000/smartcam/ws`. The Lovense Cam extension and its Video Feedback browser source connect to this endpoint.

If you need to add the browser source manually, use the `index.html` supplied with Lovense's local Video Feedback files and set its URL to include `?port=11000`. On the tested setup, the page is at `~/.config/obs-studio/dist/index.html`; in OBS, enter its absolute file URL, for example:

```text
file:///home/<your-username>/.config/obs-studio/dist/index.html?port=11000
```

Replace `<your-username>` with your Linux username. The installer does not ship `index.html` or change scene settings. Name the Browser Source `Lovense Video Feedback` to match the documented setup; the endpoint identifies its connection by URL, not source name.

In the OBS log, look for:

```text
[Lovense endpoint] listening on 127.0.0.1:11000/smartcam/ws
[Lovense endpoint] video-feedback renderer connected
[Lovense endpoint] cam extension connected
```

The renderer and extension may connect in either order. Port `11000` must be available to OBS; stop any other SmartCam listener using it. This plugin binds only to `127.0.0.1`, does not open a LAN listener, and stops when OBS unloads the module.

## Architecture

See [docs/architecture.md](docs/architecture.md) for a detailed breakdown.

**Short version:**

- **Port 11000** — SmartCam relay: three protocol lanes
  - **105** hello (encrypted): version handshake from server to client; the `data` block is mandatory (cam extension dereferences `data.version` unguarded).
  - **101** state blast (encrypted): cam extension sends `{id,scale,algin,platform,v,type,data}` objects; relay decodes inner envelope and re-encrypts for the Video Feedback renderer (opposite side).
  - **202** relay (encrypted verbatim): cross-side messages forwarded unchanged between cam and smart clients.
  - Frame cap: 1 MiB (raised in v1.2.9 for the 71,704-byte `componentsMap` sync).

- **Port 20010** — Connect-PC emulation + BLE toys
  - HTTP: `/GetToys` (polled periodically, ~3 s observed), `/usbList`, `/Vibrate`, `/Stop`, `/ws` upgrade.
  - WebSocket control-link: JSON command envelopes (`type:101`, `data.data` double-encoded) parsed to per-toy vibration levels.
  - Origin gate (v1.2.3+): requests with `Origin`/`Referer` not matching the Cam extension (`https://extension.lovense.com`, `chrome-extension://*`) are rejected; absent headers allowed (non-browser clients).
  - BLE via SimpleBLE (pinned v1.4.0) on BlueZ: Lovense GATT (`5230xxxxx` / `5330xxxxx` families), ASCII commands `DeviceType;`, `Battery;`, `Vibrate:N;`. One worker thread per toy (20 s keepalive, coalesced writes, stale-link reclaim via `bluetoothctl disconnect` + rescan).

- **Dock** — Qt `QWidget` added via `obs_frontend_add_dock_by_id("lovense-toys", ...)`; polls `ToyManager` on a 1 s timer, guarded by an `alive()` token to survive reload races.

## Troubleshooting

See [docs/troubleshooting.md](docs/troubleshooting.md) for details.

**Quick hits:**

| Symptom | Likely cause | Fix |
|---|---|---|
| Blank Video Feedback overlay | Frame cap too low for `componentsMap` | v1.2.9 raises 11000 cap to 1 MiB; restart OBS after update |
| Toy not appearing in dock / extension | BLE adapter down / stale link | `bluetoothctl power on`; if powered but not advertising, stale-link reclaim runs automatically |
| Port 20010 bind failure | Old `lovense-pc-connect.service` still running | `systemctl stop lovense-pc-connect.service`; plugin logs bind failure but SmartCam still works |
| Extension can't drive toy | Origin header blocked | Use Cam extension origin (`https://extension.lovense.com`); web pages are blocked by design |
| Module reload loses dock | In-process reload race | v1.2.7 resets `g_unloading` on load; v1.2.8+ recreates the dock; restart OBS if it still vanishes |
| Tunnel/SSH forward to 11000/20010 | Loopback binding only | Plugin binds `127.0.0.1` only; use `ssh -L 11000:127.0.0.1:11000` etc. |

**Restart OBS after module updates** — the `.so` is loaded once at OBS start; in-process reload is not guaranteed.

## Build requirements

- Linux x86_64 or ARM64
- OBS Studio development files, including the `libobs` CMake package
- CMake 3.21 or newer, a C++17 compiler, and Make
- OpenSSL, Boost.Asio headers, websocketpp headers, and nlohmann-json headers

The plugin and installer were tested with OBS Studio 33.0.0 on Arch Linux. Other distributions need the same development headers and an OBS plugin ABI compatible with their installed runtime. Flatpak OBS is not covered by the default install path or this build.

## Verified working versions

Verified 2026-12-22 on Linux x86_64 (Arch):

| Component | Version | Evidence |
|---|---|---|
| Lovense Cam browser extension | **31.6.9** (current published `lovense_cam.zip`) | Protocol-compatible: the Connect-PC handlers in this plugin were captured from extension v31.6.9 (see `src/connect_protocol.hpp`), the 105 hello replay is proven against a live Cam extension capture, and the origin gate accepts the unpacked extension's `chrome-extension://` origin. Compatibility is established at the protocol level; no browser on the verified machines currently has the extension installed. |
| obs-lovense-endpoint | 1.2.10 | Deployed build; `ctest` 10/10 (9 passed, `obs_load_smoke` skipped outside a running OBS) after a clean reconfigure. |
| OBS Studio / libobs | 33.0.0 (deployment host), 33.0.3 (build host) | `libobs` CMake package version on each host. |
| Qt | 6.12 (`qt6-base` 6.12.0 / 6.12.1) | Dock widget toolkit. |
| Toolchain | GCC 16.2.1, CMake 4.5.1 | Build host. |

## Credentials and network scope

The repository contains no account tokens, OBS WebSocket passwords, API credentials, or user configuration. The fixed SmartCam AES key and IV in `src/lovense_websocket_common.hpp` are protocol-compatibility constants required to decode SmartCam frames; they are not personal account credentials. The endpoint itself makes no cloud requests and logs connection status without logging message payloads.

Both endpoints bind loopback only. Since v1.2.3, `20010` also refuses requests that carry an `Origin` or `Referer` belonging to anything but the Cam extension (`https://extension.lovense.com`, `chrome-extension://*`) — CORS alone would not stop a visited web page from firing `GET /Vibrate` at `127.0.0.1`. Non-browser clients (OBS, `curl`, scripts) send no such header and are unaffected. The `20010` websocket caps a single frame at 64 KiB; the `11000` relay caps at 1 MiB because the Cam extension's `componentsMap` state sync measured 71,704 bytes (v1.2.9).

## Changelog

See [CHANGELOG.md](CHANGELOG.md) for version history.

## License

This project is free software released under the **GNU General Public License
Version 2 only** (SPDX: `GPL-2.0-only`) — see [LICENSE](LICENSE).

Why GPLv2: the plugin links libobs and obs-frontend-api, which are GPL-2.0-only,
so the combined work — source and compiled plugin alike — must be GPLv2-only.

No Lovense code is included. Protocol constants, wire formats, and GATT UUIDs
were derived clean-room from observation/reverse engineering of Lovense
products (provenance table in [docs/licenses.md](docs/licenses.md)); Lovense
names are used nominatively only, with no affiliation to HYTTO PTE. LTD.

Redistributing binaries is welcome: include the `LICENSE` file and the
complete corresponding source with the binary, or a written offer to provide
it (GPLv2 §3). This repository is the canonical source.

## Uninstall

Close OBS, then remove the plugin directory:

```sh
rm -r -- "$HOME/.config/obs-studio/plugins/obs-lovense-endpoint"
```

If you installed to a custom `OBS_PLUGIN_DIR`, remove that directory instead.

## Repository contents

This repository contains only the OBS endpoint module, the minimal SmartCam protocol sources it needs, locale metadata, CMake configuration, and the installer. Build output, OBS profiles, browser-source assets, bridge services, and user configuration are intentionally excluded.
