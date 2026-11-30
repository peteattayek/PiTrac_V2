# PiTrac Web Server API Documentation

## Overview
The PiTrac Web Server provides a comprehensive API for interacting with golf shot tracking data. This API enables real-time shot monitoring, retrieval of shot history, and system diagnostics.

## Base URL
`http://<pitrac-server-ip>:<port>`

## Authentication
Currently, the API does not implement authentication. Future versions may add security measures.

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

## Shot Result Ingest

### Internal Endpoint
- **POST** `/api/internal/shot-result`
- **Description**: `pitrac_lm` posts each result here as JSON; the server stores it and broadcasts it to WebSocket clients
- **Core Fields**: `result_type` (int), `speed_mps`, `carry`, `launch_angle`, `side_angle`, `back_spin`, `side_spin`, `message`, `shot_id`, `images`
- **Board v4 / Persist-First Admission Fields (`shot_admission.py`, migration `005_board_v4_event_ledger.sql`)**:
  - `event_key` (string, optional; defaults to `shot:<shot_id>`): `UNIQUE` admission key in `shot_events`. Retried POSTs with an already-admitted `event_key` are deduplicated before broadcasting or dispatching to simulators.
  - `trigger_kind` (`DETECTED | TEST`), `strobe_mode` (`LIVE | DRY`), `reconstruction_mode` (`STEREO_V2 | LEGACY`), `publish_eligible` (bool): Non-publishable or `TEST`/`DRY` hits are persisted in history/events without creating simulator dispatch rows in `sim_delivery_ledger`.
  - `metric_validity` (`{"speed": bool, "vla": bool, "hla": bool, "spin": bool}`): Checked **before** any numeric defaults so unsupported metrics remain `null` (`UNAVAILABLE`) rather than plausible zeros, while genuine measured `0.0` / `0` stays `0.0` / `0`.
- Status messages keep the previous shot's numbers and only update `result_type` and `message`
- Hits are atomically persisted to SQLite (`shots`, `shot_events`, and per-connector `sim_delivery_ledger`) before any simulator connector task is scheduled.

## Board v4 (PiTrac V2) Endpoints

Available when `/etc/pitrac/hardware-profile.conf` selects `HARDWARE_PROFILE=board_v4` (non-v4 hosts return HTTP `400` on `/api/v2/*`). All RP2354B operations proxy to `pitrac-boardd` over `/run/pitrac-boardd/board.sock`, and all native Mira220 camera operations proxy to `pitrac-camd` over `/run/pitrac-camd/camd.sock` so `pitrac-web` requires zero hardware groups or `sudo`.

### Board v4 Cockpit Page
- **GET** `/board-v4` — Renders the Board v4 Cockpit UI (`templates/board_v4.html` + `static/js/board_v4.js`) with live board telemetry, four operational gates, dual-Mira220 preview & warm `YOLO26` overlay, guarded 850 nm flash test, interactive M5a RAW12 ChArUco capture/solve, and A/B TBYB OTA.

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

### Board Telemetry, Reconciliation, Supervised Cal & OTA
- **GET** `/api/v2/board/status` — Fresh RP2354B status from `pitrac-boardd` (`reachable`, `observed_monotonic_ms`, `age_ms`, `stale`, `busy_lease`, `transport_epoch`, `ticket_session`, `power_state`, `fault`, `capabilities`, `gates`).
- **GET** `/api/v2/board/info` — `LINK_INFO` (`version`, `proto`, `partitioned`, `build_stamp`, active slot).
- **GET** `/api/v2/board/hist` — `LINK_HIST` 16-word persistent boot/shutdown/power-cut/fault counters.
- **GET** `/api/v2/board/shutdown-check` — Runs and parses `pitrac-rpi5-on-shutdown.sh check` verdict.
- **POST** `/api/v2/board/reconcile` — Cancels unresolved pre-write CLI tickets, verifies MCU disarmed/idle, and clears `RECONCILE_REQUIRED`.
- **POST** `/api/v2/board/supervised-cal` — Runs one safety-filtered Protocol 4 ticketed CLI command under an exclusive `SUPERVISED_CAL` lease.
  - Body: `{"command": "...", "intent": "supervised_cal", "gate_percent": 30.0, "measured_peak_amps": 1.2}` (optional readback triggers the procedural `>= 30%` open-load stop).
- **POST** `/api/v2/board/ota/preflight` — Validates image path, expected SHA-256, and RP2350 TBYB metadata without touching flash (`{"image_path": "...", "expected_sha256": "...", "allow_non_newer": false}`).
- **POST** `/api/v2/board/ota/apply` — Acquires `OTA_UPDATE` lease, stops `pitrac-lm.service`, stages image to RP2354B RAM, issues `UPD_APPLY`, and triggers orderly Pi shutdown.
- **POST** `/api/v2/board/ota/reconcile` — Reconciles post-reboot firmware version and `LINK_HIST` deltas against `ota_intent.json`.

### Native Dual-Mira220 Camera Endpoints (`pitrac-camd`)
- **GET** `/api/v2/cameras/status` — Returns `pitrac-camd` reachability, discovered CAM0/CAM1 V4L2/I²C devices, `/run/pitrac-camera/camera.lock` busy state (`CAMERA_BUSY` while `pitrac-lm.service` holds the cameras), and warm `YOLO26` readiness.
- **POST** `/api/v2/cameras/snapshot` — Captures on-demand `GREY` (`1600×1400`) snapshot(s) with optional warm `YOLO26` (`736×544`) ball detection.
  - Body: `{"camera": "both" | "cam0" | "cam1", "exposure_us": 25000, "yolo": false, "quality": 82}`
- **POST** `/api/v2/cameras/flash-snapshot` — Guarded single-flash 850 nm dual-Mira220 capture.
  - Body: `{"confirm_live_flash": true, "target_amps": 3.5, "pulse_us": 50, "exposure_us": 120000, "yolo": true}`
  - Enforces explicit `confirm_live_flash=true` (`CONFIRMATION_REQUIRED` otherwise), caps `target_amps <= 6.0 A` and `pulse_us <= 80 µs`, steps a `3%` gate staircase with `>= 30%` open-load abort (`< 0.1 A`), fires one synchronized flash, and always runs `strobe live off` in `finally:`.

### Interactive M5a RAW12 ChArUco Calibration & Import
- **GET** `/api/v2/calibration/raw12/status` — Returns current RAW12 session pose count under `/var/lib/pitrac/shots/charuco_v4/` plus currently imported `cam0`/`cam1` intrinsics.
- **POST** `/api/v2/calibration/raw12/capture` — Captures a synchronized `Y12P` RAW12 (`1600×1400`, `3,360,000 B`) pose pair and returns quick ChArUco corner counts (`{"exposure_us": 25000}`).
- **POST** `/api/v2/calibration/raw12/solve` — Runs `raw12_charuco_calibrator.py` (`DICT_5X5_250`, `11×8`, `20/15 mm`, pose-disjoint holdout `<= 0.50` native px) and imports validated intrinsics with rollback snapshots (`{"lens_id": "mira220-stock", "focus_mark": ""}`).
- **POST** `/api/v2/calibration/raw12/reset` — Clears captured poses in `/var/lib/pitrac/shots/charuco_v4/`.
- **POST** `/api/v2/calibration/import/{camera_role}` — Directly validates and imports a `pitrac-camera-distortion-result-v1` JSON payload for `cam0` or `cam1` (`status == "validated"`, `pose_disjoint == true`, `rms_px <= 0.50`, `physical_witness`, `image_size == [1600, 1400]`), saving any previous active record to `intrinsics_previous`.

## Error Handling
- Most errors are logged internally
- API endpoints return appropriate HTTP status codes
- WebSocket connections automatically handle disconnects

## Recommended Clients
- WebSocket support required
- Supports both real-time and polling access patterns

## Limitations
- No authentication currently implemented
- Maximum of 100 historical shots retrievable
- Image retrieval limited to stored shot images

## Future Roadmap
- Add authentication
- Implement more granular filtering for shot history
- Expand image metadata retrieval
- Add configuration management via API

## Performance Notes
- WebSocket recommended for real-time updates
- REST endpoints provide fallback data retrieval
- Sub-100ms typical response times for most endpoints