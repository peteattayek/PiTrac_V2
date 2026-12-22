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
| `gs_config.board_v4.calibration.cam0.intrinsics` | Validated `1600×1400` intrinsics object (`camera_matrix`, `dist_coeffs`, `holdout_rms_px <= 0.50`, `physical_witness`, `calibration_revision`, `source_sha256`, `imported_at`) | Written only through `v2_calibration_importer.py` (`POST /api/v2/calibration/raw12/solve` or `/api/v2/calibration/import/cam0`); unmeasured or fitted-only records are rejected |
| `gs_config.board_v4.calibration.cam1.intrinsics` | Same validated structure for `CAM1` | Independent per-physical-camera calibration record |
| `gs_config.board_v4.calibration.{cam0,cam1}.intrinsics_previous` | Prior active intrinsics snapshot | Automatically preserved before replacing active intrinsics to support instant rollback |
| `gs_config.board_v4.calibration.stereo` | Validated stereo extrinsics & world registration object (`R_10`, `t_10` with `|t_10| >= 0.02 m`, `R_world_from_cam0`, `t_world_cam0`, `holdout_rms_px <= 0.50`, `world_3d_rms_mm <= 3.0`, non-provisional `world_method`, bound `cam0_revision` / `cam1_revision`, `cam0_physical_witness` / `cam1_physical_witness`) | Written only through `v2_calibration_importer.py` (`POST /api/v2/calibration/raw12/solve-stereo`, `/solve-world-only`, or `/import-stereo`); invalidated automatically when either mono calibration or `swap_cameras` changes |
| `gs_config.board_v4.calibration.stereo_previous` | Prior active stereo/world calibration snapshot | Automatically preserved before replacing active `stereo` calibration to support instant rollback |
| `gs_config.board_v4.session.mode` | `"standby"` \| `"dry"` \| `"live"` \| `"live_once"` (default `"standby"`) | Persisted session operating mode for `pitrac-lm` (`BoardV4SessionConfig`) |
| `gs_config.board_v4.session.ready_gate` | `"p6_required"` (fail-closed default) \| `"mat_mark_bypass"` | Controls P6 Ready-for-Hit tee-ball gating; must agree with `require_ready_ball` (`mat_mark_bypass` enforces `>= 2000 ms` post-shot cooldown in both `DRY` and `LIVE`) |
| `gs_config.board_v4.session.require_ready_ball` | boolean (default `true`) | Legacy/synced P6 gate boolean (`true` for `p6_required`, `false` for `mat_mark_bypass`) |
| `gs_config.board_v4.session.min_behind_sheet_m` | number `0.015..0.12` (default `0.042` m) | Minimum tee-ball distance behind the 3D light-sheet plane for `IsBallInReadyZone3D` |
| `gs_config.board_v4.session.shot_analogue_gain` | integer `1..8` (default `4`) | Controls native `Y12P` black-subtracted unpack digital gain (`1` = native RAW8; `>= 2` enables `raw12_tight` retention) |
| `gs_config.board_v4.session.sheet_x_boundary_px` | number `0.0..1600.0` (default `0.0`) | Optional 2D light-sheet X boundary fallback in native 1600 px coordinates (`0` = disabled) |
| `gs_config.board_v4.session.tee_side_is_left` | boolean (default `true`) | Selects which side of `sheet_x_boundary_px` is the tee side in 2D fallback mode |
| `gs_config.board_v4.session.preview_exposure_us` | integer `1000..150000` (default `25000` µs) | Free-running exposure used by Ready-for-Hit P6 polling |
| `gs_config.board_v4.session.swap_cameras` | boolean (default `false`) | Swaps logical `CAM0` / `CAM1` assignment; changing this atomically invalidates mono/stereo calibrations and resets `charuco_v4/` |
| `gs_config.board_v4.session.beam_duty_pct` | integer `2..25` (default `25` %) | Active light-sheet duty cycle (`CR-12` 25% limit), synced to `pitrac-boardd` (`set_beam_duty`) |
| `gs_config.board_v4.session.piv_period_us` | `null` (default: auto ROI-derived) \| integer `4500..25000` µs | Optional explicit Multi-Frame PIV period override; `null`/unset derives automatically from `PITRAC_V4_ROI_HEIGHT` (`1400 -> 11500`, `1000 -> 8350`, `900 -> 7550` µs) and syncs to `pitrac-boardd` (`sync_optical_timing`, runtime-only, never `cfg save`) |
| `gs_config.board_v4.session.beam_path_mm` | number `0.01..1000.0` (default `38.00` mm) | Optical beam path length in mm, synced to `pitrac-boardd` (`detect path`, runtime-only, never `cfg save`) |
| `gs_config.board_v4.session.target_a` | number `2.0..9.0` (default `9.0` A) | Single source of truth for Board v4 strobe calibration target current across Session LIVE and Bench calibration |
| `gs_config.board_v4.session.idle_sleep_sec` | integer `0..3600` (default `0` s = disabled; Cockpit UI offers `< 300 s`: `0 / 60 / 120 / 240`) | Idle sleep timeout (`disarm_live_for_sleep` + low-duty optical wake standby) |
| `gs_config.board_v4.session.standby_beam_duty_pct` | integer `2..25` (default `5` %) | DRY optical wake duty used while `pitrac-lm` is in idle sleep standby |
| `gs_config.board_v4.session.wake_live_prompt_ui_only` | boolean (default `false`) | When `false`, optical wake runs verified same-boot warm LIVE re-arm (`rearm_live_from_sleep`, falling back to `standby` + banner on error); when `true`, woken `LIVE` sessions always park in `standby` until explicitly re-armed in `/board-v4` |
| `gs_config.board_v4.session.flash_timing_calibration` | object (optional) | Optional DB fallback for static `flash-snapshot` optical timing bounds when `/etc/pitrac/flash-timing-cal.json` (`PITRAC_FLASH_TIMING_CAL_FILE`) is absent |
| `gs_config.board_v4.power.auto_shutdown_sec` | integer `0` or `300..86400` (default `3600` s) | Orderly Pi/board idle auto-shutoff timeout (`0` disables countdown) |
| `gs_config.board_v4.power.debug_stay_on` | boolean (default `true`) | When `true`, pauses the idle auto-shutoff countdown for bench/debug sessions |
| `gs_config.board_v4.power.pause_on_ssh` | boolean (default `true`) | When `true`, pauses the idle auto-shutoff countdown while active SSH sessions exist (`/proc/net/tcp{,6}`) |

### Board v4 Runtime Environment Overrides (`pitrac_lm` / `pitrac-web` / `pitrac-boardd`)

| Variable | Target Process(es) | Behavior |
| :--- | :--- | :--- |
| `PITRAC_V4_MARKER_FILE` | `pitrac_lm`, `pitrac-web` | Overrides Board v4 provisioning marker path (default `/etc/pitrac/v4-provisioned`) |
| `PITRAC_V4_SESSION_MODE` | `pitrac_lm` | Overrides `gs_config.board_v4.session.mode` (`standby`, `dry`, `live`, `live_once`) |
| `PITRAC_V4_READY_GATE` | `pitrac_lm` | Precedence over `PITRAC_V4_REQUIRE_READY_BALL` and stored config; only exact `"mat_mark_bypass"` disables P6 (empty or unrecognized value fails closed to `"p6_required"`) |
| `PITRAC_V4_REQUIRE_READY_BALL` | `pitrac_lm` | Legacy P6 boolean override (`"0"`, `"false"`, `"f"`, case-insensitive disables P6 when `PITRAC_V4_READY_GATE` is unset) |
| `PITRAC_V4_SHOT_GAIN` | `pitrac_lm` | Integer `0..8` overriding `shot_analogue_gain` (`>= 2` enables native `Y12P` + `raw12_tight`) |
| `PITRAC_V4_SWAP_CAMERAS` | `pitrac_lm` | Overrides `swap_cameras` (`"0"`, `"f"`, `"F"` = false; any other non-empty string = true) |
| `PITRAC_V4_POST_LIVE_COOLDOWN_MS` | `pitrac_lm` | Integer `0..10000` ms overriding `post_live_shot_rearm_cooldown_ms` (default `2000` ms; `mat_mark_bypass` enforces `>= 2000` ms floor) |
| `PITRAC_V4_DATASET_DIR` | `pitrac_lm` | Enables opt-in lossless archival (`rigs/`, `attempts.jsonl`, per-shot `.raw12`, `_grey8.pgm`, `meta.json`) into the target directory |
| `PITRAC_V4_DATASET_TAG` | `pitrac_lm` | Optional dataset cohort tag recorded in `attempts.jsonl` and `meta.json` |
| `PITRAC_V4_ENABLE_C4_FALLBACK` | `pitrac_lm` | `"0"`, `"f"`, or `"F"` disables Pass-2 C4 wide spherical spin fallback (enabled by default) |
| `PITRAC_DISABLE_AUTO_SHUTDOWN` | `pitrac-web` | `"1"`, `"true"`, or `"yes"` disables idle auto-shutoff (`env_override_disabled=true` in `/api/v2/power/policy`) |

Board v4 uses zero-skew intrinsics (`fx`, `fy`, `cx`, `cy`) and four or five Brown-Conrady coefficients. Direct and bulk imports reject conflicting or failed holdout evidence. After an upgrade, the effective configuration marks unsupported stored intrinsics and their dependent stereo calibration `invalidated`; the original records remain available in a configuration export. Re-import valid mono intrinsics and solve or import stereo bound to the active revisions.

## Notes

- pitrac_lm reads every setting from the merged config served at `/api/internal/config`
- The `requiresRestart` flag triggers automatic process restart when changed via web UI
- On Board v4 hosts, `pitrac-web` restarts `pitrac-lm.service` via narrow polkit authorization (`50-pitrac-web.rules`) rather than spawning `pitrac_lm` as a child process under `pitrac-web`.