# PiTrac Configuration Schema Documentation

This document describes the structure and options for configuration objects in `configurations.json`.

## Configuration Object Format

Each configuration entry is a key-value pair where the key is a dot-notation path (e.g., `gs_config.cameras.kCamera1Gain`) and the value is an object with the following properties:

### Required Fields

| Field | Type | Description |
|-------|------|-------------|
| `category` | string | Main category for grouping settings |
| `displayName` | string | Human-readable name shown in UI |
| `description` | string | Detailed explanation of the setting |
| `type` | string | Data type: `select`, `boolean`, `number`, `text`, `path` |
| `default` | varies | Default value (type depends on `type` field) |

### Optional Fields

| Field | Type | Description |
|-------|------|-------------|
| `showInBasic` | boolean | Whether to show in basic/simple configuration view |
| `basicSubcategory` | string | Subcategory for basic view organization |
| `requiresRestart` | boolean | Whether changing this setting requires system restart |
| `visibleWhen` | object | Conditional visibility based on other settings |
| `affectsSettings` | array | List of other settings affected by this one |

### Type-Specific Fields

#### For `type: "select"`
| Field | Type | Description |
|-------|------|-------------|
| `options` | array | Array of valid option values |

#### For `type: "number"`
| Field | Type | Description |
|-------|------|-------------|
| `min` | number | Minimum allowed value |
| `max` | number | Maximum allowed value |
| `step` | number | Increment step for UI controls |

## Categories

Available categories for organizing settings:
- `System` - Core system configuration
- `Cameras` - Camera hardware and settings
- `Ball Detection` - Ball tracking algorithms
- `AI Detection` - Neural network settings
- `Simulators` - Golf simulator interfaces
- `Strobing` - LED strobe configuration
- `Storage` - File paths and directories
- `Logging` - Debug and logging options
- `Network` - Network and messaging configuration
- `Spin Analysis` - Spin calculation settings
- `Advanced` - Expert-level parameters

## Conditional Visibility

Use `visibleWhen` to show/hide settings based on other configuration values:

```json
"visibleWhen": {
  "system.mode": "single"  // Only visible in single Pi mode
}
```

## Setting Dependencies

Use `affectsSettings` to indicate which other settings are impacted:

```json
"affectsSettings": ["cameras.slot2.type", "cameras.slot2.lens", "gs_config.cameras.kCamera2Gain"]
```

## Example Configuration Entry

```json
"gs_config.cameras.kCamera1SearchCenterX": {
  "category": "Cameras",
  "showInBasic": false,
  "displayName": "Camera 1 Search Center X",
  "description": "X coordinate for ball search center in Camera 1",
  "type": "number",
  "min": 0,
  "max": 1920,
  "step": 10,
  "default": 850,
  "requiresRestart": true
}
```

## Basic View Subcategories

Settings shown in basic view are organized into subcategories with display order:
1. System
2. Cameras  
3. Simulators
4. Ball Detection
5. AI Detection
6. Storage
7. Logging
8. Network
9. Advanced

## Board v4 (PiTrac V2) Configuration & Host Profile

Board v4 installations add a host-level hardware profile file resolved **before**
any hardware initialization, plus Board/Enclosure v4 selections and validated
camera-intrinsics keys stored via `ConfigurationManager`:

### Host Hardware Profile (`/etc/pitrac/hardware-profile.conf`)
Written by `packaging/build.sh dev --profile=board_v4` (override path with
`PITRAC_HARDWARE_PROFILE_FILE`):
- `HARDWARE_PROFILE=board_v4` — Activates Board v4 mode across `pitrac-boardd`,
  `pitrac-camd`, `pitrac-web`, and `pitrac_lm`. Both `pitrac_lm` and
  `pitrac-boardd` **fail closed** if the file is missing or malformed on a v4
  install rather than falling back to legacy GPIO25/SPI1.

### Web Server Auth & Security Environment Variables (Tailscale / LAN Bind)
- `PITRAC_OPERATOR_TOKEN` / `PITRAC_OPERATOR_TOKEN_FILE` (default `/etc/pitrac/operator.token`) — Shared operator token/PIN required in `X-PiTrac-Token` (or `Authorization: Bearer`) for all state-changing operator API routes (`POST`/`PUT`/`DELETE`/`PATCH` under `/api/*`). Fails closed (`503` unconfigured / `401` unauthorized) when `TESTING != true`.
- `PITRAC_INTERNAL_TOKEN` / `PITRAC_INTERNAL_TOKEN_FILE` (default `/etc/pitrac/internal.token`) — Optional additional token required in `X-PiTrac-Internal-Token` on loopback-only `/api/internal/*` routes.
- `PITRAC_ALLOWED_ORIGINS` — Optional comma-separated list of extra allowed browser `Origin` values (in addition to same-host `Origin` matching `Host`).

### Board v4 Keys in `configurations.json` & `ConfigurationManager`

| Key | Value / Structure | Notes |
| :--- | :--- | :--- |
| `gs_config.strobing.kConnectionBoardVersion` | `"4"` (`Version 4.0 (PiTrac V2 RP2354B)`) | Selectable alongside `"1"`, `"2"`, `"3"`; disables legacy V3 SPI1 DAC / GPIO10 strobe access |
| `gs_config.system.kEnclosureVersion` | `"4"` (`Version 4.0 (PiTrac V2 Dual-Mira220 Stand)`) | Selectable alongside `"2"`, `"3"` |
| `gs_config.board_v4.calibration.cam0.intrinsics` | Validated `1600×1400` intrinsics object (`camera_matrix`, `dist_coeffs`, `holdout_rms_px <= 0.50`, `physical_witness`, `source_sha256`, `imported_at`) | Written only through `v2_calibration_importer.py` (`POST /api/v2/calibration/raw12/solve` or `/api/v2/calibration/import/cam0`); unmeasured or fitted-only records are rejected |
| `gs_config.board_v4.calibration.cam1.intrinsics` | Same validated structure for `CAM1` | Independent per-physical-camera calibration record |
| `gs_config.board_v4.calibration.{cam0,cam1}.intrinsics_previous` | Prior active intrinsics snapshot | Automatically preserved before replacing active intrinsics to support instant rollback |

Board v4 uses zero-skew intrinsics (`fx`, `fy`, `cx`, `cy`) and four or five Brown-Conrady coefficients. Direct and bulk imports reject conflicting or failed holdout evidence. After an upgrade, the effective configuration marks unsupported stored intrinsics and their dependent stereo calibration `invalidated`; the original records remain available in a configuration export. Re-import valid mono intrinsics and solve or import stereo bound to the active revisions.

## Notes

- pitrac_lm reads every setting from the merged config served at `/api/internal/config`
- The `requiresRestart` flag triggers automatic process restart when changed via web UI
- On Board v4 hosts, `pitrac-web` restarts `pitrac-lm.service` via narrow polkit authorization (`50-pitrac-web.rules`) rather than spawning `pitrac_lm` as a child process under `pitrac-web`.