// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// shot.h -- the firing sequencer. One shot, start to finish.
//
// WHY THIS MODULE EXISTS
//
// Phases 4, 6 and 7 all need the same sequence:
//
//   comparator edge -> ADC refinement (ch5) + mic analysis (ch7)
//                   -> camera handshake -> strobe burst -> log
//
// That belongs to none of the other modules. detect.c is the edge timer,
// power_fsm.c is power, cli.c is the operator interface. With nowhere to live,
// it would have leaked into cli.c one command at a time.
//
// STATUS (Checkpoint 3, DRY + WP5 LIVE):
//   - TEST shots (`cam shot`, `cam trig`; BENCH_P5_P7_MIC_CAMERA.md 7a/7b) run
//     the camera handshake in PIO1 (camera.h) and a DRY camera-gated burst in
//     PIO0 (strobe_gated_arm()). A camera timeout latches FAULT_CAM_TIMEOUT
//     and proves the strobe gate stayed closed.
//   - DETECTED shots (`shot arm`, `shot arm live`, `shot disarm|last|cfg`) arm
//     the HPF (configurable via `shot cfg hpf track|hold`, default `HPF_TRACK`
//     to eliminate ~15-17 s HOLD leakage drift disarms) and 4-ch ADC_MODE_ARMED
//     ({5V_IN, TIA, DETECT, MIC} @ 125 ksps/ch, keeping +5V_IN fresh) and
//     trigger directly from a pure-C11 software Schmitt-trigger FSM on
//     incremental ch5 DMA samples (Option B, retiring U15 / PIO2 SM0 from the
//     detected-shot path while remaining mutually exclusive with bench
//     `detect arm`). Plain `shot arm` stays strictly DRY ONLY (refused while
//     live strobe mode is armed); explicit `shot arm live` enters monitored
//     HPF_TRACK baseline settling (`SHOT_SETTLING`), then fires a two-phase
//     live burst (first 28 ms watched on ADC0 in `ADC_MODE_BURST` with
//     hardware-bounded IDLE handoff, optional unwatched tail up to 150 ms
//     authorized only after Phase A passes `STROBE_VERDICT_OK` and
//     schedule-matched load proof).
//   - A saturated detected shot defaults (`shot cfg clip fallback`) to the
//     fixed upstream driver fallback with zero speed-based deadline. Optional
//     `hybrid` / `estimate` modes may select a derated 4:1 profile while
//     preserving `DQ_SATURATED`, zero certified bounds, `LINK_SHOT_F_UNCERTAIN`,
//     and conservative `delay_us = 0`.
//   - Every state that waits has a deadline (audit SHOT-01).
//
// ---------------------------------------------------------------------------
// THE ORDERING CONSTRAINT THIS MODULE OWNS (ARCHITECTURE.md A9)
//
// The ADC ring is ONE resource with mode-scoped contents. Entering BURST
// restarts it and changes the stride, so every ch5 and ch7 sample already
// captured becomes UNREADABLE -- not stale, unreadable.
//
// Any required snapshot MUST be copied to static BSS BEFORE leaving ARMED.
// Normal optical mic diagnostics use that copy at publication. Fast SHORT
// takes no snapshot and uses only the already observed Schmitt event; its
// speed estimate has no certified interval. Test shots never touch ADC mode.
// ---------------------------------------------------------------------------

#ifndef PITRAC_SHOT_H
#define PITRAC_SHOT_H

#include <stdbool.h>
#include <stdint.h>

#include "adc_engine.h"
#include "cam_plan.h"
#include "camera.h"
#include "detect_shot.h"
#include "strobe.h"
#include "strobe_profile.h"

// Minimum service-polled PIN_IRQ_OUT high deadline (us). Driven and cleared by
// shot_step() polling (not a hardware-timed exact 1000 us pulse); dropped
// immediately if live Pi 3V3 sense or rails are lost.
#define SHOT_IRQ_PULSE_US         1000u
#define SHOT_CAM_TIMEOUT_DEFAULT  4000u   // default camera strobe wait timeout (us; Mira220 handshake ~0.23 us)
#define SHOT_LIVE_CAM_BUDGET_MARGIN_US 1000u // live BURST launch headroom margin for max_cam clamp (us)

// 1.87 (FW-4): Calibrated optical Schmitt-to-FWHM speed multiplier and fast-trigger
// bypass window for SHORT multi-frame PIV optical shots (skips ARMED snapshot and
// FWHM refinement, starting the 200 us ADC0 safety baseline immediately).
#define SHOT_CMP_K_SCHMITT        1.584f
#define SHOT_FAST_CMP_MIN_US       350u
#define SHOT_FAST_CMP_MAX_US      3000u
#define SHOT_FAST_V_MIN_MPS       10.0f
#define SHOT_FAST_V_MAX_MPS       80.0f

// Clipped-flank strobe planning policy (runtime-only; mutable only in SHOT_IDLE).
typedef enum {
    SHOT_CLIP_FALLBACK = 0, // always safe D4/D8 upstream driver fallback on DQ_SATURATED (default)
    SHOT_CLIP_HYBRID,       // derated 4:1 plan when speed_valid && clip_frac <= clip_max_pct, else fallback
    SHOT_CLIP_ESTIMATE,     // derated 4:1 plan whenever 4:1 fit passes quality gates (speed_valid)
    SHOT_CLIP__COUNT
} shot_clip_mode_t;

#define SHOT_CLIP_MAX_PCT_DEFAULT     100u // 1.00x FWHM max clip fraction in hybrid mode
#define SHOT_CLIP_MAX_PCT_LIMIT       200u // 0..200%
#define SHOT_CLIP_DERATE_PCT_DEFAULT    8u // 8% downward speed derate on clipped plans
#define SHOT_CLIP_DERATE_PCT_LIMIT     30u // 0..30%

const char *shot_clip_mode_name(shot_clip_mode_t m);

// 1.72-B / 1.74: ch7 acoustic trigger policy (runtime-only; opt-in).
typedef enum {
    SHOT_MIC_OFF = 0,       // ch7 diagnostic scoring and acoustic backup disabled (OPTICAL_ONLY)
    SHOT_MIC_LOG,           // post-shot diagnostic onset logging only (default; OPTICAL_MIC_LOG)
    SHOT_MIC_BACKUP,        // streaming ch7 onset + grace countdown with optical priority
    SHOT_MIC_ONLY,          // 1.74: explicit opt-in beam-off acoustic-only trigger (DRY & LIVE)
    SHOT_MIC__COUNT
} shot_mic_mode_t;

typedef enum {
    SHOT_MIC_PAT_DRIVER = 0,// upstream 8-pulse driver (21.8 ms, 10 us, 0.72 mC)
    SHOT_MIC_PAT_IRON,      // aperiodic 5-pulse mixed @ 35 m/s (7.7 ms, 1.125 mC)
    SHOT_MIC_PAT_WEDGE,     // aperiodic 5-pulse mixed @ 20 m/s (13.4 ms, 1.125 mC)
    SHOT_MIC_PAT_SHORT,     // aperiodic 5-pulse short @ 20 m/s (13.4 ms, 0.45 mC)
    SHOT_MIC_PAT_MIXED,     // aperiodic 5-pulse mixed @ 35 m/s (7.7 ms, 1.125 mC)
    SHOT_MIC_PAT_PUTTER,    // slow-movie PIV putter (11+1 BG x 15 us) or legacy 6-pulse putter
    SHOT_MIC_PAT_CUSTOM,    // 1.73: explicit validated custom strobe_profile_t
    SHOT_MIC_PAT__COUNT
} shot_mic_backup_pat_t;

// 1.85 (FW-1): Acoustic trigger detector selector for SHOT_MIC_ONLY.
typedef enum {
    SHOT_MIC_DET_AUTO = 0,    // STALTA when mic_backup_pat == SHOT_MIC_PAT_PUTTER, else TRACKER
    SHOT_MIC_DET_TRACKER = 1, // quiet-RMS rise FSM (detect_mic_tracker)
    SHOT_MIC_DET_STALTA  = 2, // causal STA/LTA + min_dev live trigger (detect_mic_stalta)
    SHOT_MIC_DET__COUNT
} shot_mic_det_t;

#define SHOT_MIC_GRACE_MIN_US          200u
#define SHOT_MIC_GRACE_MAX_US        25000u // strictly < 30.72 ms ARMED snapshot depth
#define SHOT_MIC_GRACE_DRIVER_US      4500u // 1.73 reference club preset: Driver
#define SHOT_MIC_GRACE_IRON_US        6500u // 1.73 reference club preset: Iron
#define SHOT_MIC_GRACE_WEDGE_US       8500u // 1.73 reference club preset: Wedge
#define SHOT_MIC_WARMUP_MAX_US     2000000u // 1.74: bounded mic warmup readiness ceiling (2.0 s)
#define SHOT_MIC_ONLY_SNAP_GROUPS     1024u // 1.74: 8.192 ms ch7 snapshot preserved pre-BURST (A9)

// 1.74: Extended per-attempt trigger, profile, fallback, and timing-origin enums
// (exact wire values frozen in INTERFACE_CONTRACT_v1.74.md).
typedef enum {
    SHOT_TRIG_SRC_NONE = 0,
    SHOT_TRIG_SRC_OPTICAL = 1,
    SHOT_TRIG_SRC_MIC_BACKUP = 2,
    SHOT_TRIG_SRC_MIC_ONLY = 3,
    SHOT_TRIG_SRC_PROBE = 4,
    SHOT_TRIG_SRC_TEST = 5,
} shot_trig_source_t;

typedef enum {
    SHOT_MIC_DEC_NONE = 0,
    SHOT_MIC_DEC_OFF = 1,
    SHOT_MIC_DEC_DIAG_LOG_ONLY = 2,
    SHOT_MIC_DEC_OPTICAL_BEFORE_GRACE = 3,
    SHOT_MIC_DEC_OPTICAL_IN_GRACE = 4,
    SHOT_MIC_DEC_BACKUP_GRACE_EXPIRED = 5,
    SHOT_MIC_DEC_MIC_ONLY_TRIGGERED = 6,
    SHOT_MIC_DEC_NOT_READY = 7,
    SHOT_MIC_DEC_OVERRUN_CANCELLED = 8,
    SHOT_MIC_DEC_SLOW_REJECTED = 9,
    SHOT_MIC_DEC_CONV_ERR_REJECTED = 10,
    SHOT_MIC_DEC_NO_ONSET = 11,
} shot_mic_decision_t;

typedef enum {
    SHOT_PROF_REQ_LUT = 0,
    SHOT_PROF_REQ_SHORT = 1,
    SHOT_PROF_REQ_MIXED = 2,
    SHOT_PROF_REQ_UPSTREAM_DRIVER = 3,
    SHOT_PROF_REQ_UPSTREAM_PUTTER = 4,
    SHOT_PROF_REQ_CUSTOM = 5,
    SHOT_PROF_REQ_MIC_DRIVER = 6,
    SHOT_PROF_REQ_MIC_IRON = 7,
    SHOT_PROF_REQ_MIC_WEDGE = 8,
    SHOT_PROF_REQ_MIC_SHORT = 9,
    SHOT_PROF_REQ_MIC_MIXED = 10,
    SHOT_PROF_REQ_MIC_PUTTER = 11,
    SHOT_PROF_REQ_MIC_CUSTOM = 12,
    SHOT_PROF_REQ_PROBE = 13,
    SHOT_PROF_REQ_TEST = 14,
    SHOT_PROF_REQ_NONE = 0xFFu,
} shot_prof_req_t;

typedef enum {
    SHOT_PROF_EXEC_NONE = 0,
    SHOT_PROF_EXEC_LUT = 1,
    SHOT_PROF_EXEC_SHORT = 2,
    SHOT_PROF_EXEC_MIXED = 3,
    SHOT_PROF_EXEC_UPSTREAM_DRIVER = 4,
    SHOT_PROF_EXEC_UPSTREAM_PUTTER = 5,
    SHOT_PROF_EXEC_CUSTOM = 6,
    SHOT_PROF_EXEC_PROBE = 7,
    SHOT_PROF_EXEC_TEST = 8,
} shot_prof_exec_t;

typedef enum {
    SHOT_FB_NONE = 0,
    SHOT_FB_LUT_MISSING_BIN = 1,
    SHOT_FB_LUT_FLAGGED_BIN = 2,
    SHOT_FB_SPEED_INVALID = 3,
    SHOT_FB_INTERVAL_UNCERTAIN = 4,
    SHOT_FB_SATURATED_CLIP = 5,
    SHOT_FB_SAT_HISTORY_UNKNOWN = 6,
    SHOT_FB_WINDOW_CLIP_PUTTER = 7,
    SHOT_FB_MIC_BACKUP_GRACE = 8,
    SHOT_FB_DELIBERATE_UPSTREAM = 9,
    SHOT_FB_CUSTOM_REFUSED = 10,
} shot_fallback_reason_t;

typedef enum {
    SHOT_DELAY_REF_NONE = 0,
    SHOT_DELAY_REF_OPTICAL_FALL = 1,
    SHOT_DELAY_REF_MIC_ONSET = 2,
    SHOT_DELAY_REF_TEST_OR_PROBE = 3,
} shot_delay_ref_t;

typedef enum {
    SHOT_SPEED_Q_UNAVAILABLE = 0,
    SHOT_SPEED_Q_CERTIFIED_OPTICAL = 1,
    SHOT_SPEED_Q_UNCERTAIN_INTERVAL = 2,
    SHOT_SPEED_Q_CLIPPED_ESTIMATE = 3,
    SHOT_SPEED_Q_NA_NON_OPTICAL = 4,
} shot_speed_qual_t;

const char *shot_prof_req_name(uint8_t p);
const char *shot_prof_exec_name(uint8_t p);
const char *shot_fallback_reason_name(uint8_t r);
const char *shot_sat_history_name(uint8_t h);
const char *shot_trig_source_name(uint8_t s);

const char *shot_mic_mode_name(shot_mic_mode_t m);
const char *shot_mic_backup_pat_name(shot_mic_backup_pat_t p);
const char *shot_mic_det_name(shot_mic_det_t d);
shot_mic_det_t shot_mic_det_effective(void);

// 1.72-D: Hardware-synced dark-garage P6 stereo ready-probe (`shot probe`)
// and idle ch7 tap-to-wake counter.
#define SHOT_PROBE_WIDTH_MIN_US          5u // matches STROBE_MIN_WIDTH_US
#define SHOT_PROBE_WIDTH_DEFAULT_US     10u // 0.09 mC @ 9 A
#define SHOT_PROBE_WIDTH_MAX_US         15u // hard probe width cap (<= 0.135 mC)
#define SHOT_PROBE_MIN_INTERVAL_MS    1500u // firmware rate limit (>= 1.5 s)
#define SHOT_PROBE_CAM_HOLD_US        1500u // 1.5 ms slave shutter exposure window

#define SHOT_MIC_TAP_MIN_DEV_DEFAULT    80u // 1.73 idle mat-tap / ball-drop threshold (codes; 12..2000)
#define SHOT_MIC_TAP_SNR_DEFAULT         8u // quiet RMS multiplier (3..32)
#define SHOT_MIC_TAP_RISE_MAX_US      1000u // < 1 ms sharp tap rise bound (100..20000)
#define SHOT_MIC_TAP_DEBOUNCE_MS       500u // 500 ms tap debounce (50..5000)

typedef enum {
    SHOT_PROBE_OK = 0,
    SHOT_PROBE_ERR_WIDTH,        // width_us outside [5, 15] us
    SHOT_PROBE_ERR_STATE,        // shot_state() != SHOT_IDLE
    SHOT_PROBE_ERR_RATE_LIMIT,   // < SHOT_PROBE_MIN_INTERVAL_MS since previous probe
    SHOT_PROBE_ERR_RAIL,         // rails not ready
    SHOT_PROBE_ERR_FAULT,        // fault latched
    SHOT_PROBE_ERR_CAM_BUSY,     // camera busy or trigger high
    SHOT_PROBE_ERR_ADC_OWNED,    // bench capture or bench detect owns ADC
    SHOT_PROBE_ERR_STROBE,       // strobe_live_shot_may_arm() refused (not live/calibrated)
    SHOT_PROBE_ERR_BURST_BEGIN,  // strobe_live_burst_begin() failed
} shot_probe_err_t;

const char *shot_probe_err_text(shot_probe_err_t e);

typedef struct {
    uint32_t seq;            // monotonic count of idle ch7 mat-tap / ball-drop events
    uint32_t last_tap_ms;    // boot timestamp (ms) of most recent tap (0 if seq == 0)
    uint16_t last_peak_dev;  // peak deviation of most recent tap (codes)
    uint16_t baseline;       // current idle ch7 quiet DC mean (codes)
    uint16_t quiet_rms_x16;  // current idle ch7 quiet RMS * 16 (Q4)
    uint16_t thr_peak;       // current idle tap peak threshold (codes)
    bool     ready;          // true once 16 ms idle ch7 warmup completed
} shot_mic_tap_t;

typedef struct {
    bool     ready;          // true once 16 ms armed ch7 warmup completed
    bool     grace_active;   // true while waiting out grace_us for optical trigger
    uint16_t baseline;       // current/last armed ch7 quiet DC mean (codes)
    uint16_t quiet_rms_x16;  // current/last armed ch7 quiet RMS * 16 (Q4)
    uint16_t thr_peak;       // active peak threshold (codes)
    uint16_t thr_pre;        // active pre-onset threshold (codes)
    uint16_t last_peak_dev;  // peak deviation of most recent accepted onset (codes)
    uint16_t max_dev;        // max |v - baseline| over valid ch7 samples after ready==true in SHOT_MIC_BACKUP/ONLY (reset on new arm, retained across shot end & disarm)
    uint32_t onsets;         // qualifying sharp transients observed in armed session
    uint32_t slow_rejected;  // slow ramps rejected (> rise_max_us) in armed session
} shot_mic_diag_t;

typedef struct {
    float                 x_ref_mm;       // calibrated reference x (mm past sheet center)
    uint32_t              quiet_us;       // detect_shot quiet window (us)
    uint32_t              min_transit_us; // detect_shot min active pulse duration (us)
    strobe_hand_t         hand;           // STROBE_HAND_RH or STROBE_HAND_LH
    strobe_pattern_mode_t pattern_mode;   // STROBE_PAT_LUT .. STROBE_PAT_CUSTOM
    uint32_t              cam_timeout_us; // runtime-only: camera handshake wait timeout (us)
    uint16_t              thr_high_delta; // runtime-only: Schmitt rising delta above base (codes)
    uint16_t              thr_low_delta;  // runtime-only: Schmitt falling delta above base (codes)
    hpf_mode_t            armed_hpf_mode; // runtime-only: HPF mode while SHOT_ARMED (default HPF_TRACK)
    shot_clip_mode_t      clip_mode;      // runtime-only: clipped-shot planning policy (default FALLBACK)
    uint16_t              clip_max_pct;   // runtime-only: hybrid max clip fraction in % FWHM (0..200)
    uint8_t               clip_derate_pct;// runtime-only: downward speed derate in % (0..30)
    bool                  mic_diag;       // runtime-only: true when mic_mode != SHOT_MIC_OFF (default true)
    shot_mic_mode_t       mic_mode;       // runtime-only: off / log (default) / backup
    shot_mic_backup_pat_t mic_backup_pat; // runtime-only: fallback pattern in SHOT_MIC_BACKUP
    uint32_t              mic_grace_us;   // runtime-only: grace countdown (200..25000 us)
    uint16_t              mic_min_dev;    // runtime-only: onset min deviation floor (12..2000 codes)
    uint16_t              mic_rise_max_us;// runtime-only: max pre->peak rise time (100..20000 us)
    uint8_t               mic_snr_mult;   // runtime-only: SNR multiplier over quiet RMS (3..32)
    bool                  fast_trigger;   // 1.87 (FW-4) runtime-only: fast optical SHORT bypass (default true)
    strobe_profile_t      custom;         // explicit profile when pattern_mode == CUSTOM
} shot_cfg_t;

typedef struct {
    uint32_t              cam_timeout_us;
    uint16_t              thr_high_delta;
    uint16_t              thr_low_delta;
    hpf_mode_t            armed_hpf_mode;
    shot_clip_mode_t      clip_mode;
    uint16_t              clip_max_pct;
    uint8_t               clip_derate_pct;
    bool                  mic_diag;
    shot_mic_mode_t       mic_mode;
    shot_mic_backup_pat_t mic_backup_pat;
    uint32_t              mic_grace_us;
    uint16_t              mic_min_dev;
    uint16_t              mic_rise_max_us;
    uint8_t               mic_snr_mult;
    bool                  fast_trigger;
} shot_runtime_cfg_t;

void shot_cfg_default(shot_cfg_t *out);
const shot_cfg_t *shot_cfg(void);
void shot_get_runtime_cfg(shot_runtime_cfg_t *out);
void shot_set_runtime_cfg(const shot_runtime_cfg_t *rt);
void shot_apply_runtime_cfg(shot_cfg_t *dst, const shot_runtime_cfg_t *rt);
void shot_set_runtime_options(uint16_t high, uint16_t low, uint32_t timeout_us);
bool shot_set_cfg_checked(const shot_cfg_t *cfg);
void shot_set_cfg(const shot_cfg_t *cfg);
// 1.74 (Rev 07): Flash-restore entry point called by config_store.c cfg_apply_shot().
// Refuses to silently activate an empty CUSTOM mode across reboot; latches
// shot_custom_restore_blocked() until a valid custom profile is loaded or
// another valid pattern mode is explicitly selected.
void shot_restore_cfg(const shot_cfg_t *cfg);
bool shot_custom_restore_blocked(void);

// F7/F8: Monitored post-beam-on optical baseline settling criteria in HPF_TRACK
// before live `shot arm live` enters SHOT_ARMED and asserts READY. Because the
// board HPF has tau = 0.653 s (cli.c:69-79), exiting on 16 codes/20 ms (800
// codes/s) exited prematurely at ~470 codes. Requiring 250 ms minimum dwell,
// 100 ms probe spacing, <= 6 codes/100 ms (<= 60 codes/s -> residual ~39 codes
// on tau=0.653 s), 3 consecutive flat intervals (300 ms), and total 300 ms span
// <= 12 codes converges cleanly to residual < 25 codes in ~2.4-3.1 s while
// rejecting non-monotonic post-strobe bounces. The 10.0 s hard cap (raised from
// 5.0 s in 1.70) gives a golfer ample time to settle/address the ball after
// arming without timing out. (In 1.70, DSHOT_ADC_DRIFT_FAULT is gated strictly
// to HPF_HOLD.)
#define SHOT_LIVE_SETTLE_MIN_US          250000u   // 250 ms minimum dwell in HPF_TRACK
#define SHOT_LIVE_SETTLE_US              SHOT_LIVE_SETTLE_MIN_US
#define SHOT_LIVE_SETTLE_STEP_US         100000u   // 100 ms spacing between baseline probes
#define SHOT_LIVE_SETTLE_WIN_SAMPLES        256u   // 2.048 ms @ 125 ksps ch5 window (static BSS)
#define SHOT_LIVE_SETTLE_MAX_DRIFT_CODES      6u   // max |mean_k - mean_{k-1}| across 100 ms (<= 60 codes/s)
#define SHOT_LIVE_SETTLE_MAX_SPAN_CODES      12u   // max excursion across the 300 ms flat run
#define SHOT_LIVE_SETTLE_MAX_P2P_CODES       64u   // max peak-to-peak excursion within 2.048 ms
#define SHOT_LIVE_SETTLE_REQ_CONSEC           3u   // 3 consecutive stable 100 ms intervals (300 ms flat)
#define SHOT_SETTLE_CONSEC_MAX                8u   // max configurable settle_consec (1..8)
#define SHOT_LIVE_SETTLE_MAX_US        10000000u   // 10.0 s (> 15.3 * tau) hard settle timeout

// 1.78 (Task 2): Maximum Schmitt pulse transit width (us) for immediate
// ARMED -> BURST overlap in step_triggered() so the 200 us 500 ksps ADC0
// baseline fill runs concurrently with refine + mic + plan (D2(A)).
// This is not a speed cutoff: Schmitt width depends on amplitude too.
// Longer events stay in 4-ch ADC_MODE_ARMED through any pre-fire dwell.
// If an early BURST needs DWELL_FOR_BUDGET, step_analysing() aborts it
// and requires a +5V_IN refresh for re-entry.
#define SHOT_LIVE_BURST_OVERLAP_MAX_CMP_US 2500u

// 1.73: Runtime-only prototyping parameters (static BSS in shot.c, zero flash
// schema change, zero stack growth in cfg_apply_shot(), mutable only in
// SHOT_IDLE, preserved across `cfg default -> cfg save`, reset via `default`).
typedef struct {
    // Optical geometry, timing, settling, and interval-check
    float    x_exit_mm;        // 0.0..150.0 mm, def 36.3
    uint32_t lut_delay_us;     // 0..5000 us, def STROBE_LUT_DELAY_US (0)
    uint32_t settle_min_ms;    // 50..5000 ms, def 250
    uint32_t settle_max_ms;    // 1000..30000 ms, def 10000
    uint16_t settle_drift;     // 1..200 codes, def 6
    uint16_t settle_span;      // 2..400 codes, def 12
    uint16_t settle_p2p;       // 8..1000 codes, def 64
    uint8_t  settle_consec;    // 1..8 intervals, def 3
    uint16_t iv_wdiff_us;      // 0..50 us, def 10
    uint16_t iv_tdiff_us;      // 0..2000 us, def 200
    uint32_t probe_hold_us;    // 100..25000 us, def 1500
    uint32_t blocked_max_us;   // 2000..100000 us, def 80000
    uint16_t drift_blocks;     // 5..250 blocks, def 25
    uint32_t cam_margin_us;    // 200..5000 us, def 1000

    // Idle mic_tap + diagnostic post-shot mic onset floor
    uint16_t tap_min_dev;      // 12..2000 codes, def 80
    uint8_t  tap_snr;          // 3..32, def 8
    uint16_t tap_rise_us;      // 100..20000 us, def 1000
    uint16_t tap_debounce_ms;  // 50..5000 ms, def 500
    uint16_t mic_diag_min;     // 8..500 codes, def 32

    // Pattern-builder & acoustic-backup knobs
    uint8_t  mix_n_short;      // 1..8, def 2  (paired: mix_n_short + mix_n_long <= 16)
    uint8_t  mix_n_long;       // 0..12, def 3
    uint16_t mix_short_w;      // 5..100 us, def 10
    uint16_t mix_long_w;       // 5..100 us, def 35
    float    mix_spacing_mm;   // 0 (aperiodic) or 25..150 mm, def 0
    uint8_t  short_count;      // 2..16, def 10
    uint8_t  mic_short_count;  // 2..16, def 5
    uint16_t short_w;          // 0 (auto) or 5..100 us, def 10
    float    short_spacing_mm; // 0 (aperiodic) or 25..150 mm, def 0
    uint8_t  upstream_kind;    // 0=driver, 1=putter, def 0
    uint16_t driver_w;         // 5..100 us, def 10
    uint16_t putter_w;         // 5..100 us, def 35
    float    putter_vmin;      // 0.5..3.0 m/s, def 1.0 (paired: putter_vmin < putter_vmax)
    float    putter_vmax;      // 1.5..8.0 m/s, def 4.0
    float    mic_iron_v;       // 5..90 m/s, def 35.0
    float    mic_wedge_v;      // 5..90 m/s, def 20.0
    float    mic_short_v;      // 5..90 m/s, def 20.0

    // 1.80: Unified multi-frame 87 fps PIV + +1 BG frame scheduler knobs
    uint8_t  piv_mode;         // 0=legacy 1-frame, 1=multi-frame PIV+movie (def 1)
    uint8_t  piv_bg_frame;     // 0=off, 1=+1 zero-strobe BG frame (def 1)
    uint8_t  piv_max_frames;   // 2..16 total frames incl. BG (def 12)
    uint32_t piv_gap_us;       // 60..500 us REQ_EXP LOW gap (def 100)
    uint32_t piv_period_us;    // 2500..25000 us frame cadence (def 11500)
    uint32_t piv_fov_mm;       // 150..600 mm usable FOV travel after P0 (def 340)
    uint32_t piv_pulse_us;     // 5..40 us sharp PIV/movie pulse width (def 10)
    uint16_t piv_pair2_us;     // 1.85 (FW-2): 0=off or 1000..6000 us second f1 pulse offset (def 0)
    uint8_t  piv_exposure_mode;// 1.86: 0=indoor (def), 1=outdoor shutter
    uint16_t piv_outdoor_hold_us;      // 1.86: 110..500 us outdoor f1..fN+BG hold (def 120)
    uint16_t piv_outdoor_max_hold0_us; // 1.86: 110..2500 us outdoor max f0 hold (def 1500, >= piv_outdoor_hold_us)

    // 1.85 (FW-1): Live STA/LTA trigger knobs for SHOT_MIC_ONLY
    uint8_t  mic_det;          // 0=auto (stalta for putter), 1=tracker, 2=stalta (def 0)
    uint16_t mic_stalta_q8;    // 384..8192 Q8.8 onset ratio threshold (def 768 = 3.0x)
    uint16_t mic_stalta_min_dev;// 8..2000 codes absolute peak floor (def 20)
} shot_proto_t;

typedef enum {
    SHOT_PT_U8 = 0,
    SHOT_PT_U16,
    SHOT_PT_U32,
    SHOT_PT_F32,
    SHOT_PT_U16_ZERO_OR,
    SHOT_PT_F32_ZERO_OR,
    SHOT_PT_UPSTREAM,
    SHOT_PT_PIV_EXP,
} shot_param_type_t;

#define SHOT_PF_TAP  (1u << 0) // re-inits s_idle_tap_tracker on change
#define SHOT_PF_PAT  (1u << 1) // pattern-builder parameter (`shot pat`)

typedef struct {
    const char *name;
    uint16_t    off;
    uint8_t     type;
    uint8_t     flags;
    float       lo;
    float       hi;
} shot_param_desc_t;

typedef enum {
    SHOT_PARAM_OK = 0,
    SHOT_PARAM_ERR_STATE,     // shot_state() != SHOT_IDLE
    SHOT_PARAM_ERR_UNKNOWN,   // unknown parameter name
    SHOT_PARAM_ERR_RANGE,     // value malformed or outside [lo, hi]
    SHOT_PARAM_ERR_PAIRED,    // paired invariant violated
} shot_param_err_t;

const shot_proto_t      *shot_proto(void);
size_t                   shot_param_count(void);
const shot_param_desc_t *shot_param_desc(size_t idx);
const shot_param_desc_t *shot_param_find(const char *name);
shot_param_err_t         shot_param_set_u32(const shot_param_desc_t *d, uint32_t v);
shot_param_err_t         shot_param_set_f32(const shot_param_desc_t *d, float v);
bool                     shot_proto_reset(uint8_t flag_mask);
bool                     shot_mic_tap_reset(void);
bool                     shot_custom_valid(void);
strobe_burst_err_t       shot_set_custom_profile(const strobe_profile_t *prof);
bool                     shot_clear_custom_profile(void);
void                     shot_fill_pattern_cfg(strobe_pattern_cfg_t *out, strobe_pattern_mode_t mode);

typedef enum {
    SHOT_DISARM_NONE = 0,
    SHOT_DISARM_USER,
    SHOT_DISARM_SETTLE_TIMEOUT,
    SHOT_DISARM_SETTLE_HOLD_LOST,
    SHOT_DISARM_SETTLE_ADC_INIT,
    SHOT_DISARM_ARMED_DRIFT_FAULT,
    SHOT_DISARM_ARMED_HOLD_LOST,
    SHOT_DISARM_ARMED_HW_ERR,
    SHOT_DISARM_MIC_WARMUP_TIMEOUT,
    SHOT_DISARM_SUPERVISED_END,
    SHOT_DISARM__COUNT
} shot_disarm_reason_t;

typedef struct {
    shot_disarm_reason_t reason;
    uint32_t             elapsed_ms; // time spent in SETTLING or ARMED prior to disarm (ms)
    uint16_t             last_mean;  // last observed ch5 window mean (codes)
    uint16_t             last_p2p;   // last observed ch5 window peak-to-peak (codes)
    uint16_t             last_drift; // last inter-probe drift (SETTLING) or |mean-base| (ARMED)
    uint16_t             base_code;  // Schmitt baseline (candidate for SETTLE_ADC_INIT; 0 if not selected)
} shot_disarm_info_t;

const char *shot_disarm_reason_name(shot_disarm_reason_t r);
const shot_disarm_info_t *shot_last_disarm(void);

typedef enum {
    SHOT_IDLE = 0,     // nothing running. Nothing is watching ch5.
    SHOT_ARMED,        // HPF in configured mode (default TRACK), ch5 Schmitt armed, waiting for pass
    SHOT_TRIGGERED,    // a pass closed; copy any required channels before leaving ARMED
    SHOT_ANALYSING,    // optional refinement + profile planning + strobe gate arm before trigger
    SHOT_CAM_WAIT,     // trigger high, waiting on both strobe returns (camera.h)
    SHOT_FIRING,       // FIRE given or due; the burst and the hold running
    SHOT_LOGGING,      // record the shot, then ALWAYS return to SHOT_IDLE (never auto-rearms)
    SHOT_ABORT,        // something unexpected; unwind safely
    SHOT_SETTLING,     // F8: live beam ON in HPF_TRACK settling before ARMED/READY
    SHOT__COUNT
} shot_state_t;

const char *shot_state_name(shot_state_t s);
shot_state_t shot_state(void);
// Called once after each superloop service pass. Defers non-urgent I/O
// during optical exit or ADC0 priming for at most one 3 ms window until
// a non-urgent pass resets the timer, regardless of ADC progress.
bool shot_fast_poll_active(void);
// 1.87 (FW-4): Precomputed multi-frame schedule LUT observability (for tests/diag).
uint32_t shot_fast_lut_rebuild_count(void);
bool     shot_fast_lut_valid(void);

void shot_init(void);

// Stepped from the superloop, next to detect_service(). Non-blocking: every
// state either completes immediately or checks a deadline and returns.
//
// NOTHING IN THE FIRING PATH MAY BLOCK. It runs from pitrac_service(), which also
// runs inside every blocking command's yield -- so it must never call anything
// that yields (strobe_run(), strobe_gate_set(), pitrac_yield_ms()).
void shot_step(void);

// Arm / disarm the detected-pass sequence:
//   - shot_arm(true):  DRY ONLY (`shot arm`). Refuses whenever strobe_live_armed()
//                      is true so an operator can never accidentally fire 9 A
//                      from a dry command.
//   - shot_arm_live(): EXPLICIT LIVE (`shot arm live`, WP5). Requires strobe live
//                      armed with a staircase-proven gate level > 0, enables the
//                      beam, freezes HPF, arms PIO2 SM0 shot mode and 4-ch
//                      ADC_MODE_ARMED. Rolls back every resource on failure.
//   - shot_arm(false): disarms either dry or live SHOT_ARMED (turning beam back
//                      off if live, returning ADC to IDLE and HPF to TRACK).
//                      Disarming from SHOT_IDLE is a no-op and never tears down
//                      a bench-owned detector.
bool shot_arm(bool on);
bool shot_arm_live(void);
bool shot_armed_live(void);

typedef enum {
    SHOT_END_NONE = 0,
    SHOT_END_FIRED,            // both strobes seen, FIRE, the dry burst completed (IRQ0)
    SHOT_END_HANDSHAKE,        // both strobes seen, FIRE, trigger released; no burst asked for
    SHOT_END_CAM_TIMEOUT,      // FAULT_CAM_TIMEOUT latched: trigger dropped, and (with a burst
                               // armed) the stopped strobe engine PROVED its gate never opened
    SHOT_END_REFUSED,          // the plan, the camera or the strobe refused: nothing was driven
    SHOT_END_ABORTED,          // the rail went down, safe-off, or a fault latched, mid-shot
    SHOT_END_ENGINE,           // an engine misbehaved (bad word, no report, FIRE not reaching
                               // the gate, a burst timeout, a deadline, a camera timeout the
                               // strobe gate contradicts): FAULT_INTERNAL
    SHOT_END_NOT_IMPLEMENTED,  // a detected pass: no ball speed yet, nothing timed or fired
} shot_end_t;

const char *shot_end_text(shot_end_t e);

// A test shot: no beam, no detector -- the shot starts at the camera handshake.
typedef struct {
    uint32_t       first_delay_us;  // trigger -> FIRE when the cameras are already exposing
    uint32_t       timeout_us;      // trigger -> CAM_TIMEOUT
    bool           strobe;          // false: the handshake alone (`cam trig` / `shot test`)
    strobe_burst_t burst;           // the dry burst, when strobe
    uint32_t       hold_us;         // FIRE -> trigger released, when !strobe (with a
                                    // burst: its duration + CAM_HOLD_MARGIN_US)
    cam_multi_t    multi;           // 0/1 = single frame; >1 = trigger only, 16-bit period in us
} shot_test_req_t;

typedef struct {
    uint32_t         seq;
    uint32_t         t_ms;
    bool             test;           // a test shot, not a detected pass
    shot_end_t       end;
    shot_state_t     ended_in;       // the state it ended from
    shot_test_req_t  req;
    cam_req_t        cam_req;        // what the camera engine was asked
    cam_plan_err_t   plan_err;       // REFUSED by the plan
    cam_start_t      cam_start;      // REFUSED by the camera engine
    cam_run_t        cam;            // the handshake's record (camera.h)
    strobe_result_t  strobe;         // the gated burst's record, when req.strobe
    strobe_gate_seen_t gate;         // the strobe gate as the stopped engine showed it
                                     // (strobe.h); UNKNOWN when no burst was armed
    uint8_t          pulses_fired;   // the burst's count when it completed, else 0

    // WP3 / WP6 detected-shot telemetry & plan (populated when !test; zeroed for test shots)
    detect_shot_event_t   det_ev;
    detect_shot_refined_t refined;
    adc_armed_snap_meta_t snap_meta;
    strobe_hand_t         hand;
    strobe_pattern_mode_t pattern_mode;
    strobe_profile_t      profile;
    uint8_t               lut_bin;        // 0..100, or 0xFF if none/fallback
    uint8_t               lut_flags;      // STROBE_LUT_F_* (actual table/custom flags; never overloaded for interval uncertainty)
    bool                  used_fallback;  // D4 upstream driver fallback used
    bool                  interval_rejected; // uncertified (incl. Schmitt-only) or non-equivalent speed interval
    bool                  late;           // true if target fire deadline was missed at PIO trigger-rise boundary
    uint32_t              first_delay_us; // actual delay programmed at PIO trigger-rise boundary (ref: physical fall midpoint)
    uint32_t              analysis_us;    // physical fall ref -> PIO trigger-rise launch elapsed (incl. delivery, refine, plan, strobe arm, cam setup)
    uint16_t              pulse_peak_ma[STROBE_PROFILE_MAX_PULSES]; // 0 in dry WP6

    // Clipped-plan & diagnostic mic telemetry (CLI / log / Protocol 5 flags & LINK_SHOT_MIC)
    shot_clip_mode_t      clip_mode;      // clip policy active when shot ran
    uint16_t              clip_max_pct;
    uint8_t               clip_derate_pct;
    bool                  clip_plan_used; // true iff DQ_SATURATED shot used derated 4:1 plan (not fallback)
    float                 clip_plan_speed_mps; // derated planning speed when clip_plan_used, else 0
    detect_shot_mic_t     mic;            // diagnostic / streaming ch7 mic onset scoring
    bool                  mic_backup_triggered; // 1.72-B: fired via ch7 acoustic backup (no optical pass)
    bool                  mic_only_triggered;   // 1.74: fired via beam-off ch7 acoustic-only mode
    bool                  probe;                // 1.72-D: fired via live hardware-synced `shot probe`
    shot_mic_backup_pat_t mic_backup_pat;       // 1.72-B/1.74: acoustic pattern when mic_backup or mic_only
    uint32_t              mic_grace_us;         // 1.72-B: configured grace window when mic_backup_triggered
    int32_t               mic_onset_lead_us;    // 1.72-B: onset lead before trigger (us)

    // 1.74: Supervised correlation, truthful provenance, applied beam duty & observables
    uint32_t              sup_session_id;       // 0 if unsupervised/legacy
    uint32_t              attempt_gen;          // 0 if unsupervised/legacy
    uint8_t               trigger_mode_req;     // shot_mic_mode_t (0..3) or 0xFF
    uint8_t               trigger_source;       // shot_trig_source_t
    uint8_t               mic_decision;         // shot_mic_decision_t
    uint8_t               profile_requested;    // shot_prof_req_t
    uint8_t               profile_executed;     // shot_prof_exec_t (NONE when refused/unfired)
    uint8_t               fallback_reason;      // shot_fallback_reason_t
    uint8_t               first_delay_time_ref; // shot_delay_ref_t
    uint8_t               speed_quality_code;   // shot_speed_qual_t
    uint16_t              arm_beam_cfg_pm;      // configured beam duty permille at arm (0..250, 0xFFFF unknown)
    uint16_t              arm_beam_applied_pm;  // applied PWM duty permille at arm (controller evidence != LED light)
    uint16_t              trig_beam_applied_pm; // applied PWM duty permille at trigger
    uint16_t              mic_rise_us;          // streaming mic pre->peak rise (0xFFFF if none)
    uint32_t              mic_onset_t_ms;       // boot ms of streaming mic onset (0xFFFFFFFF if none)
    uint32_t              warmup_ms;            // arm -> READY ms (0xFFFFFFFF if N/A)
    uint32_t              trigger_latency_us;   // onset/fall -> SHOT_TRIGGERED us (0xFFFFFFFF if N/A)
    uint32_t              recovery_ms;          // prior shot end -> READY ms (0xFFFFFFFF if N/A)
    uint16_t              evidence_flags;       // LINK_SHOT_EXT evidence_flags bitmask
    uint16_t              watched_pulse_mask;   // bit k = 1 iff pulse k was watched (<= 28 ms LIVE)
    uint16_t              unwatched_pulse_mask; // bit k = 1 iff pulse k was unwatched Phase B tail
    uint8_t               n_pulses_watched;
    uint8_t               n_pulses_unwatched;

    // 1.80: Multi-frame PIV + movie + BG layout (reported via LINK_SHOT_FRAMES 0x0B)
    strobe_frame_plan_t   frame_plan;

    // 1.83: Passive ~224 ms streaming ch7 STA/LTA + peak latch summary (LINK_SHOT_FRAMES[37..45])
    detect_mic_stalta_summary_t mic_stalta;
} shot_result_t;

// ---------------------------------------------------------------------------
// 1.74: Firmware-Owned Supervised Single-Detected-Shot Lifecycle (Scope B)
// ---------------------------------------------------------------------------
#define SHOT_SUP_EXT_VERSION      1u
#define SHOT_SUP_LEASE_MIN_MS     1000u
#define SHOT_SUP_LEASE_MAX_MS    15000u
#define SHOT_SUP_CAL_MIN_MS       2000u
#define SHOT_SUP_CAL_MAX_MS      20000u
#define SHOT_SUP_CONFIRM_MIN_MS   2000u
#define SHOT_SUP_CONFIRM_MAX_MS  30000u
#define SHOT_SUP_TTL_MIN_MS       2000u
#define SHOT_SUP_TTL_MAX_MS      60000u

typedef enum {
    SHOT_SUP_IDLE = 0,
    SHOT_SUP_CALIBRATING = 1,
    SHOT_SUP_WAIT_CONFIRM = 2,
    SHOT_SUP_AUTHORIZED = 3,
    SHOT_SUP_TERMINAL = 4,
} shot_sup_state_t;

typedef enum {
    SHOT_SUP_KIND_NONE = 0,
    SHOT_SUP_KIND_DRY_ONCE = 1,
    SHOT_SUP_KIND_LIVE_ONCE = 2,
} shot_sup_kind_t;

typedef enum {
    SHOT_SUP_TERM_NONE = 0,
    SHOT_SUP_TERM_SHOT_COMPLETED = 1,
    SHOT_SUP_TERM_SHOT_REFUSED = 2,
    SHOT_SUP_TERM_SHOT_CAM_TIMEOUT = 3,
    SHOT_SUP_TERM_SHOT_ABORTED_OR_ENGINE = 4,
    SHOT_SUP_TERM_CANCELLED_BY_OWNER = 5,
    SHOT_SUP_TERM_OWNER_SILENT = 6,
    SHOT_SUP_TERM_TRANSPORT_DISCONNECTED = 7,
    SHOT_SUP_TERM_PHASE_EXPIRED = 8,
    SHOT_SUP_TERM_SESSION_TTL_EXPIRED = 9,
    SHOT_SUP_TERM_FAULT_LATCHED = 10,
    SHOT_SUP_TERM_CAL_FAILED = 11,
    SHOT_SUP_TERM_ARM_DISARMED_AUTO = 12,
    SHOT_SUP_TERM_MANUAL_LIVE_LOST = 13,
} shot_sup_term_t;

typedef enum {
    SHOT_SUP_OUT_ACCEPTED = 0,
    SHOT_SUP_OUT_COMPLETED_IDEMPOTENT = 1,
    SHOT_SUP_OUT_REFUSED = 2,
} shot_sup_outcome_t;

typedef enum {
    SHOT_SUP_OK = 0x00,
    SHOT_SUP_E_UNSUPPORTED_VERSION = 0x81,
    SHOT_SUP_E_UNSUPPORTED_MODE    = 0x82,
    SHOT_SUP_E_STATE               = 0x83,
    SHOT_SUP_E_BOOT_MISMATCH       = 0x84,
    SHOT_SUP_E_CUSTOM_INVALID      = 0x85,
    SHOT_SUP_E_CAL_NOT_PROVEN      = 0x86,
    SHOT_SUP_E_EXPIRED             = 0x87,
    SHOT_SUP_E_DUPLICATE_AUTH      = 0x88,
    SHOT_SUP_E_DUTY_MISMATCH       = 0x89,
    SHOT_SUP_E_PARAM_RANGE         = 0x8A,
    SHOT_SUP_E_PRECONDITION        = 0x8B,
    SHOT_SUP_E_ARM_REFUSED         = 0x8C,
    SHOT_SUP_E_SESSION_MISMATCH    = 0x8D,
} shot_sup_err_t;

#define SHOT_SUP_AF_CAL_PROVEN       0x01u
#define SHOT_SUP_AF_CONFIRM_PENDING  0x02u
#define SHOT_SUP_AF_AUTH_ACTIVE      0x04u
#define SHOT_SUP_AF_AUTH_CONSUMED    0x08u
#define SHOT_SUP_AF_CUSTOM_VALID     0x10u
#define SHOT_SUP_AF_CUSTOM_RBLK      0x20u
#define SHOT_SUP_AF_MIC_READY        0x40u
#define SHOT_SUP_AF_SAFE_OFF_PROVEN  0x80u

#define SHOT_SUP_HW_RAILS_READY      0x0001u
#define SHOT_SUP_HW_PI_PRESENT_FSM   0x0002u
#define SHOT_SUP_HW_PI_3V3_SENSED    0x0004u
#define SHOT_SUP_HW_STROBE_LIVE      0x0008u
#define SHOT_SUP_HW_STROBE_GATE_NZ   0x0010u
#define SHOT_SUP_HW_STROBE_PULSE_HI  0x0020u
#define SHOT_SUP_HW_GPIO27_DEFEATED  0x0040u
#define SHOT_SUP_HW_BEAM_ENABLED     0x0080u
#define SHOT_SUP_HW_READY_PIN        0x0100u
#define SHOT_SUP_HW_CAM_TRIG_HIGH    0x0200u
#define SHOT_SUP_HW_SHOT_BUSY        0x0400u
#define SHOT_SUP_HW_WDOG_ARMED       0x0800u

#define SHOT_EV_ARM_BEAM_EN          0x0001u
#define SHOT_EV_TRIG_BEAM_EN         0x0002u
#define SHOT_EV_BEAM_EVER_ON_ARMED   0x0004u
#define SHOT_EV_MIC_RING_PRESERVED   0x0008u
#define SHOT_EV_MIC_CLIPPED          0x0010u
#define SHOT_EV_MIC_WARMUP_OK        0x0020u
#define SHOT_EV_LIVE_FIRED           0x0040u
#define SHOT_EV_READBACK_COVERED     0x0080u
#define SHOT_EV_LOAD_MATCHED         0x0100u
#define SHOT_EV_SPEED_CERTIFIED      0x0200u
#define SHOT_EV_RING_GEN_BOUND_SAT   0x0400u
#define SHOT_EV_SUPERVISED           0x0800u

typedef struct {
    uint8_t  ext_version;
    uint32_t boot_session_id;
    uint32_t sup_session_id;
    uint32_t attempt_gen;
    uint8_t  sup_state;
    uint8_t  sup_kind;
    uint8_t  req_trigger_mode;
    uint8_t  terminal_reason;
    uint8_t  auth_flags;
    uint16_t hw_state_flags;
    uint8_t  power_state;
    uint8_t  fault_code;
    uint8_t  shot_state;
    uint8_t  shot_disarm_reason;
    uint8_t  strobe_live_exit;
    uint16_t strobe_gate_cmd;
    uint16_t strobe_gate_hw;
    uint16_t beam_cfg_duty_pm;
    uint16_t beam_applied_duty_pm;
    uint32_t uptime_ms;
    uint32_t lease_rem_ms;
    uint32_t phase_rem_ms;
    uint32_t ttl_rem_ms;
    uint32_t bound_shot_seq;
    uint32_t auth_nonce;
} shot_sup_status_t;

typedef struct {
    uint8_t  ext_version;
    uint8_t  sup_kind;
    uint8_t  req_trigger_mode;
    uint8_t  req_mic_pat;         // 0..6 or 0xFF = keep current
    uint8_t  req_flags;
    uint32_t boot_session_id;
    uint32_t owner_lease_ms;
    uint32_t cal_timeout_ms;
    uint32_t confirm_timeout_ms;
    uint32_t session_ttl_ms;
} shot_sup_begin_req_t;

typedef struct {
    uint8_t  ext_version;
    uint8_t  req_trigger_mode;
    uint8_t  req_live;            // 0 = DRY, 1 = LIVE
    uint32_t boot_session_id;
    uint32_t sup_session_id;
    uint32_t auth_nonce;
    uint16_t expected_beam_duty_pm; // 0 required for MIC_ONLY; 0..250 for optical
    uint8_t  req_pattern_mode;    // 0..4 or 0xFF
    uint8_t  req_mic_pat;         // 0..6 or 0xFF
} shot_sup_confirm_req_t;

void     shot_set_boot_session(uint32_t boot_session_id);
uint32_t shot_boot_session(void);
uint32_t shot_sup_active_id(void);     // zero outside an active owner session
bool     shot_sup_calibrating(void);
void     shot_sup_cal_failed(void);
void     shot_sup_on_transport_disconnect(void);
void     shot_sup_get_status(shot_sup_status_t *out);
shot_sup_err_t shot_sup_begin(const shot_sup_begin_req_t *req, shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st);
shot_sup_err_t shot_sup_cal_done(uint8_t ext_ver, uint32_t boot_id, uint32_t sup_id, shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st);
shot_sup_err_t shot_sup_confirm(const shot_sup_confirm_req_t *req, shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st);
shot_sup_err_t shot_sup_heartbeat(uint8_t ext_ver, uint32_t boot_id, uint32_t sup_id, shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st);
shot_sup_err_t shot_sup_cancel(uint8_t ext_ver, uint32_t boot_id, uint32_t sup_id, shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st);
const char *shot_sup_state_name(shot_sup_state_t s);
const char *shot_sup_term_name(shot_sup_term_t t);
uint16_t shot_beam_cfg_duty_permille(void);
uint16_t shot_beam_applied_duty_permille(void);

// Start a test shot. Returns at once. false: refused and nothing was driven;
// *out says why. true: running -- poll shot_busy(), then shot_last().
bool shot_test_start(const shot_test_req_t *req, shot_result_t *out);

// 1.72-D: Start a hardware-synced live stereo ready-probe (`shot probe [width_us]`).
// Non-blocking: enforces SHOT_IDLE, width in [5, 15] us, >= 1.5 s firmware rate
// limit, live strobe armed & calibrated, fault == NONE, cameras idle, and full
// live charge-budget + ADC_MODE_BURST current readback.
bool shot_probe_start(uint32_t width_us, shot_probe_err_t *err_out, uint32_t *wait_ms_out);

// 1.72-D / 1.72-B: Read-only idle tap-to-wake status & armed acoustic tracker diagnostics.
void shot_mic_tap_status(shot_mic_tap_t *out);
void shot_mic_diag_status(shot_mic_diag_t *out);
uint32_t shot_adc_blocked_discarded(void);

// A shot is between its start and its log (not IDLE, not ARMED).
bool shot_busy(void);

// 1.78 (Task 3): Compact per-stage trigger-to-launch timing telemetry for the
// last detected shot or probe (28 B per record, current + last in BSS).
// These are selected stages, not a partition of analysis_us: e.g. delivery
// time before step_triggered() is not included. Bench tests are not timed.
typedef struct {
    uint32_t seq;          // shot_result_t.seq this breakdown belongs to (0 = none)
    uint32_t snap_us;      // adc_armed_snapshot() in step_triggered()
    uint32_t burst_us;     // ARMED->BURST begin + nb_stop / RING_WAIT polls (or deferred serial BURST)
    uint32_t refine_us;    // pre-launch optical or acoustic refinement; excludes deferred mic diagnostics
    uint32_t plan_us;      // strobe_build_pattern() + plan_interval_consistent() + watch_plan()
    uint32_t arm_cam_us;   // gated arm through IRQ-masked camera launch (or failed attempt)
    uint32_t loop_gap_us;  // superloop gap between step_triggered/step_analysing passes
} shot_stage_timing_t;

bool shot_last(shot_result_t *out);
const shot_result_t *shot_last_ref(void);
const shot_stage_timing_t *shot_last_stage_timing(void);

#endif // PITRAC_SHOT_H
