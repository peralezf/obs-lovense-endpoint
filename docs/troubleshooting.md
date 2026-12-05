# Troubleshooting

This document covers common issues, their likely causes, and fixes. All entries are grounded in the source code; unknowns are marked explicitly.

---

## Quick Reference

| Symptom | Section |
|---------|---------|
| Blank Video Feedback overlay | [Frame Cap](#frame-cap--blank-video-feedback) |
| Toy not appearing / not connecting | [BLE / Toy Discovery](#ble--toy-discovery) |
| Port 20010 bind failure | [Port 20010 Taken](#port-20010-taken) |
| Extension can't drive toy (vibration does nothing) | [Origin Gate](#origin-gate--extension-blocked) |
| Dock vanishes after OBS scripting reload | [Reload Dock Loss](#reload--dock-loss) |
| Module loads but no log lines | [Silent Load Failure](#silent-load-failure) |
| `Module ... not loaded`, `libssl.so.N: cannot open shared object file` | [OpenSSL Mismatch](#openssl-mismatch--module-not-loaded) |
| SSH/tunnel to 11000/20010 doesn't work | [Loopback Binding](#loopback-binding--tunnels) |

---

## OpenSSL Mismatch / Module Not Loaded

**Symptom**: OBS log shows

```
os_dlopen(.../obs-lovense-endpoint.so): libssl.so.4: cannot open shared object file: No such file or directory
Module '...obs-lovense-endpoint.so' not loaded
```

and 11000/20010 never listen. OBS keeps running, so this is easy to miss.

**Cause**: the module links OpenSSL (`libssl`/`libcrypto` for the AES-framed relay). A module built on a machine with OpenSSL 4 and copied to one with OpenSSL 3 records a `libssl.so.4` dependency that the target cannot satisfy. Observed 2026-12-05: lap had `openssl 4.1.0`, archbox `3.6.5`; the lap-built module failed on archbox.

**Fix**: build on the target machine (`./install.sh` does this), or link against the target's major version. To build elsewhere, extract the target's `openssl-3` package and pass `-DOPENSSL_ROOT_DIR=<prefix>/usr -DOPENSSL_INCLUDE_DIR=<prefix>/usr/include -DCMAKE_SKIP_RPATH=ON`. Check the artifact with:

```bash
objdump -p obs-lovense-endpoint.so | grep NEEDED | grep -E 'libssl|libcrypto'
ldd obs-lovense-endpoint.so | grep -E 'ssl|crypto'
```

**Recovery**: the installer keeps `obs-lovense-endpoint.so.bak`; copying it back over the module and restarting OBS restores the previous version.


---

## Frame Cap / Blank Video Feedback

**Symptom**: Video Feedback browser source shows blank/black overlay. Cam extension connects (log shows "cam extension connected"), renderer connects ("video-feedback renderer connected"), but no video.

**Cause**: The Cam extension sends a `componentsMap` state sync (71,704 bytes measured) via the 101 state blast lane. Prior to v1.2.9, the SmartCam relay enforced a **64 KiB** frame cap — websocketpp failed the whole connection on that frame, dropping `componentsMap` and everything after it, leaving the renderer without the component layout.

**Fix**: Update to **v1.2.9+** (frame cap raised to **1 MiB**). Restart OBS after updating the plugin.

**Code reference**: `smart_server.cpp` `WsServer` constructor sets `set_max_message_size(1024 * 1024)` (1 MiB in v1.2.9).

**Verification**: OBS log should show both connections and no dropped relay connection after the state sync.

---

## BLE / Toy Discovery

### Toy not appearing in dock or extension

**Symptom**: No toy rows in "Lovense Toys" dock. Extension Toy Status card shows "No toy connected".

**Likely causes** (in order):

1. **Bluetooth adapter down**
   ```bash
   bluetoothctl power on
   bluetoothctl scan on
   ```

2. **Toy not advertising `LVS-` prefix**
   - Toy must advertise name like `LVS-Diamo1`, `LVS-Lush3`, etc.
   - Check: `bluetoothctl scan on` → look for `LVS-` in device list
   - **Unknown**: whether renamed toys (via Lovense app) keep the prefix

3. **Stale BlueZ link (powered but not advertising)**
   - Plugin runs **stale-link reclaim** automatically:
     - Detects powered toys in `bluetoothctl devices Connected` that aren't advertising
     - Runs `bluetoothctl disconnect <mac>` + rescan
     - Per-address cooldown of 60 s prevents hammering (see `reclaim_attempts_` in `toy_ble.cpp`)
   - BlueZ's connected-device list is refreshed at most every 5 min (`kBlueZListRefresh`)

4. **GATT service not exposed on connect**
   - Plugin removes the BlueZ device object (`bluetoothctl remove <mac>`) between the three connect cycles when a toy fails to expose its service
   - Two generations supported: `5230xxxxx` (legacy/Diamo) and `5330xxxxx` (newer)
   - **Unknown**: whether all current Lovense models use `5330xxxxx`

5. **SimpleBLE / BlueZ version mismatch**
   - SimpleBLE pinned at **v1.4.0** (FetchContent)
   - Requires `dbus` runtime package and BlueZ 5.x
   - **Unknown**: behavior on BlueZ 6.x

### Toy connects but vibration does nothing

**Symptom**: Toy appears in dock with battery level, but slider changes have no effect.

**Likely causes**:

1. **Vibration level not reaching toy** — check OBS log for `[Lovense toys] <id> level <level>` lines
2. **BLE write failures** — worker thread paces writes at 50 ms minimum (`write_mutex_`, `kWritePacing`); after 5 consecutive failed cycles (`kMaxWriteFailures`) the link is marked dead and reclaimed
3. **Toy requires re-pairing** — some models need `DeviceType;` handshake first (handled automatically on connect)

---

## Port 20010 Taken

**Symptom**: OBS log shows:
```
[Lovense toys] bind failed on 127.0.0.1:20010: bind: Address already in use (is lovense-pc-connect.service still running?)
```
But SmartCam relay (11000) works fine: `[Lovense endpoint] listening on 127.0.0.1:11000/smartcam/ws`

**Cause**: The old `lovense-pc-connect.service` (Python bridge) is still running and holding port 20010.

**Fix**:
```bash
systemctl stop lovense-pc-connect.service
systemctl disable lovense-pc-connect.service
```
Then restart OBS (or wait for module reload — the plugin does not retry 20010 bind automatically after failure).

**Code reference**: `endpoint.cpp:165-170` — on `g_connectpc->start()` failure, both `g_connectpc` and `g_toys` are reset; SmartCam continues.

---

## Origin Gate / Extension Blocked

**Symptom**: The extension cannot drive the toy: `/GetToys` and `/Vibrate` are rejected (or return 403) and `/ws` commands have no effect. No toy vibration.

**Cause**: Since v1.2.3, the Connect-PC endpoint enforces an **origin gate** (`request_origin_allowed()` in `connect_protocol.cpp`) on every HTTP request and on the `/ws` upgrade:

| Request headers | Allowed? |
|-----------------|----------|
| No `Origin` / `Referer` (curl, OBS, scripts) | ✅ Yes |
| `Origin: https://extension.lovense.com` | ✅ Yes |
| `Origin: chrome-extension://<id>` | ✅ Yes |
| Any other origin (web page, `https://evil.example`) | ❌ **No** |
| Unparseable: `null`, bare host, `data:`, `file:` | ❌ **No** (fail closed) |

**Fix**: Ensure the browser source URL uses the Cam extension's origin. The extension must be the one initiating requests — a manually crafted page or different extension will be blocked.

**Why fail-closed?**: A visited web page must not be able to drive a toy just because it can reach `127.0.0.1:20010`. CORS alone would not stop `GET /Vibrate` from a malicious page.

**Verification**: OBS log shows `[Lovense toys] rejected cross-origin <path> from <origin>` on blocked HTTP requests, or `[Lovense toys] rejected cross-origin websocket from <origin>` on blocked upgrades.

---

## Reload / Dock Loss

**Symptom**: After using OBS Scripting → "Reload Scripts" (or hot-reload), the "Lovense Toys" dock vanishes or shows stale data.

**Cause**: In-process reload calls `obs_module_unload()` then `obs_module_load()` without restarting OBS. Prior to v1.2.7, `g_unloading` stayed `true` after reload; v1.2.7 reset it, but the dock still did not come back because `g_dock_added` stayed set and `FINISHED_LOADING` never re-fires. Prior to v1.2.8:
- Dock's `alive()` guard (`!g_unloading && g_toys.get() == my_toys`) never passed
- Dock became permanently inert

**Fix**: Update to **v1.2.8+** (commit `384e226`). `try_add_dock()` is called directly from the load path when `g_frontend_ready` is set.

**Workaround**: Restart OBS fully (close and reopen).

**Code reference**: `endpoint.cpp:146` (`g_unloading = false;`) and `endpoint.cpp:177-178` (direct `try_add_dock()` call when `g_frontend_ready`).

---

## Silent Load Failure

**Symptom**: Plugin appears in OBS Tools → Plugins list but no log lines like `[Lovense endpoint] listening on...` or `[Lovense toys] Connect-PC endpoint listening...`

**Likely causes**:

1. **Missing dependencies** — `ldd` shows missing libs (run `install.sh` verification or manual `ldd /path/to/obs-lovense-endpoint.so`)
2. **Missing symbols** — `obs_module_load` / `obs_module_unload` not exported (verify with `nm -D`)
3. **OBS ABI mismatch** — Plugin built against different OBS version than runtime
4. **Exception in `obs_module_load`** — Caught and logged as `[Lovense endpoint] module startup failed: <error>`

**Debug**: Check OBS log (Help → Log Files → View Current Log) for `[Lovense endpoint] module startup failed:`.

---

## Loopback Binding / Tunnels

**Symptom**: SSH tunnel (`ssh -L 11000:localhost:11000 user@host`) or similar doesn't connect to the plugin from another machine.

**Cause**: Both endpoints bind **`127.0.0.1` only** (IPv4 loopback). They do not bind `0.0.0.0` or `::1`.

**Fix**: Use SSH tunnel with explicit loopback binding:
```bash
# On client machine:
ssh -L 11000:127.0.0.1:11000 user@obs-host
ssh -L 20010:127.0.0.1:20010 user@obs-host

# Then connect to 127.0.0.1:11000 / 127.0.0.1:20010 locally
```
Do **not** use `localhost` in the tunnel spec if it resolves to `::1` (IPv6) on the server — the plugin only binds IPv4 `127.0.0.1`.

**Code reference**: `smart_server.cpp` `WsServer::listen()` and `connect_server.cpp` both bind to `127.0.0.1` explicitly.

---

## Installer Verification Failures

**Symptom**: `./install.sh` fails at post-install verification.

| Check | Failure message | Fix |
|-------|-----------------|-----|
| File missing | `Error: missing or empty file: ...` | Re-run installer; check `cmake --install` output |
| obs.json invalid JSON | `Error: obs.json is not valid JSON` | Check `obs.json` syntax; must be valid JSON |
| obs.json version mismatch | `Error: obs.json version mismatch: got "X", expected "1.2.9"` | `obs.json` must match CMake project version (authoritative) |
| Missing dynamic deps | `Error: plugin has missing dynamic dependencies:` + `ldd` output | Install missing system packages (OpenSSL, Boost, Qt6, libobs, SimpleBLE deps) |
| Missing symbols | `Error: required symbol not exported: obs_module_load` | Rebuild; ensure `OBS_DECLARE_MODULE()` and `OBS_MODULE_USE_DEFAULT_LOCALE` in `endpoint.cpp` |

**Idempotency**: The installer is idempotent — re-running it cleans the temp build dir and reinstalls. It does not modify OBS settings or restart OBS.

---

## Log Lines to Watch For

### Healthy Startup
```
[Lovense endpoint] listening on 127.0.0.1:11000/smartcam/ws
[Lovense toys] Connect-PC endpoint listening on 127.0.0.1:20010
[Lovense endpoint] video-feedback renderer connected
[Lovense endpoint] cam extension connected
[Lovense toys] connected to LVS-Diamo1 (DE:BB:5F:0B:03:D3) toy_id debb5f0b03d3
```

### Common Warnings (non-fatal)
```
[Lovense toys] bind failed on 127.0.0.1:20010: bind: Address already in use (is lovense-pc-connect.service still running?)
[Lovense toys] rejected cross-origin /Vibrate from https://evil.example
[Lovense endpoint] start failed: bind failed on 11000: bind: Address already in use
```

### Errors (action required)
```
[Lovense endpoint] module startup failed: <exception>
[Lovense toys] connect failed for <mac>: <error>
[Lovense toys] <mac> worker error: <error> (repeated → link marked dead after 5 failed cycles)
```

---

## Version-Specific Notes

| Version | Change | Impact |
|---------|--------|--------|
| **1.2.9** | Frame cap 64 KiB → 1 MiB | Fixes blank Video Feedback; restart OBS after update |
| **1.2.8** | Reload-safe dock (direct `try_add_dock()`, pointer-checked `alive()`) | Fixes dock loss on Scripting reload |
| **1.2.7** | `g_unloading` reset on load (precursor) | Alone did not restore the dock |
| **1.2.3** | Origin gate on 20010 | Blocks web pages; extension must use correct origin |
| **1.2.3** | Frame cap enforcement (64 KiB) | Pre-1.2.9: could drop `componentsMap` |
| **1.1.0** | Connect-PC + BLE added | Replaces `lovense-pc-connect.service`; stop/disable old service |

---

## Unknowns / Not Verified

| Area | Unknown |
|------|---------|
| ARM64 BLE | SimpleBLE supports it; not tested in CI |
| Flatpak OBS | Default install path (`~/.config/obs-studio/plugins/`) does not apply; untested |
| OBS < 33.0.0 | Plugin built against 33.0.0 ABI; older versions may work but untested |
| BlueZ 6.x | SimpleBLE v1.4.0 compatibility unknown |
| Toy rename persistence | Whether `LVS-` prefix survives Lovense app rename |
| WSS cert capture | `GetCertDir()` returns empty; no cert handling implemented (OPEN 10) |

---

## Reporting Issues

When reporting an issue, include:

1. **OBS version** (`Help → About`)
2. **Plugin version** (from `obs.json` or OBS Tools → Plugins)
3. **OS / distro** (Arch, Ubuntu, etc.)
4. **Relevant OBS log lines** (filter for `[Lovense` in log file)
5. **`ldd` output** for the plugin `.so` if load fails
6. **`bluetoothctl` status** if BLE-related: `power on`, `devices`, `devices Connected`

---

*Grounded in source code as of v1.2.9. Update when behavior changes.*