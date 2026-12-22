# PiTrac Web Server API Documentation

## Overview
The PiTrac Web Server provides a comprehensive API for interacting with golf shot tracking data. This API enables real-time shot monitoring, retrieval of shot history, and system diagnostics.

## Base URL
`http://<pitrac-server-ip>:<port>`

## Authentication & CSRF Protection
The server preserves LAN/Tailscale access (`0.0.0.0:8080`) while protecting state-changing operator routes (`POST`, `PUT`, `DELETE`, `PATCH` under `/api/*`):
- **Operator Token / PIN (`X-PiTrac-Token` or `Authorization: Bearer <token>`):** Configured via `PITRAC_OPERATOR_TOKEN` or file `PITRAC_OPERATOR_TOKEN_FILE` (default `/etc/pitrac/operator.token`). Required in production (`TESTING != true`); fails closed (`503` if unconfigured, `401` if invalid/missing). Use `GET /api/auth/status` and `POST /api/auth/verify` (or the Cockpit Operator Auth bar in `/board-v4`).
- **CSRF Guard:** Enforces same-origin `Origin`/`Referer` + `Sec-Fetch-Site != cross-site` + strict `Content-Type` (`application/json` on JSON routes, `application/octet-stream` on `/api/v2/board/ota/upload`, `multipart/form-data` on multipart uploads).
- Authenticated mutations must include a same-origin `Origin` (or `Referer`) and the endpoint's media type even on empty POSTs. The legacy DAC diagnostic/start and Pico RMS stream, and update branch/check reads, also require operator authentication. Legacy camera-control WebSockets require the browser Origin and the operator token in their first JSON message. Internal shot posts are loopback JSON; Board v4 hits require a nonempty producer `event_key`.
- Schema 6 upgrades populated schema-5 ledgers without losing existing event keys or delivery outcomes. Session deletion detaches the event receipt; a retried keyed hit is not replayed. An anonymous legacy-format hit has no retry identity. Schema 7 records carry availability separately from speed. Missing carry is null; a supplied, valid zero is zero. For pre-7 event rows a stored zero is ambiguous and reported as null; nonzero carry is retained.
- **OTA camera-release verification:** `boardd` independently verifies that `pitrac-lm.service` is inactive (using narrow polkit rule `50-pitrac-board-lm-stop.rules` authorizing `pitrac-board` only to stop `pitrac-lm.service`) and that `/run/pitrac-camera/camera.lock` is accessible and unheld (`2750 pitrac-cam:pitrac-cam-lock` via `/etc/tmpfiles.d/pitrac-v4.conf`, `pitrac-board` in `pitrac-cam-lock` for read-only traversal/flock). During the stop, the departing LM may disarm, clear readiness and release its lease; other requests receive `HANDOVER_IN_PROGRESS`. At apply or abort, boardd acquires an exclusive flock on the pre-created `0640` regular file and holds it through the operation. A missing, inaccessible or newly busy lock refuses the update before staging or abort.
- **Internal Routes (`/api/internal/*`):** Restricted to loopback (`127.0.0.1`, `::1`, `localhost`) with forwarded proxy headers rejected, plus optional `X-PiTrac-Internal-Token` when `PITRAC_INTERNAL_TOKEN` or `/etc/pitrac/internal.token` is configured.

## Endpoints

### 1. Dashboard
- **GET** `/`
- **Description**: Renders the main dashboard HTML page
- **Response**: HTML dashboard with current shot data

### 2. WebSocket Connection
- **Endpoint**: `/ws`
- **Protocol**: WebSocket
- **Description**: Real-time shot data updates
- **Connection Behaviors**:
  - On connect: Sends current shot data
  - Continuous: Broadcasts shot updates to all connected clients

### 3. Shot Data Endpoints

#### Get Current Shot
- **GET** `/api/shot`
- **Description**: Retrieves the most recent shot data
- **Response**:
  ```json
  {
    "speed": 98.5,         // Ball speed in mph
    "launch_angle": 12.3,  // Launch angle in degrees
    "side_angle": -2.1,    // Side angle in degrees
    "backspin": 3200,      // Backspin RPM
    "sidespin": 500,       // Sidespin RPM
    "timestamp": "2025-09-03T14:30:45.123Z"
  }
  ```

#### Get Shot History
- **GET** `/api/history`
- **Query Parameters**:
  - `limit` (optional): Number of historical shots to return (default: 10, max: 100)
- **Response**: Array of shot data objects

#### Reset Shot Data
- **POST** `/api/reset`
- **Description**: Resets the current shot data
- **Response**:
  ```json
  {
    "status": "reset",
    "timestamp": "2025-09-03T14:30:45.123Z"
  }
  ```

### 4. Image Retrieval
- **GET** `/api/images/{filename}`
- **Description**: Retrieves shot images by filename
- **Responses**:
  - `200`: Image file
  - `{"error": "Image not found"}` if image doesn't exist

### 5. System Diagnostics

#### Health Check
- **GET** `/health`
- **Description**: Provides system health and connectivity status
- **Response**:
  ```json
  {
    "status": "healthy",              // Overall system status
    "pitrac_running": true,           // Main PiTrac service status
    "websocket_clients": 3            // Active WebSocket connections
  }
  ```

#### System Statistics
- **GET** `/api/stats`
- **Description**: Provides detailed system statistics
- **Response**:
  ```json
  {
    "websocket_connections": 3,
    "transport": "http",
    "shot_history_count": 25
  }
  ```

## Shot Result Ingest & Internal IPC

### Internal Endpoints
- **POST** `/api/internal/shot-result`
  - **Description**: `pitrac_lm` posts each result here as JSON; the server stores it and broadcasts it to WebSocket clients
  - **Core Fields**: `result_type` (int), `speed_mps`, `carry`, `launch_angle`, `side_angle`, `back_spin`, `side_spin`, `message`, `shot_id`, `images`
  - **Board v4 / Persist-First Admission Fields (`shot_admission.py`, migration `005_board_v4_event_ledger.sql`)**:
    - `event_key` (string): `UNIQUE` admission key in `shot_events`. On Board v4 hits, a non-empty `event_key` is required (HTTP `422` if missing/blank); retried POSTs with an already-admitted `event_key` are deduplicated before broadcasting or dispatching to simulators.
    - **Strict Board v4 Validation (`validate_board_v4_hit_body`):** Rejects non-object bodies, unknown `trigger_kind` / `strobe_mode` / `reconstruction_mode` / `trajectory_model`, non-boolean `publish_eligible` / `stale_for_sim` / `metric_validity.*`, booleans or non-finite values (`NaN`, `Inf`) in numeric fields, malformed `omega_world_rad_s` / `p0_world_m` 3-vectors, non-integer `shot_id`, or non-string `images`/`session_id` metadata with **HTTP `400`** before database admission.
    - `trigger_kind` (`DETECTED | TEST | DARK | REPLAY | FAULT | DUPLICATE`), `strobe_mode` (`LIVE | DRY`), `reconstruction_mode` (`STEREO | MONO_ESTIMATE | LEGACY`), `trajectory_model` (`AIRBORNE_BALLISTIC | MAT_ROLLING | BOUNCE_OR_IMPULSE | AMBIGUOUS_ROLL_VS_FLIGHT`), `publish_eligible` (bool): `MONO_ESTIMATE`, `BOUNCE_OR_IMPULSE`, `AMBIGUOUS_ROLL_VS_FLIGHT`, non-publishable `MAT_ROLLING`, or `TEST`/`DRY`/`DARK`/`REPLAY`/`FAULT`/`DUPLICATE` hits persist cleanly in SQLite with simulator ledger rows marked `WITHHELD`. Verified live stereo `MAT_ROLLING` putts (`publish_eligible=true`, `launch_angle=0.0`, `metric_validity.vla=true`) are eligible for simulator delivery subject to per-connector `STEREO` range validation.
    - **Rolling-putt delivery:** `MAT_ROLLING` has no legacy or partial-shot opt-in. Send explicit `DETECTED`, `LIVE`, `STEREO`, `publish_eligible=true`, `0.2 < speed_mps <= 8.0`, zero VLA, and finite metrics with `metric_validity.speed/vla/hla/spin` all true. Missing spin withholds simulator delivery, not the solved putt display.
    - **3D Spin & Velocity-Reference Provenance:** Optional `rifle_spin`, `total_spin`, `effective_2d_spin`, `omega_world_rad_s` (`[wx, wy, wz]`), `spin_projection_basis`, `spin_source`, `velocity_reference` (`FIRST_OBSERVED_PULSE_MIDPOINT`), `first_observed_pulse_slot`, `first_observed_midpoint_us`, `observed_span_us`, `p0_world_m` (`[x, y, z]`).
    - **Staleness & Session-Boundary Firewall (`15 s`):** `session_id`, `captured_unix_ms`, `captured_utc`, `stale_for_sim`. Retries arriving `> 15,000 ms` after capture, marked `stale_for_sim=true`, or belonging to a retired LM `session_id` after LM stop/restart still persist in SQLite (`stale_for_sim=true`, `publish_eligible=false`) while recording `WITHHELD` in `sim_delivery_ledger` (`0` simulator swings).
    - **Per-Connector `STEREO` Range Checks:** GSPro, OGS, and E6 validate finite metrics and reject out-of-range `STEREO` values fail-closed (`WITHHELD` / `SEND_NOT_SENT`) without silent clamping.
    - `metric_validity` (`{"speed": bool, "vla": bool, "hla": bool, "spin": bool}`): Checked **before** any numeric defaults so unsupported metrics remain `null` (`UNAVAILABLE`) rather than plausible zeros, while genuine measured `0.0` / `0` stays `0.0` / `0`.
    - `STEREO_2BALL_ANGLES_ONLY` and `STEREO_2BALL_HLA_ONLY` are diagnostic hits with ambiguous timing. Speed and spin are `null`, `publish_eligible=false`, and the latter also has `launch_angle=null`. A reported VLA assumes uninterrupted flight: the 0.5° bound covers timing spread, not bounce or stereo measurement error. Use `shot_events.speed_val` and `speed_valid` for analysis, not the legacy non-null `shots.speed` placeholder.
    - **Watch-Window & Archive Provenance (`v4_board_client` / `v4_dataset_archive`):** When capturing shots into `PITRAC_V4_DATASET_DIR`, `pitrac_lm` enforces the **`28 ms` ADC0 watch window on Firmware `1.75+`** (`kAdcWatchWindowV175Us`, vs. **`30 ms` on `<= 1.74`**) for `current_verified` pulse readback and archives `ready_gate` (`"p6_required" | "mat_mark_bypass"`), `require_ready_ball` (`bool`), `adc_watch_window_us`, `mcu_end_name`, and `shot_ext` in each shot's `meta.json` and `attempts.jsonl`.
  - Status messages keep the previous shot's numbers and only update `result_type` and `message`
  - Hits are atomically persisted to SQLite (`shots`, `shot_events`, and per-connector `sim_delivery_ledger`) before any simulator connector task is scheduled.
- **POST** `/api/internal/image-ready`
  - **Description**: Notifies connected WebSocket clients (`{"type": "image_ready", "filename": "..."}`) when `pitrac_lm` finishes writing a new shot image (`{"filename": "..."}`).
- **GET** `/api/internal/config`
  - **Description**: Returns the merged runtime configuration JSON consumed by `pitrac_lm` at startup (including `gs_config.board_v4.*` session, camera, and validated calibration records).

## Board v4 (PiTrac V2) Endpoints

Available when `/etc/pitrac/hardware-profile.conf` selects `HARDWARE_PROFILE=board_v4` (non-v4 hosts return HTTP `400` on `/api/v2/*`). All RP2354B operations proxy to `pitrac-boardd` over `/run/pitrac-boardd/board.sock`, and all native Mira220 camera operations proxy to `pitrac-camd` over `/run/pitrac-camd/camd.sock` so `pitrac-web` requires zero hardware groups or `sudo`.

### Board v4 Cockpit Page
- **GET** `/board-v4` — Renders the Board v4 Cockpit UI (`templates/board_v4.html` + `static/js/board_v4.js`) with live board telemetry, four operational gates, session mode controls (`standby` / `dry` / `live`), dual-Mira220 preview & warm `YOLO26` overlay, ambient NIR health check, guarded 850 nm flash test, guided `strobe cal 9` & `strobe prof` tools, interactive RAW12 ChArUco mono/stereo/world calibration, and Web A/B TBYB OTA upload/apply.

### Strobe Safety & Operational Gates
- **GET** `/api/strobe-safety` and **GET** `/api/v2/board/gates`
- **Description**: On Board v4, returns strict boolean `safe` plus the four operational gates computed by `pitrac-boardd` (legacy SPI1/GPIO10 hardware access is unconditionally refused).
- **Response (Board v4)**:
  ```json
  {
    "safe": false,
    "board_version": 4,
    "reason": "...",
    "gates": {
      "can_start_diagnostics": true,
      "can_arm_dry": false,
      "can_arm_live": false,
      "can_run_maintenance_or_ota": true
    }
  }
  ```

### Board Telemetry, Reconciliation, Supervised Cal, Strobe Tools & OTA
- **GET** `/api/v2/board/status` — Fresh RP2354B status from `pitrac-boardd` (`reachable`, `observed_monotonic_ms`, `age_ms`, `stale`, `busy_lease`, `transport_epoch`, `ticket_session`, `power_state`, `fault`, `capabilities` incl. `1.74` `LINK_CAPS` flags, fresh `sup_status` when `1.74+` and `fresh=true`, `gates`). The Cockpit orders completed observations and clears readiness, voltage and OTA approval on failed or timed-out status (6 s client deadline); an older status or preflight reply cannot restore them.
- **GET** `/api/v2/board/supervised/status` — Fresh read-only Firmware `1.74+` `LINK_SUP_STATUS (0x08)` (`sup_state_name`, `safe_off_proven`, `boot_session_id`, `sup_session_id`, `beam_applied_duty_pm`, `uptime_ms`). Fails closed (`ok: false`, `CAPABILITY_UNAVAILABLE`) on pre-`1.74` firmware (`1.73`); `503 BOARD_UNAVAILABLE` if `pitrac-boardd` is unreachable. Never extends firmware lease or TTL timers.
- **GET** `/api/v2/board/shot-ext` — Firmware `1.74+` `LINK_SHOT_EXT (0x0A)` extended shot provenance and timing observables (missing/sentinel values preserved as `null`, never `0`). Fails closed (`CAPABILITY_UNAVAILABLE`) on `1.73`.
- **POST** `/api/v2/board/supervised/cancel` — Operator-authenticated Firmware `1.74+` `SUP_OP_CANCEL` stop & postcondition verification (`{"boot_session_id": 0, "sup_session_id": 0}`, `0` = wildcard). Returns `400 INVALID_BODY` on non-integer/bool/negative parameters, `CAPABILITY_UNAVAILABLE` on `1.73`, `503 BOARD_UNAVAILABLE` if daemon unreachable, or `safe_off_verified` + `final_status` (`SAFE_OFF_UNVERIFIED` if `SAFE_OFF_PROVEN` is not established after `DAC_SETTLE_MS` polling).
- **GET** `/api/v2/board/info` — `LINK_INFO` (`version`, `proto`, `partitioned`, `build_stamp`, active slot).
- **GET** `/api/v2/board/hist` — `LINK_HIST` 16-word persistent boot/shutdown/power-cut/fault counters.
- **GET** `/api/v2/board/shutdown-check` — Runs and parses `pitrac-rpi5-on-shutdown.sh check` verdict.
- **POST** `/api/v2/board/reconcile` — Cancels unresolved pre-write CLI tickets, clears non-rail-dropping soft faults (`CAM_TIMEOUT=9`, `BEAM_BLOCKED=8`, `ADC_OVERRUN=7`) only while MCU is in `PS_RUNNING` (`state == 3`, never auto-clearing hardware/power/strobe faults), verifies MCU disarmed/idle, and clears `RECONCILE_REQUIRED`.
- **POST** `/api/v2/board/diagnostic` — Operator-authenticated, typed diagnostics only. `{"diagnostic": "shot_cfg" | "beam" | "shot_mic" | "shot_pat_custom"}` read firmware settings on demand without acquiring a lease or sending disarm. Inspect `ok` and `data.output`; a busy or unhealthy board, unresolved state, unsupported command or incomplete reply returns `ok:false` without a supervised retry. `shot_cfg` includes the effective detection path and mic mode. `beam` reports beam state and pin duty, not proof of applied LIVE duty.
  - `id`, `stat`, `pins`, `shot`, `shot_last`, `strobe`, `strobe_live`, `detect`, `cam`, `adc0`, `adc_ringtest`, `upd` and `cam_trig_dry` still use `SUPERVISED_CAL` and can disarm. Legacy **POST** `/api/v2/board/supervised-cal` accepts `{"diagnostic": "<name>"}` (when `"command"` is omitted) and routes to the same allowlisted typed diagnostic handler; any free-form `"command"` payload returns `403 FREEFORM_CLI_REMOVED`.
- **POST** `/api/v2/board/configure-optical-pilot` — Operator-authenticated `OPTICAL_ONLY` RAM setup via `SUPERVISED_CAL` (`{"confirm_optical_pilot": true, "path_hundredths_mm": 3800}`, optional `"gaps_preset": "default" | "t1_opt" | "wide_halfball" | "alt_56" | "alt_53"`, `"pattern_mode": "lut" | "short"`, and when `pattern_mode == "short"`, `"short_width_us": 5..100` default `20` and `"short_count": 2..10` default `5`). Applies optional gap table (`alt_56` = `56/98/65/79 mm`, `alt_53` = `53/99/64/78 mm`, `wide_halfball` = `64/72/108/68 mm`), optional pattern mode (`short` sends `short_count`, `short_w`, `short_spacing_mm 0` for aperiodic gaps, and `shot cfg mode short` covering `>= 4.5 mph`; `lut` restores `shot cfg mode lut` for `< 4.5 mph` slow putts), `shot cfg clip hybrid`, `shot mic log` (optical-only triggering with passive `ADC7` diagnostic logging), `detect path` (default `38.00 mm`), and verifies `shot cfg` with `beam=off`.
  - Omitted path and period use saved session values. Supply `piv_period_us` as a JSON integer in `[4500, 25000]` to override, or `auto_piv: true` alone to clear the override. The daemon verifies the runtime update and `shot pat piv` readback, not just `shot cfg`. The automatic periods `11500 / 8350 / 7550 µs` for `H = 1400 / 1000 / 900` are calculated, not measured frame intervals.
  - **Requested vs. scheduled:** Firmware 1.74+ can retime gaps and reduce the count to meet the 150 ms limit. With `wide_halfball` and `5×20 µs` requested, the offline planner schedules four pulses at 4.50 mph and five at 40 m/s. Use the shot report or archived `scheduled_pulses` for count, widths and timing; configuration success does not prove emission.
- **POST** `/api/v2/board/configure-mic-only` — Operator-authenticated Firmware `1.74+` genuine beam-off `MIC_ONLY` RAM setup via `SUPERVISED_CAL` (`{"confirm_mic_only": true, "preset": "t1_a" | "t1_a_20us" | "driver" | "iron" | "wedge" | "short" | "mixed" | "putter"}`, optional positional `mic_min_dev`, `mic_snr_mult`, `mic_rise_max_us`). With `preset="t1_a"` (`13×10 µs`, `34,870 µs` span) or `preset="t1_a_20us"` (`13×20 µs`, `34,880 µs` span), loads the 13-pulse `T1-A` pattern via 3 `shot pat custom` lines, enables `shot mic only custom`, and verifies `shot cfg` + `shot pat custom`. Fails closed (`CAPABILITY_UNAVAILABLE`) on pre-`1.74` firmware.
- **POST** `/api/v2/board/strobe-cal` — Guided `3%` gate staircase + `strobe cal <target_amps>` bisection solve on one `SUPERVISED_CAL` lease with mandatory verified `strobe live off` in `finally:`.
  - Body: `{"confirm_live_cal": true, "target_amps": 9.0, "max_staircase_pct": 36}` (requires literal JSON boolean `confirm_live_cal === true`; requires `target_amps` in `[2.0, 9.0]`, checks `>= 30%` open-load `< 0.1 A` after pulsing `30%`, requires positive load proof before `strobe cal`, requires `solved === true` and verified `disarmed === true` for `ok=true`).
- **POST** `/api/v2/board/live-once/calibrate` — Operator-only, with current `live_once.request_id` from board status, explicit `target_amps`, literal `confirm_live_cal:true`, and optional allowlisted `ready_gate` (`"p6_required"` | `"mat_mark_bypass"`). Uses the guarded calibration on a reserved camera session. `awaiting_confirmation:true` means manual LIVE remains active under LM ownership; no shot authorization yet. A failed/ambiguous result is not proof of OFF.
- **POST** `/api/v2/board/live-once/confirm` — Operator-only, with the **new** `request_id` from phase `confirm`, literal `confirm_one_shot:true`, and optional allowlisted `ready_gate` (`"p6_required"` | `"mat_mark_bypass"`). Grants a single attempt, not hardware readiness. Stale, mismatched and repeated approvals fail. No polling endpoint approves a shot. **POST** `/api/pitrac/stop` cancels the LM.
  - Both one-shot operations use the policy registered by the LM for the current `request_id`, not the saved configuration. Optional `ready_gate` and `require_ready_ball` are assertions, not overrides. A policy mismatch (`409 READY_GATE_MISMATCH`) or missing/mismatched reservation (`409 CONFIRMATION_REQUIRED`) stops the operation before calibration or approval. Success returns the registered pair in `data`. Malformed bodies (`400 INVALID_BODY`), invalid policies (`400 INVALID_READY_GATE`), and unavailable/stale daemon status (`503 BOARD_UNAVAILABLE`) also fail closed. No error proves shutdown. Calibration targets are reported at the same one-decimal precision sent to the MCU. The cockpit offers confirmation only on fresh `RUNNING`, fault-free, reconciled status.
- **POST** `/api/v2/board/live-session/arm` — Operator-authenticated continuous auto-rearm LIVE startup (`{"confirm_live_cal": true, "confirm_continuous_live": true, "force_recalibrate": false, "target_amps": 9.0, "beam_duty_pct": 25, "piv_period_us": null, "beam_path_mm": 38.0, "ready_gate": "p6_required" | "mat_mark_bypass", "require_ready_ball": true, "shot_analogue_gain": 8}`). Both confirmations must be literal JSON `true`. Stops any existing `pitrac-lm`, saves session settings and syncs beam duty. Unless forced, first tries `reuse_live_session` for an already LIVE, ready solve within `±0.05 A` with matching duty/path. Otherwise verifies OFF and optical timing, then runs `strobe cal` under `SUPERVISED_CAL`. A confirmed, fault-free same-boot solve within `±0.1 A` permits `warm_rearm` after Stop: skip only the additional Python 3% staircase. Cold, mismatched or forced starts retain the staircase. Calibration fires pulses on both firmware versions.
  - Hands LIVE over to `pitrac-lm` with a 60 s startup auto-disarm watchdog, persists `mode="live"` and starts `pitrac-lm.service` (rolling back to `standby` + `disarm_live_session` on start failure). **POST** `/api/pitrac/stop` also calls `disarm_live_session`. Only the original confirmed continuous lease may automatically re-arm after a DRY wake gesture; **wake calibration can fire LIVE pulses** even before a ready ball is detected.
- **POST** `/api/v2/board/strobe-prof` — Read-only MCU `strobe prof` burst-timing preview via `SUPERVISED_CAL` (never fires the strobe).
  - Body: `{"mode": "lut" | "driver" | "putter" | "short" | "mixed", "speed_mps": 40.0, "hand": "rh" | "lh"}`
- **POST** `/api/v2/board/verify-live-readiness` — Queries fresh `LINK_STATUS` + ticketed `strobe live` on `pitrac-boardd` (`1.63+`) to update TTL-bounded live strobe attestation for the current `transport_epoch`.
- **GET** `/api/v2/board/ota/images` — Lists staged `.bin` firmware images in the OTA image directories with file sizes and SHA-256 digests.
- **POST** `/api/v2/board/ota/upload` — Streams a raw `application/octet-stream` firmware `.bin` body (hard cap `<= 1016 KiB`, `1,040,384 B`, filename in `X-Firmware-Filename`) atomically into the staged OTA directory and returns its `path` and computed SHA-256.
- **POST** `/api/v2/board/ota/preflight` — Validates confined regular-file image path (`O_NOFOLLOW`, `<= 1016 KiB`), expected SHA-256, and RP2350 TBYB metadata without touching flash (`{"image_path": "...", "expected_sha256": "...", "allow_non_newer": false}`) and records single-use SHA-256 approval for `apply`.
- **POST** `/api/v2/board/ota/apply` — Requires literal `confirm_ota_apply: true`, `confirm_sha256` matching the preflight-approved staged image SHA-256, acquires `OTA_UPDATE` lease, stops `pitrac-lm.service` + verifies `/run/pitrac-camera/camera.lock` release, stages image, issues `UPD_APPLY`, and triggers orderly Pi shutdown.
- **POST** `/api/v2/board/ota/abort` — Guarded recovery abort (`{"confirm_abort": true}`) clearing a confirmed `STAGED` image on the board back to `idle`. `prior_staged_version` identifies the version observed on the MCU before cancellation. With no matching transfer, no host digest or boot history is inferred; cancelling another stage does not settle an outstanding APPLY.
- **POST** `/api/v2/board/ota/reconcile` — Reconciles post-reboot firmware version, partition flip, `UPD_STATUS`, and `LINK_HIST` deltas (`boots >= 1`) against `ota_intent.json`. For a known aborted attempt, the outcome is `UPDATE_ABORTED` when idle, with the previous MCU installation result labeled separately. A pending update or a cleanup-failure warning is not an abort success. `last_aborted_staged_version` identifies a confirmed cancellation separately from the intent being verified. Repeated reconciliation checks the current version, partition and history again; a later mismatch does not rewrite a previously settled receipt.

### Board v4 Session Configuration
- **GET** `/api/v2/session/config` — Returns persisted `gs_config.board_v4.session` (`mode`, `ready_gate` (`"p6_required"` | `"mat_mark_bypass"`, fail-closed default `"p6_required"`), `require_ready_ball` (synced bool), `min_behind_sheet_m` (`0.015..0.12`, default `0.042`), `shot_analogue_gain`, `sheet_x_boundary_px`, `tee_side_is_left`, `preview_exposure_us`, `swap_cameras`, `beam_duty_pct`, `piv_period_us` (`null` = auto ROI-derived override or int `4500..25000`), `recommended_piv_period_us`, `effective_piv_period_us`, `effective_fps`, `roi_height`, `beam_path_mm` (default `38.0`), `target_a` (default `9.0`), `idle_sleep_sec`, `standby_beam_duty_pct`, `wake_live_prompt_ui_only`), `pitrac-lm` running state, and calibration readiness flags (`cam0_validated`, `cam1_validated`, `stereo_registered`).
- **POST** `/api/v2/session/config` — Persists session settings, syncs `beam_duty_pct` (`set_beam_duty`) and optional `piv_period_us` / `beam_path_mm` (`sync_optical_timing`) to `pitrac-boardd`, resets the idle auto-shutoff timer, and optionally restarts `pitrac-lm` (gated by `is_strobe_safe`).
  - `400 INVALID_READY_GATE` when `ready_gate` is outside `{"p6_required", "mat_mark_bypass"}`, `require_ready_ball` is non-boolean, or both are supplied with conflicting values.
  - GET reflects legacy LM-only false values (e.g. `"0"`) when `ready_gate` is absent. POST uses JSON booleans only. Continuous arm with neither field supplied uses the saved policy and refuses malformed or conflicting saved fields before stopping the LM. Re-save a valid pair first.
  - The selector and saved settings are not runtime attestation. Restart LM to load changes. `PITRAC_V4_READY_GATE` takes precedence over legacy `PITRAC_V4_REQUIRE_READY_BALL` and stored settings. An empty or unrecognized override forces P6. Only exact `mat_mark_bypass` or a legacy false token (`0`, `false`, `f`, case-insensitive) disables P6 via the environment.
  - `409 SESSION_BUSY` before persistence when board status is unavailable/stale or a one-shot reservation is active, including an LM started by environment override.
  - `502 BEAM_DUTY_SYNC_FAILED` means saved but **not** synchronized. A successful save reports `live_applied_beam_duty_pct` (`null` when unknown) and `live_rearm_required`; a saved target is not proof of applied LIVE duty.
  - Body: `{"mode": "standby" | "dry" | "live" | "live_once", "ready_gate": "p6_required" | "mat_mark_bypass", "require_ready_ball": true, "min_behind_sheet_m": 0.042, "shot_analogue_gain": 4, "sheet_x_boundary_px": 0.0, "tee_side_is_left": true, "preview_exposure_us": 25000, "swap_cameras": false, "beam_duty_pct": 25, "idle_sleep_sec": 0, "standby_beam_duty_pct": 5, "wake_live_prompt_ui_only": false, "restart_lm": false}`
  - Note: `ready_gate = "mat_mark_bypass"` skips `P6` (`IsBallInReadyZone3D`) for out-of-FOV mat-mark tee experiments while enforcing a mandatory `>= 2000 ms` post-shot re-arm cooldown in both `DRY` and `LIVE`, keeping all normal live readiness, idle drain, fresh status, slave-mode, and `LIVE_ONCE` single-shot gates active, and archiving `ready_gate` + `require_ready_ball` in every shot `meta.json` and `attempts.jsonl`.
  - Note: `beam_duty_pct` and `standby_beam_duty_pct` are strictly bounded to `2..25 %` (`CR-12` operating limit). When `idle_sleep_sec > 0` (Cockpit UI offers safe `< 300 s` options: `0 / 60 / 120 / 240 s`, staying ahead of FW's `300 s` dead-man timer), `pitrac-lm` cleanly disarms LIVE strobe (`disarm_live_for_sleep`) after idle expiry, enters `5 %` DRY optical wake standby, never publishes wake gestures as shots, auto-resumes DRY sessions, and under default `wake_live_prompt_ui_only: false` automatically warm-rearms LIVE (`rearm_live_from_sleep`, falling back to `STANDBY` + `/board-v4` banner on error); when `wake_live_prompt_ui_only: true`, woken LIVE sessions park in `STANDBY` with a `/board-v4` confirmation banner.
  - Note: `shot_analogue_gain` (`1..8`, default `4`) controls `Y12P` digital unpack gain in `V4L2Mira220Backend` (the Mira220 kernel driver fixes hardware analog gain at `1×`). Toggling `swap_cameras` atomically invalidates active mono/stereo calibrations and resets in-progress RAW12 poses.

### Board v4 Idle Auto-Shutoff & Power Policy (Phase B)
- **GET** `/api/v2/power/policy` — Returns persisted `gs_config.board_v4.power` (`auto_shutdown_sec` default `3600`, `debug_stay_on` default `true`, `pause_on_ssh` default `true`), `env_override_disabled` (`PITRAC_DISABLE_AUTO_SHUTDOWN=1`), live `/proc/net/tcp{,6}` `ssh_active` status, `countdown_active`, `pause_reason`, `idle_sec`, `remaining_sec`, `sleep_state` (`"awake"` | `"sleeping"` | `"waking_rearming"` | `"needs_live_rearm"`), `wake_needs_live_rearm`, and last activity metadata.
  - `auto_shutdown_triggered` indicates an accepted request, not physical power loss. `auto_shutdown_uncertain` suppresses repeat requests until new activity. A definite failure sets `auto_shutdown_last_error` and backs off for 60 s.
- **POST** `/api/v2/power/policy` — Updates `auto_shutdown_sec` (`0` or `300..86400`), `debug_stay_on` (`bool`), `pause_on_ssh` (`bool`), optional `reset_timer` (`bool`, default `true`), and optional `clear_wake_notice` (`bool`). When countdown expires (`debug_stay_on=false`, no `PITRAC_DISABLE_AUTO_SHUTDOWN`, and not paused by SSH), `pitrac-web` invokes `pitrac-boardd` `request_idle_poweroff(confirm_poweroff=True)` across the existing least-privilege polkit boundary (`pitrac-board` stops `pitrac-lm`, verifies `strobe live off` + `shot disarm` + `beam off`, and issues orderly `systemd-logind poweroff`).
- **POST** `/api/v2/power/heartbeat` — Resets the idle auto-shutoff countdown (`{"reason": "ui_reset", "clear_wake_notice": false}`).
- **POST** `/api/internal/power-heartbeat` — Loopback-only (`X-PiTrac-Internal-Token`) endpoint called by `pitrac-lm` on shots (`shot`), sleep entry (`enter_sleep`, which intentionally preserves the 1-hr idle clock), and optical wake (`wake_rearming` / `wake_live_resumed` / `wake_dry_resumed` / `wake_live_needs_rearm`).

### Native Dual-Mira220 Camera Endpoints (`pitrac-camd`)
- **GET** `/api/v2/cameras/status` — Returns `pitrac-camd` reachability, discovered CAM0/CAM1 V4L2/I²C devices, active `swap_cameras` role mapping, `/run/pitrac-camera/camera.lock` busy state (`CAMERA_BUSY` while `pitrac-lm.service` holds the cameras), and warm `YOLO26` readiness.
- **POST** `/api/v2/cameras/swap` — Persists `gs_config.board_v4.session.swap_cameras` (`{"swap_cameras": true | false}`), atomically invalidating any active validated calibrations and resetting in-progress RAW12 ChArUco poses when changed so logical `CAM0` (Lower/Level) and `CAM1` (Upper/-22°) match physical lenses without rewiring CSI cables.
- **POST** `/api/v2/cameras/snapshot` — Captures on-demand `GREY` (`1600×H`) snapshot(s) with optional warm `YOLO26` (`736×544`) ball detection.
  - Body: `{"camera": "both" | "cam0" | "cam1", "exposure_us": 25000, "yolo": false, "quality": 82, "full_frame": false}`
  - Status reports configured geometry; snapshot and flash results report captured `height` and `roi_y` per camera (also `cam0_roi_y`, `cam1_roi_y`). Offsets are active-array rows, **not** native V4L2 crop coordinates. `full_frame: true` and ChArUco calibration use all 1400 rows at offset zero.
  - Board v4 runtime profile keys `PITRAC_V4_ROI_HEIGHT`, `PITRAC_V4_CAM0_ROI_Y`, `PITRAC_V4_CAM1_ROI_Y` default to `1400, 0, 0`. Environment overrides are per process. Use matching LM and camd settings. Height must be a multiple of four in `[64, 1400]`; offsets must be even in `[0, 1400-H]`. Nondefault capture requires the patched driver.
- **POST** `/api/v2/cameras/ambient-health` — Captures dry (strobe-off) dual-Mira220 frames (`{"exposure_us": 25000}`) and classifies ambient 850 nm NIR floor (`EXCELLENT | OK | ELEVATED_GLARE | HIGH_SUNLIGHT_GLARE`) with per-camera mean/max/sharpness metrics (`I6`).
- **POST** `/api/v2/cameras/flash-snapshot` — Guarded single-flash 850 nm dual-Mira220 capture.
  - Body: `{"confirm_live_flash": true, "target_amps": 3.5, "pulse_us": 50, "exposure_us": 120000, "yolo": true}`
  - Enforces explicit `confirm_live_flash=true` (`CONFIRMATION_REQUIRED` otherwise), caps `target_amps <= 6.0 A` and `pulse_us <= 80 µs`, steps a `3%` gate staircase with `>= 30%` open-load abort (`< 0.1 A`), fires one synchronized flash, and always runs `strobe live off` in `finally:`.
- **POST** `/api/v2/cameras/raw12-ambient` — Captures a dry (strobe-off) lossless 12-bit linear (`Y12P`) dark/ambient stereo pair plus `meta.json` into a dedicated destination directory under `/var/lib/pitrac/shots/` while `pitrac-lm.service` is stopped.
  - Body: `{"dataset_dir": "/var/lib/pitrac/shots/<dir>", "dataset_tag": "dark", "exposure_us": 25000}` (`exposure_us` clamped `100..250000`, default `25000`; `dataset_tag` default `"dark"`). Strictly forbids `charuco_v4` (`INVALID_DATASET_DIR`) so dark/ambient captures cannot pollute ChArUco sessions.

### Interactive M5a / M6 RAW12 ChArUco Mono, Stereo & World Calibration
- **GET** `/api/v2/calibration/raw12/status` — Returns current RAW12 session pose count & world-pose state under `/var/lib/pitrac/shots/charuco_v4/` plus currently imported `cam0`, `cam1`, and `stereo` records.
- **POST** `/api/v2/calibration/raw12/capture` — Captures a synchronized `Y12P` RAW12 (`1600×1400`, `3,360,000 B`) pose pair and returns quick ChArUco corner counts.
  - Body: `{"exposure_us": 25000, "use_strobe": false, "confirm_live_flash": false, "target_amps": 4.0, "pulse_us": 70}`. When `use_strobe: true`, `exposure_us` defaults to `120000` (`40000..200000` µs), requires literal `confirm_live_flash: true`, caps `target_amps` to `[0.5, 6.0]` A and `pulse_us` to `[10, 80]` µs, runs the `3%` staircase (`>= 30%` open-load guard), verifies dual-camera flash evidence + affirmative `strobe live off` in `finally:`, and atomically publishes only after disarm.
- **POST** `/api/v2/calibration/raw12/capture-world` — Captures (or atomically replaces) the dedicated synchronized RAW12 world-registration pose pair (`charuco_v4/world/frame_0000.raw12`) with the ChArUco target aligned to the hitting mat / target line. Accepts the exact same ambient or strobe-lit body parameters (`exposure_us`, `use_strobe`, `confirm_live_flash`, `target_amps`, `pulse_us`) as `/api/v2/calibration/raw12/capture`.
- **POST** `/api/v2/calibration/raw12/solve` — Runs `raw12_charuco_calibrator.py` (`DICT_5X5_250`, `11×8`, `20/15 mm`, pose-disjoint holdout `<= 0.50` native px) and imports validated mono intrinsics with rollback snapshots (`{"lens_id": "mira220-stock", "focus_mark": ""}`).
- **POST** `/api/v2/calibration/raw12/solve-stereo` — Runs joint stereo extrinsics (`R_10`, `t_10`) + world-frame registration (`R_world_from_cam0`, `t_world_cam0`) via `raw12_charuco_calibrator.py` (`{"board_placement": "vertical_facing_lm" | "mat_flat"}`) and imports validated `gs_config.board_v4.calibration.stereo`.
- **POST** `/api/v2/calibration/raw12/solve-world-only` — Same placement options, using only the synchronized world pair and active bound intrinsics/stereo. Preserves the rigid transform and stereo holdout; refuses stale, degenerate or provisional results. Both solves flag `lm_restart_required` when the running LM still has the old rig.
- **POST** `/api/v2/calibration/raw12/reset` — Clears captured poses in `/var/lib/pitrac/shots/charuco_v4/`.
- **POST** `/api/v2/calibration/import/{camera_role}` — Directly validates and imports a `pitrac-camera-distortion-result-v1` JSON payload for `cam0` or `cam1` (`status == "validated"`, `pose_disjoint == true`, `rms_px <= 0.50`, `physical_witness`, `image_size == [1600, 1400]`), saving any previous active record to `intrinsics_previous`.
- **POST** `/api/v2/calibration/import-stereo` — Directly validates and imports a stereo extrinsics + world registration JSON payload (`status == "validated"`, `holdout_rms_px <= 0.50`, `world_3d_rms_mm <= 3.0`, baseline `>= 0.02 m`, proper right-handed `R_10` and `R_world_from_cam0`, with both `cam0`/`cam1` intrinsics already validated), saving any previous active record to `stereo_previous`.

## Error Handling
- Most errors are logged internally
- API endpoints return appropriate HTTP status codes
- WebSocket connections automatically handle disconnects

## Recommended Clients
- WebSocket support required
- Supports both real-time and polling access patterns

### OpenGolfSim result attribution
A successful send records delivery, not a carry result. On a connection with multiple shots, a result must echo the five transmitted `data.shot` metrics and match exactly one send. Partial echoes, repeated rounded shot signatures and duplicate results are not written to history. A result without an echo is accepted only for the sole shot sent on that connection. Matching retains at most 4,096 distinct signatures per connection: additional shots still transmit, without result attribution for untracked signatures. Reconnect discards outstanding replies.

## Limitations
- Operator authentication uses a single shared operator token/PIN (no multi-user RBAC)
- Maximum of 100 historical shots retrievable
- Image retrieval limited to stored shot images

## Future Roadmap
- Add multi-user authentication / RBAC if needed beyond single-operator deployments
- Implement more granular filtering for shot history
- Expand image metadata retrieval
- Add configuration management via API

## Performance Notes
- WebSocket recommended for real-time updates
- REST endpoints provide fallback data retrieval
- Sub-100ms typical response times for most endpoints