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
    bool                  mic_diag;       // runtime-only: diagnostic mic onset scoring on ch7 (default true)
    strobe_profile_t      custom;         // explicit profile when pattern_mode == CUSTOM
} shot_cfg_t;

typedef struct {
    uint32_t         cam_timeout_us;
    uint16_t         thr_high_delta;
    uint16_t         thr_low_delta;
    hpf_mode_t       armed_hpf_mode;
    shot_clip_mode_t clip_mode;
    uint16_t         clip_max_pct;
    uint8_t          clip_derate_pct;
    bool             mic_diag;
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
#define SHOT_LIVE_SETTLE_MAX_US        10000000u   // 10.0 s (> 15.3 * tau) hard settle timeout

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

    // Clipped-plan & diagnostic mic telemetry (CLI / log only; Protocol 5 layout unchanged)
    shot_clip_mode_t      clip_mode;      // clip policy active when shot ran
    uint16_t              clip_max_pct;
    uint8_t               clip_derate_pct;
    bool                  clip_plan_used; // true iff DQ_SATURATED shot used derated 4:1 plan (not fallback)
    float                 clip_plan_speed_mps; // derated planning speed when clip_plan_used, else 0
    detect_shot_mic_t     mic;            // diagnostic-only ch7 mic onset scoring
} shot_result_t;

// Start a test shot. Returns at once. false: refused and nothing was driven;
// *out says why. true: running -- poll shot_busy(), then shot_last().
bool shot_test_start(const shot_test_req_t *req, shot_result_t *out);

// A shot is between its start and its log (not IDLE, not ARMED).
bool shot_busy(void);

bool shot_last(shot_result_t *out);
const shot_result_t *shot_last_ref(void);

#endif // PITRAC_SHOT_H
