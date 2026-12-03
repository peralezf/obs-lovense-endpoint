# Architecture

This document describes the internal architecture of the OBS Lovense SmartCam Endpoint plugin. It is grounded in the source code as of v1.2.9; unknowns are marked explicitly.

## High-Level Overview

The plugin is a single OBS module (`obs-lovense-endpoint.so`) that hosts three independent services:

1. **SmartCam Relay** — `127.0.0.1:11000/smartcam/ws` (WebSocket)
2. **Connect-PC Emulation** — `127.0.0.1:20010` (HTTP + WebSocket)
3. **BLE Toy Control** — System Bluetooth adapter via BlueZ/SimpleBLE

All services are started from `obs_module_load()` in `src/endpoint.cpp` and stopped in `obs_module_unload()`. The module also registers an OBS dock (`Docks → Lovense Toys`) via the frontend API.

---

## 1. SmartCam Relay (Port 11000)

### Code Location
- `src/endpoint.cpp` — `EndpointServer` / `LocalProxy`
- `src/smart_server.hpp` / `src/smart_server.cpp` — `Server`, `Proxy<WsServer>`, `WsServer`
- `src/lovense_websocket_common.hpp` / `.cpp` — AES framing, `WebServerImpl`, client-type tags

### Protocol Lanes

| Lane | Direction | Encryption | Purpose |
|------|-----------|------------|---------|
| **105 Hello** | Server → Client | Yes (AES-128-CBC) | Version handshake. The `data` block is **mandatory** — the Cam extension dereferences `data.version` unguarded (2026-10-20 live capture). Default values are replay-proven. |
| **101 State Blast** | Cam → Server → Smart | Yes | Cam extension sends `{type:"101", to:<smart-id>, data:{id,scale,algin,platform,v,type,data}}` objects. The server decodes the inner envelope and re-encrypts for the Video Feedback renderer (opposite side). |
| **202 Relay** | Cross-side | Yes (verbatim) | The received ciphertext is relayed **verbatim** to clients on the opposite side (no decrypt/re-encrypt). |

### Client-Type Tags
- `CLIENT_FROM_CAM = 0` — Cam extension (browser)
- `CLIENT_FROM_SMART = 1` — Video Feedback renderer (OBS browser source)

The relay identifies connections by the `?from=cam|smart` query parameter (default: smart). A client-sent `{type:"105", from:...}` re-registers the side and re-sends the 105 hello.

### Frame Cap
- **1 MiB** (raised in v1.2.9 from 64 KiB)
- Reason: the Cam extension's `componentsMap` state sync measured 71,704 bytes on the wire (2026-12-03)
- Enforced by `websocketpp` `set_max_message_size(1024 * 1024)` in the `WsServer` constructor (see `smart_server.cpp`)

### Port Strategy
- `PORT_STATIC` (default for OBS endpoint): bind exactly to configured port (11000), fail if taken
- `PORT_INC10`: hop +10 and retry up to 11 times (used by standalone test builds)

### TLS (WSS)
- `WssServer` class exists but **WSS stays down by design** — no captured cert directory exists (`GetCertDir()` returns empty). See `smart_server.hpp` OPEN 10.

### AES Constants
Fixed protocol-compatibility constants (not credentials):
```cpp
SMARTCAM_AES_KEY = "3d4ab4b0bb42dd54"
SMARTCAM_AES_IV  = "262ef81aafa7a095"
```
Located in `src/lovense_websocket_common.hpp:25-26`.

---

## 2. Connect-PC Emulation (Port 20010)

### Code Location
- `src/connect_server.hpp` / `.cpp` — `ConnectServer` (HTTP+WS transport)
- `src/connect_protocol.hpp` / `.cpp` — Protocol logic (no OBS, no sockets)
- `src/toy_ble.hpp` / `.cpp` — `ToyManager` implements `ToyControl`

### HTTP Endpoints

| Method | Path | Description |
|--------|------|-------------|
| GET | `/GetToys?from=camext&email=...&live=0` | Polled periodically by the extension (~3 s observed). Returns map keyed by toy ID (BLE MAC, lowercase, no separators). `/GetToy` (singular) is handled as an alias. |
| GET | `/usbList?timestamp=...` | USB dongle toy list (returns empty array — no dongle support). |
| GET | `/Vibrate?v=<0-20>&t=<toyId>&date=<ms>` | Tip/test vibration. Routed to specific toy by ID. |
| GET | `/Stop`, `/Command` | Stops all toys. |
| GET | `/rotate`, `/air`, `/preset`, `/position` | Acked and ignored (only `Vibrate` is mapped). |
| GET | `/ws` | WebSocket upgrade for control-link commands. |
| OPTIONS | * | CORS preflight (200 + empty object). |

### Response Format
All responses: `{"code":200,"message":"ok","data":...}`. Unknown paths return 404 and a rejected origin returns 403 (`{"code":403,"message":"forbidden origin"}`).

### WebSocket Control-Link
Wire shape (captured 2026-11-25):
```json
{
  "type": "101",
  "from": "system",
  "data": {
    "type": "command",
    "data": "{\"version\":4,\"cate\":\"id\",\"id\":{\"<toyId>\":{\"v\":20}}}"
  }
}
```
- `data.data` is a **double-encoded** JSON string
- `v` = vibration level 0–20
- Release command adds `"operateType":2` with `v:0`
- Parsed by `parse_ws_command()` in `connect_protocol.cpp`

### Origin Gate (v1.2.3+)
`request_origin_allowed(origin, referer)` in `connect_protocol.cpp`:
- **Allowed**: empty headers (non-browser: OBS, curl, tests), `https://extension.lovense.com`, `chrome-extension://*`
- **Rejected**: any other origin/referer, unparseable headers (`null`, bare host, `data:`)
- **Fail closed**: sandboxed iframes and local files send unparseable headers — blocked by design

### Frame Caps
- HTTP: no explicit cap (handled by websocketpp)
- WebSocket (`/ws`): **64 KiB** single-frame cap

---

## 3. BLE Toy Control

### Code Location
- `src/toy_ble.hpp` / `.cpp` — `Toy`, `ToyManager`
- `src/connect_protocol.hpp` — `ToyControl` interface, `ToyInfo`
- `src/toy_text.hpp` — ID normalization (`normalize_id`, `colonize`; header-only)

### Discovery
- Scan for peripherals with advertised name prefix **`LVS-`** (e.g., `LVS-Diamo1`, `LVS-Lush3`)
- Uses SimpleBLE (pinned v1.4.0) via BlueZ D-Bus API
- One shared scanner thread (`ToyManager::scan_loop`)

### GATT Profile
Two generations, same command structure:
| Generation | Service UUID Prefix | Example Model |
|------------|---------------------|---------------|
| Legacy | `5230xxxxx` | Diamo |
| Newer | `5330xxxxx` | Lush129 (per code comment; model mapping unverified) |

**Commands (ASCII, `;` terminator):**
- `DeviceType;` → returns model identifier
- `Battery;` → returns battery percentage
- `Vibrate:N;` → set vibration level (0–20)

### Per-Toy Worker Thread (`Toy::worker_loop`)
- **Keepalive**: `Battery;` poll every **20 seconds**
- **Vibration writes**: coalesced, latest-wins, paced at **50 ms** minimum interval (`write_mutex_`)
- **Reconnect loop**: scanner retries unconnected toys every `kRetryDelay` (3 s); worker errors back off `kErrorBackoff` (1 s)
- **Notify buffer**: accumulates fragmented BLE notifications (`notify_buffer_`)

### Stale-Link Reclaim
When a toy is powered but not advertising (stale BlueZ link):
1. `bluetoothctl disconnect <mac>` via `popen`
2. Rescan to rediscover
3. Per-address cooldown of **60 s** (`reclaim_attempts_` map) prevents hammering
4. BlueZ connected-device list cached (`bluez_connected_`), refreshed at most every **5 min** (`kBlueZListRefresh`)

On connect failure the GATT cache is also cleared by removing the BlueZ device object (`bluetoothctl remove <mac>`) between the three connect cycles.

### Toy ID Normalization
- Internal ID = BLE MAC **lowercase, no separators** (e.g., `debb5f0b03d3`)
- `normalize_id("DE:BB:5F:0B:03:D3")` → `debb5f0b03d3`
- `colonize("debb5f0b03d3")` → `DE:BB:5F:0B:03:D3` (for BlueZ CLI)
- Round-trip guaranteed: `normalize_id(colonize(id)) == id`

### Multi-Toy Support
- `ToyManager` holds `std::map<std::string, shared_ptr<Toy>> toys_`
- Each toy: independent worker thread, independent BLE connection
- `set_level_for(toy_id, level)` routes to specific toy
- `stop_all()` sends `Vibrate:0;` to all connected toys

---

## 4. OBS Dock

### Code Location
- `src/dock.hpp` / `.cpp` — `LovenseDock` (QWidget)
- `src/endpoint.cpp` — `try_add_dock()`, `frontend_event()`

### Registration
```cpp
obs_frontend_add_dock_by_id("lovense-toys", "Lovense Toys", dock)
```
Added to **Docks** menu as "Lovense Toys".

### Polling Model
- **1 s QTimer** (`timer_` in `LovenseDock`)
- Calls `refresh()` → `sync_rows()` → reads `ToyManager::snapshot_all()`
- Row widgets: `QSlider` (0–20), `QLabel` (model, id, battery)
- **Stop all toys** button → `ToyManager::stop_all()`

### Reload-Safe Guard (`alive()` token)
Problem: OBS frontend may defer dock widget deletion; in-process reload swaps `g_toys` for a new instance. A stale widget polling the old `ToyManager` would crash or show stale data.

Solution (v1.2.8+):
```cpp
auto *my_toys = g_toys.get();
auto *dock = new LovenseDock(my_toys,
    [my_toys] { return !g_unloading.load() && g_toys.get() == my_toys; },
    [] { return g_relay_bound.load(); },
    [] { return g_connectpc != nullptr; });
```
- `alive()` returns `false` if:
  - Module is unloading (`g_unloading`)
  - `g_toys` has been replaced (reload occurred)
- Dock becomes permanently inert when `alive()` is false

### Status Indicators
- **Relay**: `g_relay_bound` (set by `LocalProxy::on_start("")` on successful bind)
- **Connect-PC**: `g_connectpc != nullptr` (non-null = port 20010 bound successfully)

---

## 5. Module Lifecycle

### `obs_module_load()`
1. Reset `g_unloading = false` (v1.2.7+ — critical for reload)
2. Create `EndpointServer` → `initialize(config)` → `start()` (binds 11000)
3. Create `ToyManager` and `ConnectServer` → `set_toy(g_toys.get())` → `start()` (binds 20010)
   - If bind fails: log, reset both, SmartCam continues alone
   - Otherwise start `ToyManager` (`g_toys->start()`, scanner thread)
4. Register `frontend_event` callback
5. If `g_frontend_ready` (in-process reload): call `try_add_dock()` immediately

### `obs_module_unload()`
1. `g_unloading = true` (stops dock polls immediately)
2. Remove frontend event callback
3. Remove dock if added
4. Stop `ConnectServer` → `reset()`
5. Stop `ToyManager` → `reset()`
6. Shutdown `EndpointServer` → `reset()` → log "stopped"

### In-Process Reload (OBS Scripting Hot-Reload)
- `obs_module_unload()` → `obs_module_load()` without OBS restart
- `g_frontend_ready` remains `true` (FINISHED_LOADING never re-fires)
- `g_unloading` reset to `false` at load start (v1.2.7+)
- Dock recreated via direct `try_add_dock()` call (bypasses event wait)

---

## 6. Build & Dependencies

### CMake Targets
| Target | Type | Purpose |
|--------|------|---------|
| `smartcam-core` | Static lib | SmartCam WS/WSS server + AES framing |
| `connect-protocol` | Static lib | Connect-PC HTTP/WS logic (OBS-free, tested standalone) |
| `obs-lovense-endpoint` | **MODULE** | OBS plugin (`.so`) — links above + SimpleBLE + Qt + OBS |

### External Dependencies
| Dependency | Purpose | Version Pin |
|------------|---------|-------------|
| OBS Studio | `libobs`, `obs-frontend-api` CMake packages | Runtime ABI |
| Qt6 Widgets | Dock UI | System |
| OpenSSL | AES-128-CBC, WSS (unused) | System |
| Boost.Asio | SmartCam transport | Headers only |
| websocketpp | WebSocket server (both ports) | Headers only |
| nlohmann-json | JSON parsing/serialization | Headers only |
| SimpleBLE | BLE via BlueZ D-Bus | **v1.4.0** (FetchContent) |
| libobs | OBS module API | CMake package |

### SimpleBLE FetchContent
```cmake
set(SIMPLEBLE_TAG "v1.4.0" CACHE STRING "SimpleBLE version to vendor")
FetchContent_Declare(simpleble
  GIT_REPOSITORY https://github.com/SimpleBLE/SimpleBLE.git
  GIT_TAG ${SIMPLEBLE_TAG}
  SOURCE_SUBDIR simpleble
)
FetchContent_MakeAvailable(simpleble)
```
Overridable via `-DSIMPLEBLE_TAG=`.

---

## 7. Known Unknowns / Open Items

| Item | Location | Status |
|------|----------|--------|
| Exact SmartCam `componentsMap` size | Observed 71,704 bytes on the wire | Empirical (2026-12-03) |
| WSS cert capture path | `GetCertDir()` returns "" | OPEN 10 in `smart_server.hpp` |
| CertificateManager implementation | `lovense_certificate_manager.hpp` missing | Stub only |
| OBS plugin ABI version compatibility | Tested on 33.0.0 | Other versions untested |
| ARM64 BLE behavior | SimpleBLE supports it | Untested in CI |

---

## 8. Data Flow Summary

```
┌─────────────────────────────────────────────────────────────────┐
│                      OBS Process                                 │
│  ┌──────────────────┐    ┌──────────────────┐                   │
│  │  SmartCam Relay  │    │ Connect-PC Emu   │                   │
│  │   (11000)        │    │   (20010)        │                   │
│  │  ┌────────────┐  │    │  ┌────────────┐  │                   │
│  │  │ 105 Hello  │  │    │  │ HTTP:      │  │                   │
│  │  │ 101 Blast  │  │    │  │ /GetToys   │  │                   │
│  │  │ 202 Relay  │  │    │  │ /Vibrate   │  │                   │
│  │  └────────────┘  │    │  │ /ws (WS)   │  │                   │
│  └────────┬─────────┘    └────────┬─────────┘                   │
│           │                       │                              │
│           │              ┌────────▼────────┐                     │
│           │              │  ToyManager     │                     │
│           │              │  (BLE toys)     │                     │
│           │              │  - Scanner      │                     │
│           │              │  - Per-toy      │                     │
│           │              │    workers      │                     │
│           │              └────────┬────────┘                     │
│           │                       │ BlueZ D-Bus                  │
│           ▼                       ▼                              │
│  ┌──────────────────────────────────────────┐                   │
│  │           LovenseDock (Qt)                │                   │
│  │  - Relay status (g_relay_bound)           │                   │
│  │  - Connect-PC status (g_connectpc)        │                   │
│  │  - Per-toy: model, id, battery, slider    │                   │
│  │  - Stop all button                        │                   │
│  └──────────────────────────────────────────┘                   │
└─────────────────────────────────────────────────────────────────┘
```

---

*Generated from source code as of v1.2.9 (commit 01e79d7). Update when architecture changes.*