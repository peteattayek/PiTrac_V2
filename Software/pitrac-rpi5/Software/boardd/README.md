<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# `pitrac-boardd` — Board v4 Single-Owner UART Daemon

`pitrac-boardd` is the sole Raspberry Pi 5 process allowed to open `/dev/ttyAMA0` on
a **Board v4 (PiTrac V2 RP2354B)** host. It serializes all binary Protocol 4 & Protocol 5 UART
traffic behind one lock, authenticates every local client using Linux kernel
`SO_PEERCRED`, enforces exclusive hardware leases and safety interlocks, durably
journals every ticketed CLI command before the first byte hits UART, and orchestrates
A/B Try-Before-You-Buy (TBYB) firmware updates.

See [`../../README.md`](../../README.md) for the overall 3-user architecture and
[`../../CAPABILITY_MATRIX.md`](../../CAPABILITY_MATRIX.md) for the frozen firmware
capability gate.

---

## 1. Runtime & Fail-Closed Startup

- **Systemd unit:** `pitrac-boardd.service` (user `pitrac-board`, groups `dialout,gpio,pitrac-board-ipc`)
- **Unix stream socket:** `/run/pitrac-boardd/board.sock` (`0660`, group `pitrac-board-ipc`), newline-delimited JSON RPC
- **Durable state directory:** `/var/lib/pitrac-boardd/` (`ticket_journal.json`, `ota_intent.json`)
- **Fail-closed profile gate:** At startup, [`pitrac_boardd/daemon.py`](pitrac_boardd/daemon.py) refuses to run unless `/etc/pitrac/hardware-profile.conf` exists and contains `HARDWARE_PROFILE=board_v4`.
- **Environment overrides:** `PITRAC_HARDWARE_PROFILE_FILE`, `PITRAC_LINK_PORT` (default `/dev/ttyAMA0`), `PITRAC_BOARDD_SOCKET`, `PITRAC_BOARDD_STATE_DIR`.
- **Protocol 5 & Firmware `1.74` support:** Firmware `1.74` r2 ([`INTERFACE_CONTRACT_v1.74.md`](../../../../Hardware/firmware/captures/review_2026-12-12_v1.74/INTERFACE_CONTRACT_v1.74.md), offline independent review `PASS` for Prototype-Ready / Bench-Bring-Up gate) keeps `LINK_PING.proto = 5` and existing Protocol 5 opcodes byte-compatible while adding `LINK_CAPS (0x07)`, `LINK_SUP_STATUS (0x08)`, `LINK_SUP_CTL (0x09)`, and `LINK_SHOT_EXT (0x0A)`. `pitrac-boardd` discovers `0x07` capabilities on connect, fails closed cleanly (`CAPABILITY_UNAVAILABLE`) on pre-`1.74` firmware (`1.23`..`1.73`, where `LINK_CAPS` returns `LINK_E_UNKNOWN = 0xFE`), NEVER silently downgrades `MIC_ONLY` to `shot mic backup`, and preserves `None`/`null` for sentinel values (`0xFF`/`0xFFFF`/`0xFFFFFFFF`). Note: ADC0 watched window for `SHOT_PEAK_UNWATCHED` (`0xFFFF`) is **`> 28 ms` on Firmware `1.75+`** vs **`> 30 ms` on `<= 1.74`**, `SAFE_OFF_PROVEN` (`auth_flags & 0x80`) is a firmware controller/register/pin/RC-timer postcondition after `20 ms` `DAC_SETTLE_MS` (not an analog gate measurement), `beam_applied_duty_pm` is controller PWM compare evidence (not an optical LED waveform), and `LINK_SUP_STATUS` NEVER extends lease/TTL deadlines.

---

## 2. `SO_PEERCRED` Authorization & Lease Matrix

Peer roles are derived strictly from the kernel-verified peer UID (`SO_PEERCRED`),
never from self-reported client payloads ([`pitrac_boardd/leases.py`](pitrac_boardd/leases.py)):

| Linux User | `PeerRole` | Permitted Leases | Exclusive? | Purpose |
| :--- | :--- | :--- | :--- | :--- |
| `pitrac-cam` | `pitrac-cam` | `SHOT_SESSION` | Yes | `pitrac_lm` shot session, dry test triggers, Protocol 5 (`1.46+` / `1.65`) dry & live arm/disarm |
| `pitrac-web` | `pitrac-web` | `MONITOR`, `SUPERVISED_CAL`, `OTA_UPDATE` | `MONITOR` shared; `SUPERVISED_CAL` & `OTA_UPDATE` exclusive | Web telemetry polling, supervised strobe/CLI workflows, A/B TBYB OTA |
| `pitrac-board` / `root` | `pitrac-board` | `MONITOR` | Shared | Daemon/admin diagnostics & reconciliation |
| Any other UID | `unknown` | *(none — denied)* | — | Rejected with `PERMISSION_DENIED` |

### Unified Handover Order & `RECONCILE_REQUIRED`

When `SUPERVISED_CAL` or `OTA_UPDATE` preempts an active `SHOT_SESSION`:
1. Block new arm requests on `SHOT_SESSION`.
2. Explicitly disarm the RP2354B and **verify** fault-free disarmed/idle state.
3. For `OTA_UPDATE` (or when `require_camera_release=true`), stop `pitrac-lm` / confirm camera release. The handover stays reserved while the retiring LM completes its cleanup RPCs; failure to verify disarm still latches reconciliation.
4. Grant the exclusive lease.

If MCU disarm verification fails, the lease owner disconnects while armed, UART drops while armed, or a board fault latches while armed, `pitrac-boardd` latches **`RECONCILE_REQUIRED`** — blocking all arming and exclusive lease handovers until an explicit `reconcile` RPC cancels pending tickets and verifies MCU idle. A durable obligation survives a daemon restart. A per-shot disarm parks the sequencer; it is not proof that manual live mode is OFF. After a live shot, lease teardown or recovery must also verify manual OFF. Recovery parks a dry beam that boardd may have enabled before the restart (including older markers with unknown ownership).

---

## 3. JSON-RPC Operations (`daemon.py`)

Requests are newline-delimited JSON `{"op": "<name>", "params": {...}}`; replies are `{"ok": true, "data": ...}` or `{"ok": false, "error": "<CODE>", "message": "..."}`.

| `op` | Role / Lease | Behavior |
| :--- | :--- | :--- |
| `get_status` | Any authorized peer | Polls fresh `LINK_STATUS` (paused during foreign exclusive `SUPERVISED_CAL`/`OTA_UPDATE` leases, returning honest `{observed_monotonic_ms, age_ms, stale, busy_lease, transport_epoch, ticket_session, capabilities, gates}`) |
| `get_capabilities` | Any authorized peer | Returns probed Protocol/FW capability flags (`detected_dry_pass_arm` and `binary_shot_report` are `true` on Protocol 5 / image `1.46+`; `live_strobe_attestation` is `true` on Checkpoint 3 `1.63+`; on Firmware `1.74+` also exposes `LINK_CAPS (0x07)` discovery flags `caps_discovered`, `cap_flags`, `boot_session_id`, `supervised_oneshot_v174`, `mic_only_beam_off`, `shot_ext_evidence`, `applied_beam_duty`, `multi_frame_shots` [`1.80+`, `CAP_F_MULTI_FRAME`], and `v174_limits`) |
| `get_info` | Any authorized peer | Queries `LINK_INFO` (`version`, `proto`, `partitioned`, `build_stamp`, active slot) |
| `read_idle_diagnostic` | `MONITOR` permission, no exclusive lease | `{"diagnostic": "shot_cfg" | "beam" | "shot_mic" | "shot_pat_custom"}` (`shot_cfg`/`shot_mic`/`shot_pat_custom` require Protocol 5). Checks fresh board status under the UART lock and journals the fixed query without acquiring a lease, stopping LM, or issuing disarm. Returns CLI output, not LIVE attestation. |
| `run_diagnostic` | `pitrac-web` + `SUPERVISED_CAL` owner | Executes an allowlisted diagnostic command (`id`, `stat`, `pins`, `shot`, `shot_last`, `strobe`, `strobe_live`, `beam`, `detect`, `cam`, `adc0`, `adc_ringtest`, `upd`, `cam_trig_dry`) via ticketed CLI; non-read-only commands invalidate live attestation. |
| `get_hist` | Any authorized peer | Queries `LINK_HIST` (16 `uint32` persistent boot/shutdown/fault counters) |
| `get_shot_report` | Any authorized peer | Queries Protocol 5 `LINK_SHOT_REPORT` (`0x05`) + seq-matched `LINK_SHOT_MIC` (`0x06`, `1.72+`) + correlation-checked `LINK_SHOT_EXT` (`0x0A`, `1.74+`, joined by `(boot_session_id, shot_seq, t_ms, n_pulses_programmed)` with `0xFF`/`0xFFFF`/`0xFFFFFFFF` sentinels preserved as `null`; `unwatched=true` when `peak_ma == 0xFFFF`, reflecting **`> 28 ms` on FW `1.75+`** vs **`> 30 ms` on `<= 1.74`**) + correlation-checked `LINK_SHOT_FRAMES` (`0x0B`, `1.80+`, joined by `(boot_session_id, seq, n_pulses)` attaching `shot_frames` and per-pulse `frame_index`; defaults to 1-frame `frame_index=0` when `CAP_F_MULTI_FRAME == 0`) |
| `get_shot_mic` | `CAM` / `WEB` / `BOARD` | **Firmware `1.72+`:** fetches `LINK_SHOT_MIC` (`0x06`) standalone acoustic telemetry; returns `CAPABILITY_UNAVAILABLE` on pre-`1.72` FW |
| `get_shot_ext` | Any authorized peer | **Firmware `1.74+` (`CAP_F_SHOT_EXT_EVIDENCE`):** fetches `LINK_SHOT_EXT (0x0A)` directly; returns `CAPABILITY_UNAVAILABLE` on pre-`1.74` FW |
| `get_shot_frames` | `CAM` / `WEB` / `BOARD` | **Firmware `1.80+` (`CAP_F_MULTI_FRAME`):** fetches `LINK_SHOT_FRAMES (0x0B)` multi-frame burst layout and pulse-to-frame mapping directly; returns `CAPABILITY_UNAVAILABLE` when `CAP_F_MULTI_FRAME == 0` |
| `get_sup_status` | Any authorized peer | **Firmware `1.74+` (`CAP_F_SUPERVISED_ONESHOT`):** fetches fresh read-only `LINK_SUP_STATUS (0x08)` (never extends `lease_rem_ms`); fails closed with `CAPABILITY_UNAVAILABLE` on pre-`1.74` FW |
| `sup_begin` / `sup_cal_done` / `sup_confirm` / `sup_heartbeat` | Exclusive `SHOT_SESSION` or `SUPERVISED_CAL` owner | **Firmware `1.74+` (`LINK_SUP_CTL 0x09`):** manages supervised `DRY_ONCE` / `LIVE_ONCE` lifecycle, single-use `auth_nonce`, and `MIC_ONLY` (`expected_beam_duty_pm == 0`); fails closed on pre-`1.74` FW or missing `CAP_F_MIC_ONLY_BEAM_OFF` (never falls back to `shot mic backup`) |
| `sup_cancel` | `CAM` / `WEB` / `BOARD` | **Firmware `1.74+` (`SUP_OP_CANCEL`):** stops active supervised session (always permitted even under `RECONCILE_REQUIRED`) and polls fresh `LINK_SUP_STATUS` across `DAC_SETTLE_MS` requiring `SAFE_OFF_PROVEN == true`; returns `SAFE_OFF_UNVERIFIED` and latches `RECONCILE_REQUIRED` if unverified |
| `verify_live_readiness` | Any authorized peer | **Checkpoint 3 (`1.63+`):** polls fresh `LINK_STATUS` + ticketed `strobe live` and sets fresh live attestation for the current `transport_epoch` ONLY when `live: *** ARMED ***`, `proven_level > 0`, `session_cap_level > 0`, `may fire: yes`, and `FAULT_NONE` |
| `register_live_once` | `pitrac-cam` + `SHOT_SESSION` owner | Reserves the current camera-ready `SHOT_SESSION` connection (`beam_duty_pct`, `require_ready_ball` P6 policy) on a healthy manual-LIVE-OFF board and enters `waiting` phase (`120 s` deadline) |
| `handover_live_once` | `pitrac-web` + `SUPERVISED_CAL` owner | Verifies solved calibration + `strobe live` + `strobe` gate/rail/GPIO27 hardware readback on the borrowed `live_once` lease, returns ownership to the reserved camera connection, and enters `confirm` phase (`30 s` deadline) |
| `confirm_live_once` | `pitrac-web` + `SUPERVISED_CAL` permission | Validates `confirm_one_shot=true` + current `request_id` in `confirm` phase against fresh healthy board status and advances to single-use `approved` phase (`30 s` deadline) |
| `handover_live_session` | `pitrac-web` + `SUPERVISED_CAL` owner | Transitions a verified continuous `strobe cal` solve cleanly to `pitrac-lm` (`live_session_armed=true`) while preserving `_reconcile_latch_live_uncertain` and a 60 s startup watchdog (auto-disarming LIVE if `pitrac-lm` never claims `SHOT_SESSION`; disconnected/released `SHOT_SESSION` verifies `strobe live off` + `shot disarm`). |
| `reuse_live_session` | `pitrac-web` + `SUPERVISED_CAL` permission | Checks fresh `strobe live` (`ready_for_live_shot`, `confirm_ok`, `cal_target_a` within `±0.05 A` of `target_amps`), `SUP_STATUS` gate command and hardware compare against the solved level, configured beam duty in permille and exact `shot cfg` path. Verifies PIV timing and starts the 60 s continuous LIVE startup watchdog. A mismatch requires verified OFF and a fresh sweep; a failed readback is not authorization. |
| `sync_optical_timing` | Web, camera, board | Stores `piv_period_us` (`null` = auto from `PITRAC_V4_ROI_HEIGHT`) and `beam_path_mm` in `session_timing.json` (never `cfg save`) and applies them to an idle MCU (`shot pat piv_period_us` + `shot pat piv` verify, `detect path` when DRY); also re-synced automatically on `connect_and_reconcile()` after board reboot. |
| `disarm_live_session` | `pitrac-web` / `pitrac-board` | Cancels the continuous startup timer and runs verified `strobe live off` + `shot disarm` if no active lease owns LIVE. |
| `disarm_live_for_sleep` | `pitrac-cam` + `SHOT_SESSION` owner | Verifies `strobe live off` + `shot disarm` + MCU idle before entering low-duty optical wake standby; raises `DISARM_VERIFY_FAILED` if unverified |
| `rearm_live_from_sleep` | `pitrac-cam` + original continuously authorized `SHOT_SESSION` | After LM retires the DRY gesture via `disarm_shot`, requires fresh `fault_code == 0`, `safe_off_proven == true` and a confirmed same-boot solve within `±0.1 A`. Runs `shot disarm` → `beam off` → `adc 0 4096` → `beam duty` → `strobe live on confirm` → `strobe cal <target_amps>` (fires calibration pulses) → 200 ms settling → `strobe live` and `SUP_STATUS` gate/duty verification. Attempts verified `strobe live off` + `shot disarm` on any failure after attempting LIVE. A new lease cannot inherit authorization from a saved mode or calibration. |
| `set_cameras_ready` | `pitrac-cam` | Updates camera readiness flag feeding operational gates |
| `acquire_lease` | Per role matrix | Acquires `MONITOR`, `SHOT_SESSION`, `SUPERVISED_CAL`, or `OTA_UPDATE` (running unified handover if needed) |
| `release_lease` | Lease owner | Verifies MCU disarmed/idle and releases the active lease |
| `configure_optical_pilot` | `pitrac-web` + `SUPERVISED_CAL` owner | `{"confirm_optical_pilot":true}` sets hybrid clipping, `mic=log` (optical-only triggering with passive `ADC7` diagnostic logging) and `detect path` in RAM (`path_hundredths_mm` defaults to saved path, else `3800`). On multi-frame boards applies saved or ROI-derived PIV; pass `piv_period_us` to override or `auto_piv_roi_height` to clear the override. Optional `gaps_preset`: `default`, `t1_opt`, `wide_halfball` (`64/72/108/68 mm`), `alt_56` (`56/98/65/79 mm`), or `alt_53` (`53/99/64/78 mm`); optional `pattern_mode`: `lut` or `short`. Only `short` accepts `short_width_us` (`5..100`, default `20`) and `short_count` (`2..10`, default `5`); it sets `short_spacing_mm 0` for aperiodic gaps. The count is requested, not guaranteed: check the report's pulse list. Use `lut` + `default` for slow putts below `4.5 mph`. Requires a healthy controller, strobe LIVE off, shot idle/dry and beam off. Verifies `shot cfg` (including `mode=` when specified); never saves to MCU flash, enables the beam or arms. On any error, check for partial application before proceeding. |
| `configure_mic_only` | `pitrac-web` + `SUPERVISED_CAL` owner | **Firmware `1.74+` (`CAP_F_MIC_ONLY_BEAM_OFF`):** `{"confirm_mic_only":true,"preset":"t1_a"|"t1_a_20us"|"driver"|"iron"|"wedge"|"short"|"mixed"|"putter"}` (with optional positional `mic_min_dev`, `mic_snr_mult`, `mic_rise_max_us`) loads the 3-line low-gap `T1-A` 13-pulse custom profile (`preset="t1_a"` = `13×10 µs`, `34,870 µs` span; `preset="t1_a_20us"` = `13×20 µs`, `34,880 µs` span) and switches to `shot mic only <pat>` (`beam=off`) in RAM, verifying `shot cfg` and `shot pat custom`. Fails closed (`CAPABILITY_UNAVAILABLE`) on pre-`1.74` FW or while `live_once` is active. |
| `arm_shot` | `pitrac-cam` + `SHOT_SESSION` | **Protocol 4 (`1.23`):** `CAPABILITY_UNAVAILABLE`. **Protocol 5 (`1.46+`):** `strobe_live=false` issues ticketed `shot arm`. On `1.74+` when `shot cfg` is `mic=only(...)`, DRY `arm_shot` skips `beam duty`/`beam on` so the detection beam stays physically OFF, and `LIVE_ONCE` accepts `"shot SETTLING (LIVE, mic warmup, detection beam OFF)."`. **Checkpoint 3 (`1.63+`):** `strobe_live=true` requires fresh `verify_live_readiness` attestation on the current epoch (`LIVE_NOT_ATTESTED` otherwise) and issues ticketed `shot arm live` (`BOARD_REFUSED` if MCU refuses) |
| `disarm_shot` | `pitrac-cam` + `SHOT_SESSION` | Issues `shot disarm` on Protocol 5+ and verifies MCU fault-free idle; latches `RECONCILE_REQUIRED` on verification failure |
| `set_beam_duty` | Web, camera, board | `beam_duty_pct` (integer 2..25) sets a target, not an immediate LIVE adjustment. Explicit LIVE requests and reduced targets require matching supervised duty evidence or fail with `BEAM_DUTY_MISMATCH`. Unknown applied duty is `null`. |
| `request_idle_poweroff` | Web, board | Requires `confirm_poweroff=true`. Reserves handover while allowing LM teardown RPCs; refuses a remaining exclusive lease. A helper timeout is `uncertain`, not `requested`; a failed helper returns an error. |
| `reconcile` | `WEB` / `CAM` / `BOARD` | Cancels unresolved journaled CLI tickets (`cli_cancel`), optionally clears non-rail-dropping soft faults (`CAM_TIMEOUT=9`, `BEAM_BLOCKED=8`, `ADC_OVERRUN=7`) via non-confirm `fault clear` only when MCU is already in `PS_RUNNING` (`state == 3`, never auto-clearing hardware/power/strobe faults), verifies MCU idle, and clears `RECONCILE_REQUIRED` |
| `run_supervised_cli` | `pitrac-web` + `SUPERVISED_CAL` | Runs one safety-filtered Protocol 4 ticketed CLI command with pre-write `fsync` journaling and optional procedural `>= 30%` open-load check (`gate_percent`, `measured_peak_amps`) |
| `trigger_dry_test` | `pitrac-cam` + `SHOT_SESSION` | Issues bounded `cam trig <hold_us>` (`100..200000 µs`) via ticketed CLI |
| `ota_preflight` | `pitrac-web` | Validates image path, SHA-256, RP2350 TBYB header, and slot eligibility without touching flash |
| `ota_apply` | `pitrac-web` + `OTA_UPDATE` | Writes `ota_intent.json`, stages image to MCU RAM, sends `UPD_APPLY`, and initiates clean Pi poweroff |
| `ota_abort` | `pitrac-web` + `OTA_UPDATE` | Acquires exclusive `/run/pitrac-camera/camera.lock` `flock` and issues `UPD_ABORT` (`confirm_abort=true`) to clear a confirmed `STAGED` image back to `idle` |
| `ota_reconcile` | `MONITOR` | Reconciles post-reboot running version and `LINK_HIST` deltas against `ota_intent.json` |
| `parse_shutdown_check` | Any authorized peer | Parses `pitrac-rpi5-on-shutdown.sh check` stdout verdict |

---

### Supervised one-shot

`register_live_once` reserves the current, camera-ready `SHOT_SESSION` connection with an explicit beam duty and P6 policy. It requires a healthy controller with manual LIVE off. Only `SUPERVISED_CAL` with the current `live_once_id` may borrow this reservation. Normal exclusive handovers, settings changes and dry triggers cannot run concurrently. The existing calibration guard checks and pre-write journal apply.

`handover_live_once` requires the same calibration connection and lease, acknowledged duty, verified solve, independent live status, matching DAC readback, limiter evidence, and unchanged transport epoch and controller session. Ownership returns atomically to the original camera connection; the durable LIVE teardown obligation remains. The authorization is single-use, never persisted or transferred to another camera process. `confirm_live_once` accepts a separate current confirmation ID and literal boolean. Only the reserved camera can attest, then consume the approval with an explicit matching LIVE duty. The arm attempt consumes it **before** the command is sent.

`get_status.live_once` reports the phase, request ID, duty, P6 policy and remaining time. Software deadlines: `waiting` 120 s, `calibrating` 45 s, `confirm` 30 s, `approved` 30 s, `consumed` 60 s. Expiry initiates verified teardown under the UART lock; an in-flight ticket can delay it. While a calibration ticket owns the UART, only the reserved camera connection can receive the cached `calibrating` heartbeat. It is marked stale with every authorization gate closed, never proof of readiness.

One reservation allows one calibration arm attempt. A guard refusal retires it immediately. Both `disarm_shot` and `disarm_live_for_sleep` require verified manual OFF and shot idle for `live_once`. If the calibrator leaves before handover and OFF succeeds, the original camera connection gets back only its **ended** lease, so it can acknowledge shutdown and release, never rearm. Unverified stop, transport or persistence failure requires reconciliation. Never treat approval, a heartbeat, or the settling interval as physical READY.

## 4. Safety Interlocks, Journals & Provenance

- **Forbidden Seated-Pi CLI Commands (`leases.py`):** `pitrac-boardd` unconditionally rejects `forceoff`, `reset force`, `bootsel`, `adc5vcal`, `fault clear confirm`, `gpio 27` (`PIN_PULSE_LIMIT_DIS`), and direct `gpio 10` drive over IPC (`FORBIDDEN_COMMAND`).
- **Procedural 30% Open-Load Stop:** When staircase readback is passed to `run_supervised_cli`, reaching `>= 30%` gate with `< 0.05 A` (and `< 0.10 A` in `V2CameraManager`'s guarded flash flow) aborts with `OPEN_LOAD_STOP`.
- **Pre-Write `fsync` Ticket Journal ([`pitrac_boardd/ticket_journal.py`](pitrac_boardd/ticket_journal.py)):** Using the additive `on_ticket` callback in [`pitrac_boardd/pitrac_link.py`](pitrac_boardd/pitrac_link.py), `(session, ticket, intent, command, state="ISSUED")` is atomically written and `fsync`ed before sending a CLI command. Only the exact idempotent stops `strobe live off`, `shot disarm`, and `beam off` may still transmit when this write fails. Such stops are **not verified** and latch `RECONCILE_REQUIRED`. No activation command has this exception. On restart or crash recovery, `connect_and_reconcile()` automatically issues `cli_cancel` for any unresolved ticket.
- **OTA Orchestrator ([`pitrac_boardd/ota.py`](pitrac_boardd/ota.py)):** Persists `ota_intent.json` with pre-update `LINK_HIST` snapshot so post-boot reconciliation proves orderly shutdown (`power_cuts` unchanged) and successful TBYB buy.
- **License & Sync Provenance (`GPL-3.0-or-later`):** `pitrac-boardd` is a standalone PiTrac V2 daemon communicating with `pitrac_lm` and `pitrac-web` strictly over `/run/pitrac-boardd/board.sock` AF_UNIX IPC (never linked into `GPL-2.0-only` `pitrac_lm`). Every module in `Software/boardd/` — including `pitrac_boardd/pitrac_link.py`, synced from `Hardware/firmware/pi/pitrac_link.py` at `cc5f844` (`1.77`, `>28 ms`, opcodes `0x06..0x0A`, canonical source SHA-256 `A975D8C20C2766C5C658C3A47EB22E17B4FB7605C8B1E7E1B96DB7BB6D8B19D8`, standalone `boardd` copy SHA-256 `6E61007469E912AD2B997001F5C1B4EAC96C7E7C2FA7EF8FB510FBC3F995D885`) with the single additive `on_ticket` hook — stays strictly **`GPL-3.0-or-later`**; see [`../../UPSTREAM_SYNC.md`](../../UPSTREAM_SYNC.md) §2.

---

## 5. Tests

Run the standalone fake-board, lease, soft-fault reconcile, crash-journal, and OTA suite (`77` tests, Linux or Windows):

```bash
python3 -m pytest Software/pitrac-rpi5/Software/boardd/tests/test_pitrac_boardd.py
```
