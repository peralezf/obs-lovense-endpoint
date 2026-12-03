# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.2.9] - 2026-12-03

### Changed
- Raised SmartCam relay (port 11000) frame cap from 64 KiB to 1 MiB to accommodate the Cam extension's `componentsMap` state sync (71,704 bytes measured). Fixes blank Video Feedback overlay after state sync.

## [1.2.8] - 2026-11-XX

### Fixed
- Reload-safe dock lifecycle: dock creation factored into `try_add_dock()` and called directly from `obs_module_load` when the frontend is already up (`g_frontend_ready`), `g_dock_added` reset on unload, and `alive()` now also compares the captured `ToyManager` pointer so a stale widget from a deferred frontend deletion stays inert. Complements the v1.2.7 `g_unloading` reset, which alone did not restore the dock on in-process reload.

## [1.2.7] - 2026-11-XX

### Fixed
- Reset `g_unloading` on module load (first half of the in-process reload fix; dock re-creation itself landed in v1.2.8).

## [1.2.6] - 2026-11-XX

### Changed
- Idle-scan hygiene: added transition logging, throttled BlueZ connected-device poll, and merged multi-toy stale-link reclaim so a reclaim on one toy doesn't starve others.

## [1.2.5] - 2026-11-XX

### Fixed
- Dock relay status now reflects actual bind result (`g_relay_bound` atomic) instead of assuming success. The dock shows "Relay: down" when port 11000 fails to bind.

## [1.2.4] - 2026-11-XX

### Fixed
- Round-1 loop fixes: notify UAF (use-after-free) on BLE disconnect, reclaim throttle (per-address cooldown), zombie worker cleanup, and general hygiene.

## [1.2.3] - 2026-11-XX

### Added
- Cross-site origin gate for Connect-PC endpoint (port 20010): requests carrying `Origin` or `Referer` headers not matching the Lovense Cam extension (`https://extension.lovense.com`, `chrome-extension://*`) are rejected. Non-browser clients (no headers) are unaffected.
- SmartCam relay (11000) frame cap enforcement (64 KiB at this version).
- Connect-PC websocket frame cap (64 KiB).

### Changed
- Fail-closed behavior on unparseable `Origin`/`Referer` headers (e.g., `null`, bare host, `data:`).

## [1.2.2] - 2026-11-XX

### Fixed
- Second-pass eval fixes: dispatch-thread safety for BLE notify callbacks and worker loops.

## [1.2.1] - 2026-11-XX

### Fixed
- Review fixes: worker resilience (write failure backoff), level-race (coalesced latest-wins), toy lifetime (shutdown serialization).

## [1.2.0] - 2026-11-XX

### Added
- Multi-toy registry (`ToyManager`) with per-toy BLE connection, battery keepalive, and vibration coalescing.
- OBS dock (`Docks → Lovense Toys`) with live toy rows (model, id, battery, 0–20 slider) and **Stop all toys** button.

## [1.1.0] - 2026-11-XX

### Added
- Lovense Connect-PC emulation on `127.0.0.1:20010` (HTTP + WebSocket control-link).
- Direct BLE toy control via system Bluetooth adapter (BlueZ + SimpleBLE), replacing the external `lovense-pc-connect` Python service.
- Lovense GATT profile support: `DeviceType;`, `Battery;`, `Vibrate:N;` (0–20).
- Two GATT generations: legacy `5230xxxxx` (Diamo) and newer `5330xxxxx` (Lush129 in code comments; model mapping unverified).

## [1.0.0] - 2026-11-XX

### Added
- Initial clean release of OBS Lovense SmartCam endpoint.
- SmartCam WebSocket relay on `127.0.0.1:11000/smartcam/ws` (lanes 105 hello, 101 state blast, 202 relay).
- AES-128-CBC SmartCam framing with fixed protocol key/IV.
- OBS module boilerplate (`obs_module_load`/`obs_module_unload`), locale support.

---

**Note**: Pre-1.2.9 dates are placeholders (`2026-11-XX`) — versions before 1.2.9 were cut on 2026-11-16..30 per `git log`, but only 1.2.9 has a date recorded here. Check commit metadata for exact times.