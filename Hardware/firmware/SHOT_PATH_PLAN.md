# The detected-shot path: plan

Written 2026-11-20. **Rollup `1.72`–`1.79` (2026-12-16) — see [`PROGRESS.md`](PROGRESS.md) §0/§10 and [`Software/pitrac-rpi5/CAPABILITY_MATRIX.md`](../../Software/pitrac-rpi5/CAPABILITY_MATRIX.md) for current board/firmware state:**
- **`1.79` (uncommitted, `Dec 16 2026 09:25:22`, `PITRAC_XIP_QSPI_EB=ON`, `PITRAC_TBYB=ON`, BIN `315,508 B`):** silicon-verified on Board 1 (`COM5`, Partition B `0x100000`, `1.78` fallback in A) via SRAM `flash_safe_execute(explicit_buy_cb)` exiting XIP before Boot ROM `'E','B'` (`fw_layout.c`) + pre-`CHAN_ABORT` `dma_stop_t.remaining` capture and `adc_run(false)` ordering (`dma_safe.[ch]`, `adc_engine.c`), passing Tests A–D (`100%`, incl. live TBYB `0xEB` buy + soft reset persistence and `8/8` `ch7` + `1/1` `ch5` `capture trig` with `overran=0`).
- **`1.78` (uncommitted):** VFP `float` parity in `detect_shot.c` + `shot.c`, `SHOT_LIVE_BURST_OVERLAP_MAX_CMP_US` `1500 -> 2500 us`, `cmd_id()` `xip qmi` readout (`D004`), `shot_stage_timing_t` (`shot stage` / `shot stat`), `PITRAC_XIP_QSPI_EB=ON` (`boot2_w25q080` `75.0 MHz` `0xEB` cont-read XIP). Bought in Partition A on Board 5 (`1.77` in B; hit the `0xEB` TBYB hang at `~550 ms` after `'E','B'`, awaits plain 24 V PSU power-cycle + OTA to `1.79`).
- **`1.75`–`1.77` (committed `cc5f844`, prototyping builds on Board 5):** `1.75` (`STROBE_LIVE_WATCH_MAX_US` `30,000 -> 28,000 us`, slow-putt/slow-chip `SHORT` routing); `1.76` (`strobe_tail.pio` `pre_wait:` filling `32/32` PIO0 slots, `6 ms` tail slack, `tail_cut`); `1.77` (`capture trig` `15,360` max samples / `1,024`-slot DMA stop headroom + `shot mic` `max_dev`). Ran live shots with `pitrac2` `6307b22` (`RAW12` + `ready_gate`).
- **`1.72`–`1.74 r2`:** `1.72 r2`, `1.73 r3`, and `1.74 r2` (`INDEPENDENT_REVIEW_v1.74_r2.md` `PASS` `2026-12-13`, committed `5959907` — Scopes A + B + C: Review 06/07, supervised `0x07..0x0A`, genuine beam-off `SHOT_MIC_ONLY` + T1-A) all cleared independent review and ran on Board 5 before being superseded by `1.75`–`1.79`.

**12° Rigid-Pod Rebuilt Aperiodic Strobe LUT (`1.71` r2, 2026-12-10/11, branch `feature/pitrac-rpi5-integration`, committed `d7cec9e8` — PASSED INDEPENDENT FINAL REVIEW [`INDEPENDENT_REVIEW_v1.71_r2.md`](captures/review_2026-12-10_v1.71/INDEPENDENT_REVIEW_v1.71_r2.md) `VERDICT: PASS` AND PREVIOUSLY BOUGHT ON BOARD 5; SUPERSEDED BY `1.72`–`1.79`; [review brief](captures/review_2026-12-10_v1.71/REVIEW_BRIEF_v1.71.md), [acceptance contract](captures/review_2026-12-10_v1.71/ACCEPTANCE.md)):**
regenerates `src/strobe_lut.[ch]` verbatim via fail-closed `tools/lut_from_controller.py` (`pitrac-fw169-aperiodic-lut-v1` + legacy `CONTROLLER.json` compatibility) from `Faceplate_Design\designs\rigid_pod_yaw_20261209\winner\CONTROLLER_FW169_LUT_250US.json` (SHA-256 `4af46c8b…7de248c1`): contiguous `4..95 m/s` (`92 RH + 92 LH = 184` strict `STROBE_LUT_F_OK` bins, `0` flagged, bins `0..3` & `96..100` `MISSING`), exact RH == LH mirror symmetry, `5` active pulses in slots `0..4`, widths `[10, 100] us`, `<= 2.880 mC` @ `9 A`, `>= 553 us` gap @ `bin + 1`, `<= 67,111 us` PIO duration @ `bin 4`, `54,000 um` base aperiodic spacing, and `STROBE_LUT_READINESS_US = 250u` (zero other `src/` changes, zero flash-schema / Protocol 5 / locked-perimeter changes; `N1`: refined `8.934954 m/s` fails closed unbooked with `SHOT_END_REFUSED` / `STROBE_REFUSE_ADC` since `193 us < 200 us` baseline remains after watch + `1,000 us` margin).
**`HPF_HOLD`-Only Drift Fault, `10.0 s` Live Settle Timeout, `shot cfg tmo` Range Fix (`1.70`, 2026-12-10, committed `25bc549` + Pi daemon `LIVE_SETTLE_GRACE_MS = 10500` in `33d2a21` — PASSED INDEPENDENT FINAL REVIEW [`INDEPENDENT_REVIEW_v1.70.md`](captures/review_2026-12-10_v1.70/INDEPENDENT_REVIEW_v1.70.md) `VERDICT: PASS` AND LIVE ON BOARD 5):**
gates `DSHOT_ADC_DRIFT_FAULT` strictly to `HPF_HOLD`, raises `SHOT_LIVE_SETTLE_MAX_US` `5.0 -> 10.0 s`, and fixes `shot cfg tmo` rejected-range text to `10..50000 us`.
**Board 5 Live-Session Fixes 1–4 + Aperiodic Non-Overlapping Pulse Schedule (`1.69` r3, 2026-12-09, branch `feature/pitrac-rpi5-integration`, committed `e3b9292` — PASSED INDEPENDENT FINAL REVIEW [`INDEPENDENT_REVIEW_v1.69_r3.md`](captures/review_2026-12-09_v1.69/INDEPENDENT_REVIEW_v1.69_r3.md) `VERDICT: PASS` AND LIVE/BOUGHT ON BOARD 5 in Partition B `0x100000` with `1.68` r2 fallback in Partition A; on-board live hit acceptance pending; [review brief](captures/review_2026-12-09_v1.69/REVIEW_BRIEF_v1.69.md), [acceptance contract](captures/review_2026-12-09_v1.69/ACCEPTANCE.md)):**
tightens `SHOT_SETTLING` (`250 ms` min dwell, `100 ms` probes, `<= 6 codes/100 ms`, `3` flat intervals, `300 ms` span `<= 12 codes`, `5.0 s` cap) and records `shot_last_disarm()` diagnostics (printed in `shot`); lowers `SHOT_CAM_TIMEOUT_DEFAULT` `20,000 -> 4,000 us`, widens `max_cam` margin `200 -> 1,000 us` (matching tight long-burst dwell `pre_fire_us`), and anchors post-launch capture validation at `t_trig_launch` (`strobe_gated_budget_ok_after_launch()`); completes non-blocking `ARMED -> BURST` stop + first ADC0 sample before synchronous `refine + mic + plan` on fast shots (`cmp_transit_us <= 1,500 us`) while preserving `F6` slow-ball dwell (`> 1,500 us`) in `ADC_MODE_ARMED`; raises `STROBE_FREEZE_SPACING_UM` `42,670 -> 54,000 um` and `STROBE_D8_PULSE0_US` `9 -> 10 us` (`STROBE_MIN_WIDTH_US = 5` unchanged), applies verified aperiodic gaps `{54, 60, 96, 58, 82, 64, 90, 56, 76} mm` (`0..636 mm`) to `mixed` (default `2x10 + 3x35 us`, `5` pulses, `1.125 mC`, `268 mm` nominal with owner-approved `profile_enforce_live_tail_slack()` Phase B retiming across `2..100 m/s`), default `short`, and regenerated `lut` (`>= 10 us` floor, `strobe_lut_slot_pos_um()`), and updates `plan_interval_consistent()` to use `strobe_lut_slot_pos_um(first_slot_idx)`. Zero flash schema or Protocol 5 wire changes; target RP2354B WCET and on-board acceptance remain unmeasured.
**Bench-validated Upgrades A/B/C (`1.68` r2, 2026-12-08/09, branch
`feature/pitrac-rpi5-integration` — doc & review-bundle-only closure of r1 `F1` + `N2`,
binaries byte-identical to r1 — PASSED INDEPENDENT FINAL REVIEW `VERDICT: PASS`,
0 blocking, 1 carried non-blocking comment note `N1` in `src/shot.h:126`,
[r2 PASS report](captures/review_2026-12-08_v1.68/INDEPENDENT_REVIEW_v1.68_r2.md);
r1 [FAIL report](captures/review_2026-12-08_v1.68/INDEPENDENT_REVIEW_v1.68.md)
preserved untouched; LIVE ON BOARD 5 in Partition A `0x002000` bought via Pi OTA
`1.67 -> 1.68`, `1.67` r2 intact in Partition B fallback, `power_cuts +0`,
Upgrade A `HPF_TRACK` 40.1 s continuous dry hold PASS;
[review brief](captures/review_2026-12-08_v1.68/REVIEW_BRIEF_v1.68.md),
[acceptance contract](captures/review_2026-12-08_v1.68/ACCEPTANCE.md)):**
builds on reviewed `1.67` r2 with three runtime-only upgrades (zero flash schema
or Protocol 5 changes): (A) `shot cfg hpf track|hold` defaulting to `HPF_TRACK`
while armed (eliminating ~15–17 s `HPF_HOLD` leakage drift disarms while keeping
`HPF_TRACK` `SHOT_SETTLING`, bound armed HPF integrity checks, and
`DSHOT_ADC_DRIFT_FAULT`); (B) `adc_clip_frac_q8` (`sat_span / fwhm` in Q8, zero
certified bounds on clipped peaks) plus `shot cfg clip fallback|hybrid|estimate`
(default `fallback`), `clip_max` (`0..200%`, default `100%`), and `clip_derate`
(`0..30%`, default `8%`) keeping `DQ_SATURATED`, `LINK_SHOT_F_UNCERTAIN = 1`,
conservative `first_delay_us = 0`, and unchanged live-strobe/safety guards; and
(C) `shot cfg mic off|log` (default `log`) diagnostic-only O(N)/O(1)-stack (`72 B`
frame, verified work bound `<= 64 + 2*N` reads for `N <= 3,840`) integer mic onset
scoring (`detect_shot_refine_mic()`) on reused `s_snap_ch7[4096]` printed in
`shot last` with zero optical veto (fast-shot processing `cmp_transit_us <= 1,500 us`
starts while the 200 µs `ADC_MODE_BURST` baseline fills; slow-shot scoring precedes
`ADC_MODE_BURST`; target RP2354B WCET and timing slack remain unmeasured).
**Option B (`1.67` r2, 2026-12-08, branch `feature/pitrac-rpi5-integration`,
committed `d1cf98f` off `02cca05` — PASSED INDEPENDENT FINAL
REVIEW `VERDICT: PASS`, 0 blocking, 2 non-blocking doc/comment notes `R2-N1`–`R2-N2`,
[r2 PASS report](captures/review_2026-12-08_v1.67/INDEPENDENT_REVIEW_v1.67_r2.md); r1
[FAIL report](captures/review_2026-12-08_v1.67/INDEPENDENT_REVIEW_v1.67.md)
preserved untouched; LIVE ON BOARD 5 in Partition B `0x100000` bought via Pi OTA
`1.66 -> 1.67`, `1.66` r3 intact in Partition A fallback, Step 1 `WP0.3` PASS
`10/10` real balls / `3 min 14 s` quiet soak `0` false triggers;
[review brief](captures/review_2026-12-08_v1.67/REVIEW_BRIEF_v1.67.md),
[acceptance contract](captures/review_2026-12-08_v1.67/ACCEPTANCE.md)):**
retires `U15` (LM393) / `PIO2 SM0` from the detected-shot path (`shot arm` /
`shot arm live`) and triggers directly from the running 4-channel
`ADC_MODE_ARMED` DMA ring (`{5V_IN, TIA, DETECT, MIC}` @ `125 ksps/ch` = `8 us/sample`,
`4096` samples/ch) via an incremental non-blocking read-only `ch5` cursor
(`src/adc_engine.[ch]`: `adc_idle_ch5_baseline`, `adc_armed_cursor_sync`,
`adc_armed_read_ch5_since`, reusing `s_settle_ch5[256]`) and a pure-C11 software
Schmitt-trigger FSM (`src/detect_shot.[ch]`: runtime-only `shot cfg thr_high|thr_low`,
pre-arm quiet sync, post-sync monotonicity latch, ns-grid pulse duration,
sub-sample linear-interpolated fall estimate rounded to whole microseconds +
closed physical fall bracket, `> 28 ms` blocked-beam discard staying armed, and
sustained `HPF_HOLD` baseline-drift disarm to `SHOT_IDLE`); adds diagnostic-only
4:1 clipped-flank Gaussian FWHM recovery (`FWHM = sqrt((w1^2 - w2^2) / 2)`,
zero planning interval endpoints) in `detect_shot_refine()` when `DQ_SATURATED`
triggers, with noise-adaptive limb monotonicity, flank flat-shelf rejection
(`clip_shelf_ok`), 2:1 midpoint check, slow-shot snapshot copy cap
(`DETECT_SHOT_COPY_MAX_GROUPS = 3840`), and unconditional safe fixed fallback
(`STROBE_UPSTREAM_DRIVER`, `interval_rejected = true`, no speed-based deadline)
in `shot.c` whenever `DQ_SATURATED` is set (owner-approved Option B closing r1
F1), preserving Protocol 5 `LINK_SHOT_REPORT`, `pitrac_link.py`, `config_store`,
all `.pio` programs, `safe_state.c`, `power_fsm.c`, `strobe_live.c`, and
retained RAM.
**Checkpoint 3 (`1.63`, Round 17, 2026-12-03, branch
`feature/fw-shot-path`, `WP5` live detected shot) PASSED the full independent
offline confirm review (`0` blocking, 1 minor reporting-label note `V163-N1`;
[PASS report](captures/review_2026-12-02_v1.63/INDEPENDENT_REVIEW_v1.63.md);
[review brief](captures/review_2026-12-02_v1.63/REVIEW_BRIEF_v1.63.md); NOT
flashed, zero hardware acceptance yet; closes both blocking findings
`V162-F1`–`F2` and `V162-N1`–`N2` from NOT PASSED `1.62`,
[1.62 report](captures/review_2026-12-02_v1.62/INDEPENDENT_REVIEW_v1.62.md),
and prior NOT PASSED `1.47`–`1.61`):**
wires unconditionally $O(N)$-bounded single-pass integer waveform judgement
(`strobe_live_measure_window` uniform loop + exact $O(N + 128)$ 2-pass 6-bit radix
`median_code()` + exact integer mean/baseline accumulation, zero $O(N^2)$ loops, zero
per-sample float/soft-double calls) + contiguous 11-instruction 4-sample 32-bit
`adc_ring_nb_copy()` (proving complete unconditional Cortex-M33 @ 150 MHz execution
`<= 3,464 us` across EVERY accepted `STROBE_VERDICT_OK` waveform including 3×100-sample
strictly descending plateaus + 3,696 isolated 11.0 A spikes, strictly inside both bin 4's
`3,839 us` and canonical 9 µs putter's `5,031 us` Phase B launch budgets) + `shot_busy()`-confined
non-blocking unprimed (`ADC_5VIN_NOT_SAMPLED` with `<= 16 us` live-motion & `active_ring_newest_of()`
error-bit checks, zero 1,048 us spin under any `shot_busy()` condition) and 1-word primed fast path
in `adc_5vin_read()` (keeping `!shot_busy()` / `PS_STANDBY` 5.05 V latch admission strictly on the
full 524-word post-request read and preserving `src/power_fsm.c` unchanged), unified
`ADC_SUPPLY_NEEDS_CONFIRM` parked-confirmation entry in `gated_live_analyse()`,
non-blocking live readback FSM (zero transitive `dma_stop_safely()`,
unbounded `READY`, `adc_quiesce_sync()`, or blocking waits from `shot_step()`),
deferred USB CDC `[pi]` echo (with suppressed-count reporting `V158-N1`) &
`stdio_flush()` in `src/pi_link.c`, synchronous `strobe_safe_off()` BEFORE any
USB acknowledgement in `cmd_off()`/`cmd_forceoff()`, and non-blocking busy Pi
power-rule refusal in `src/cli.c` while `shot_busy()` so every decoded Pi
emergency stop (`strobe off`, `strobe live off`, `off`, `forceoff confirm`)
parks optical output immediately with zero prior USB writes and zero post-request
GPIO25 edges even under 35 ms+ USB back-pressure, monitored `ch5` baseline
stability qualification in `SHOT_SETTLING` (`HPF_TRACK` before `HPF_HOLD`), D3
150 ms live span / full 30 ms watched window (`STROBE_LIVE_WATCH_MAX_US = 30000u`,
`STROBE_LIVE_SPAN_MAX_US = 150000u`, `STROBE_LIVE_BURST_MAX_US = 32000u`,
`STROBE_LIVE_BURST_HARD_STOP_US = 31500u`, zero unsampled POST credit,
pre-enable capture-budget gate INSIDE `camera_start_for_deadline()`'s
IRQ-masked bracket), zero-stop slow-ball pre-fire dwell (keeping 4-ch
`ADC_MODE_ARMED` continuously running + in-place `ARMED -> IDLE` promotion),
explicit generation-checked `s_frozen_burst_held` / `s_frozen_burst_gen`
frozen-record ownership decoupled from `s_idle_ring[]` supply recovery (with
bounded `READY`/FIFO-drain/DMA-abort proof across
`adc_restart_idle_handoff_ring()`, `adc_ring_nb_stop_poll()`, synchronous
`adc_engine_set_mode()`, standalone `adc_capture()`, AND `adc_capture_triggered()`
including bounded single-conversion baseline reads `adc_read_single_bounded()`
so zero unbounded `READY` loops remain on triggered bench capture), atomic
discard-and-redirect inside `adc_ring_release_frozen_burst()` preventing a due
BURST stop callback at unmask from recreating frozen ownership, single absolute
`<= 31,500 us` `s_ch1_loss_deadline_us` preserved across all explicit and
automatic aborts via single-bracket atomic `adc_ring_convert_and_begin_nb_stop()`,
generation-bound pre-stop alarms (`s_pre_stop_token` + `id == s_burst_stop_alarm`)
retired atomically on mode change, uniform 8-word RP2350 DMA in-flight guard
(`ADC_RING_INFLIGHT_WORDS = 8u`) across both ordinary readers and
`adc_5vin_from_ring()`/`adc_5vin_read()` plus post-sum closing-bracket
generation/FCS/DMA/lap validation in `adc_5vin_read()`, known-good
`s_idle_ring[]` kept running through Phase B with 3-state
`adc_ring_supply_health()` (`ADC_SUPPLY_UNHEALTHY`, `ADC_SUPPLY_NEEDS_CONFIRM`,
`ADC_SUPPLY_HEALTHY`) keeping output parked in `TAIL_WAIT` while a healthy moving
writer earns its post-gap confirmation after `>= 3,000 us` waveform processing
while strictly requiring `ADC_SUPPLY_HEALTHY` before enabling SM0 (so a stalled
writer never confirms) & post-Phase-B restoration to full 4,096-sample/ch
`s_ring[]`, explicit `adc_ring_avg()` error propagation
in `detect_threshold_sweep()` / `cli.c`, preserved `s_gated_copy_flags`,
two-phase Phase A / Phase B unwatched-tail interlock (Phase B never loaded before Phase A hardware-latched
`IRQ1` + `IRQ0` completion + `STROBE_VERDICT_OK`, post-push final END veto +
zero-gap single-cycle `mov pins, pins` hardware-interlocked
`src/strobe_tail.pio` at PIO0 offsets 3..18 gating every Phase B edge on
`GPIO10` `PIN_CAM_TRIGGER` with `INPUT_SYNC_BYPASS` + SRAM `PIO1_IRQ_0`
defense-in-depth), SM0-disable-before-pad-disconnect in `strobe_safe_off()`,
D2(A) overlapped `refine()` + `plan()` with `RING_WAIT` (`encode()` runs after
ring readiness), continuous in-flight live supervision, conservative
FIRE/exit-anchored pacing & 25-day-safe 10 s charge budget, explicit `shot arm
live` admitted by CLI live dispatch (keeping `cam shot` and dry `shot arm`
strictly DRY ONLY with `STROBE_REFUSE_GATED_LIVE`), and Protocol 5
`LINK_SHOT_REPORT` hardware-latched `IRQ1` `LINK_SHOT_F_LIVE` + time-matched
per-pulse `peak_ma` + `LINK_SHOT_PEAK_UNWATCHED = 0xFFFFu`, while keeping
`src/detect.pio`, `src/power_fsm.c`, and `src/beam.c` unchanged.
**Checkpoint 2 (`1.46`, Round 17, 2026-12-01, committed `0e39ec0`, DRY ONLY)
PASSED independent offline confirm review (`0` blocking, `0` non-blocking;
[PASS report](captures/review_2026-11-30_v1.46/INDEPENDENT_REVIEW_v1.46.md);
NOT flashed, zero hardware acceptance yet).** `1.46` closes Round 16 NOT PASSED
`1.45` findings `V145-F1`–`F3` (0 non-blocking; no firmware C defect identified
in `1.43`–`1.45` reviews; no firmware C changes in `1.44`–`1.46`) on top of
Rounds 1–15 NOT PASSED `1.30`–`1.44`, preserving locked Option B 4-channel
`ADC_MODE_ARMED` `{1,2,5,7}` @ 125 ksps/ch keeping `+5V_IN` fresh with unchanged
`src/power_fsm.c`, and dry single-stage raw LUT rehearsal with
`require_slot0 = false`, while `WP5` two-stage D5/D8 live fast-start and 150 ms
live D3 span remain unimplemented for **Checkpoint 3 (`1.47+`)**. Checkpoint 1
(`1.29`, `WP0`–`WP2`) also PASSED independent offline software & artifact
review. The owner decided D1–D8 on 2026-11-20 (§3a).
*(Timing reference note, V132-F4: detected-shot `first_delay_us` targets an
absolute fire timestamp `target_fire_us = t_fall_ref_us + travel_us +
readiness_us + delay_us + first_slot_offset_us` anchored to the physical fall
midpoint `t_fall_ref_us = (t_last_fall_min_us + t_last_fall_max_us) / 2`,
carried directly into `camera_start_for_deadline()`'s IRQ-masked PIO trigger
launch bracket.)*
*(External note on locked `src/power_fsm.c`, V131-N3: `src/power_fsm.c` is locked
unchanged during Checkpoint 2; its historical comment referring to `ADC_MODE_ARMED`
omitting `+5V_IN` is superseded by Option B 4-channel `{1,2,5,7}` ARMED where
`adc_5vin_read()` stays continuously `ADC_5VIN_FRESH`.)*

- **Source:** `Github-Personal\Faceplate\Faceplate_Design\FIRMWARE_COMPATIBILITY_HANDOFF.md`
  (2026-11-20), the workbench side's view of what the firmware needs.
- **Checked against:** image 1.12's source, and the controller the stand was scored with,
  `Faceplate_Design\designs\weighted020\CONTROLLER.json`.
- **Background:** the stand's geometry and timing models are in
  [`../Stand/README.md`](../Stand/README.md) §4.

---

## 1. Where things stand *(historical baseline as of 2026-11-20, image 1.12)*

*(Historical snapshot prior to `WP0`–`WP6`; current Checkpoint 2 dry status is in the header above and `PROGRESS.md` §0/§10.)* Phases 3–4 (detection), 6 (strobe) and 7 (cameras) each work on their own. `shot.c` chains
them only for a test shot started from the CLI (`cam shot`):

- A **detected** pass ends `SHOT_END_NOT_IMPLEMENTED` after `SHOT_ANALYSING`.
- Nothing calls `shot_arm()`.
- The firmware computes no ball speed.
- Camera-gated bursts are **dry only** (`STROBE_REFUSE_GATED_LIVE`).

This plan is the work that makes a ball crossing the sheet produce a timed, current-checked,
logged burst that matches what the stand was optimized for.

---

## 2. The handoff, checked claim by claim

| # | The handoff says | Verdict | What the source and the controller file show |
|---|---|---|---|
| 1 | `detect_service()` waits 2 ms (`DETECT_COALESCE_US`) after the fall: a latency bug | **Real, but not a bug today** | It is the bench-logging coalescer, retunable from the CLI. The shot path is not written, so nothing is late yet. The shot path must not wait on it |
| 1a | Anchor on `time_us_64()` at the confirmed fall; FIRE to ±1 µs | **Not achievable as written** | `s_frag_last_end_us` is the time the superloop **read** the FIFO word; `detect.c` says so ("`now` dates the read, not the edge"). Core 0's superloop latency is unbounded: USB CLI, pi_link, power FSM, and yields inside blocking commands. A precise anchor needs either a bounded hot loop (ARCHITECTURE: core 1 "planned for the hot path") or a hardware-timed edge |
| 2 | `strobe_burst.pio` already takes per-pulse (width, gap) pairs; the C side is uniform | **Correct** | `width_0, gap_0, … , 0`; N + 2 µs high, M + 8 µs low. `strobe_burst_t` and `strobe_encode()` are uniform |
| 3 | `STROBE_REFUSE_BEAM`, `_DETECT` and `_GATED_LIVE` block live firing | **Correct** | They exist as named |
| 3a | Switch to BURST, and `STROBE_REFUSE_ADC` is "naturally satisfied"; admit when `adc == ADC_MODE_BURST` | **Wrong** | `STROBE_REFUSE_ADC` requires **IDLE**: the live path switches to BURST itself. It then waits for 200 µs of ADC0 baseline (`STROBE_LIVE_PRE_US`). On board 1 that baseline was written 198–200 µs after the switch, on every live firing (6c, 2026-10-12 and 13). **So with the reviewed live readback, the first flash comes about 0.2 ms after the switch, not 25–50 µs after the trailing edge.** (First written here as about 0.4 ms, from a half-rate ADC reading: PROGRESS §6, 2026-11-20) |
| 3b | Quench the beam with a new `beam_quench_for_shot()` | **Exists already** | `beam_enable(false)` drives GPIO31 low through SIO at once, without blocking, and clears the flag `STROBE_REFUSE_BEAM` checks. It also stops the demodulator, so re-arming needs a settle. It never touches GPIO15 |
| 4 | `72.67 mm` is the wrong length for the ADC5 50 % width; the right one is about 42–50 mm | **Right that 72.67 mm is wrong; the number is off** | 72.67 mm (ball + 30 mm sheet) is the full contact length. A backscatter model (the ball's chord inside the sheet) gives a **50 %-of-peak width of 36.2 mm** for a 30 mm top-hat sheet, and **41.1 mm** for a Gaussian of 30 mm FWHM (§6). Either way, calibrate it |
| 5 | Slow shots of 4–9.5 m/s span 38–71 ms, past the 30 ms readback window | **Only bin 4** | Only the 4–5 m/s bin (7 pulses) exceeds 30 ms: 71.1 ms at 4 m/s. Every other bin fits. D3 raises the span limit to 150 ms and watches the first 30 ms (§3a) |
| 5a | Option A: sample ADC0 every 6–8 µs and allow 90 ms bursts | **Not without an owner decision and independent review** | The live overcurrent stop rules are explicitly sampled every 2 µs (`board.h`). An 11 µs pulse would get one or two samples. It also raises a live-strobe limit |
| 6 | The LUT is 89 contiguous bins, 4–92 m/s, identical in form for both hands | **Wrong** | **67 bins**: 4 and 7–89, with gaps at 5–6, 33, 39–40, 48, 54–57, 65–71, 80 and 84. In the workbench's own model a missing bin goes to the fallback (`MISSING_STORED_LUT_BIN`). RH and LH differ by up to 9.8 µs |
| 6a | Every bin passes the firmware's limits | **Mostly** | Charge ≤ 3.77 mC (limit 6.0), widths ≤ 100 µs, gaps ≥ 508 µs (≥ 150). But ten widths are 4.08–4.99 µs, under the 5 µs floor. **Bin 23 has no active pulse.** Bins 9, 12, 14, 15, 18, 24, 30 and 35 drop the two sharp spin pulses |
| 6b | A fixed-period fallback | **Not the workbench's fallback** | weighted020 uses `flat15` × 10. The 2026-09-06 controller handoff describes it as 15 µs pulses with dark gaps doubling from 0.5 ms. That is **255.65 ms for 10 pulses**; 6 pulses take 15.59 ms. Only six or fewer fit 30 ms. Confirm against the workbench's `pattern_commands()` before encoding it. **Superseded by D4 (§3a): the live fallback is upstream PiTrac's driver pattern** |
| 7 | Use the external I²S mic on PIO1 | **Wrong block** | PIO1 is the camera handshake. ARCHITECTURE plans the I²S mic on PIO0 SM1 |
| 8 | The safety-invariants table | **Consistent** | It matches `board.h` and `HANDOFF.md`: GPIO27, A7, slices 7B and 10A, the HPF polarity, A9, the Pi-present watchdog policy, CR-09 |

**The workbench model the firmware must reproduce** (`clock_model.program()`):

- Pulse k's rising edge comes at trailing edge + readiness + delay + k · 47.331 mm / v.
- The trailing edge is the ball's geometric full exit from a 30 mm slab, with its centre
  36.3 mm past the sheet centre.
- Speed is 72.67 mm divided by the geometric contact time.
- Disabled slots keep their time positions.
- A speed outside the LUT's declared domain, or a missing bin, uses the fallback.

---

## 2a. The owner's direction (2026-11-20): the first flash as soon as reasonable, at any speed

The speed is not needed until after the first flash.

**The workbench already models it this way.** Pulse 0 comes at trailing edge + readiness,
whatever the speed. The speed sets only pulses 1–9: their times (k · 47.331 mm / v) and the
bin's widths.

**What it changes:**

- **Speed is off the critical path.**
  - Snapshot the ch5/ch7 window at the trailing edge, then switch to BURST at once.
  - Refine the speed on the copy while pulse 0 goes out.
  - Pulse 1 is due 526 µs after pulse 0 at 90 m/s, and later at any slower speed. That is
    ample time for `refine()`.
- **Pulse 0's width cannot come from the bin.** The LUT's slot 0 runs from 4.1 to 14.0 µs,
  and from 9.6 to 14.0 µs at 60 m/s and above.
  - A fixed width of about 10 µs blurs a 90 m/s ball by 0.9 mm.
  - Alternatively, take a coarse speed from the comparator's transit word. The PIO delivers
    it at the falling edge, with no analysis.
  - **Decided (D8):** fixed at the width that gives a 100 m/s shot a sharp image, about
    9 µs.
- **Every bin must start with pulse 0.** Slot 0 is off in bins 9, 12 (RH only), 14, 15, 18,
  23, 24, 30 and 35. The workbench has to regenerate the LUT with slot 0 always on at the fixed
  width, then re-score.
- **The burst is fed in two stages.**
  - Pulse 0 is loaded when the shot arms.
  - The gap after it, and pulses 1–9, are pushed once the speed is known.
  - The PIO waits LOW in `pull` meanwhile. The first gap word must subtract the time already
    spent waiting, so pulse 1 lands at its scheduled time.
  - This changes the reviewed strobe-arm path: independent review.
- **What is left on the critical path:**
  - the time for the CPU to see the trailing edge (D1);
  - the beam quench and the camera trigger, both under 1 µs once the CPU acts;
  - **the live current readback's start-up**: ADC0 has to write 200 µs of baseline after the
    switch to BURST (198–200 µs on board 1). D2 now chooses how to treat that.

---

## 3. Decisions the owner must make

Each changes what gets built. **All eight were decided on 2026-11-20: §3a.** The table keeps
the options as they were offered.

| | Decision | Options | Recommendation |
|---|---|---|---|
| D1 | Where the armed hot path runs | (a) Core 0, with a bounded armed loop: no CLI output and no blocking commands while armed. (b) Core 1, as ARCHITECTURE planned. (c) A hardware-timed edge | Measure first (WP0). Then (a) if the loop's worst case is a few µs, else (b) |
| D2 | How to meet "as soon as reasonable" (§2a), given the live readback's start-up | (A) Switch to BURST at the trailing edge, after the ch5 snapshot. The ring is not slow to start: the baseline is ready 198–200 µs after the switch. Shortening PRE changes reviewed code, and the record must keep its 50-sample baseline minimum (`STROBE_LIVE_PRE_MIN_SAMPLES`; the 200 µs wait gives 76–77). The first flash comes about 0.2 ms after the switch, plus the detection latency, and the ADC5 speed is kept. (B) Switch to BURST at the **leading** edge, so the baseline is ready by the trailing edge (the pass takes at least ~0.6 ms at 90 m/s). The first flash comes tens of µs after the edge, but the schedule uses the comparator's speed: amplitude-biased by about ±10 %, which can close the 47.3 mm spacing to one ball diameter (42.7 mm). The ADC5 shape check and the mic are also lost during the pass. (C) A new mode sampling ch0 and ch5 together at 250 ksps each, running while armed. This keeps ADC5 and gives the earliest flash, but samples current every 4 µs, against the reviewed 2 µs rules: independent review | **(A).** The baseline time is already measured (WP0.2). With the design's 32 µs of detection on top, four whole-ball freezes fit CAM0's view at 100 m/s (7c.3). That holds while detection and the CPU take under 90 µs at 47.33 mm spacing, or 230 µs at 42.67 mm. Keep (B) and (C) in reserve |
| D3 | Bin 4 (4–5 m/s) | (a) Shed pulses to fit 30 ms: 3 pulses at 4 m/s, 4 at 5 m/s. (b) The fallback below 7 m/s | (a). Keep the 30 ms limit |
| D4 | The live fallback | (a) `flat15` × 6 (15.59 ms). (b) Another pattern within 30 ms. Re-score either in the workbench | (a) |
| D5 | Odd LUT bins (23, and those without the sharp pulses) | Ask the workbench side whether they are intended. The firmware refuses any bin that breaks its rules and uses the fallback | Refuse to fallback, and report |
| D6 | The microphone | The analog mic (ch7) cannot run during BURST, and at fast speeds the impact sound arrives after FIRE (Stand README §4.2). So it cannot gate the burst | Post-shot use only, then the I²S mic on PIO0 SM1 later |
| D7 | How the LUT reaches the board | (a) A compile-time table generated from `CONTROLLER.json` by a tool. (b) An upload over pi_link (frames ≤ 255 B, chunked like `UPD_DATA`) into flash config | (a) first: reviewable and host-tested. (b) later |
| D8 | Pulse 0's width (§2a) | (a) Fixed at about 10 µs. (b) From the comparator's coarse speed | (a), with the workbench's LUT regenerated so slot 0 is always on at that width |

### 3a. Decided by the owner, 2026-11-20

| | Decision | What it means for the work |
|---|---|---|
| D1 | **Measure, then decide.** WP0.1 measures core 0's worst-case loop period while armed. Core 0 if it is under about 20 µs with CLI output and blocking commands held off; otherwise core 1 | The budget from 7c.3: detection and the CPU must take under 90 µs for four freezes at 100 m/s with 47.33 mm spacing |
| D2 | **(A): switch to BURST at the trailing edge**, after the ch5/ch7 snapshot | The first flash comes about 0.2 ms after the edge, plus detection. The ADC5 speed and the 2 µs current sampling are kept |
| D3 | **Watch the first 30 ms; later pulses fire unwatched.** The live span limit rises from 30 ms to 150 ms, which covers upstream's 145 ms putter pattern | **A change to a reviewed live-strobe limit, by the owner's decision: independent review in WP5.** The readback, its 2 µs sampling and its stop rules apply to the first 30 ms. The 6 mC per burst, the booking and the pacing count every pulse. A bad reading still ends live mode. The hardware still caps each pulse at 137 µs. No bin needs shedding: bin 4 spans 71.1 ms |
| D4 | **The live fallback is upstream PiTrac's driver pattern:** `kStrobePulseVectorDriver = [0.7, 1.8, 3.0, 2.2, 3.0, 7.1, 4.0, 0]` ms (PiTracLM/PiTrac `main`, `Software/web-server/configurations.json`) | Each entry is a pulse, then that wait, start to start (`pulse_strobe.cpp`, `BuildPulseTrain`). So 8 pulses at 0, 0.7, 2.5, 5.5, 7.7, 10.7, 17.8 and 21.8 ms: 21.8 ms in all. Upstream's width is 1 bit at 115200 baud, about 8.7 µs; here it is D8's width. Upstream's Pi software already decodes this spacing. The putter pattern, `[5.0, 30.0, 30.0, 30.0, 50.0, 0]` (145 ms), is allowed by D3. When to use it is open: upstream selects it by club, on the Pi |
| D5 | **The workbench regenerates the table under the firmware's rules** | Widths 5–100 µs; gaps ≥ 150 µs; ≤ 6 mC; span ≤ 150 ms (D3); slot 0 always on at D8's width; extended to 100 m/s (it stops at 90 m/s, so 90–100 m/s goes to the fallback today). Then re-score. The firmware still refuses any bin that breaks a rule, uses the fallback and reports it |
| D6 | **The analog mic is for after the shot only.** The I²S mic on PIO0 SM1 later | Under D2 (A) the ch7 record ends at the trailing edge, so it holds the impact sound only below roughly 75–90 m/s |
| D7 | **The table is compiled in first.** Upload over pi_link later | `tools/lut_from_controller.py` (WP1.3). The detected shot therefore uses the table's spacing, 47.331 mm. `STROBE_FREEZE_SPACING_UM` (42.67 mm) stays for `cam shot` test bursts |
| D8 | **Pulse 0's width is fixed at what gives a 100 m/s shot a sharp image** | The workbench's sharp rule for a driver is a spin blur of 3.5 px. At CAM0's ~3.5 px/mm, motion alone allows 10 µs. The workbench's own 89 m/s bin uses 10.1 µs, about 9 µs scaled to 100 m/s. The workbench computes the exact value when it regenerates the table (D5). Estimate: 9 µs |

---

## 4. Work packages, in order

Every image follows HANDOFF.md: "reflash first" with stamp, size and SHA256; host tests; and an
independent review wherever strobe, beam, power or detection behaviour changes.

### WP0 — Measure, and change no behaviour

1. **Superloop latency:**
   - add a counter for the longest and typical superloop period, printed by `stat`, and
     whether a blocking command was running;
   - measure it idle, with pi_link traffic, and during CLI output;
   - it decides D1: core 0 if its armed worst case is under about 20 µs.
2. **Live BURST start-up: done from the records.** Every live firing prints
   `ring: first sample +N us, 100 ready +M us`. On board 1 (6c, 2026-10-12 and 13): the first
   sample at +2 to +5 µs (once +38 µs, a late poll), and `100 ready` at **+198 to +200 µs**.
3. **Comparator chatter:**
   - from the Phase 3/4 pass logs (`fragments`, `DQ_CHATTER`), find the longest gap inside
     one ball's pass;
   - that sets the de-chatter window. The handoff's 12–15 µs is a guess.

### WP1 — Host-only plumbing, not wired to anything that fires

1. **`strobe_profile_t`:** per-pulse widths, gaps and a count. Add an encoder alongside
   `strobe_encode()`; the uniform burst becomes the special case.
   - Round each rising edge's absolute time to the µs, not each gap, so error does not
     accumulate.
   - Skipped slots keep their time positions.
   - Never encode a width of 0, which is the PIO's end sentinel.
2. **Profile validator:** width 5–100 µs, gap ≥ 150 µs, charge ≤ 6.0 mC at the clamp-limited
   width, span ≤ 150 ms (D3; `STROBE_LIVE_SPAN_MAX_US` stays 30 ms until WP5's review). The
   other live rules are unchanged.
3. **LUT:**
   - `tools/lut_from_controller.py` reads `CONTROLLER.json` and writes a C table: per hand,
     per bin, 10 widths in µs, plus spacing, readiness, delay and fallback, with a source
     SHA-256;
   - it rejects any bin the validator would reject, and lists them;
   - in firmware, lookup is bin = ⌊v⌋, missing to the fallback, as the workbench does.
4. **Schedule:** pulse 0 at a fixed latency from the reference event (§2a); then speed → bin →
   pulses 1–9, pushed as a second stage, with the PIO's wait subtracted from the first gap.
   - First delay = (36.3 mm − x_ref) / v + readiness + delay + the first active slot's offset.
     x_ref is where the ball centre is at the firmware's reference event (WP4).
   - No shedding: under D3 every bin fits 150 ms. Bin 4 spans 71.1 ms.
5. **Host tests:**
   - all 134 bins, through the encoder against the PIO cycle maths;
   - skipped-slot bins and the fallback;
   - that the first-delay arithmetic holds for any analysis time;
   - the A9 ordering, as `shot_timing` cases in the existing harness.

### WP2 — A fast trailing-edge reference for the shot path

1. **Keep the coalescer** for bench logging (`detect`, `detect stats`).
2. **Add a shot-mode reference event:** a comparator fall after a transit of at least
   `DETECT_MIN_TRANSIT_US`, followed by a quiet window sized from WP0.3.
3. **Anchor it** within the bound D1 sets:
   - (a) a bounded poll; or
   - (b) the PIO pushing the LOW interval or raising an IRQ on the fall, so the edge is
     measured rather than inferred. `detect.h` already describes this option.
4. **Snapshot the ch5 (and ch7) window** from the ring at the reference event. Run `refine()`
   on the copy, so the switch to BURST can start at once and the analysis overlaps the PRE fill
   and pulse 0. Under D2 (B) the switch happens at the leading edge instead, and there is no
   ch5 to copy.

### WP3 — A dry detected shot on board 1: beam, detect, cameras and a dry burst; no current

1. **`shot_arm()` gets a CLI command.**
2. **The sequence:**
   - ARMED → TRIGGERED: `beam_enable(false)`, `detect_arm(false)`, the ch5/ch7 snapshot;
   - ANALYSING: speed, bin, profile;
   - CAM_WAIT: `camera_start` with the computed first delay, and a **dry** gated multi-width
     burst;
   - LOGGING: the full record;
   - back to IDLE. Re-arming waits for the demodulator and HPF to settle after the beam
     comes back.
3. **Bench section to write:** "BENCH_P9" or a new 7d, with a logic analyser on GPIO46, 31, 10,
   8/9 and 25.
   - Pass criteria: the quench time, the trigger time, the multi-width train's widths and
     edges against the plan, and the first-edge time against the computed schedule.
   - Ball drops or ramp passes.

### WP4 — Calibrate the speed and the reference position

1. **The Phase 4 experiment:**
   - two or more known speeds with an independent reference (photogates, or calibrated video);
   - fit `l_eff_fwhm` for the ADC5 50 % width (modelled 36–41 mm);
   - fit x_ref, where the ball centre is at the reference event.
2. **Feed the measured readiness, fallback and spacing back into the workbench** and re-score
   weighted020 (D2, D4).
   - The September controller study's declared latencies were 0, 25, 50, 100, 250, 500 and
     1000 µs.

### WP5 — The live detected shot

**Safety-critical: independent review is mandatory.**

1. **A non-blocking live readback:** `strobe_run()`'s live sequence (ring-ready wait, enable,
   freeze, coverage proof, analysis) as states the shot path can step. `strobe_run()` yields,
   and the firing path may not.
   - **Under D3** it watches the first 30 ms of the burst. Later pulses are booked and
     counted, not watched.
   - `STROBE_LIVE_SPAN_MAX_US` rises to 150 ms only here, under the independent review.
   - The camera's exposure must span the burst, up to 150 ms, as upstream's does for
     putting.
2. **Replace `STROBE_REFUSE_GATED_LIVE`** with an admission for detected shots only.
   - It keeps every existing live check: the rail, faults, the pulse limit, A7, live mode and
     its gate, the session cap, the staircase, the interval and budget, the Pi-present policy,
     beam off and detect disarmed.
   - It adds a proved ARMED → BURST transition.
   - Owner decision first.
3. **The bench:**
   - board 1, J3 on, following the 6c staircase discipline;
   - per-pulse current checked at 2 µs sampling;
   - GPIO27 low throughout.

### WP6 — The shot report to the Pi

1. **A pi_link shot-report message:** under 255 B for 10 pulses.
   - Fields: sequence, hand, ADC transit, peak, the saturated flag, v, bin, fallback reason,
     `t_cam`, each pulse's scheduled rising edge and width, each pulse's measured peak current.
2. **A pulse on `PIN_IRQ_OUT` (GPIO3)**, and `pitrac-link` support on the Pi.
3. **The Pi must already have both cameras streaming in slave mode** before the board arms
   (the 7c tools).

---

## 5. What does not change

- **The live limits:**
  - 6.0 mC per burst;
  - 100 µs software maximum width;
  - 150 µs minimum gap;
  - the readback's **30 ms watched window**. The span limit itself rises to 150 ms under D3,
    by the owner's decision, in WP5 under independent review;
  - **2 µs readback sampling**;
  - the staircase, the pacing (100 ms, 30 mC per 10 s), the stop currents and the session
    cap.
- **The hardware rules:**
  - GPIO27 stays 0;
  - GPIO12 and GPIO15 stay SIO;
  - the A9 ordering;
  - the Pi-present watchdog policy.
- **Never raise a live-strobe limit to make a LUT bin fit.** D3 is the owner's decision, made
  for slow shots and the putter pattern, and it goes through review like any other change.

---

## 6. The numbers behind §2

**The weighted020 LUT** (`CONTROLLER.json`; RH shown; LH has the same bins):

| Bin, m/s | Active pulses | Widths, µs | Span at the bin's floor | Charge |
|---|---:|---|---:|---:|
| 4 | 7 | 10.9, 11.6, 53.0, 63.0, 78.2, 100, 100 | **71.1 ms** | 3.75 mC |
| 9 | 4 | 0, 0, 30.6, 38.4, 51.4, 100 | 15.9 ms | 1.98 mC |
| 10 | 6 | 13.1, 14.2, 47.6, 57.4, 74.0, 100 | 23.8 ms | 2.76 mC |
| 20 | 6 | 7.6, 7.4, 31.8, 40.1, 53.1, 55.2 | 11.9 ms | 1.76 mC |
| 75 | 6 | 11.4, 11.7, 7.3, 8.8, 10.8, 13.7 | 3.2 ms | 0.57 mC |

**The bump width.** Backscatter is modelled as proportional to the ball's projected chord inside
the sheet. This is the ball-sized bump the ADC5 50 % measurement sees:

| Sheet | Width at 50 % | at 20 % | at 5 % | Support |
|---|---:|---:|---:|---:|
| Top-hat, 30 mm | 36.2 mm | 53.9 mm | 65.5 mm | 72.6 mm |
| Gaussian, 30 mm FWHM | 41.1 mm | 60.9 mm | 80.9 mm | — |
| Top-hat, 3 mm | 36.8 mm | 41.5 mm | 44.0 mm | 45.6 mm |

- **The 50 % width barely depends on the sheet**, which is why ADC5 is the speed path.
- **The comparator's width depends on where its threshold sits**, which is why it is not.
- **The trailing reference moves with it:**
  - the ADC5 falling 50 % crossing comes about 18–21 mm past the sheet centre;
  - a comparator fall at 5–20 % of peak comes about 27–40 mm past it;
  - the workbench's trailing edge is at 36.3 mm.
