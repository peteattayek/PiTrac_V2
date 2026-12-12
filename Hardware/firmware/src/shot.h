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
//     live burst (first 30 ms watched on ADC0 in `ADC_MODE_BURST` with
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
// So the firing path MUST copy the immutable ch5/ch7 snapshot into static BSS
// buffers BEFORE leaving ADC_MODE_ARMED (to IDLE in dry WP3, or to BURST in
// future live WP5). Analysis runs on that immutable copy while ADC is already
// in IDLE/BURST. The test shot fires DRY and never touches the ADC mode.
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

// 1.72-B: Club-aware ch7 acoustic backup trigger policy (runtime-only; opt-in).
typedef enum {
    SHOT_MIC_OFF = 0,       // ch7 diagnostic scoring and acoustic backup disabled
    SHOT_MIC_LOG,           // post-shot diagnostic onset logging only (default)
    SHOT_MIC_BACKUP,        // streaming ch7 onset + grace countdown with optical priority
    SHOT_MIC__COUNT
} shot_mic_mode_t;

typedef enum {
    SHOT_MIC_PAT_DRIVER = 0,// upstream 8-pulse driver (21.8 ms, 10 us, 0.72 mC)
    SHOT_MIC_PAT_IRON,      // aperiodic 5-pulse mixed @ 35 m/s (7.7 ms, 1.125 mC)
    SHOT_MIC_PAT_WEDGE,     // aperiodic 5-pulse mixed @ 20 m/s (13.4 ms, 1.125 mC)
    SHOT_MIC_PAT_SHORT,     // aperiodic 5-pulse short @ 20 m/s (13.4 ms, 0.45 mC)
    SHOT_MIC_PAT_MIXED,     // aperiodic 5-pulse mixed @ 35 m/s (7.7 ms, 1.125 mC)
    SHOT_MIC_PAT_PUTTER,    // upstream 6-pulse putter (145 ms, 35 us, 1.89 mC)
    SHOT_MIC_PAT_CUSTOM,    // 1.73: explicit validated custom strobe_profile_t
    SHOT_MIC_PAT__COUNT
} shot_mic_backup_pat_t;

#define SHOT_MIC_GRACE_MIN_US          200u
#define SHOT_MIC_GRACE_MAX_US        25000u // strictly < 30.72 ms ARMED snapshot depth
#define SHOT_MIC_GRACE_DRIVER_US      4500u // 1.73 reference club preset: Driver
#define SHOT_MIC_GRACE_IRON_US        6500u // 1.73 reference club preset: Iron
#define SHOT_MIC_GRACE_WEDGE_US       8500u // 1.73 reference club preset: Wedge

const char *shot_mic_mode_name(shot_mic_mode_t m);
const char *shot_mic_backup_pat_name(shot_mic_backup_pat_t p);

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
} shot_runtime_cfg_t;

void shot_cfg_default(shot_cfg_t *out);
const shot_cfg_t *shot_cfg(void);
void shot_get_runtime_cfg(shot_runtime_cfg_t *out);
void shot_set_runtime_cfg(const shot_runtime_cfg_t *rt);
void shot_apply_runtime_cfg(shot_cfg_t *dst, const shot_runtime_cfg_t *rt);
void shot_set_runtime_options(uint16_t high, uint16_t low, uint32_t timeout_us);
void shot_set_cfg(const shot_cfg_t *cfg);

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
    uint32_t probe_hold_us;    // 500..25000 us, def 1500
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
} shot_proto_t;

typedef enum {
    SHOT_PT_U8 = 0,
    SHOT_PT_U16,
    SHOT_PT_U32,
    SHOT_PT_F32,
    SHOT_PT_U16_ZERO_OR,
    SHOT_PT_F32_ZERO_OR,
    SHOT_PT_UPSTREAM,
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
    SHOT_TRIGGERED,    // a pass closed; copy ch5/ch7 snapshot before leaving ARMED
    SHOT_ANALYSING,    // ch5 refinement + profile planning + strobe gate arm before trigger
    SHOT_CAM_WAIT,     // trigger high, waiting on both strobe returns (camera.h)
    SHOT_FIRING,       // FIRE given or due; the burst and the hold running
    SHOT_LOGGING,      // record the shot, then ALWAYS return to SHOT_IDLE (never auto-rearms)
    SHOT_ABORT,        // something unexpected; unwind safely
    SHOT_SETTLING,     // F8: live beam ON in HPF_TRACK settling before ARMED/READY
    SHOT__COUNT
} shot_state_t;

const char *shot_state_name(shot_state_t s);
shot_state_t shot_state(void);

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
    bool           strobe;          // false: the handshake alone (`cam trig`)
    strobe_burst_t burst;           // the dry burst, when strobe
    uint32_t       hold_us;         // FIRE -> trigger released, when !strobe (with a
                                    // burst: its duration + CAM_HOLD_MARGIN_US)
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
    bool                  interval_rejected; // V141-N1: clipped peak (uncertified) or non-equivalent unclipped speed interval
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
    bool                  probe;          // 1.72-D: fired via live hardware-synced `shot probe`
    shot_mic_backup_pat_t mic_backup_pat; // 1.72-B: backup pattern when mic_backup_triggered
    uint32_t              mic_grace_us;   // 1.72-B: configured grace window when mic_backup_triggered
    int32_t               mic_onset_lead_us; // 1.72-B: onset lead before trigger (us)
} shot_result_t;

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

bool shot_last(shot_result_t *out);
const shot_result_t *shot_last_ref(void);

#endif // PITRAC_SHOT_H
