// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// The firing sequencer. See shot.h for the Checkpoint 2 DRY detected-shot
// sequence (WP3), test-shot handshake (Phase 7), A9 snapshot ordering, and
// WP5 live-firing boundary.

#include "shot.h"
#include "board.h"
#include "beam.h"
#include "camera.h"
#include "cam_plan.h"
#include "detect.h"
#include "detect_shot.h"
#include "adc_engine.h"
#include "panel.h"
#include "power_fsm.h"
#include "safe_state.h"
#include "service.h"
#include "strobe.h"
#include "strobe_lut.h"
#include "strobe_profile.h"

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"
#include <math.h>
#include <stddef.h>
#include <string.h>

static shot_state_t      s_state = SHOT_IDLE;
static uint64_t          s_deadline_us;      // for the current state; 0 = none
static uint32_t          s_seq;
static bool              s_test;             // the shot in progress is a test shot
static bool              s_shot_live;        // current armed/in-flight detected shot is LIVE (WP5)
static bool              s_live_burst_started; // F6: ADC_MODE_BURST started for current live shot
static bool              s_live_burst_need_5vin_refresh; // F1: require fresh IDLE +5V_IN after aborting premature fast BURST
static bool              s_live_priming;
static uint64_t          s_fast_poll_until_us;
static adc_ring_snap_t   s_reentry_probe; // previous IDLE generation / write count for the nonblocking refresh
static bool              s_plan_ready;       // SHOT_ANALYSING finished refine + plan while overlapping RING_WAIT
static bool              s_plan_has_deadline;
// Only an actual F6 dwell makes an already-staged capture eligible to wait
// for a short camera window. An immediate fast shot keeps its explicit timeout veto.
static enum { DWELL_NONE, DWELL_FOR_BUDGET, DWELL_FOR_CAMERA } s_plan_dwell;
static uint64_t          s_plan_target_fire_us;
static uint64_t          s_plan_t_fall_ref_us;
static uint64_t          s_phase_start_us;     // entry timestamp of current SETTLING or ARMED phase
static uint64_t          s_settle_next_us;     // F7: next ch5 stability probe time in SHOT_SETTLING
static uint64_t          s_settle_deadline_us; // F7: hard max settle timeout (SHOT_LIVE_SETTLE_MAX_US or mic warmup)
static bool              s_settle_have_prev;   // F7: have previous stable window mean
static uint16_t          s_settle_means[SHOT_SETTLE_CONSEC_MAX + 1u]; // sliding flat-run means (up to 8 intervals)
static uint32_t          s_settle_consec;      // F7: consecutive stable 100 ms intervals (0..settle_consec)
static uint16_t          s_diag_last_mean;     // latest ch5 window mean for disarm diagnostics
static uint16_t          s_diag_last_p2p;      // latest ch5 window p2p for disarm diagnostics
static uint16_t          s_diag_last_drift;    // latest drift metric for disarm diagnostics
static bool              s_diag_have_settle_mean;
static uint16_t         *s_diag_armed_batch;   // last nonempty successful ARMED read
static size_t            s_diag_armed_count;
static shot_disarm_info_t s_last_disarm;       // most recent disarm diagnostic snapshot
static shot_cfg_t        s_cfg;
static shot_proto_t      s_proto;              // 1.73 runtime-only prototyping knobs (static BSS, 0 .data)
static bool              s_proto_inited;
static hpf_mode_t        s_armed_hpf = HPF_TRACK; // bound at arm, immutable while armed
static detect_adc_fsm_t  s_adc_fsm;
static adc_armed_cursor_t s_ch5_cursor;
static bool              s_snap_ok;
static bool              s_irq_high;
static uint64_t          s_irq_end_us;
static shot_result_t     s_cur;              // the shot in progress
static shot_result_t     s_last;
static bool              s_have_last;

// 1.78 (Task 3): Compact per-stage trigger-to-launch timing telemetry (BSS).
static shot_stage_timing_t s_cur_stage;
static shot_stage_timing_t s_last_stage;
static uint64_t            s_stage_last_exit_us;
static bool                s_stage_tracking;

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void stage_end_at(uint32_t *acc, uint64_t t0, uint64_t t1) {
    if (t1 <= t0) return;
    const uint64_t sum = (uint64_t)(*acc) + (t1 - t0);
    *acc = (sum >= (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)sum;
}

static inline void stage_end(uint32_t *acc, uint64_t t0) {
    stage_end_at(acc, t0, time_us_64());
}

static void stage_reset_cur(bool track) {
    memset(&s_cur_stage, 0, sizeof s_cur_stage);
    s_stage_last_exit_us = 0u;
    s_stage_tracking     = track;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static bool timed_burst_begin(void) {
    const uint64_t t0 = time_us_64();
    const bool ok = strobe_live_burst_begin(&s_cur.strobe);
    s_live_priming = ok;
    stage_end(&s_cur_stage.burst_us, t0);
    return ok;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static strobe_ring_wait_t timed_ring_poll(void) {
    const uint64_t t0 = time_us_64();
    const strobe_ring_wait_t rw = strobe_live_ring_poll(&s_cur.strobe);
    s_live_priming = (rw == STROBE_RING_WAIT);
    stage_end(&s_cur_stage.burst_us, t0);
    return rw;
}

static inline float f32_step_signed(float x, int32_t delta) {
    if (!isfinite(x) || delta == 0) return x;
    uint32_t u;
    memcpy(&u, &x, sizeof u);
    const int32_t ord = (u & 0x80000000u) ? -(int32_t)(u & 0x7FFFFFFFu) : (int32_t)u;
    const int64_t n   = (int64_t)ord + (int64_t)delta;
    if (n >= 0x7F800000ll)       u = 0x7F800000u;
    else if (n <= -0x7F800000ll) u = 0xFF800000u;
    else if (n >= 0)             u = (uint32_t)n;
    else                         u = 0x80000000u | (uint32_t)(-n);
    memcpy(&x, &u, sizeof x);
    return x;
}

// 1.74: Zero-loss static BSS deduplication (replaces separate bcfg/pcfg & bres/pres, -468 B;
// s_settle_ch5[256] removed via s_snap_ch5[0..511] ping-pong, -512 B -> 980 B saved).
static strobe_pattern_cfg_t    s_pat_cfg;
static strobe_pattern_result_t s_pat_res;

// 1.87 (FW-4): Precomputed speed-binned multi-frame schedule LUT (< 4 KiB BSS),
// fast-path latch, and post-burst deferred optical refine_shot_mic() state.
static strobe_mf_lut_t    s_mf_lut;
static bool               s_fast_path_shot;
static bool               s_deferred_mic_pending;
static detect_shot_snap_t s_deferred_mic_snap;
static int64_t            s_deferred_mic_ref_age_us;

// 1.74: Review 06/07 & Scope C (MIC_ONLY) / observables state (compact BSS).
static bool              s_custom_restore_blocked;
static shot_mic_mode_t   s_armed_trig_mode = SHOT_MIC_LOG;
static uint32_t          s_armed_ring_gen;
static bool              s_arm_beam_on;
static bool              s_beam_seen_on_armed;
static uint16_t          s_arm_beam_cfg_pm;
static uint16_t          s_arm_beam_applied_pm;
static uint32_t          s_last_warmup_ms   = UINT32_MAX;
static uint32_t          s_last_recovery_ms = UINT32_MAX;
static uint32_t          s_last_shot_end_ms;
static bool              s_have_last_shot_end;
static bool              s_armed_mic_had_overrun;
static uint32_t          s_shot_wave_gen; // distinguish this watch from calibration/previous shot

// 1.74: Firmware-owned supervised single-detected-shot lifecycle (Scope B).
typedef struct {
    uint32_t boot_session_id;
    uint32_t sup_session_id;
    uint32_t attempt_gen;
    uint32_t auth_nonce;
    uint32_t bound_shot_seq;
    uint32_t t_lease_exp_ms;
    uint32_t t_phase_exp_ms;
    uint32_t t_hard_exp_ms;
    uint32_t owner_lease_ms;
    uint32_t confirm_timeout_ms;
    uint8_t  prior_mic_mode;
    uint8_t  prior_mic_pat;
    uint8_t  state;            // shot_sup_state_t
    uint8_t  kind;             // shot_sup_kind_t
    uint8_t  req_trigger_mode; // shot_mic_mode_t or 0xFF
    uint8_t  req_mic_pat;      // shot_mic_backup_pat_t or 0xFF
    uint8_t  term_reason;      // shot_sup_term_t
    bool     cal_proven;
    bool     auth_consumed;
    bool     confirming_now;
} shot_sup_ctx_t;

static shot_sup_ctx_t s_sup;

uint32_t shot_sup_active_id(void) {
    return (s_sup.state == SHOT_SUP_IDLE || s_sup.state == SHOT_SUP_TERMINAL)
         ? 0u : s_sup.sup_session_id;
}

bool shot_sup_calibrating(void) { return s_sup.state == SHOT_SUP_CALIBRATING; }

static bool config_available(void) {
    return s_state == SHOT_IDLE && !shot_sup_active_id();
}

// 1.72-B / 1.85: Armed ch7 streaming acoustic tracker & live STA/LTA state (O(1) BSS).
static detect_mic_tracker_t     s_mic_tracker;
static detect_mic_stalta_t      s_mic_stalta;
static detect_mic_stalta_live_t s_mic_stalta_live;
static bool                     s_mic_only_use_stalta;
static detect_mic_onset_t       s_mic_onset;
static bool                     s_mic_armed_latch;
static uint64_t                 s_mic_first_late_group;

// 1.72-D: Hardware-synced live probe rate limiter & idle ch7 tap-to-wake tracker (O(1) BSS).
static bool                 s_have_probe;
static uint64_t             s_last_probe_us;
static detect_mic_tracker_t s_idle_tap_tracker;
static bool                 s_idle_mic_have_gen;
static uint32_t             s_idle_mic_gen;
static uint64_t             s_idle_mic_last_retired;
static uint64_t             s_idle_mic_read_us;
static uint32_t             s_mic_tap_seq;
static uint32_t             s_mic_tap_last_ms;
static uint16_t             s_mic_tap_last_peak;
static bool                 s_mic_tap_have_last;

// Static BSS snapshot buffers (A9 / D2(A): 16 KB total, NEVER on the stack).
static uint16_t s_snap_ch5[DETECT_SHOT_SNAP_MAX_SAMPLES];
static uint16_t s_snap_ch7[DETECT_SHOT_SNAP_MAX_SAMPLES];

static const char *const k_names[SHOT__COUNT] = {
    [SHOT_IDLE]      = "IDLE",
    [SHOT_ARMED]     = "ARMED",
    [SHOT_TRIGGERED] = "TRIGGERED",
    [SHOT_ANALYSING] = "ANALYSING",
    [SHOT_CAM_WAIT]  = "CAM_WAIT",
    [SHOT_FIRING]    = "FIRING",
    [SHOT_LOGGING]   = "LOGGING",
    [SHOT_ABORT]     = "ABORT",
    [SHOT_SETTLING]  = "SETTLING",
};

static uint32_t now_ms(void) { return to_ms_since_boot(get_absolute_time()); }

// Enter a state with a deadline (0: none). Audit SHOT-01: every state that
// waits on hardware has one, so a stuck engine ends the shot instead of the
// sequencer sitting in CAM_WAIT forever with the trigger high.
static void enter(shot_state_t s, uint32_t deadline_us) {
    s_state = s;
    if (s == SHOT_ARMED) {
        s_diag_armed_count = 0u;
        s_diag_last_drift = 0u;  // the arm baseline is the reference from here
    } else if (s == SHOT_TRIGGERED) {
        panel_notify_shot_triggered();
    }
    s_deadline_us = deadline_us ? time_us_64() + deadline_us : 0u;
}

static bool past_deadline(void) { return s_deadline_us && time_us_64() > s_deadline_us; }

const char *shot_state_name(shot_state_t s) {
    return (s < SHOT__COUNT && k_names[s]) ? k_names[s] : "?";
}
shot_state_t shot_state(void) { return s_state; }

bool shot_fast_poll_active(void) {
    const bool priming = s_state == SHOT_ANALYSING && s_shot_live &&
                         s_live_burst_started && s_live_priming && s_plan_dwell == DWELL_NONE;
    const bool optical = s_state == SHOT_ARMED && s_armed_trig_mode != SHOT_MIC_ONLY &&
        ((s_adc_fsm.state == DSHOT_ADC_QUIET_WAIT && s_adc_fsm.quiet_run_active) ||
         (s_adc_fsm.state == DSHOT_ADC_IN_PULSE && s_adc_fsm.have_prev &&
          s_adc_fsm.expected_group >= s_adc_fsm.pulse_start_group &&
          s_adc_fsm.expected_group - s_adc_fsm.pulse_start_group <= SHOT_FAST_CMP_MAX_US / 8u));
    if (!optical && !priming && s_state != SHOT_TRIGGERED) {
        // Count the first urgent service pass too, not just the time
        // between its exit and the end of the last deferred pass.
        s_fast_poll_until_us = (s_state == SHOT_ARMED || s_state == SHOT_ANALYSING)
                             ? time_us_64() + SHOT_FAST_CMP_MAX_US : 0u;
        return false;
    }
    // One wall-clock allowance across consecutive superloop deferrals.
    // New glitches can replace a candidate within a single ADC batch, and
    // deadband or stalled samples need not advance the quiet timer at all.
    // After expiry keep servicing I/O until a non-urgent pass rearms us.
    const uint64_t now = time_us_64();
    if (!s_fast_poll_until_us) s_fast_poll_until_us = now + SHOT_FAST_CMP_MAX_US;
    return now < s_fast_poll_until_us;
}

uint32_t shot_fast_lut_rebuild_count(void) { return s_mf_lut.rebuild_count; }
bool     shot_fast_lut_valid(void)         { return s_mf_lut.ready; }

bool shot_busy(void) {
    return s_state != SHOT_IDLE && s_state != SHOT_ARMED && s_state != SHOT_SETTLING;
}

const char *shot_end_text(shot_end_t e) {
    switch (e) {
        case SHOT_END_NONE:            return "none";
        case SHOT_END_FIRED:           return "FIRED: handshake complete, burst complete";
        case SHOT_END_HANDSHAKE:       return "HANDSHAKE: complete, no burst asked for";
        case SHOT_END_CAM_TIMEOUT:     return "CAM_TIMEOUT: trigger dropped, nothing fired, fault latched";
        case SHOT_END_REFUSED:         return "REFUSED: nothing was driven";
        case SHOT_END_ABORTED:         return "ABORTED: the rail went down, safe-off, or a fault latched mid-shot";
        case SHOT_END_ENGINE:          return "ENGINE FAULT: a PIO engine misbehaved; everything stopped, INTERNAL fault latched";
        case SHOT_END_NOT_IMPLEMENTED: return "NOT IMPLEMENTED: a detected pass has no ball speed yet; nothing timed or fired";
    }
    return "?";
}

static const char *lookup_name(uint32_t idx, const char *const *tbl, size_t n, const char *def) {
    return (idx < n && tbl[idx]) ? tbl[idx] : def;
}

const char *shot_clip_mode_name(shot_clip_mode_t m) {
    static const char *const k[] = { "fallback", "hybrid", "estimate" };
    return lookup_name((uint32_t)m, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_mic_mode_name(shot_mic_mode_t m) {
    static const char *const k[] = { "off", "log", "backup", "only" };
    return lookup_name((uint32_t)m, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_prof_req_name(uint8_t p) {
    static const char *const k[] = {
        "lut", "short", "mixed", "upstream_driver", "upstream_putter", "custom",
        "mic_driver", "mic_iron", "mic_wedge", "mic_short", "mic_mixed",
        "mic_putter", "mic_custom", "probe", "test",
    };
    return lookup_name((uint32_t)p, k, sizeof(k) / sizeof(k[0]), "none");
}

const char *shot_prof_exec_name(uint8_t p) {
    static const char *const k[] = {
        "none", "lut", "short", "mixed", "upstream_driver", "upstream_putter",
        "custom", "probe", "test",
    };
    return lookup_name((uint32_t)p, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_fallback_reason_name(uint8_t r) {
    static const char *const k[] = {
        "none", "lut_missing_bin", "lut_flagged_bin", "speed_invalid",
        "interval_uncertain", "saturated_clip", "sat_history_unknown",
        "window_clip_putter", "mic_backup_grace", "deliberate_upstream",
        "custom_refused",
    };
    return lookup_name((uint32_t)r, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_sat_history_name(uint8_t h) {
    if (h == (uint8_t)DETECT_SAT_HIST_NOT_APPLICABLE) return "na";
    static const char *const k[] = { "unknown", "known_clean", "observed_clipped" };
    return lookup_name((uint32_t)h, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_trig_source_name(uint8_t s) {
    static const char *const k[] = { "none", "optical", "mic_backup", "mic_only", "probe", "test" };
    return lookup_name((uint32_t)s, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_sup_state_name(shot_sup_state_t s) {
    static const char *const k[] = { "IDLE", "CALIBRATING", "WAIT_CONFIRM", "AUTHORIZED", "TERMINAL" };
    return lookup_name((uint32_t)s, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_sup_term_name(shot_sup_term_t t) {
    static const char *const k[] = {
        "none", "SHOT_COMPLETED", "SHOT_REFUSED", "SHOT_CAM_TIMEOUT",
        "SHOT_ABORTED_OR_ENGINE", "CANCELLED_BY_OWNER", "OWNER_SILENT",
        "TRANSPORT_DISCONNECTED", "PHASE_EXPIRED", "SESSION_TTL_EXPIRED",
        "FAULT_LATCHED", "CAL_FAILED", "ARM_DISARMED_AUTO", "MANUAL_LIVE_LOST",
    };
    return lookup_name((uint32_t)t, k, sizeof(k) / sizeof(k[0]), "?");
}

uint16_t shot_beam_cfg_duty_permille(void) {
    const float d = beam_duty();
    if (!isfinite(d) || d < 0.0f) return 0xFFFFu;
    const long pm = lroundf(d * 1000.0f);
    if (pm <= 0L) return 0u;
    return (pm > 250L) ? 250u : (uint16_t)pm;
}

static uint16_t beam_compare_permille(void) {
    const uint32_t lvl = beam_level();
    if (lvl == 0u) return 0u;
    const uint32_t top = beam_top();
    if (top > 0u) {
        const uint64_t period = (uint64_t)top + 1ull;
        const uint64_t pm = ((uint64_t)lvl * 1000ull + (period / 2ull)) / period;
        return (pm > 250ull) ? UINT16_MAX : (uint16_t)pm;
    }
    return UINT16_MAX;
}

uint16_t shot_beam_applied_duty_permille(void) {
    return beam_enabled() ? beam_compare_permille() : 0u;
}

const char *shot_mic_backup_pat_name(shot_mic_backup_pat_t p) {
    static const char *const k[] = { "driver", "iron", "wedge", "short", "mixed", "putter", "custom" };
    return lookup_name((uint32_t)p, k, sizeof(k) / sizeof(k[0]), "?");
}

const char *shot_mic_det_name(shot_mic_det_t d) {
    static const char *const k[] = { "auto", "tracker", "stalta" };
    return lookup_name((uint32_t)d, k, sizeof(k) / sizeof(k[0]), "?");
}

static void ensure_proto_init(void);

shot_mic_det_t shot_mic_det_effective(void) {
    ensure_proto_init();
    if (s_proto.mic_det == (uint8_t)SHOT_MIC_DET_STALTA)  return SHOT_MIC_DET_STALTA;
    if (s_proto.mic_det == (uint8_t)SHOT_MIC_DET_TRACKER) return SHOT_MIC_DET_TRACKER;
    return (s_cfg.mic_backup_pat == SHOT_MIC_PAT_PUTTER)
         ? SHOT_MIC_DET_STALTA : SHOT_MIC_DET_TRACKER;
}

// ---------------------------------------------------------------------------
// 1.73: Table-driven runtime-only prototyping parameters (zero flash schema
// change, zero Core-0 stack buffers, strict range & paired-invariant guards).
// ---------------------------------------------------------------------------

static const shot_proto_t k_proto_default = {
    .x_exit_mm        = STROBE_EXIT_CENTER_MM,
    .lut_delay_us     = STROBE_LUT_DELAY_US,
    .settle_min_ms    = SHOT_LIVE_SETTLE_MIN_US / 1000u,
    .settle_max_ms    = SHOT_LIVE_SETTLE_MAX_US / 1000u,
    .settle_drift     = SHOT_LIVE_SETTLE_MAX_DRIFT_CODES,
    .settle_span      = SHOT_LIVE_SETTLE_MAX_SPAN_CODES,
    .settle_p2p       = SHOT_LIVE_SETTLE_MAX_P2P_CODES,
    .settle_consec    = SHOT_LIVE_SETTLE_REQ_CONSEC,
    .iv_wdiff_us      = 10u,
    .iv_tdiff_us      = 200u,
    .probe_hold_us    = SHOT_PROBE_CAM_HOLD_US,
    .blocked_max_us   = DETECT_ADC_BLOCKED_MAX_US,
    .drift_blocks     = DETECT_ADC_DRIFT_BLOCKS,
    .cam_margin_us    = SHOT_LIVE_CAM_BUDGET_MARGIN_US,
    .tap_min_dev      = SHOT_MIC_TAP_MIN_DEV_DEFAULT,
    .tap_snr          = SHOT_MIC_TAP_SNR_DEFAULT,
    .tap_rise_us      = SHOT_MIC_TAP_RISE_MAX_US,
    .tap_debounce_ms  = SHOT_MIC_TAP_DEBOUNCE_MS,
    .mic_diag_min     = DETECT_MIC_ONSET_THRESH_MIN,
    .mix_n_short      = 2u,
    .mix_n_long       = 3u,
    .mix_short_w      = STROBE_D8_PULSE0_US,
    .mix_long_w       = 35u,
    .mix_spacing_mm   = 0.0f,
    .short_count      = BURST_PULSES_NOMINAL,
    .mic_short_count  = 5u,
    .short_w          = STROBE_D8_PULSE0_US,
    .short_spacing_mm = 0.0f,
    .upstream_kind    = (uint8_t)STROBE_UPSTREAM_DRIVER,
    .driver_w         = STROBE_D8_PULSE0_US,
    .putter_w         = STROBE_PUTTER_WIDTH_US,
    .putter_vmin      = STROBE_LUT_PUTTER_V_MIN_MPS,
    .putter_vmax      = STROBE_LUT_PUTTER_V_MAX_MPS,
    .mic_iron_v       = 35.0f,
    .mic_wedge_v      = 20.0f,
    .mic_short_v      = 20.0f,
    .piv_mode         = 1u,
    .piv_bg_frame     = 1u,
    .piv_max_frames   = STROBE_PIV_MAX_FRAMES_DEFAULT,
    .piv_gap_us       = STROBE_PIV_GAP_DEFAULT_US,
    .piv_period_us    = STROBE_PIV_PERIOD_DEFAULT_US,
    .piv_fov_mm       = STROBE_PIV_FOV_DEFAULT_MM,
    .piv_pulse_us     = STROBE_PIV_PULSE_DEFAULT_US,
    .piv_pair2_us     = 0u,
    .piv_exposure_mode        = (uint8_t)STROBE_PIV_EXP_INDOOR,
    .piv_outdoor_hold_us      = STROBE_PIV_OUTDOOR_HOLD_DEFAULT_US,
    .piv_outdoor_max_hold0_us = STROBE_PIV_OUTDOOR_MAX_HOLD0_DEF_US,
    .mic_det          = (uint8_t)SHOT_MIC_DET_AUTO,
    .mic_stalta_q8    = DETECT_MIC_STALTA_THR_Q8_DEFAULT,
    .mic_stalta_min_dev = DETECT_MIC_STALTA_MIN_DEV_DEFAULT,
};

#define PF_DESC(nm, fld, ty, fl, lo_v, hi_v) \
    { nm, (uint16_t)offsetof(shot_proto_t, fld), (uint8_t)(ty), (uint8_t)(fl), (float)(lo_v), (float)(hi_v) }

static const shot_param_desc_t k_param_descs[] = {
    PF_DESC("x_exit_mm",        x_exit_mm,        SHOT_PT_F32,         0u,          0.0f,    150.0f),
    PF_DESC("lut_delay_us",     lut_delay_us,     SHOT_PT_U32,         0u,          0.0f,   5000.0f),
    PF_DESC("settle_min_ms",    settle_min_ms,    SHOT_PT_U32,         0u,         50.0f,   5000.0f),
    PF_DESC("settle_max_ms",    settle_max_ms,    SHOT_PT_U32,         0u,       1000.0f,  30000.0f),
    PF_DESC("settle_drift",     settle_drift,     SHOT_PT_U16,         0u,          1.0f,    200.0f),
    PF_DESC("settle_span",      settle_span,      SHOT_PT_U16,         0u,          2.0f,    400.0f),
    PF_DESC("settle_p2p",       settle_p2p,       SHOT_PT_U16,         0u,          8.0f,   1000.0f),
    PF_DESC("settle_consec",    settle_consec,    SHOT_PT_U8,          0u,          1.0f,      8.0f),
    PF_DESC("iv_wdiff_us",      iv_wdiff_us,      SHOT_PT_U16,         0u,          0.0f,     50.0f),
    PF_DESC("iv_tdiff_us",      iv_tdiff_us,      SHOT_PT_U16,         0u,          0.0f,   2000.0f),
    PF_DESC("probe_hold_us",    probe_hold_us,    SHOT_PT_U32,         0u,        100.0f,  25000.0f),
    PF_DESC("blocked_max_us",   blocked_max_us,   SHOT_PT_U32,         0u,       2000.0f, 100000.0f),
    PF_DESC("drift_blocks",     drift_blocks,     SHOT_PT_U16,         0u,          5.0f,    250.0f),
    PF_DESC("cam_margin_us",    cam_margin_us,    SHOT_PT_U32,         0u,        200.0f,   5000.0f),
    PF_DESC("tap_min_dev",      tap_min_dev,      SHOT_PT_U16,         SHOT_PF_TAP, 12.0f,  2000.0f),
    PF_DESC("tap_snr",          tap_snr,          SHOT_PT_U8,          SHOT_PF_TAP,  3.0f,    32.0f),
    PF_DESC("tap_rise_us",      tap_rise_us,      SHOT_PT_U16,         SHOT_PF_TAP,100.0f, 20000.0f),
    PF_DESC("tap_debounce_ms",  tap_debounce_ms,  SHOT_PT_U16,         0u,         50.0f,   5000.0f),
    PF_DESC("mic_diag_min",     mic_diag_min,     SHOT_PT_U16,         0u,          8.0f,    500.0f),
    PF_DESC("mix_n_short",      mix_n_short,      SHOT_PT_U8,          SHOT_PF_PAT,  1.0f,     8.0f),
    PF_DESC("mix_n_long",       mix_n_long,       SHOT_PT_U8,          SHOT_PF_PAT,  0.0f,    12.0f),
    PF_DESC("mix_short_w",      mix_short_w,      SHOT_PT_U16,         SHOT_PF_PAT,  5.0f,   100.0f),
    PF_DESC("mix_long_w",       mix_long_w,       SHOT_PT_U16,         SHOT_PF_PAT,  5.0f,   100.0f),
    PF_DESC("mix_spacing_mm",   mix_spacing_mm,   SHOT_PT_F32_ZERO_OR, SHOT_PF_PAT, 25.0f,   150.0f),
    PF_DESC("short_count",      short_count,      SHOT_PT_U8,          SHOT_PF_PAT,  2.0f,    16.0f),
    PF_DESC("mic_short_count",  mic_short_count,  SHOT_PT_U8,          SHOT_PF_PAT,  2.0f,    16.0f),
    PF_DESC("short_w",          short_w,          SHOT_PT_U16_ZERO_OR, SHOT_PF_PAT,  5.0f,   100.0f),
    PF_DESC("short_spacing_mm", short_spacing_mm, SHOT_PT_F32_ZERO_OR, SHOT_PF_PAT, 25.0f,   150.0f),
    PF_DESC("upstream_kind",    upstream_kind,    SHOT_PT_UPSTREAM,    SHOT_PF_PAT,  0.0f,     1.0f),
    PF_DESC("driver_w",         driver_w,         SHOT_PT_U16,         SHOT_PF_PAT,  5.0f,   100.0f),
    PF_DESC("putter_w",         putter_w,         SHOT_PT_U16,         SHOT_PF_PAT,  5.0f,   100.0f),
    PF_DESC("putter_vmin",      putter_vmin,      SHOT_PT_F32,         SHOT_PF_PAT,  0.5f,     3.0f),
    PF_DESC("putter_vmax",      putter_vmax,      SHOT_PT_F32,         SHOT_PF_PAT,  1.5f,     8.0f),
    PF_DESC("mic_iron_v",       mic_iron_v,       SHOT_PT_F32,         SHOT_PF_PAT,  5.0f,    90.0f),
    PF_DESC("mic_wedge_v",      mic_wedge_v,      SHOT_PT_F32,         SHOT_PF_PAT,  5.0f,    90.0f),
    PF_DESC("mic_short_v",      mic_short_v,      SHOT_PT_F32,         SHOT_PF_PAT,  5.0f,    90.0f),
    PF_DESC("piv_mode",         piv_mode,         SHOT_PT_U8,          SHOT_PF_PAT,  0.0f,     1.0f),
    PF_DESC("piv_gap_us",       piv_gap_us,       SHOT_PT_U32,         SHOT_PF_PAT, 60.0f,   500.0f),
    PF_DESC("piv_period_us",    piv_period_us,    SHOT_PT_U32,         SHOT_PF_PAT, STROBE_PIV_PERIOD_MIN_US, STROBE_PIV_PERIOD_MAX_US),
    PF_DESC("piv_bg_frame",     piv_bg_frame,     SHOT_PT_U8,          SHOT_PF_PAT,  0.0f,     1.0f),
    PF_DESC("piv_fov_mm",       piv_fov_mm,       SHOT_PT_U32,         SHOT_PF_PAT,150.0f,   600.0f),
    PF_DESC("piv_max_frames",   piv_max_frames,   SHOT_PT_U8,          SHOT_PF_PAT,  2.0f,    16.0f),
    PF_DESC("piv_pulse_us",     piv_pulse_us,     SHOT_PT_U32,         SHOT_PF_PAT,  5.0f,    40.0f),
    PF_DESC("piv_pair2_us",     piv_pair2_us,     SHOT_PT_U16_ZERO_OR, SHOT_PF_PAT,1000.0f, 6000.0f),
    PF_DESC("piv_exposure_mode",        piv_exposure_mode,        SHOT_PT_PIV_EXP, SHOT_PF_PAT,   0.0f,    1.0f),
    PF_DESC("piv_outdoor_hold_us",      piv_outdoor_hold_us,      SHOT_PT_U16,     SHOT_PF_PAT, 110.0f,  500.0f),
    PF_DESC("piv_outdoor_max_hold0_us", piv_outdoor_max_hold0_us, SHOT_PT_U16,     SHOT_PF_PAT, 110.0f, 2500.0f),
    PF_DESC("mic_det",          mic_det,          SHOT_PT_U8,          0u,           0.0f,     2.0f),
    PF_DESC("mic_stalta_q8",    mic_stalta_q8,    SHOT_PT_U16,         0u,         384.0f,  8192.0f),
    PF_DESC("mic_stalta_min_dev",mic_stalta_min_dev,SHOT_PT_U16,       0u,           8.0f,  2000.0f),
};
#undef PF_DESC

static void ensure_proto_init(void) {
    if (!s_proto_inited) {
        s_proto        = k_proto_default;
        s_proto_inited = true;
    }
}

static bool proto_paired_ok(const shot_proto_t *p) {
    if (!p) return false;
    if (!detect_adc_transit_window_ok(s_cfg.min_transit_us, p->blocked_max_us)) return false;
    if (!(p->putter_vmin < p->putter_vmax)) return false;
    if ((uint32_t)p->mix_n_short + (uint32_t)p->mix_n_long > STROBE_PROFILE_MAX_PULSES) return false;
    // Paired-guard non-empty settling window:
    //   settle_min_ms + settle_consec * 100 ms < settle_max_ms
    // Leaves a legal sampling window; delayed polls or an unstable input may
    // still time out. Never shorten the separation between observed windows.
    const uint32_t step_ms = SHOT_LIVE_SETTLE_STEP_US / 1000u;
    if (p->settle_min_ms + (uint32_t)p->settle_consec * step_ms >= p->settle_max_ms) return false;
    if (p->piv_outdoor_max_hold0_us < p->piv_outdoor_hold_us) return false;
    return true;
}

static void reinit_idle_tap_tracker(void) {
    ensure_proto_init();
    const detect_mic_cfg_t tcfg = {
        .min_dev     = s_proto.tap_min_dev,
        .rise_max_us = s_proto.tap_rise_us,
        .snr_mult    = s_proto.tap_snr,
    };
    (void)detect_mic_tracker_init(&s_idle_tap_tracker, &tcfg);
    s_idle_mic_have_gen = false;
}

const shot_proto_t *shot_proto(void) {
    ensure_proto_init();
    return &s_proto;
}

size_t shot_param_count(void) {
    return sizeof(k_param_descs) / sizeof(k_param_descs[0]);
}

const shot_param_desc_t *shot_param_desc(size_t idx) {
    return (idx < shot_param_count()) ? &k_param_descs[idx] : NULL;
}

const shot_param_desc_t *shot_param_find(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0u; i < shot_param_count(); i++) {
        if (!strcmp(k_param_descs[i].name, name)) return &k_param_descs[i];
    }
    return NULL;
}

static size_t param_field_size(uint8_t type) {
    switch ((shot_param_type_t)type) {
        case SHOT_PT_U8:
        case SHOT_PT_UPSTREAM:
        case SHOT_PT_PIV_EXP:     return sizeof(uint8_t);
        case SHOT_PT_U16:
        case SHOT_PT_U16_ZERO_OR: return sizeof(uint16_t);
        case SHOT_PT_U32:         return sizeof(uint32_t);
        case SHOT_PT_F32:
        case SHOT_PT_F32_ZERO_OR: return sizeof(float);
        default:                  return 0u;
    }
}

shot_param_err_t shot_param_set_u32(const shot_param_desc_t *d, uint32_t v) {
    ensure_proto_init();
    if (!d) return SHOT_PARAM_ERR_UNKNOWN;
    if (!config_available()) return SHOT_PARAM_ERR_STATE;

    const uint32_t lo = (uint32_t)d->lo;
    const uint32_t hi = (uint32_t)d->hi;
    switch ((shot_param_type_t)d->type) {
    case SHOT_PT_U8:
    case SHOT_PT_U16:
    case SHOT_PT_U32:
    case SHOT_PT_UPSTREAM:
    case SHOT_PT_PIV_EXP:
        if (v < lo || v > hi) return SHOT_PARAM_ERR_RANGE;
        break;
    case SHOT_PT_U16_ZERO_OR:
        if (v != 0u && (v < lo || v > hi)) return SHOT_PARAM_ERR_RANGE;
        break;
    default:
        return SHOT_PARAM_ERR_RANGE;
    }

    shot_proto_t cand = s_proto;
    uint8_t *dst = (uint8_t *)&cand + d->off;
    if (d->type == SHOT_PT_U8 || d->type == SHOT_PT_UPSTREAM || d->type == SHOT_PT_PIV_EXP) {
        uint8_t x = (uint8_t)v;
        memcpy(dst, &x, sizeof x);
    } else if (d->type == SHOT_PT_U16 || d->type == SHOT_PT_U16_ZERO_OR) {
        uint16_t x = (uint16_t)v;
        memcpy(dst, &x, sizeof x);
    } else {
        memcpy(dst, &v, sizeof v);
    }
    if (!proto_paired_ok(&cand)) return SHOT_PARAM_ERR_PAIRED;
    s_proto = cand;
    if ((d->flags & SHOT_PF_PAT) != 0u) strobe_mf_lut_invalidate(&s_mf_lut);
    if ((d->flags & SHOT_PF_TAP) != 0u) reinit_idle_tap_tracker();
    return SHOT_PARAM_OK;
}

shot_param_err_t shot_param_set_f32(const shot_param_desc_t *d, float v) {
    ensure_proto_init();
    if (!d) return SHOT_PARAM_ERR_UNKNOWN;
    if (!config_available()) return SHOT_PARAM_ERR_STATE;
    if (!isfinite(v)) return SHOT_PARAM_ERR_RANGE;
    if (v == 0.0f) v = 0.0f;

    if (d->type == SHOT_PT_F32) {
        if (v < d->lo || v > d->hi) return SHOT_PARAM_ERR_RANGE;
    } else if (d->type == SHOT_PT_F32_ZERO_OR) {
        if (v != 0.0f && (v < d->lo || v > d->hi)) return SHOT_PARAM_ERR_RANGE;
    } else {
        return SHOT_PARAM_ERR_RANGE;
    }

    shot_proto_t cand = s_proto;
    memcpy((uint8_t *)&cand + d->off, &v, sizeof v);
    if (!proto_paired_ok(&cand)) return SHOT_PARAM_ERR_PAIRED;
    s_proto = cand;
    if ((d->flags & SHOT_PF_PAT) != 0u) strobe_mf_lut_invalidate(&s_mf_lut);
    return SHOT_PARAM_OK;
}

bool shot_proto_reset(uint8_t flag_mask) {
    ensure_proto_init();
    if (!config_available()) return false;
    if (flag_mask == 0u) {
        s_proto = k_proto_default;
        strobe_nonuniform_gaps_reset();
        strobe_mf_lut_invalidate(&s_mf_lut);
        reinit_idle_tap_tracker();
        return true;
    }
    shot_proto_t cand = s_proto;
    for (size_t i = 0u; i < shot_param_count(); i++) {
        if ((k_param_descs[i].flags & flag_mask) != 0u) {
            const size_t sz = param_field_size(k_param_descs[i].type);
            memcpy((uint8_t *)&cand + k_param_descs[i].off,
                   (const uint8_t *)&k_proto_default + k_param_descs[i].off, sz);
        }
    }
    if (!proto_paired_ok(&cand)) return false;
    s_proto = cand;
    if ((flag_mask & SHOT_PF_PAT) != 0u) {
        strobe_nonuniform_gaps_reset();
        strobe_mf_lut_invalidate(&s_mf_lut);
    }
    if ((flag_mask & SHOT_PF_TAP) != 0u) reinit_idle_tap_tracker();
    return true;
}

bool shot_mic_tap_reset(void) {
    if (s_state != SHOT_IDLE) return false;
    s_mic_tap_seq       = 0u;
    s_mic_tap_last_ms   = 0u;
    s_mic_tap_last_peak = 0u;
    s_mic_tap_have_last = false;
    return true;
}

// p has canonical derived edges. Check the same watched-prefix / tail split
// used at live launch, without changing the operator's explicit gaps.
static strobe_burst_err_t custom_profile_error(const strobe_profile_t *p) {
    const strobe_burst_err_t err = strobe_validate_live_profile(p, (uint32_t)STROBE_SW_MAX_US);
    if (err != STROBE_BURST_OK) return err;
    strobe_watch_plan_t wp;
    return strobe_live_watch_plan(p->t_rise_us, p->width_us, p->gap_us, p->count,
                                  strobe_profile_duration_us(p), STROBE_LIVE_WATCH_MAX_US, &wp)
         ? STROBE_BURST_OK : STROBE_BURST_SPAN;
}

bool shot_custom_valid(void) {
    return custom_profile_error(&s_cfg.custom) == STROBE_BURST_OK;
}

strobe_burst_err_t shot_set_custom_profile(const strobe_profile_t *prof) {
    if (!prof || !config_available()) return STROBE_BURST_COUNT;
    strobe_profile_t tmp = *prof;
    strobe_profile_finalize(&tmp);
    const strobe_burst_err_t err = custom_profile_error(&tmp);
    if (err != STROBE_BURST_OK) return err;
    s_cfg.custom = tmp;
    s_custom_restore_blocked = false;
    return STROBE_BURST_OK;
}

bool shot_clear_custom_profile(void) {
    if (!config_available()) return false;
    if (s_cfg.pattern_mode == STROBE_PAT_CUSTOM) {
        return false;
    }
    if ((s_cfg.mic_mode == SHOT_MIC_BACKUP || s_cfg.mic_mode == SHOT_MIC_ONLY) &&
        s_cfg.mic_backup_pat == SHOT_MIC_PAT_CUSTOM) {
        return false;
    }
    memset(&s_cfg.custom, 0, sizeof s_cfg.custom);
    return true;
}

bool shot_custom_restore_blocked(void) {
    return s_custom_restore_blocked;
}

void shot_fill_pattern_cfg(strobe_pattern_cfg_t *out, strobe_pattern_mode_t mode) {
    if (!out) return;
    ensure_proto_init();
    strobe_pattern_cfg_default(out, mode);
    out->hand            = s_cfg.hand;
    out->putter_vmin_mps = s_proto.putter_vmin;
    out->putter_vmax_mps = s_proto.putter_vmax;
    switch (mode) {
    case STROBE_PAT_LUT:
        out->short_width_us = s_proto.driver_w;
        out->long_width_us  = s_proto.putter_w;
        break;
    case STROBE_PAT_SHORT:
        out->count          = s_proto.short_count;
        out->short_width_us = s_proto.short_w;
        if (s_proto.short_spacing_mm > 0.0f) {
            out->spacing_um    = (uint32_t)lroundf(s_proto.short_spacing_mm * 1000.0f);
            out->force_uniform = true;
        } else {
            out->spacing_um    = 0u;
            out->force_uniform = false;
        }
        break;
    case STROBE_PAT_MIXED:
        out->n_short        = s_proto.mix_n_short;
        out->n_long         = s_proto.mix_n_long;
        out->short_width_us = s_proto.mix_short_w;
        out->long_width_us  = s_proto.mix_long_w;
        if (s_proto.mix_spacing_mm > 0.0f) {
            out->spacing_um    = (uint32_t)lroundf(s_proto.mix_spacing_mm * 1000.0f);
            out->force_uniform = true;
        } else {
            out->spacing_um    = 0u;
            out->force_uniform = false;
        }
        break;
    case STROBE_PAT_UPSTREAM:
        out->upstream_kind  = (strobe_upstream_kind_t)s_proto.upstream_kind;
        out->short_width_us = (out->upstream_kind == STROBE_UPSTREAM_PUTTER)
                            ? s_proto.putter_w : s_proto.driver_w;
        break;
    case STROBE_PAT_CUSTOM:
        out->custom = s_cfg.custom;
        break;
    default:
        break;
    }
}

const char *shot_probe_err_text(shot_probe_err_t e) {
    switch (e) {
        case SHOT_PROBE_OK:              return "ok";
        case SHOT_PROBE_ERR_WIDTH:       return "width outside 5..15 us";
        case SHOT_PROBE_ERR_STATE:       return "shot not IDLE (disarm first)";
        case SHOT_PROBE_ERR_RATE_LIMIT:  return "probe rate-limited (min 1500 ms interval)";
        case SHOT_PROBE_ERR_RAIL:        return "+5V rail not ready";
        case SHOT_PROBE_ERR_FAULT:       return "fault latched";
        case SHOT_PROBE_ERR_CAM_BUSY:    return "camera busy or trigger high";
        case SHOT_PROBE_ERR_ADC_OWNED:   return "bench capture or detect owns ADC";
        case SHOT_PROBE_ERR_STROBE:      return "strobe live mode not armed & calibrated";
        case SHOT_PROBE_ERR_BURST_BEGIN: return "ADC_MODE_BURST start failed";
        default:                         return "?";
    }
}

const char *shot_disarm_reason_name(shot_disarm_reason_t r) {
    switch (r) {
        case SHOT_DISARM_NONE:              return "none";
        case SHOT_DISARM_USER:              return "USER";
        case SHOT_DISARM_SETTLE_TIMEOUT:    return "SETTLE_TIMEOUT";
        case SHOT_DISARM_SETTLE_HOLD_LOST:  return "SETTLE_HOLD_LOST";
        case SHOT_DISARM_SETTLE_ADC_INIT:   return "SETTLE_ADC_INIT";
        case SHOT_DISARM_ARMED_DRIFT_FAULT:  return "ARMED_DRIFT_FAULT";
        case SHOT_DISARM_ARMED_HOLD_LOST:    return "ARMED_HOLD_LOST";
        case SHOT_DISARM_ARMED_HW_ERR:       return "ARMED_HW_ERR";
        case SHOT_DISARM_MIC_WARMUP_TIMEOUT: return "MIC_WARMUP_TIMEOUT";
        case SHOT_DISARM_SUPERVISED_END:     return "SUPERVISED_END";
        default:                             return "?";
    }
}

const shot_disarm_info_t *shot_last_disarm(void) { return &s_last_disarm; }

void shot_cfg_default(shot_cfg_t *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->x_ref_mm        = STROBE_EXIT_CENTER_MM;
    out->quiet_us        = DETECT_SHOT_QUIET_US_DEFAULT;
    out->min_transit_us  = DETECT_SHOT_MIN_TRANSIT_US_DEFAULT;
    out->hand            = STROBE_HAND_RH;
    out->pattern_mode    = STROBE_PAT_LUT;
    out->cam_timeout_us  = SHOT_CAM_TIMEOUT_DEFAULT;
    out->thr_high_delta  = DETECT_ADC_THR_HIGH_DEFAULT;
    out->thr_low_delta   = DETECT_ADC_THR_LOW_DEFAULT;
    out->armed_hpf_mode  = HPF_TRACK;
    out->clip_mode       = SHOT_CLIP_FALLBACK;
    out->clip_max_pct    = SHOT_CLIP_MAX_PCT_DEFAULT;
    out->clip_derate_pct = SHOT_CLIP_DERATE_PCT_DEFAULT;
    out->mic_diag        = true;
    out->mic_mode        = SHOT_MIC_LOG;
    out->mic_backup_pat  = SHOT_MIC_PAT_DRIVER;
    out->mic_grace_us    = SHOT_MIC_GRACE_DRIVER_US;
    out->mic_min_dev     = DETECT_MIC_STREAM_MIN_DEV_DEFAULT;
    out->mic_rise_max_us = DETECT_MIC_STREAM_RISE_MAX_DEFAULT;
    out->mic_snr_mult    = DETECT_MIC_STREAM_SNR_DEFAULT;
    out->fast_trigger    = true;
}

const shot_cfg_t *shot_cfg(void) { return &s_cfg; }

void shot_get_runtime_cfg(shot_runtime_cfg_t *out) {
    if (!out) return;
    out->cam_timeout_us  = s_cfg.cam_timeout_us;
    out->thr_high_delta  = s_cfg.thr_high_delta;
    out->thr_low_delta   = s_cfg.thr_low_delta;
    out->armed_hpf_mode  = s_cfg.armed_hpf_mode;
    out->clip_mode       = s_cfg.clip_mode;
    out->clip_max_pct    = s_cfg.clip_max_pct;
    out->clip_derate_pct = s_cfg.clip_derate_pct;
    out->mic_diag        = s_cfg.mic_diag;
    out->mic_mode        = s_cfg.mic_mode;
    out->mic_backup_pat  = s_cfg.mic_backup_pat;
    out->mic_grace_us    = s_cfg.mic_grace_us;
    out->mic_min_dev     = s_cfg.mic_min_dev;
    out->mic_rise_max_us = s_cfg.mic_rise_max_us;
    out->mic_snr_mult    = s_cfg.mic_snr_mult;
    out->fast_trigger    = s_cfg.fast_trigger;
}

static bool runtime_cfg_valid(const shot_runtime_cfg_t *rt) {
    if (!rt) return false;
    if (!detect_adc_thresholds_valid(0u, rt->thr_high_delta, rt->thr_low_delta)) return false;
    if (rt->cam_timeout_us < CAM_TIMEOUT_MIN_US || rt->cam_timeout_us > CAM_TIMEOUT_MAX_US) return false;
    if (rt->armed_hpf_mode != HPF_TRACK && rt->armed_hpf_mode != HPF_HOLD) return false;
    if (rt->clip_mode >= SHOT_CLIP__COUNT) return false;
    if (rt->clip_max_pct > SHOT_CLIP_MAX_PCT_LIMIT) return false;
    if (rt->clip_derate_pct > SHOT_CLIP_DERATE_PCT_LIMIT) return false;
    if (rt->mic_mode >= SHOT_MIC__COUNT) return false;
    if (rt->mic_backup_pat >= SHOT_MIC_PAT__COUNT) return false;
    if (rt->mic_grace_us < SHOT_MIC_GRACE_MIN_US || rt->mic_grace_us > SHOT_MIC_GRACE_MAX_US) return false;
    const detect_mic_cfg_t mc = {
        .min_dev     = rt->mic_min_dev,
        .rise_max_us = rt->mic_rise_max_us,
        .snr_mult    = rt->mic_snr_mult,
    };
    if (!detect_mic_cfg_valid(&mc)) return false;
    return true;
}

static void normalize_mic_mode(shot_mic_mode_t in_mode, bool in_diag,
                               shot_mic_mode_t *out_mode, bool *out_diag) {
    if (in_mode == SHOT_MIC_ONLY) {
        *out_mode = SHOT_MIC_ONLY;
        *out_diag = true;
    } else if (!in_diag) {
        *out_mode = SHOT_MIC_OFF;
        *out_diag = false;
    } else if (in_mode == SHOT_MIC_BACKUP) {
        *out_mode = SHOT_MIC_BACKUP;
        *out_diag = true;
    } else {
        *out_mode = SHOT_MIC_LOG;
        *out_diag = true;
    }
}

void shot_apply_runtime_cfg(shot_cfg_t *dst, const shot_runtime_cfg_t *rt) {
    if (!dst || !runtime_cfg_valid(rt)) return;
    dst->cam_timeout_us  = rt->cam_timeout_us;
    dst->thr_high_delta  = rt->thr_high_delta;
    dst->thr_low_delta   = rt->thr_low_delta;
    dst->armed_hpf_mode  = rt->armed_hpf_mode;
    dst->clip_mode       = rt->clip_mode;
    dst->clip_max_pct    = rt->clip_max_pct;
    dst->clip_derate_pct = rt->clip_derate_pct;
    normalize_mic_mode(rt->mic_mode, rt->mic_diag, &dst->mic_mode, &dst->mic_diag);
    dst->mic_backup_pat  = rt->mic_backup_pat;
    dst->mic_grace_us    = rt->mic_grace_us;
    dst->mic_min_dev     = rt->mic_min_dev;
    dst->mic_rise_max_us = rt->mic_rise_max_us;
    dst->mic_snr_mult    = rt->mic_snr_mult;
    dst->fast_trigger    = rt->fast_trigger;
}

void shot_set_runtime_cfg(const shot_runtime_cfg_t *rt) {
    if (!config_available() || !runtime_cfg_valid(rt)) return;
    if ((rt->mic_mode == SHOT_MIC_BACKUP || rt->mic_mode == SHOT_MIC_ONLY) &&
        rt->mic_backup_pat == SHOT_MIC_PAT_CUSTOM && !shot_custom_valid()) {
        return;
    }
    shot_apply_runtime_cfg(&s_cfg, rt);
}

// Apply the non-persisted threshold/timeout controls without altering other fields.
void shot_set_runtime_options(uint16_t high, uint16_t low, uint32_t timeout_us) {
    if (!config_available() || !detect_adc_thresholds_valid(0u, high, low) ||
        timeout_us < CAM_TIMEOUT_MIN_US || timeout_us > CAM_TIMEOUT_MAX_US) return;
    s_cfg.thr_high_delta = high;
    s_cfg.thr_low_delta = low;
    s_cfg.cam_timeout_us = timeout_us;
}

static bool sanitize_shot_cfg(const shot_cfg_t *c, shot_cfg_t *v) {
    shot_cfg_default(v);
    if (!c) return true;
    if (isfinite(c->x_ref_mm) && c->x_ref_mm >= 1.0f && c->x_ref_mm <= 100.0f)
        v->x_ref_mm = c->x_ref_mm;
    if (c->quiet_us >= 10u && c->quiet_us <= DETECT_SHOT_QUIET_US_MAX)
        v->quiet_us = c->quiet_us;
    if (c->min_transit_us >= 10u && c->min_transit_us <= 5000u) {
        if (!detect_adc_transit_window_ok(c->min_transit_us, shot_proto()->blocked_max_us)) return false;
        v->min_transit_us = c->min_transit_us;
    }
    if (c->hand < STROBE_HAND__COUNT)
        v->hand = c->hand;
    if (c->pattern_mode < STROBE_PAT__COUNT)
        v->pattern_mode = c->pattern_mode;
    if (c->cam_timeout_us >= CAM_TIMEOUT_MIN_US && c->cam_timeout_us <= CAM_TIMEOUT_MAX_US)
        v->cam_timeout_us = c->cam_timeout_us;
    if (detect_adc_thresholds_valid(0u, c->thr_high_delta, c->thr_low_delta)) {
        v->thr_high_delta = c->thr_high_delta;
        v->thr_low_delta  = c->thr_low_delta;
    }
    if (c->armed_hpf_mode == HPF_TRACK || c->armed_hpf_mode == HPF_HOLD)
        v->armed_hpf_mode = c->armed_hpf_mode;
    if (c->clip_mode < SHOT_CLIP__COUNT)
        v->clip_mode = c->clip_mode;
    if (c->clip_max_pct <= SHOT_CLIP_MAX_PCT_LIMIT)
        v->clip_max_pct = c->clip_max_pct;
    if (c->clip_derate_pct <= SHOT_CLIP_DERATE_PCT_LIMIT)
        v->clip_derate_pct = c->clip_derate_pct;
    if (c->mic_mode < SHOT_MIC__COUNT) {
        normalize_mic_mode(c->mic_mode, c->mic_diag, &v->mic_mode, &v->mic_diag);
    } else {
        v->mic_mode = c->mic_diag ? SHOT_MIC_LOG : SHOT_MIC_OFF;
        v->mic_diag = c->mic_diag;
    }
    if (c->mic_backup_pat < SHOT_MIC_PAT__COUNT)
        v->mic_backup_pat = c->mic_backup_pat;
    if (c->mic_grace_us >= SHOT_MIC_GRACE_MIN_US && c->mic_grace_us <= SHOT_MIC_GRACE_MAX_US)
        v->mic_grace_us = c->mic_grace_us;
    {
        const detect_mic_cfg_t mc = {
            .min_dev     = c->mic_min_dev,
            .rise_max_us = c->mic_rise_max_us,
            .snr_mult    = c->mic_snr_mult,
        };
        if (detect_mic_cfg_valid(&mc)) {
            v->mic_min_dev     = c->mic_min_dev;
            v->mic_rise_max_us = c->mic_rise_max_us;
            v->mic_snr_mult    = c->mic_snr_mult;
        }
    }
    v->fast_trigger = c->fast_trigger;
    v->custom = c->custom;
    strobe_profile_finalize(&v->custom);
    return true;
}

bool shot_set_cfg_checked(const shot_cfg_t *c) {
    // V132-N1: Refuse config mutations while a shot is armed or in flight so
    // s_adc_fsm.cfg and s_cfg never diverge mid-arm.
    if (!config_available()) return false;
    shot_cfg_t v;
    if (!sanitize_shot_cfg(c, &v)) return false;
    // 1.74 (Rev 07): Validate required CUSTOM profile at public API selection
    // before activating optical CUSTOM or acoustic CUSTOM.
    if (v.pattern_mode == STROBE_PAT_CUSTOM &&
        custom_profile_error(&v.custom) != STROBE_BURST_OK) {
        return false;
    }
    if ((v.mic_mode == SHOT_MIC_BACKUP || v.mic_mode == SHOT_MIC_ONLY) &&
        v.mic_backup_pat == SHOT_MIC_PAT_CUSTOM &&
        custom_profile_error(&v.custom) != STROBE_BURST_OK) {
        return false;
    }
    if (v.pattern_mode != s_cfg.pattern_mode) {
        strobe_mf_lut_invalidate(&s_mf_lut);
    }
    s_cfg = v;
    s_custom_restore_blocked = false;
    return true;
}

void shot_set_cfg(const shot_cfg_t *c) {
    (void)shot_set_cfg_checked(c);
}

void shot_restore_cfg(const shot_cfg_t *c) {
    if (!config_available()) return;
    shot_cfg_t v;
    if (!sanitize_shot_cfg(c, &v)) return;
    if (v.pattern_mode == STROBE_PAT_CUSTOM &&
        custom_profile_error(&v.custom) != STROBE_BURST_OK) {
        // 1.74 (Rev 07): Flash persisted CUSTOM without a RAM vector. Do NOT
        // silently substitute LUT or allow arming an empty CUSTOM; keep the
        // requested mode visible and explicitly block arming until reloaded
        // via `shot pat custom ...` or switched to another valid mode.
        memset(&v.custom, 0, sizeof v.custom);
        strobe_mf_lut_invalidate(&s_mf_lut);
        s_cfg = v;
        s_custom_restore_blocked = true;
        return;
    }
    if (v.pattern_mode != s_cfg.pattern_mode) {
        strobe_mf_lut_invalidate(&s_mf_lut);
    }
    s_cfg = v;
    s_custom_restore_blocked = false;
}

// V130-F1: Single owner for Pi-facing outputs (PIN_SYSTEM_READY, PIN_IRQ_OUT).
// Require live PIN_PI_3V3_SENSE (power_pi_3v3_sensed()) in addition to the
// FSM's Pi classification and ready rails so a sensed Pi power loss drops both
// pins immediately even while power_fsm is still in PS_RUNNING.
static bool pi_lines_allowed(void) {
    return power_pi_present() && power_pi_3v3_sensed() && power_rails_ready();
}

static void irq_pulse_clear(void) {
    gpio_put(PIN_IRQ_OUT, 0);
    s_irq_high   = false;
    s_irq_end_us = 0u;
}

static void irq_pulse_start(void) {
    if (!pi_lines_allowed()) {
        irq_pulse_clear();
        return;
    }
    gpio_put(PIN_IRQ_OUT, 1);
    s_irq_high   = true;
    s_irq_end_us = time_us_64() + SHOT_IRQ_PULSE_US;
}

static void irq_pulse_service(void) {
    if (!s_irq_high) return;
    if (!pi_lines_allowed() || time_us_64() >= s_irq_end_us) {
        irq_pulse_clear();
    }
}

static void clear_mic_latch(void) {
    s_mic_armed_latch       = false;
    s_mic_first_late_group  = 0u;
    memset(&s_mic_onset, 0, sizeof s_mic_onset);
}

static void record_streaming_onset(uint64_t ref_us) {
    const uint64_t t = s_mic_onset.t_onset_us;
    const uint64_t d = ref_us >= t ? ref_us - t : t - ref_us;
    const int32_t lead = (d > INT32_MAX) ? (ref_us >= t ? INT32_MAX : INT32_MIN)
                                        : (ref_us >= t ? (int32_t)d : -(int32_t)d);
    s_cur.mic_onset_lead_us = s_cur.mic.onset_lead_us = lead;
    s_cur.mic.valid        = true;
    s_cur.mic.onset_valid  = true;
    s_cur.mic.conv_err     = s_mic_only_use_stalta ? s_mic_stalta_live.conv_err : s_mic_tracker.conv_err;
    s_cur.mic.clipped      = s_mic_onset.clipped;
    s_cur.mic.baseline     = s_mic_onset.baseline;
    s_cur.mic.peak_dev     = s_mic_onset.peak_dev;
    s_cur.mic.rms_x16      = s_mic_onset.quiet_rms_x16;
    s_cur.mic.onset_thresh = s_mic_onset.thr_peak;
    s_cur.mic_rise_us      = s_mic_onset.rise_us;
    s_cur.mic_onset_t_ms   = (uint32_t)(t / 1000ull);
}

static void refine_shot_mic(const detect_shot_snap_t *snap, int64_t ref_age_us) {
    ensure_proto_init();
    if (s_cur.mic.onset_valid) {
        // Keep the observed onset even when it predates the optical snapshot.
        detect_shot_mic_t m;
        if (detect_shot_refine_mic_ex(snap, ref_age_us, s_proto.mic_diag_min, &m) && m.valid) {
            if (m.peak_dev > s_cur.mic.peak_dev) s_cur.mic.peak_dev = m.peak_dev;
            s_cur.mic.rms_x16  = m.rms_x16;
            s_cur.mic.samples  = m.samples;
            s_cur.mic.conv_err = s_cur.mic.conv_err || m.conv_err;
            s_cur.mic.clipped  = s_cur.mic.clipped  || m.clipped;
        }
    } else {
        (void)detect_shot_refine_mic_ex(snap, ref_age_us, s_proto.mic_diag_min, &s_cur.mic);
        if (s_cur.mic.onset_valid) s_cur.mic_onset_lead_us = s_cur.mic.onset_lead_us;
    }
}

static void init_armed_mic_tracker(void) {
    ensure_proto_init();
    clear_mic_latch();
    s_armed_mic_had_overrun = false;
    detect_mic_stalta_init(&s_mic_stalta);
    memset(&s_cur.mic_stalta, 0, sizeof s_cur.mic_stalta);
    memset(&s_mic_stalta_live, 0, sizeof s_mic_stalta_live);
    s_mic_only_use_stalta = (s_cfg.mic_mode == SHOT_MIC_ONLY &&
                             shot_mic_det_effective() == SHOT_MIC_DET_STALTA);
    if (s_mic_only_use_stalta) {
        const detect_mic_stalta_live_cfg_t scfg = {
            .thr_q8  = s_proto.mic_stalta_q8,
            .min_dev = s_proto.mic_stalta_min_dev,
        };
        (void)detect_mic_stalta_live_init(&s_mic_stalta_live, &s_mic_stalta, &scfg);
        memset(&s_mic_tracker, 0, sizeof s_mic_tracker);
    } else if (s_cfg.mic_mode == SHOT_MIC_BACKUP || s_cfg.mic_mode == SHOT_MIC_ONLY) {
        const detect_mic_cfg_t mcfg = {
            .min_dev     = s_cfg.mic_min_dev,
            .rise_max_us = s_cfg.mic_rise_max_us,
            .snr_mult    = s_cfg.mic_snr_mult,
        };
        (void)detect_mic_tracker_init(&s_mic_tracker, &mcfg);
    } else {
        memset(&s_mic_tracker, 0, sizeof s_mic_tracker);
    }
}

void shot_init(void) {
    s_state = SHOT_IDLE;
    s_deadline_us = 0u;
    s_seq = 0;
    s_have_last = false;
    s_snap_ok = false;
    memset(&s_mf_lut, 0, sizeof s_mf_lut);
    s_fast_poll_until_us = 0u;
    s_live_priming = false;
    s_fast_path_shot = false;
    s_deferred_mic_pending = false;
    memset(&s_deferred_mic_snap, 0, sizeof s_deferred_mic_snap);
    s_deferred_mic_ref_age_us = 0;
    memset(&s_cur_stage, 0, sizeof s_cur_stage);
    memset(&s_last_stage, 0, sizeof s_last_stage);
    s_stage_last_exit_us = 0u;
    s_stage_tracking = false;
    s_shot_live = false;
    s_live_burst_started = false;
    s_live_burst_need_5vin_refresh = false;
    s_plan_ready = false;
    s_plan_has_deadline = false;
    s_plan_target_fire_us = 0u;
    s_plan_t_fall_ref_us = 0u;
    s_phase_start_us = 0u;
    s_settle_next_us = 0u;
    s_settle_deadline_us = 0u;
    s_settle_have_prev = false;
    memset(s_settle_means, 0, sizeof s_settle_means);
    s_settle_consec = 0u;
    s_diag_last_mean = 0u;
    s_diag_last_p2p = 0u;
    s_diag_last_drift = 0u;
    memset(&s_last_disarm, 0, sizeof s_last_disarm);
    shot_cfg_default(&s_cfg);
    s_proto = k_proto_default;
    s_proto_inited = true;
    s_custom_restore_blocked = false;
    s_armed_trig_mode = SHOT_MIC_LOG;
    s_armed_ring_gen  = 0u;
    s_arm_beam_on     = false;
    s_beam_seen_on_armed = false;
    s_arm_beam_cfg_pm     = 0xFFFFu;
    s_arm_beam_applied_pm = 0u;
    s_last_warmup_ms      = UINT32_MAX;
    s_last_recovery_ms    = UINT32_MAX;
    s_last_shot_end_ms    = 0u;
    s_have_last_shot_end  = false;
    s_armed_mic_had_overrun = false;
    {
        const uint32_t keep_boot = s_sup.boot_session_id ? s_sup.boot_session_id : 0x5A170001u;
        memset(&s_sup, 0, sizeof s_sup);
        s_sup.boot_session_id  = keep_boot;
        s_sup.req_trigger_mode = 0xFFu;
        s_sup.req_mic_pat      = 0xFFu;
    }
    strobe_nonuniform_gaps_reset();
    s_armed_hpf = HPF_TRACK;
    memset(&s_adc_fsm, 0, sizeof s_adc_fsm);
    memset(&s_ch5_cursor, 0, sizeof s_ch5_cursor);
    memset(&s_cur, 0, sizeof s_cur);
    memset(&s_mic_tracker, 0, sizeof s_mic_tracker);
    detect_mic_stalta_init(&s_mic_stalta);
    memset(&s_mic_stalta_live, 0, sizeof s_mic_stalta_live);
    s_mic_only_use_stalta = false;
    clear_mic_latch();
    s_have_probe          = false;
    s_last_probe_us       = 0u;
    memset(&s_idle_tap_tracker, 0, sizeof s_idle_tap_tracker);
    s_idle_mic_have_gen     = false;
    s_idle_mic_gen          = 0u;
    s_idle_mic_last_retired = 0u;
    s_mic_tap_seq           = 0u;
    s_mic_tap_last_ms     = 0u;
    s_mic_tap_last_peak   = 0u;
    s_mic_tap_have_last   = false;
    adc_engine_set_shot_owned(false);
    strobe_live_set_shot_armed(false);
    gpio_put(PIN_SYSTEM_READY, 0);
    irq_pulse_clear();
}

// V132-F1: Treat an effectively dark beam (slices disabled, PWM compare 0, or
// zero duty) as not optically ready without modifying locked src/beam.c.
static bool beam_optically_active(void) {
    return beam_enabled() && beam_level() > 0u && beam_duty() > 0.0f;
}

// 1.74 (Scope C): Keep strobe_info_t (~360 B) on its own noinline leaf frame
// off shot_step() -> step_analysing()'s Core-0 critical stack path!
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static bool live_pacing_ready(void) {
    strobe_info_t si;
    strobe_info(&si);
    return si.live && si.live_in.interval_ok && si.live_in.budget_ok &&
           (double)si.budget_used_mc + s_cur.profile.charge_mc <= (double)STROBE_LIVE_BUDGET_MC + 1e-6;
}

static void record_disarm(shot_disarm_reason_t reason, uint16_t base_code) {
    const uint64_t now   = time_us_64();
    const uint64_t el_us = (now >= s_phase_start_us)
                         ? (now - s_phase_start_us) : 0u;
    const uint64_t el_ms = el_us / 1000u;
    if (s_state == SHOT_ARMED && s_diag_armed_count != 0u) {
        // Reduce only on disarm, not on the 125 ksps detection path.
        uint32_t sum = 0u;
        uint16_t lo = 4095u, hi = 0u;
        for (size_t i = 0; i < s_diag_armed_count; ++i) {
            const uint16_t v = s_diag_armed_batch[i] & 0x0FFFu;
            sum += v;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        s_diag_last_mean = (uint16_t)(sum / s_diag_armed_count);
        s_diag_last_p2p = (uint16_t)(hi - lo);
        s_diag_last_drift = (uint16_t)(s_diag_last_mean >= base_code
                            ? s_diag_last_mean - base_code : base_code - s_diag_last_mean);
    }
    s_last_disarm.reason     = reason;
    s_last_disarm.elapsed_ms = (el_ms <= UINT32_MAX) ? (uint32_t)el_ms : UINT32_MAX;
    s_last_disarm.last_mean  = s_diag_last_mean;
    s_last_disarm.last_p2p   = s_diag_last_p2p;
    s_last_disarm.last_drift = s_diag_last_drift;
    s_last_disarm.base_code  = base_code;
}

static void fill_multiframe_cfg(strobe_multiframe_cfg_t *c) {
    ensure_proto_init();
    c->gap_us               = s_proto.piv_gap_us;
    c->period_us            = s_proto.piv_period_us;
    c->fov_mm               = s_proto.piv_fov_mm;
    c->pulse_us             = s_proto.piv_pulse_us;
    c->pair2_us             = s_proto.piv_pair2_us;
    c->max_frames           = s_proto.piv_max_frames;
    c->bg_frame             = (s_proto.piv_bg_frame != 0u);
    c->exposure_mode        = s_proto.piv_exposure_mode;
    c->outdoor_hold_us      = s_proto.piv_outdoor_hold_us;
    c->outdoor_max_hold0_us = s_proto.piv_outdoor_max_hold0_us;
}

static void sync_cam_hold_from_frame_plan(void) {
    if (s_cur.frame_plan.frame_count > 1u) {
        s_cur.cam_req.hold_us = s_cur.frame_plan.hold0_us
            + (uint32_t)(s_cur.frame_plan.frame_count - 1u) * (uint32_t)s_cur.frame_plan.frame_period_us;
    } else {
        s_cur.cam_req.hold_us = strobe_profile_duration_us(&s_cur.profile) + CAM_HOLD_MARGIN_US;
        strobe_frame_plan_single(s_cur.cam_req.hold_us, 1u, &s_cur.frame_plan);
    }
}

static bool plan_piv_auto(bool fixed, float v_mps, strobe_profile_t *prof, strobe_frame_plan_t *fp) {
    strobe_multiframe_cfg_t mf;
    fill_multiframe_cfg(&mf);
    const strobe_plan_err_t pe = fixed
        ? strobe_plan_multiframe_fixed(&mf, prof, fp)
        : strobe_plan_multiframe(v_mps, &mf, prof, fp);
    return pe == STROBE_PLAN_OK;
}

static strobe_pattern_mode_t optical_planning_mode(void);
static strobe_pattern_result_t s_iv_probe;

static void shot_mf_lut_make_key(strobe_mf_lut_key_t *key) {
    memset(key, 0, sizeof(*key));
    fill_multiframe_cfg(&key->mf);
    const float p = detect_path_mm();
    uint32_t bits = 0u;
    memcpy(&bits, &p, sizeof bits);
    key->path_mm_bits = bits;
    key->pattern_mode = (uint8_t)s_cfg.pattern_mode;
    key->piv_mode     = s_proto.piv_mode;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void shot_mf_lut_ensure(void) {
    ensure_proto_init();
    if (s_proto.piv_mode == 0u || s_cfg.pattern_mode != STROBE_PAT_SHORT) {
        return;
    }
    strobe_mf_lut_key_t key;
    shot_mf_lut_make_key(&key);
    if (strobe_mf_lut_matches(&s_mf_lut, &key)) return;
    strobe_frame_plan_t fp_scratch;
    strobe_mf_lut_build(&s_mf_lut, &key, &s_iv_probe.profile, &fp_scratch);
}

static bool shot_fast_path_eligible(void) {
    if (s_cur.mic_only_triggered || s_cur.mic_backup_triggered) return false;
    if (!s_cfg.fast_trigger) return false;
    if (s_cfg.mic_mode == SHOT_MIC_ONLY) return false;
    ensure_proto_init();
    if (s_proto.piv_mode == 0u) return false;
    if (s_cfg.pattern_mode != STROBE_PAT_SHORT) return false;
    if (s_cur.det_ev.cmp_transit_us < SHOT_FAST_CMP_MIN_US ||
        s_cur.det_ev.cmp_transit_us > SHOT_FAST_CMP_MAX_US) return false;
    const float path_mm = detect_path_mm();
    if (!isfinite(path_mm) || path_mm <= 0.0f) return false;
    return true;
}

// Bind the ADC event before even the first failure exit (including failure
// to arm the pre-BURST alarm). No snapshot exists to recover this evidence.
static void bind_fast_optical_event(void) {
    detect_shot_event_t *ev = &s_cur.det_ev;
    if (s_armed_ring_gen != 0u && ev->sat_ring_gen == s_armed_ring_gen &&
        (ev->sat_history == DETECT_SAT_HIST_KNOWN_CLEAN ||
         ev->sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED)) {
        s_cur.evidence_flags |= SHOT_EV_RING_GEN_BOUND_SAT;
    } else {
        ev->sat_history = DETECT_SAT_HIST_UNKNOWN;
        ev->adc_sat_samples = DETECT_SAT_COUNT_UNKNOWN;
    }
    s_cur.refined.sat_history     = ev->sat_history;
    s_cur.refined.adc_sat_samples = ev->adc_sat_samples;
    s_cur.refined.adc_baseline    = ev->pre_edge_baseline_valid
                                  ? ev->pre_edge_baseline : s_adc_fsm.base_code;
    s_cur.refined.quality = (ev->fragments > 1u) ? DQ_CHATTER : DQ_OK;
    if (ev->sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED) {
        s_cur.refined.quality |= DQ_SATURATED;
    }
    s_cur.hand                 = s_cfg.hand;
    s_cur.pattern_mode         = STROBE_PAT_SHORT;
    s_cur.profile_requested    = SHOT_PROF_REQ_SHORT;
    s_cur.first_delay_time_ref = SHOT_DELAY_REF_OPTICAL_FALL;
    s_cur.clip_mode            = s_cfg.clip_mode;
    s_cur.clip_max_pct         = s_cfg.clip_max_pct;
    s_cur.clip_derate_pct      = s_cfg.clip_derate_pct;
    s_cur.lut_bin              = STROBE_LUT_NO_BIN;
    s_cur.lut_flags            = STROBE_LUT_F_OK;
    s_cur.interval_rejected    = true; // no FWHM interval or equivalence check
}

static bool build_mic_backup_profile(shot_mic_backup_pat_t pat, strobe_profile_t *out,
                                     strobe_frame_plan_t *fp_out);

static uint8_t mic_pat_to_prof_req(shot_mic_backup_pat_t pat) {
    switch (pat) {
        case SHOT_MIC_PAT_DRIVER: return (uint8_t)SHOT_PROF_REQ_MIC_DRIVER;
        case SHOT_MIC_PAT_IRON:   return (uint8_t)SHOT_PROF_REQ_MIC_IRON;
        case SHOT_MIC_PAT_WEDGE:  return (uint8_t)SHOT_PROF_REQ_MIC_WEDGE;
        case SHOT_MIC_PAT_SHORT:  return (uint8_t)SHOT_PROF_REQ_MIC_SHORT;
        case SHOT_MIC_PAT_MIXED:  return (uint8_t)SHOT_PROF_REQ_MIC_MIXED;
        case SHOT_MIC_PAT_PUTTER: return (uint8_t)SHOT_PROF_REQ_MIC_PUTTER;
        case SHOT_MIC_PAT_CUSTOM: return (uint8_t)SHOT_PROF_REQ_MIC_CUSTOM;
        default:                  return (uint8_t)SHOT_PROF_REQ_NONE;
    }
}

static uint8_t mic_pat_to_prof_exec(shot_mic_backup_pat_t pat) {
    switch (pat) {
        case SHOT_MIC_PAT_DRIVER: return (uint8_t)SHOT_PROF_EXEC_UPSTREAM_DRIVER;
        case SHOT_MIC_PAT_IRON:
        case SHOT_MIC_PAT_WEDGE:
        case SHOT_MIC_PAT_MIXED:  return (uint8_t)SHOT_PROF_EXEC_MIXED;
        case SHOT_MIC_PAT_SHORT:  return (uint8_t)SHOT_PROF_EXEC_SHORT;
        case SHOT_MIC_PAT_PUTTER: return (uint8_t)SHOT_PROF_EXEC_UPSTREAM_PUTTER;
        case SHOT_MIC_PAT_CUSTOM: return (uint8_t)SHOT_PROF_EXEC_CUSTOM;
        default:                  return (uint8_t)SHOT_PROF_EXEC_NONE;
    }
}

static uint8_t opt_mode_to_prof_req(strobe_pattern_mode_t mode) {
    switch (mode) {
        case STROBE_PAT_LUT:      return (uint8_t)SHOT_PROF_REQ_LUT;
        case STROBE_PAT_SHORT:    return (uint8_t)SHOT_PROF_REQ_SHORT;
        case STROBE_PAT_MIXED:    return (uint8_t)SHOT_PROF_REQ_MIXED;
        case STROBE_PAT_UPSTREAM:
            return (shot_proto()->upstream_kind == (uint8_t)STROBE_UPSTREAM_PUTTER)
                 ? (uint8_t)SHOT_PROF_REQ_UPSTREAM_PUTTER
                 : (uint8_t)SHOT_PROF_REQ_UPSTREAM_DRIVER;
        case STROBE_PAT_CUSTOM:   return (uint8_t)SHOT_PROF_REQ_CUSTOM;
        default:                  return (uint8_t)SHOT_PROF_REQ_NONE;
    }
}

// Called on a zeroed result: mark only the fields for which zero is data.
static void init_provenance_defaults(shot_result_t *r) {
    r->trigger_mode_req = 0xFFu;
    r->profile_requested = (uint8_t)SHOT_PROF_REQ_NONE;
    r->arm_beam_cfg_pm = r->arm_beam_applied_pm = r->trig_beam_applied_pm = UINT16_MAX;
    r->mic_rise_us = UINT16_MAX;
    r->mic_onset_t_ms = r->warmup_ms = r->trigger_latency_us = r->analysis_us = r->recovery_ms = UINT32_MAX;
    r->frame_plan.bg_frame_index = 0xFFu;
}

static void init_cur_provenance_defaults(void) {
    s_shot_wave_gen = strobe_live_wave_gen();
    init_provenance_defaults(&s_cur);
}

static bool arm_required_profiles_valid(void) {
    if (s_cfg.mic_mode != SHOT_MIC_ONLY) {
        if (s_custom_restore_blocked) return false;
        if (s_cfg.pattern_mode == STROBE_PAT_CUSTOM && !shot_custom_valid()) return false;
    }
    if (s_cfg.mic_mode == SHOT_MIC_BACKUP || s_cfg.mic_mode == SHOT_MIC_ONLY) {
        if (s_cfg.mic_backup_pat == SHOT_MIC_PAT_CUSTOM && !shot_custom_valid()) return false;
        if (s_cfg.mic_mode == SHOT_MIC_ONLY) {
            // IDLE only. Keep the validated charge for the SETTLING readiness
            // check; a trigger starts a fresh s_cur before analysis.
            if (!build_mic_backup_profile(s_cfg.mic_backup_pat, &s_cur.profile, NULL)) return false;
        }
    }
    return true;
}

static bool sup_allows_arm(void) {
    if (s_sup.state == (uint8_t)SHOT_SUP_IDLE || s_sup.state == (uint8_t)SHOT_SUP_TERMINAL) {
        return true; // legacy unsupervised path preserved
    }
    return (s_sup.state == (uint8_t)SHOT_SUP_WAIT_CONFIRM) && s_sup.confirming_now;
}

static void release_shot_hw_idle_nb(void) {
    clear_mic_latch();
    adc_engine_set_shot_owned(false);
    adc_engine_ensure_idle_nb();
    if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
    if (s_shot_live) strobe_live_set_shot_armed(false);
    s_shot_live                    = false;
    s_live_burst_started           = false;
    s_live_burst_need_5vin_refresh = false;
    s_armed_hpf                    = HPF_TRACK;
    s_armed_ring_gen               = 0u;
    s_ch5_cursor.synced            = false;
    s_idle_mic_have_gen            = false;
    memset(&s_adc_fsm, 0, sizeof s_adc_fsm);
    gpio_put(PIN_SYSTEM_READY, 0);
    enter(SHOT_IDLE, 0u);
}

static void disarm_armed_to_idle(shot_disarm_reason_t reason, uint16_t base_code) {
    if (s_shot_live && s_armed_trig_mode != SHOT_MIC_ONLY) beam_enable(false);
    gpio_put(PIN_SYSTEM_READY, 0);
    panel_clear_shot_trigger();
    record_disarm(reason, base_code);
    release_shot_hw_idle_nb();
}

bool shot_armed_live(void) {
    return s_state != SHOT_IDLE && !s_test && s_shot_live;
}

static bool arm_mic_only_enter(bool live, hpf_mode_t prev_hpf) {
    if (beam_enabled()) return false;
    if (live) strobe_live_set_shot_armed(true);
    if (!detect_hpf_set(HPF_TRACK)) {
        if (live) strobe_live_set_shot_armed(false);
        return false;
    }
    adc_engine_set_shot_owned(true);
    adc_engine_set_mode(ADC_MODE_ARMED);
    if (adc_engine_mode() != ADC_MODE_ARMED || !adc_ring_running() ||
        !adc_armed_cursor_sync(&s_ch5_cursor)) {
        adc_engine_set_shot_owned(false);
        adc_engine_set_mode(ADC_MODE_IDLE);
        if (live) {
            if (power_rails_ready()) detect_hpf_set(prev_hpf);
            strobe_live_set_shot_armed(false);
        }
        s_ch5_cursor.synced = false;
        gpio_put(PIN_SYSTEM_READY, 0);
        return false;
    }
    const uint64_t now_us = time_us_64();
    memset(&s_adc_fsm, 0, sizeof s_adc_fsm);
    s_test                         = false;
    s_shot_live                    = live;
    s_armed_hpf                    = HPF_TRACK;
    s_armed_trig_mode              = SHOT_MIC_ONLY;
    s_armed_ring_gen               = s_ch5_cursor.gen;
    s_arm_beam_on                  = false;
    s_beam_seen_on_armed           = false;
    s_arm_beam_cfg_pm              = shot_beam_cfg_duty_permille();
    s_arm_beam_applied_pm          = 0u;
    s_live_burst_started           = false;
    s_live_burst_need_5vin_refresh = false;
    s_phase_start_us               = now_us;
    s_settle_deadline_us           = now_us + SHOT_MIC_WARMUP_MAX_US;
    s_diag_have_settle_mean        = false;
    s_diag_last_mean               = 0u;
    s_diag_last_p2p                = 0u;
    s_diag_last_drift              = 0u;
    s_idle_mic_have_gen            = false;
    init_armed_mic_tracker();
    gpio_put(PIN_SYSTEM_READY, 0);
    enter(SHOT_SETTLING, 0u);
    return true;
}

bool shot_arm(bool on) {
    if (on) {
        if (s_state != SHOT_IDLE) return false;
        if (!sup_allows_arm()) return false;
        ensure_proto_init();
        if (!power_rails_ready() || fault_current() != FAULT_NONE) return false;
        if (strobe_live_armed() || !strobe_dry_gate_ready() ||
            camera_busy() || camera_trigger_is_high()) return false;
        if (adc_engine_bench_capture_active()) return false;
        // V131-F5: Refuse before touching HPF if a bench SM already owns detect.
        if (detect_armed()) return false;
        // 1.74 (Rev 07): Validate required optical and/or acoustic CUSTOM profiles.
        if (!arm_required_profiles_valid()) return false;

        // 1.74 (Scope C): Explicit opt-in beam-off acoustic-only DRY arm.
        // Requires detection beam OFF throughout (zero transient beam-on or optical checks).
        if (s_cfg.mic_mode == SHOT_MIC_ONLY) {
            return arm_mic_only_enter(false, HPF_TRACK);
        }

        // Optical / optical-backup DRY preconditions: beam enabled with nonzero duty.
        if (!beam_optically_active()) return false;

        // Option B (1.67): Capture a settled, flat pre-ball ch5 baseline from
        // the running ADC_MODE_IDLE ring BEFORE asserting HPF_HOLD or entering
        // ADC_MODE_ARMED (never latching mid-ball or blinded).
        uint16_t base_code = 0u;
        uint16_t base_p2p  = 0u;
        if (!adc_idle_ch5_baseline(NULL, SHOT_LIVE_SETTLE_WIN_SAMPLES,
                                   &base_code, &base_p2p) ||
            base_p2p > s_proto.settle_p2p) {
            return false;
        }

        const hpf_mode_t prev_hpf = detect_hpf_mode();
        const hpf_mode_t want_hpf = (s_cfg.armed_hpf_mode == HPF_HOLD) ? HPF_HOLD : HPF_TRACK;
        const detect_adc_cfg_t acfg = {
            .min_transit_us = s_cfg.min_transit_us,
            .quiet_us       = s_cfg.quiet_us,
            .blocked_max_us = s_proto.blocked_max_us,
            .thr_high_delta = s_cfg.thr_high_delta,
            .thr_low_delta  = s_cfg.thr_low_delta,
            .drift_blocks   = s_proto.drift_blocks,
            .check_drift    = (want_hpf == HPF_HOLD),
        };
        if (!detect_adc_init(&s_adc_fsm, &acfg, base_code)) {
            return false;
        }

        // Apply configured armed HPF mode (default HPF_TRACK; optional HPF_HOLD).
        if (!detect_hpf_set(want_hpf)) return false;

        // V130-F3 + Option B: Claim exclusive ADC ownership, start 4-ch
        // ADC_MODE_ARMED, and synchronize the incremental ch5 DMA cursor.
        // PIO2 SM0 / U15 is NOT armed or owned by the detected-shot path.
        adc_engine_set_shot_owned(true);
        adc_engine_set_mode(ADC_MODE_ARMED);
        if (adc_engine_mode() != ADC_MODE_ARMED || !adc_ring_running() ||
            !adc_armed_cursor_sync(&s_ch5_cursor)) {
            adc_engine_set_shot_owned(false);
            adc_engine_set_mode(ADC_MODE_IDLE);
            if (power_rails_ready()) detect_hpf_set(prev_hpf);
            s_ch5_cursor.synced = false;
            gpio_put(PIN_SYSTEM_READY, 0);
            return false;
        }

        detect_adc_set_ring_gen(&s_adc_fsm, s_ch5_cursor.gen);
        s_test                = false;
        s_shot_live           = false;
        s_armed_hpf           = want_hpf;
        s_armed_trig_mode     = s_cfg.mic_mode;
        s_armed_ring_gen      = s_ch5_cursor.gen;
        s_arm_beam_on         = beam_enabled();
        s_beam_seen_on_armed  = s_arm_beam_on;
        s_arm_beam_cfg_pm     = shot_beam_cfg_duty_permille();
        s_arm_beam_applied_pm = shot_beam_applied_duty_permille();
        s_phase_start_us      = time_us_64();
        s_last_warmup_ms      = 0u;
        s_last_recovery_ms    = s_have_last_shot_end
                              ? (uint32_t)(now_ms() - s_last_shot_end_ms) : UINT32_MAX;
        s_diag_last_mean      = base_code;
        s_diag_last_p2p       = base_p2p;
        s_diag_last_drift     = 0u;
        s_idle_mic_have_gen   = false;
        init_armed_mic_tracker();
        shot_mf_lut_ensure();
        gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);
        enter(SHOT_ARMED, 0u);
        return true;
    }

    // V130-F4: Disarming from SHOT_IDLE must NOT tear down a bench-owned detect SM
    // or overwrite a prior auto-disarm diagnostic snapshot.
    if (s_state == SHOT_IDLE) {
        gpio_put(PIN_SYSTEM_READY, 0);
        return true;
    }
    if (shot_busy()) return false;     // a shot in flight finishes first
    const uint16_t disarm_base = (s_state == SHOT_ARMED) ? s_adc_fsm.base_code : 0u;
    const bool was_live = s_shot_live;
    if (was_live && s_armed_trig_mode != SHOT_MIC_ONLY) beam_enable(false);
    gpio_put(PIN_SYSTEM_READY, 0);
    panel_clear_shot_trigger();
    record_disarm(SHOT_DISARM_USER, disarm_base);
    clear_mic_latch();
    adc_engine_set_shot_owned(false);
    adc_engine_set_mode(ADC_MODE_IDLE);
    if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
    if (was_live) strobe_live_set_shot_armed(false);
    s_shot_live                    = false;
    s_live_burst_started           = false;
    s_live_burst_need_5vin_refresh = false;
    s_armed_hpf                    = HPF_TRACK;
    s_armed_ring_gen               = 0u;
    s_ch5_cursor.synced            = false;
    s_idle_mic_have_gen            = false;
    memset(&s_adc_fsm, 0, sizeof s_adc_fsm);
    enter(SHOT_IDLE, 0u);
    return true;
}

bool shot_arm_live(void) {
    if (s_state != SHOT_IDLE) return false;
    if (!sup_allows_arm()) return false;
    ensure_proto_init();
    if (!power_rails_ready() || fault_current() != FAULT_NONE) return false;
    if (camera_busy() || camera_trigger_is_high()) return false;
    if (adc_engine_bench_capture_active() || detect_armed()) return false;
    if (strobe_live_shot_may_arm() != STROBE_OK) return false;
    if (!arm_required_profiles_valid()) return false;

    const hpf_mode_t prev_hpf = detect_hpf_mode();

    // 1.74 (Scope C): Genuine beam-off acoustic-only LIVE arm.
    // Imaging strobe IS armed & calibrated; detection beam MUST stay OFF throughout
    // (no transient beam_enable(true), no optical HPF settle, bounded mic warmup).
    if (s_cfg.mic_mode == SHOT_MIC_ONLY) {
        return arm_mic_only_enter(true, prev_hpf);
    }

    if (beam_level() == 0u || !(beam_duty() > 0.0f)) return false;

    // Inform strobe_live_service() before enabling beam/ARMED ADC so live
    // hold supervision switches atomically to strobe_live_may_hold_shot().
    strobe_live_set_shot_armed(true);
    if (!beam_enable(true)) {
        strobe_live_set_shot_armed(false);
        return false;
    }
    // F8: Hold HPF in TRACK (NOT armed mode yet!), leave detector DISARMED,
    // and keep PIN_SYSTEM_READY LOW while the newly lit beam & demodulator
    // settle until the monitored flat-run criteria pass in SHOT_SETTLING.
    if (!detect_hpf_set(HPF_TRACK)) {
        beam_enable(false);
        strobe_live_set_shot_armed(false);
        return false;
    }

    adc_engine_set_shot_owned(true);
    adc_engine_set_mode(ADC_MODE_ARMED);
    if (adc_engine_mode() != ADC_MODE_ARMED || !adc_ring_running()) {
        adc_engine_set_shot_owned(false);
        beam_enable(false);
        adc_engine_set_mode(ADC_MODE_IDLE);
        if (power_rails_ready()) detect_hpf_set(prev_hpf);
        strobe_live_set_shot_armed(false);
        gpio_put(PIN_SYSTEM_READY, 0);
        return false;
    }

    const uint64_t now_us = time_us_64();
    s_test               = false;
    s_shot_live          = true;
    s_armed_hpf          = (s_cfg.armed_hpf_mode == HPF_HOLD) ? HPF_HOLD : HPF_TRACK;
    s_armed_trig_mode    = s_cfg.mic_mode;
    s_armed_ring_gen     = 0u;
    s_arm_beam_on        = beam_enabled();
    s_beam_seen_on_armed = s_arm_beam_on;
    s_arm_beam_cfg_pm    = shot_beam_cfg_duty_permille();
    s_arm_beam_applied_pm = shot_beam_applied_duty_permille();
    s_live_burst_started = false;
    s_live_burst_need_5vin_refresh = false;
    s_phase_start_us     = now_us;
    s_settle_next_us     = now_us + (uint64_t)s_proto.settle_min_ms * 1000ull;
    s_settle_deadline_us = now_us + (uint64_t)s_proto.settle_max_ms * 1000ull;
    s_settle_have_prev   = false;
    memset(s_settle_means, 0, sizeof s_settle_means);
    s_settle_consec      = 0u;
    s_diag_have_settle_mean = false;
    s_diag_last_mean     = 0u;
    s_diag_last_p2p      = 0u;
    s_diag_last_drift    = 0u;
    s_idle_mic_have_gen  = false;
    init_armed_mic_tracker();
    shot_mf_lut_ensure();
    gpio_put(PIN_SYSTEM_READY, 0);
    enter(SHOT_SETTLING, 0u);
    return true;
}

bool shot_probe_start(uint32_t width_us, shot_probe_err_t *err_out, uint32_t *wait_ms_out) {
    if (wait_ms_out) *wait_ms_out = 0u;
    if (width_us < SHOT_PROBE_WIDTH_MIN_US || width_us > SHOT_PROBE_WIDTH_MAX_US) {
        if (err_out) *err_out = SHOT_PROBE_ERR_WIDTH;
        return false;
    }
    if (!config_available()) {
        if (err_out) *err_out = SHOT_PROBE_ERR_STATE;
        return false;
    }
    if (!power_rails_ready()) {
        if (err_out) *err_out = SHOT_PROBE_ERR_RAIL;
        return false;
    }
    if (fault_current() != FAULT_NONE) {
        if (err_out) *err_out = SHOT_PROBE_ERR_FAULT;
        return false;
    }
    if (camera_busy() || camera_trigger_is_high()) {
        if (err_out) *err_out = SHOT_PROBE_ERR_CAM_BUSY;
        return false;
    }
    if (adc_engine_bench_capture_active() || detect_armed()) {
        if (err_out) *err_out = SHOT_PROBE_ERR_ADC_OWNED;
        return false;
    }
    if (strobe_live_shot_may_arm() != STROBE_OK) {
        if (err_out) *err_out = SHOT_PROBE_ERR_STROBE;
        return false;
    }

    const uint64_t now_us     = time_us_64();
    const uint64_t min_gap_us = (uint64_t)SHOT_PROBE_MIN_INTERVAL_MS * 1000ull;
    if (s_have_probe && (now_us < s_last_probe_us || (now_us - s_last_probe_us) < min_gap_us)) {
        if (wait_ms_out) {
            const uint64_t rem_us = (now_us >= s_last_probe_us)
                                  ? (min_gap_us - (now_us - s_last_probe_us)) : min_gap_us;
            *wait_ms_out = (uint32_t)((rem_us + 999ull) / 1000ull);
        }
        if (err_out) *err_out = SHOT_PROBE_ERR_RATE_LIMIT;
        return false;
    }

    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count        = 1u;
    prof.width_us[0]  = width_us;
    prof.gap_us[0]    = 0u;
    prof.t_rise_us[0] = 0u;
    prof.span_us      = width_us;
    prof.charge_mc    = strobe_profile_charge_mc(&prof);
    if (strobe_validate_live_profile(&prof, SHOT_PROBE_WIDTH_MAX_US) != STROBE_BURST_OK) {
        if (err_out) *err_out = SHOT_PROBE_ERR_WIDTH;
        return false;
    }

    ensure_proto_init();
    s_fast_path_shot       = false;
    s_deferred_mic_pending = false;
    memset(&s_cur, 0, sizeof s_cur);
    init_cur_provenance_defaults();
    s_cur.t_ms                 = now_ms();
    s_cur.probe                = true;
    s_cur.hand                 = s_cfg.hand;
    s_cur.pattern_mode         = STROBE_PAT_CUSTOM;
    s_cur.lut_bin              = STROBE_LUT_NO_BIN;
    s_cur.lut_flags            = STROBE_LUT_F_OK;
    s_cur.profile              = prof;
    s_cur.req.strobe           = true;
    s_cur.cam_req.timeout_us   = s_cfg.cam_timeout_us;
    uint32_t probe_hold        = s_proto.probe_hold_us;
    if (s_proto.piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR &&
        probe_hold > (uint32_t)s_proto.piv_outdoor_hold_us) {
        probe_hold = (uint32_t)s_proto.piv_outdoor_hold_us;
    }
    s_cur.cam_req.hold_us      = probe_hold;
    strobe_frame_plan_single(s_cur.cam_req.hold_us, 1u, &s_cur.frame_plan);
    s_cur.trigger_source       = (uint8_t)SHOT_TRIG_SRC_PROBE;
    s_cur.profile_requested    = (uint8_t)SHOT_PROF_REQ_PROBE;
    s_cur.profile_executed     = (uint8_t)SHOT_PROF_EXEC_PROBE;
    s_cur.fallback_reason      = (uint8_t)SHOT_FB_NONE;
    s_cur.first_delay_time_ref = (uint8_t)SHOT_DELAY_REF_TEST_OR_PROBE;
    s_cur.speed_quality_code   = (uint8_t)SHOT_SPEED_Q_NA_NON_OPTICAL;
    s_cur.refined.sat_history  = (uint8_t)DETECT_SAT_HIST_NOT_APPLICABLE;
    s_cur.arm_beam_cfg_pm      = shot_beam_cfg_duty_permille();
    s_cur.arm_beam_applied_pm  = shot_beam_applied_duty_permille();
    s_cur.trig_beam_applied_pm = s_cur.arm_beam_applied_pm;

    adc_engine_set_shot_owned(true);
    strobe_live_set_shot_armed(true);
    stage_reset_cur(true);
    if (!timed_burst_begin()) {
        s_stage_tracking = false;
        strobe_live_set_shot_armed(false);
        adc_engine_set_shot_owned(false);
        adc_engine_ensure_idle_nb();
        if (err_out) *err_out = SHOT_PROBE_ERR_BURST_BEGIN;
        return false;
    }

    s_test                         = false;
    s_shot_live                    = true;
    s_live_burst_started           = true;
    s_live_burst_need_5vin_refresh = false;
    s_plan_ready                   = true;
    s_plan_has_deadline            = false;
    s_plan_target_fire_us          = 0u;
    s_plan_t_fall_ref_us           = now_us;
    s_plan_dwell                   = DWELL_NONE;
    s_last_probe_us                = now_us;
    s_have_probe                   = true;
    s_idle_mic_have_gen            = false;
    gpio_put(PIN_SYSTEM_READY, 0);
    enter(SHOT_ANALYSING, STROBE_LIVE_RING_TIMEOUT_US + 5000u);
    panel_note_test_or_probe();
    s_stage_last_exit_us           = time_us_64();
    if (err_out) *err_out = SHOT_PROBE_OK;
    return true;
}

void shot_mic_tap_status(shot_mic_tap_t *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->seq           = s_mic_tap_seq;
    out->last_tap_ms   = s_mic_tap_last_ms;
    out->last_peak_dev = s_mic_tap_last_peak;
    out->ready         = s_idle_mic_have_gen && s_idle_tap_tracker.ready;
    if (s_idle_tap_tracker.initialized) {
        out->baseline      = (uint16_t)((s_idle_tap_tracker.dc_mean_q4 + 8u) / 16u);
        out->quiet_rms_x16 = s_idle_tap_tracker.quiet_rms_q4;
        out->thr_peak      = s_idle_tap_tracker.thr_peak;
    }
}

void shot_mic_diag_status(shot_mic_diag_t *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->grace_active = s_mic_armed_latch;
    if (s_mic_only_use_stalta && s_mic_stalta_live.initialized) {
        out->ready         = s_mic_stalta_live.ready;
        out->baseline      = (uint16_t)((s_mic_stalta.dc_q12 + 2048u) >> 12);
        out->quiet_rms_x16 = s_mic_stalta_live.quiet_rms_x16;
        out->thr_peak      = s_mic_stalta_live.cfg.min_dev;
        out->thr_pre       = 0u;
        out->last_peak_dev = s_mic_stalta_live.last_peak_dev;
        out->max_dev       = s_mic_stalta_live.max_dev;
        out->onsets        = s_mic_stalta_live.onsets;
        out->slow_rejected = 0u;
    } else if (s_mic_tracker.initialized) {
        out->ready         = s_mic_tracker.ready;
        out->baseline      = (uint16_t)((s_mic_tracker.dc_mean_q4 + 8u) / 16u);
        out->quiet_rms_x16 = s_mic_tracker.quiet_rms_q4;
        out->thr_peak      = s_mic_tracker.thr_peak;
        out->thr_pre       = s_mic_tracker.thr_pre;
        out->last_peak_dev = s_mic_tracker.last_peak_dev;
        out->max_dev       = s_mic_tracker.max_dev;
        out->onsets        = s_mic_tracker.onsets;
        out->slow_rejected = s_mic_tracker.slow_rejected;
    }
}

uint32_t shot_adc_blocked_discarded(void) {
    return s_adc_fsm.blocked_discarded;
}

// 1.72-B / 1.80: Build a validated, speed-independent fallback strobe profile for the
// configured club acoustic-backup pattern (strictly within all live strobe limits).
static bool build_mic_backup_profile(shot_mic_backup_pat_t pat, strobe_profile_t *out,
                                     strobe_frame_plan_t *fp_out) {
    if (!out) return false;
    ensure_proto_init();
    strobe_frame_plan_t fp;
    memset(&fp, 0, sizeof fp);
    fp.bg_frame_index = 0xFFu;
    bool ok = false;

    if (pat == SHOT_MIC_PAT_CUSTOM) {
        if (!shot_custom_valid()) return false;
        *out = s_cfg.custom;
        strobe_profile_finalize(out);
        ok = true;
    } else if (s_proto.piv_mode != 0u) {
        if (pat >= SHOT_MIC_PAT__COUNT) return false;
        if (pat == SHOT_MIC_PAT_PUTTER) {
            // 1.85 (FW-1): 12-frame slow-movie PIV putt profile (11+1 BG x 15 us).
            strobe_multiframe_cfg_t mf;
            fill_multiframe_cfg(&mf);
            ok = (strobe_plan_multiframe_putter(&mf, out, &fp) == STROBE_PLAN_OK);
        } else {
            ok = plan_piv_auto(true, 0.0f, out, &fp);
        }
    } else {
        switch (pat) {
        case SHOT_MIC_PAT_DRIVER:
            ok = (strobe_build_upstream(STROBE_UPSTREAM_DRIVER, s_proto.driver_w, out) == STROBE_BURST_OK);
            break;
        case SHOT_MIC_PAT_IRON:
        case SHOT_MIC_PAT_MIXED:
            shot_fill_pattern_cfg(&s_pat_cfg, STROBE_PAT_MIXED);
            ok = (strobe_build_pattern(&s_pat_cfg, s_proto.mic_iron_v, &s_pat_res) == STROBE_PLAN_OK);
            if (ok) *out = s_pat_res.profile;
            break;
        case SHOT_MIC_PAT_WEDGE:
            shot_fill_pattern_cfg(&s_pat_cfg, STROBE_PAT_MIXED);
            ok = (strobe_build_pattern(&s_pat_cfg, s_proto.mic_wedge_v, &s_pat_res) == STROBE_PLAN_OK);
            if (ok) *out = s_pat_res.profile;
            break;
        case SHOT_MIC_PAT_SHORT:
            shot_fill_pattern_cfg(&s_pat_cfg, STROBE_PAT_SHORT);
            s_pat_cfg.count = s_proto.mic_short_count;
            ok = (strobe_build_pattern(&s_pat_cfg, s_proto.mic_short_v, &s_pat_res) == STROBE_PLAN_OK);
            if (ok) *out = s_pat_res.profile;
            break;
        case SHOT_MIC_PAT_PUTTER:
            ok = (strobe_build_upstream(STROBE_UPSTREAM_PUTTER, s_proto.putter_w, out) == STROBE_BURST_OK);
            break;
        default:
            return false;
        }
    }
    if (!ok || strobe_validate_live_profile(out, (uint32_t)STROBE_SW_MAX_US) != STROBE_BURST_OK) {
        return false;
    }
    if (fp.frame_count <= 1u) {
        strobe_frame_plan_single(strobe_profile_duration_us(out) + CAM_HOLD_MARGIN_US, 1u, &fp);
    }
    if (fp_out) *fp_out = fp;
    return true;
}

// Stop both engines now: the trigger to SIO low, the burst stopped with GPIO25
// SIO low. Records the strobe gate as the stopped engine showed it -- or, if the
// burst had already ended (the power FSM's safe-off runs first), as it was
// recorded then.
static void stop_engines(void) {
    camera_safe_off();
    if (s_cur.req.strobe) s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
    camera_poll(&s_cur.cam);
}

static void end_shot(shot_end_t e) {
    // The gate as the strobe engine recorded it when it stopped, on every path --
    // FIRED included -- so the shot and the strobe record never disagree.
    s_live_burst_need_5vin_refresh = false;
    s_stage_tracking = false;
    if (s_cur.req.strobe) s_cur.gate = s_cur.strobe.gate;
    s_cur.end = e;
    s_cur.ended_in = s_state;
    enter(SHOT_LOGGING, 0u);
}

static void engine_fault(void) {
    stop_engines();
    fault_raise(FAULT_INTERNAL);
    end_shot(SHOT_END_ENGINE);
}

bool shot_test_start(const shot_test_req_t *req, shot_result_t *out) {
    // A refused bench handshake must not replace the supervised shot report.
    if (shot_sup_active_id() && !out) return false;
    // V131-F1: Never allocate a 584 B shot_result_t on Core 0's stack.
    // When busy or invalid, write the refusal record directly to s_last without
    // disturbing an in-flight s_cur.
    if (!req || !config_available() || camera_busy()) {
        shot_result_t *r = shot_sup_active_id() ? out : &s_last;
        memset(r, 0, sizeof *r);
        init_provenance_defaults(r);
        r->test      = true;
        r->end       = SHOT_END_REFUSED;
        r->lut_bin   = STROBE_LUT_NO_BIN;
        if (req) r->req = *req;
        r->cam_start = CAM_START_BUSY;
        r->t_ms      = now_ms();
        r->ended_in  = s_state;
        r->profile_requested = SHOT_PROF_REQ_TEST;
        r->trigger_source = SHOT_TRIG_SRC_TEST;
        r->speed_quality_code = SHOT_SPEED_Q_NA_NON_OPTICAL;
        r->refined.sat_history = DETECT_SAT_HIST_NOT_APPLICABLE;
        if (r != &s_last) return false;
        s_last.seq = ++s_seq;
        s_have_last      = true;
        if (out) *out = s_last;
        return false;
    }

    // s_state == SHOT_IDLE: s_cur is idle and safe to populate in place.
    s_fast_path_shot       = false;
    s_deferred_mic_pending = false;
    memset(&s_cur, 0, sizeof s_cur);
    init_cur_provenance_defaults();
    stage_reset_cur(false);
    s_cur.test                 = true;
    s_cur.end                  = SHOT_END_REFUSED;
    s_cur.lut_bin              = STROBE_LUT_NO_BIN;
    s_cur.req                  = *req;
    s_cur.trigger_source       = (uint8_t)SHOT_TRIG_SRC_TEST;
    s_cur.profile_requested    = (uint8_t)SHOT_PROF_REQ_TEST;
    s_cur.profile_executed     = req->strobe ? (uint8_t)SHOT_PROF_EXEC_TEST : (uint8_t)SHOT_PROF_EXEC_NONE;
    s_cur.first_delay_time_ref = (uint8_t)SHOT_DELAY_REF_TEST_OR_PROBE;
    s_cur.speed_quality_code   = (uint8_t)SHOT_SPEED_Q_NA_NON_OPTICAL;
    s_cur.refined.sat_history  = (uint8_t)DETECT_SAT_HIST_NOT_APPLICABLE;
    s_cur.arm_beam_cfg_pm      = shot_beam_cfg_duty_permille();
    s_cur.arm_beam_applied_pm  = shot_beam_applied_duty_permille();
    s_cur.trig_beam_applied_pm = s_cur.arm_beam_applied_pm;

    // The handshake's hold covers the whole burst (or multi-frame DRY test sequence).
    const cam_multi_t *use_multi = (req->multi.frame_count > 1u) ? &req->multi : NULL;
    s_cur.cam_req.first_delay_us = req->first_delay_us;
    s_cur.cam_req.timeout_us     = req->timeout_us;
    cam_plan_t plan;
    if (use_multi) {
        // The test CLI is trigger-only in multi-frame mode. A uniform burst
        // has no frame assignments and may straddle a dark gap. Never truncate
        // a cadence to fit LINK_SHOT_FRAMES or publish an invalid frame count.
        const uint64_t per = (uint64_t)use_multi->gap_us + (uint64_t)use_multi->hold_rest_us;
        if (req->strobe || per > UINT16_MAX) {
            s_cur.plan_err = CAM_PLAN_HOLD;
            goto refused;
        }
        s_cur.plan_err = cam_plan_make_multi(&s_cur.cam_req, use_multi, clock_get_hz(clk_sys), &plan);
        if (s_cur.plan_err != CAM_PLAN_OK) goto refused;
        s_cur.cam_req.hold_us = use_multi->hold0_us + (use_multi->frame_count - 1u) * (uint32_t)per;
        s_cur.frame_plan.frame_count     = use_multi->frame_count;
        s_cur.frame_plan.frame_gap_us    = (uint16_t)use_multi->gap_us;
        s_cur.frame_plan.frame_period_us = (uint16_t)per;
        s_cur.frame_plan.hold0_us        = use_multi->hold0_us;
        s_cur.frame_plan.hold_rest_us    = use_multi->hold_rest_us;
    } else {
        s_cur.cam_req.hold_us = req->strobe
                              ? strobe_burst_duration_us(&req->burst) + CAM_HOLD_MARGIN_US
                              : req->hold_us;
        s_cur.plan_err = cam_plan_make(&s_cur.cam_req, clock_get_hz(clk_sys), &plan);
        if (s_cur.plan_err != CAM_PLAN_OK) goto refused;
        strobe_frame_plan_single(s_cur.cam_req.hold_us, req->strobe ? 1u : 0u, &s_cur.frame_plan);
    }

    // The strobe engine first, holding at its gate; then the camera, whose FIRE
    // opens it. In that order nothing can be missed: a FIRE before the gate was
    // armed is cleared by the arm, and there is no camera running yet to raise one.
    if (req->strobe &&
        !strobe_gated_arm(&req->burst, req->timeout_us + CAM_ENGINE_MARGIN_US, &s_cur.strobe)) {
        s_cur.gate = s_cur.strobe.gate;
        // An arm that failed AFTER its engine ran past the gate is not a refusal:
        // it is an engine that did what its program cannot. Say so.
        if (s_cur.gate == STROBE_GATE_OPENED) {
            fault_raise(FAULT_INTERNAL);
            s_cur.end = SHOT_END_ENGINE;
        }
        goto refused;
    }

    s_cur.cam_start = camera_start(&plan);
    if (s_cur.cam_start != CAM_START_OK) {
        if (req->strobe) s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
        if (s_cur.gate == STROBE_GATE_OPENED) {       // nothing should have opened it
            fault_raise(FAULT_INTERNAL);
            s_cur.end = SHOT_END_ENGINE;
        }
        goto refused;
    }
    camera_poll(&s_cur.cam);

    s_cur.end = SHOT_END_NONE;
    s_test    = true;
    enter(SHOT_CAM_WAIT, req->timeout_us + CAM_ENGINE_MARGIN_US);
    panel_note_test_or_probe();
    if (out) *out = s_cur;
    return true;

refused:
    // Logged like any other shot, so `cam` shows the last refusal too.
    s_cur.profile_executed = SHOT_PROF_EXEC_NONE;
    s_cur.seq      = ++s_seq;
    s_cur.t_ms     = now_ms();
    s_cur.ended_in = s_state;
    s_last         = s_cur;
    s_have_last    = true;
    if (out) *out  = s_last;
    return false;
}

// SHOT_CAM_WAIT: the trigger is high and the strobe engine (if asked for) holds
// at its gate.
static void step_cam_wait(void) {
    // F2: Poll camera FIRST so an authoritative camera-decoded FIRE timestamp
    // is ALWAYS handed to strobe_gated_note_fire() BEFORE strobe_gated_poll()
    // inspects the strobe SM (never replacing real FIRE with poll time `now`).
    cam_run_state_t c = camera_poll(&s_cur.cam);

    switch (c) {
    case CAM_RUN_READY:
    case CAM_RUN_DONE: {
        // Both strobes seen: FIRE is given or due. FIRING's deadline is the latest
        // the trigger can still be up, plus the margin.
        uint32_t hz = s_cur.cam.plan.sys_hz;
        if (s_cur.req.strobe && s_cur.strobe.live && hz > 0u) {
            uint32_t fire_us = (uint32_t)cam_cycles_to_us(s_cur.cam.res.fire_cycles, hz);
            if (!strobe_gated_note_fire(s_cur.cam.t_start_us + (uint64_t)fire_us)) {
                stop_engines();
                end_shot(SHOT_END_ABORTED);
                return;
            }
            if (c == CAM_RUN_DONE) strobe_gated_note_cam_done();
        }
        uint32_t end_cycles = cam_release_after_fire_cycles(&s_cur.cam.plan,
                                                            s_cur.cam.res.fire_cycles);
        uint32_t end_us = (uint32_t)cam_cycles_to_us(end_cycles, hz) + 1u;
        enter(SHOT_FIRING, end_us + CAM_ENGINE_MARGIN_US);
        return;
    }
    case CAM_RUN_TIMEOUT:
        // The 7a abort path. The program dropped the trigger and raised no FIRE.
        // Stop the strobe engine and read its gate. CAM_TIMEOUT -- and its "nothing
        // fired" -- is certified only by a gate the stopped engine shows CLOSED.
        // Anything else contradicts the camera's report (independent review
        // 2026-11-10, H7-F2): an engine fault, never a clean timeout.
        if (s_cur.req.strobe) {
            s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
            if (s_cur.gate != STROBE_GATE_CLOSED) {
                engine_fault();
                return;
            }
        }
        fault_raise(FAULT_CAM_TIMEOUT);
        end_shot(SHOT_END_CAM_TIMEOUT);
        return;
    case CAM_RUN_BAD_WORD:
    case CAM_RUN_NO_REPORT:
        engine_fault();
        return;
    case CAM_RUN_ABORTED:
        stop_engines();
        end_shot(SHOT_END_ABORTED);
        return;
    default:
        break;     // still WAITING
    }

    strobe_gated_t g = STROBE_GATED_IDLE;
    if (s_cur.req.strobe) g = strobe_gated_poll(&s_cur.strobe);
    camera_service_tx();

    // The strobe engine ended while the camera still waits: the rail, safe-off,
    // a fault, continuous live supervision loss, or a live ring abort took it down.
    if (s_cur.req.strobe && g == STROBE_GATED_FINISHED) {
        stop_engines();
        end_shot(s_cur.strobe.outcome == STROBE_RUN_ABORT_POWER ||
                 s_cur.strobe.outcome == STROBE_RUN_ABORT_FAULT ||
                 (s_cur.strobe.live && (s_cur.strobe.outcome == STROBE_RUN_NO_ADC ||
                                        s_cur.strobe.outcome == STROBE_RUN_READBACK_LOST)) ||
                 fault_current() != FAULT_NONE ? SHOT_END_ABORTED : SHOT_END_ENGINE);
        if (s_cur.end == SHOT_END_ENGINE) fault_raise(FAULT_INTERNAL);
        return;
    }
    if (past_deadline()) engine_fault();
}

// SHOT_FIRING: FIRE is given or due; the trigger is held; the burst plays.
static void step_firing(void) {
    cam_run_state_t c = camera_poll(&s_cur.cam);
    if (c == CAM_RUN_BAD_WORD || c == CAM_RUN_NO_REPORT) { engine_fault(); return; }
    if (c == CAM_RUN_ABORTED) { stop_engines(); end_shot(SHOT_END_ABORTED); return; }

    if (!s_cur.req.strobe) {
        if (c == CAM_RUN_DONE) { end_shot(SHOT_END_HANDSHAKE); return; }
        if (past_deadline()) engine_fault();
        return;
    }

    // F2: Inform live strobe engine of camera exposure END BEFORE polling
    // strobe_gated_poll() so Phase B can NEVER launch after camera release!
    if (c == CAM_RUN_DONE && s_cur.strobe.live) {
        strobe_gated_note_cam_done();
    }

    strobe_gated_t g = strobe_gated_poll(&s_cur.strobe);
    // Top up PIO1 multi-frame TX FIFO right after strobe_gated_poll() (including
    // Phase A -> Phase B freeze & strobe_live_measure_window() handoff).
    camera_service_tx();

    // The camera has finished its hold -- so it passed its FIRE long ago -- and
    // the gate is still shut: the FIRE did not reach the strobe engine.
    if (c == CAM_RUN_DONE && g == STROBE_GATED_HELD) { engine_fault(); return; }

    if (g == STROBE_GATED_FINISHED) {
        if (!s_test && s_cur.strobe.live) {
            strobe_gated_copy_peak_ma(s_cur.pulse_peak_ma);
        }
        strobe_run_t o = s_cur.strobe.outcome;
        if (o == STROBE_RUN_OPEN_LOAD) {
            // Every programmed edge ran; reject the shot without losing that evidence.
            s_cur.pulses_fired = (uint8_t)s_cur.strobe.burst.count;
        }
        if (o == STROBE_RUN_OPEN_LOAD || o == STROBE_RUN_ABORT_POWER || o == STROBE_RUN_ABORT_FAULT ||
            (s_cur.strobe.live && (o == STROBE_RUN_NO_ADC || o == STROBE_RUN_READBACK_LOST ||
                                   o == STROBE_RUN_GATE_CUT))) {
            stop_engines();
            end_shot(SHOT_END_ABORTED);
            return;
        }
        if (o != STROBE_RUN_OK) { engine_fault(); return; }
        if (c == CAM_RUN_DONE) {
            s_cur.pulses_fired = (uint8_t)s_cur.strobe.burst.count;
            end_shot(SHOT_END_FIRED);
            return;
        }
        // The burst is over; the remaining hold (including any BG frame) still runs.
    }
    if (past_deadline()) engine_fault();
}

// V140-F1: Verify that every attainable speed and LUT bin across the refined
// crossing-uncertainty interval [ref->speed_lo_mps, ref->speed_hi_mps] produces
// a valid, materially equivalent pulse train (identical active slot mask / pulse
// count / slot-0 usage, per-slot width diff <= 10 us, first-slot target timing
// spread <= 200 us). Uses static scratch so Core 0 stack does not grow.
static bool first_delay_target_us_s64(float speed_mps, uint32_t first_slot_offset_us,
                                      int64_t *target_out) {
    ensure_proto_init();
    strobe_first_delay_t fd = strobe_compute_first_delay(
        speed_mps, s_proto.x_exit_mm, s_cfg.x_ref_mm,
        STROBE_LUT_READINESS_US, s_proto.lut_delay_us,
        first_slot_offset_us, 0u);
    if (!fd.valid) return false;
    *target_out = fd.late ? -(int64_t)fd.late_us : (int64_t)fd.first_delay_us;
    return true;
}

// Shared interval-consistency scratch (declared above; keeps 208 B
// strobe_profile_t off Core 0 stack without duplicating static BSS).

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static bool plan_interval_consistent(const strobe_pattern_cfg_t *pcfg,
                                     const detect_shot_refined_t *ref,
                                     const strobe_pattern_result_t *nom,
                                     uint8_t *bad_flags_out) {
    if (!pcfg || !ref || !nom) return false;
    ensure_proto_init();
    const float v_lo  = ref->speed_lo_mps;
    const float v_hi  = ref->speed_hi_mps;
    const float v_nom = ref->speed_mps;
    if (!isfinite(v_lo) || !isfinite(v_hi) || v_lo <= 0.0f ||
        v_lo > v_nom || v_nom > v_hi) {
        return false;
    }

    strobe_pattern_result_t *const probe = &s_iv_probe;
    const uint32_t max_wdiff_us  = s_proto.iv_wdiff_us;
    const int64_t  max_tdiff_us  = (int64_t)s_proto.iv_tdiff_us;

    uint32_t off_lo = nom->first_slot_offset_us;
    uint32_t off_hi = nom->first_slot_offset_us;
    size_t   first_slot_idx = 0u;

    // 1. Pulse-shape equivalence across [v_lo, v_hi] for speed-dependent modes
    //    (UPSTREAM and CUSTOM have fixed pulse shapes, but STILL undergo step 2
    //    launch-time equivalence below; V141-F1).
    if (pcfg->mode == STROBE_PAT_LUT) {
        if (nom->used_fallback || nom->lut_bin > STROBE_LUT_BIN_MAX) return false;
        const float blo_f = floorf(v_lo);
        const float bhi_f = floorf(v_hi);
        if (blo_f < 0.0f || bhi_f > (float)STROBE_LUT_BIN_MAX) return false;

        const uint32_t bin_lo = (uint32_t)blo_f;
        const uint32_t bin_hi = (uint32_t)bhi_f;
        const strobe_lut_bin_t *nom_entry = strobe_lut_get(pcfg->hand, nom->lut_bin);
        if (!nom_entry) return false;
        while (first_slot_idx < STROBE_LUT_SLOTS && nom_entry->width_us[first_slot_idx] == 0u) {
            first_slot_idx++;
        }
        if (first_slot_idx >= STROBE_LUT_SLOTS) return false;

        uint8_t reject_mask = STROBE_LUT_F_HARD_MASK;
        if (pcfg->require_slot0) reject_mask |= STROBE_LUT_F_NO_SLOT0;

        for (uint32_t b = bin_lo; b <= bin_hi; b++) {
            const strobe_lut_bin_t *entry = strobe_lut_get(pcfg->hand, b);
            const uint8_t flags = entry ? entry->flags : STROBE_LUT_F_MISSING;
            if (!entry || (flags & reject_mask) != 0u) {
                if (bad_flags_out) *bad_flags_out = flags;
                return false;
            }
            for (size_t s = 0u; s < STROBE_LUT_SLOTS; s++) {
                const bool act_a = (entry->width_us[s] > 0u);
                const bool act_b = (nom_entry->width_us[s] > 0u);
                if (act_a != act_b) return false;
                const uint32_t wa = entry->width_us[s];
                const uint32_t wb = nom_entry->width_us[s];
                const uint32_t wd = (wa >= wb) ? (wa - wb) : (wb - wa);
                if (wd > max_wdiff_us) return false;
            }
            // Verify runtime profile build succeeds cleanly inside this bin too.
            float v_eval = (float)b + 0.5f;
            if (v_eval < v_lo) v_eval = v_lo;
            if (v_eval > v_hi) v_eval = v_hi;
            if (strobe_build_pattern(pcfg, v_eval, probe) != STROBE_PLAN_OK ||
                probe->used_fallback || probe->profile.count != nom->profile.count) {
                return false;
            }
        }

        if (strobe_build_pattern(pcfg, v_lo, probe) != STROBE_PLAN_OK ||
            probe->used_fallback || probe->profile.count != nom->profile.count) {
            return false;
        }
        off_lo = probe->first_slot_offset_us;
        if (strobe_build_pattern(pcfg, v_hi, probe) != STROBE_PLAN_OK ||
            probe->used_fallback || probe->profile.count != nom->profile.count) {
            return false;
        }
        off_hi = probe->first_slot_offset_us;
    } else if (pcfg->mode == STROBE_PAT_SHORT || pcfg->mode == STROBE_PAT_MIXED) {
        if (strobe_build_pattern(pcfg, v_lo, probe) != STROBE_PLAN_OK ||
            probe->profile.count != nom->profile.count) {
            return false;
        }
        off_lo = probe->first_slot_offset_us;
        for (uint32_t i = 0u; i < nom->profile.count; i++) {
            const uint32_t wa = probe->profile.width_us[i];
            const uint32_t wb = nom->profile.width_us[i];
            if (((wa >= wb) ? (wa - wb) : (wb - wa)) > max_wdiff_us) return false;
        }
        if (strobe_build_pattern(pcfg, v_hi, probe) != STROBE_PLAN_OK ||
            probe->profile.count != nom->profile.count) {
            return false;
        }
        off_hi = probe->first_slot_offset_us;
        for (uint32_t i = 0u; i < nom->profile.count; i++) {
            const uint32_t wa = probe->profile.width_us[i];
            const uint32_t wb = nom->profile.width_us[i];
            if (((wa >= wb) ? (wa - wb) : (wb - wa)) > max_wdiff_us) return false;
        }
    }

    // 2. Launch-time equivalence across ALL speeds in [v_lo, v_hi] for ALL modes
    //    (V141-F1 + V142-F2):
    //    - When first_slot_idx == 0 (or travel_coeff >= 0), target(v) is monotonic
    //      in v so |t_lo - t_hi| <= max_tdiff_us is exact (preserving 200 us controls).
    //    - When first_slot_idx > 0 AND travel_coeff < 0 (opposite-signed separately
    //      rounded slot offset and travel time), target(v) is an integer bounded
    //      within +/-1.0 us of the continuous sum R + D + (A + B) / v across ALL
    //      real/float v in [v_lo, v_hi], so floor(c_max + 1) - ceil(c_min - 1)
    //      provably upper-bounds the discrete spread over every interior speed!
    int64_t t_lo = 0, t_hi = 0;
    if (!first_delay_target_us_s64(v_lo, off_lo, &t_lo) ||
        !first_delay_target_us_s64(v_hi, off_hi, &t_hi)) {
        return false;
    }
    const int64_t tdiff = (t_lo >= t_hi) ? (t_lo - t_hi) : (t_hi - t_lo);
    if (tdiff > max_tdiff_us) return false;

    if (first_slot_idx > 0u && s_proto.x_exit_mm < s_cfg.x_ref_mm) {
        // The slot can nearly cancel travel, and base can nearly cancel the
        // quotient. Widen each operation BEFORE cancellation, not just the
        // final sum. Slot position (um) and base (us) are exact small integers.
        const float slot = (float)strobe_nonuniform_slot_pos_um(first_slot_idx);
        const float base = (float)STROBE_LUT_READINESS_US + (float)s_proto.lut_delay_us;
        const float dx = s_proto.x_exit_mm - s_cfg.x_ref_mm;
        const float travel_lo = f32_step_signed(f32_step_signed(dx, -1) * 1000.0f, -1);
        const float travel_hi = f32_step_signed(f32_step_signed(dx, +1) * 1000.0f, +1);
        const float comb_lo = f32_step_signed(travel_lo + slot, -1);
        const float comb_hi = f32_step_signed(travel_hi + slot, +1);
        // Both speeds are positive. Select the extremizing denominator
        // independently, including when the coefficient straddles zero.
        const float q_lo = f32_step_signed(comb_lo / (comb_lo < 0.0f ? v_lo : v_hi), -1);
        const float q_hi = f32_step_signed(comb_hi / (comb_hi < 0.0f ? v_hi : v_lo), +1);
        const float c_min_lo = f32_step_signed(base + q_lo, -1);
        const float c_max_hi = f32_step_signed(base + q_hi, +1);
        const float t_min_f = ceilf(c_min_lo - 1.0f);
        const float t_max_f = floorf(c_max_hi + 1.0f);
        if (!isfinite(t_min_f) || !isfinite(t_max_f) ||
            t_min_f < -4.0e18f || t_max_f > 4.0e18f) return false;
        const int64_t t_min_bound = (int64_t)t_min_f;
        const int64_t t_max_bound = (int64_t)t_max_f;
        if ((t_max_bound - t_min_bound) > max_tdiff_us) return false;
    }
    return true;
}

// F1: Pre-enable gate evaluated INSIDE camera_start_for_deadline()'s IRQ-masked
// bracket immediately before pio_sm_set_enabled(CAM_PIO, ..., true).
static bool shot_live_pre_enable_ok(void *ctx) {
    const uint32_t cam_timeout_us = *(const uint32_t *)ctx;
    return strobe_gated_budget_ok_at_launch(cam_timeout_us);
}

static void apply_built_pattern_provenance(bool is_clip_plan, float clip_v_plan) {
    s_cur.profile       = s_pat_res.profile;
    s_cur.lut_bin       = (!s_pat_res.used_fallback && s_pat_res.lut_bin <= STROBE_LUT_BIN_MAX)
                        ? (uint8_t)s_pat_res.lut_bin : (uint8_t)STROBE_LUT_NO_BIN;
    s_cur.lut_flags     = s_pat_res.lut_flags;
    s_cur.used_fallback = s_pat_res.used_fallback;
    if (is_clip_plan) {
        s_cur.clip_plan_used = !s_pat_res.used_fallback && s_pat_cfg.mode != STROBE_PAT_CUSTOM &&
                               s_pat_cfg.mode != STROBE_PAT_UPSTREAM;
        if (s_cur.clip_plan_used) s_cur.clip_plan_speed_mps = clip_v_plan;
    }
    if (s_pat_res.used_fallback) {
        const bool is_putt_fb = (s_pat_res.profile.count == 6u && s_pat_res.profile.span_us >= 140000u);
        s_cur.profile_executed = is_putt_fb ? (uint8_t)SHOT_PROF_EXEC_UPSTREAM_PUTTER
                                            : (uint8_t)SHOT_PROF_EXEC_UPSTREAM_DRIVER;
        s_cur.fallback_reason  = (s_pat_res.lut_flags & STROBE_LUT_F_MISSING)
                               ? (uint8_t)SHOT_FB_LUT_MISSING_BIN
                               : (uint8_t)SHOT_FB_LUT_FLAGGED_BIN;
    } else {
        s_cur.profile_executed = (s_pat_cfg.mode == STROBE_PAT_LUT)    ? (uint8_t)SHOT_PROF_EXEC_LUT
                               : (s_pat_cfg.mode == STROBE_PAT_SHORT)  ? (uint8_t)SHOT_PROF_EXEC_SHORT
                               : (s_pat_cfg.mode == STROBE_PAT_MIXED)  ? (uint8_t)SHOT_PROF_EXEC_MIXED
                               : (s_pat_cfg.mode == STROBE_PAT_CUSTOM) ? (uint8_t)SHOT_PROF_EXEC_CUSTOM
                               : (s_pat_cfg.upstream_kind == STROBE_UPSTREAM_PUTTER
                                  ? (uint8_t)SHOT_PROF_EXEC_UPSTREAM_PUTTER
                                  : (uint8_t)SHOT_PROF_EXEC_UPSTREAM_DRIVER);
        s_cur.fallback_reason  = (uint8_t)SHOT_FB_NONE;
    }
}

static bool launch_interval_consistent(const detect_shot_refined_t *ref) {
    if (!ref) return false;
    ensure_proto_init();
    const float v_lo  = ref->speed_lo_mps;
    const float v_hi  = ref->speed_hi_mps;
    const float v_nom = ref->speed_mps;
    if (!isfinite(v_lo) || !isfinite(v_hi) || v_lo <= 0.0f ||
        v_lo > v_nom || v_nom > v_hi) {
        return false;
    }
    // Below 2 m/s there is no speed-based deadline. A range crossing
    // that threshold cannot certify a consistent launch policy.
    if (v_lo < STROBE_V_MIN_MPS) return v_hi < STROBE_V_MIN_MPS;
    int64_t t_lo = 0, t_hi = 0;
    if (!first_delay_target_us_s64(v_lo, 0u, &t_lo) ||
        !first_delay_target_us_s64(v_hi, 0u, &t_hi)) {
        return false;
    }
    const int64_t tdiff = (t_lo >= t_hi) ? (t_lo - t_hi) : (t_hi - t_lo);
    return tdiff <= (int64_t)s_proto.iv_tdiff_us;
}

static bool plan_interval_consistent_piv(const strobe_multiframe_cfg_t *mf,
                                         const detect_shot_refined_t *ref,
                                         const strobe_frame_plan_t *nom) {
    if (!mf || !ref || !launch_interval_consistent(ref)) return false;
    // Preserve V140-F1: two legal profiles need not be equivalent. Check
    // pulse count, assignment and width at both ends of the speed interval.
    // The extra chip pulse at v_extra_f1 and the change to fast PIV at v_fast
    // can mask count changes; the 7 m/s boundary changes the straddle gap.
    // Outdoor Mode uses 1 pulse/frame on f1..fN without those Indoor straddle
    // discontinuities (its 1-vs-2 pulse f0 transition changes pulse_frame_idx).
    const float lo = ref->speed_lo_mps, hi = ref->speed_hi_mps;
    float speeds[4] = { lo, hi };
    unsigned probes = 2u;
    if (mf->exposure_mode == (uint8_t)STROBE_PIV_EXP_INDOOR) {
        float v_extra_f1 = 0.0f, v_fast = 0.0f;
        strobe_multiframe_crossovers(mf->period_us, &v_extra_f1, &v_fast);
        if (lo < 7.0f && hi >= 7.0f) return false;
        // With pair2 enabled the extra f1 pulse is monotonic above 7 m/s.
        // If the window admits it, a crossing necessarily changes count or
        // pulse_frame_idx[2] below. If it cannot fit, there is no crossover.
        if (mf->pair2_us == 0u) {
            if ((lo < v_extra_f1 && hi >= v_extra_f1) || (lo < v_fast && hi >= v_fast)) {
                return false;
            }
        }
    } else if (lo < 4.0f && hi >= 4.0f && mf->pulse_us != 15u) {
        // Outdoor pulses are placed relative to frame close. The width
        // change can move a pulse back inside the FOV at 4 m/s, hiding a
        // frame-count change between otherwise equivalent endpoints.
        speeds[probes++] = f32_step_signed(4.0f, -1);
        speeds[probes++] = 4.0f;
    }
    strobe_frame_plan_t probe_fp;
    for (unsigned i = 0u; i < probes; ++i) {
        const strobe_profile_t *p = &s_iv_probe.profile;
        if (strobe_plan_multiframe(speeds[i], mf, &s_iv_probe.profile, &probe_fp) != STROBE_PLAN_OK ||
            p->count != s_pat_res.profile.count ||
            probe_fp.frame_period_us != nom->frame_period_us ||
            memcmp(probe_fp.pulse_frame_idx, nom->pulse_frame_idx, p->count) != 0) return false;
        // PIV uses a uniform width within each train.
        const uint32_t a = p->width_us[0], b = s_pat_res.profile.width_us[0];
        if ((a > b ? a - b : b - a) > s_proto.iv_wdiff_us) return false;
    }
    return true;
}

// D005: keep LUT as the recorded request, but use SHORT PIV for the entire
// Outdoor planning decision. In particular, the Indoor LUT putter shortcut
// must not bypass interval checks or retry a rejected speed on fallback.
static strobe_pattern_mode_t optical_planning_mode(void) {
    if (s_cfg.pattern_mode == STROBE_PAT_LUT && s_proto.piv_mode != 0u &&
        s_proto.piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR) {
        return STROBE_PAT_SHORT;
    }
    return s_cfg.pattern_mode;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static bool plan_optical_for_speed(float v_plan, bool check_interval, bool is_clip_plan,
                                   uint32_t *first_slot_offset_out) {
    if (first_slot_offset_out) *first_slot_offset_out = 0u;
    memset(&s_cur.frame_plan, 0, sizeof s_cur.frame_plan);
    s_cur.frame_plan.bg_frame_index = 0xFFu;

    if (s_proto.piv_mode != 0u) {
        const strobe_pattern_mode_t m = optical_planning_mode();
        const bool is_lut_putt = (m == STROBE_PAT_LUT &&
                                  v_plan >= s_proto.putter_vmin && v_plan < s_proto.putter_vmax);
        if (m == STROBE_PAT_SHORT || is_lut_putt || m == STROBE_PAT_UPSTREAM) {
            const bool is_up_putt = (s_proto.upstream_kind == (uint8_t)STROBE_UPSTREAM_PUTTER);
            const bool fixed = (m == STROBE_PAT_UPSTREAM && !is_up_putt);
            const float v_use = (m == STROBE_PAT_UPSTREAM) ? 2.5f : v_plan;
            strobe_frame_plan_t fp;
            if (!plan_piv_auto(fixed, v_use, &s_pat_res.profile, &fp)) {
                // A valid optical estimate can be outside the PIV domain.
                // No interval was certified and no LUT bin was consulted.
                if (check_interval && s_proto.piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR) {
                    s_cur.interval_rejected = true;
                }
                return false;
            }

            if (check_interval && !is_lut_putt) {
                strobe_multiframe_cfg_t mf;
                fill_multiframe_cfg(&mf);
                const bool iv_ok = (m == STROBE_PAT_SHORT)
                    ? plan_interval_consistent_piv(&mf, &s_cur.refined, &fp)
                    : launch_interval_consistent(&s_cur.refined);
                if (!iv_ok) { s_cur.interval_rejected = true; return false; }
            }
            s_cur.profile    = s_pat_res.profile;
            s_cur.frame_plan = fp;
            s_cur.lut_bin    = STROBE_LUT_NO_BIN;
            if (is_lut_putt) {
                const strobe_lut_bin_t *e = strobe_lut_get(s_cfg.hand, (uint32_t)floorf(v_plan));
                const uint8_t fl = e ? e->flags : STROBE_LUT_F_MISSING;
                s_cur.lut_flags        = fl;
                s_cur.used_fallback    = true;
                s_cur.profile_executed = (uint8_t)SHOT_PROF_EXEC_UPSTREAM_PUTTER;
                s_cur.fallback_reason  = (fl & STROBE_LUT_F_MISSING)
                                       ? (uint8_t)SHOT_FB_LUT_MISSING_BIN
                                       : (uint8_t)SHOT_FB_LUT_FLAGGED_BIN;
            } else {
                s_cur.lut_flags        = STROBE_LUT_F_OK;
                s_cur.used_fallback    = false;
                s_cur.fallback_reason  = (uint8_t)SHOT_FB_NONE;
                s_cur.profile_executed = (m == STROBE_PAT_SHORT)
                    ? (uint8_t)SHOT_PROF_EXEC_SHORT
                    : (is_up_putt ? (uint8_t)SHOT_PROF_EXEC_UPSTREAM_PUTTER
                                  : (uint8_t)SHOT_PROF_EXEC_UPSTREAM_DRIVER);
                if (is_clip_plan && m == STROBE_PAT_SHORT) {
                    s_cur.clip_plan_used      = true;
                    s_cur.clip_plan_speed_mps = v_plan;
                }
            }
            return true;
        }
    }

    shot_fill_pattern_cfg(&s_pat_cfg, s_cfg.pattern_mode);
    if (strobe_build_pattern(&s_pat_cfg, v_plan, &s_pat_res) == STROBE_PLAN_OK) {
        uint8_t interval_bad_flags = STROBE_LUT_F_OK;
        if (check_interval && !s_pat_res.used_fallback &&
            !plan_interval_consistent(&s_pat_cfg, &s_cur.refined, &s_pat_res, &interval_bad_flags)) {
            s_cur.lut_flags         = (interval_bad_flags != STROBE_LUT_F_OK)
                                    ? interval_bad_flags : s_pat_res.lut_flags;
            s_cur.interval_rejected = true;
            return false;
        }
        if (s_pat_res.used_fallback && s_proto.piv_mode != 0u) {
            strobe_frame_plan_t fp;
            if (plan_piv_auto(true, 0.0f, &s_pat_res.profile, &fp)) s_cur.frame_plan = fp;
        }
        if (first_slot_offset_out) *first_slot_offset_out = s_pat_res.first_slot_offset_us;
        apply_built_pattern_provenance(is_clip_plan, v_plan);
        return true;
    }
    s_cur.lut_flags = s_pat_res.lut_flags;
    return false;
}

static void step_analysing(void) {
    if (s_stage_tracking && s_stage_last_exit_us > 0u) {
        stage_end(&s_cur_stage.loop_gap_us, s_stage_last_exit_us);
    }
    if (!power_rails_ready() || fault_current() != FAULT_NONE ||
        (s_shot_live ? !strobe_live_armed() : strobe_live_armed())) {
        if (s_shot_live) strobe_live_burst_abort();
        end_shot(SHOT_END_ABORTED);
        return;
    }

    // When step_triggered() started BURST (normal overlap through 2500 us,
    // fast SHORT through 3000 us), finish the non-blocking DMA stop and confirm
    // ADC0 BURST has started writing samples via strobe_live_ring_poll() BEFORE
    // running any synchronous refinement and planning so the 200 us baseline fill
    // overlaps Core 0 analysis (restoring D2(A) instead of stalling BURST entry).
    if (s_shot_live && s_live_burst_started && !s_plan_ready) {
        strobe_ring_wait_t rw = timed_ring_poll();
        if (rw == STROBE_RING_FAIL) {
            s_live_burst_started = false;
            end_shot(SHOT_END_ABORTED);
            return;
        }
        if (adc_engine_mode() != ADC_MODE_BURST || !adc_ring_running() ||
            adc_ring_written() == 0u) {
            if (past_deadline()) {
                strobe_live_burst_abort();
                s_live_burst_started = false;
                end_shot(SHOT_END_ABORTED);
            }
            goto stay_analysing;
        }
    }

    // D2(A) overlap: in live mode, ADC_MODE_BURST is already filling its 100-sample
    // (200 us) baseline while refine + pattern planning run on the immutable BSS copy.
    if (!s_plan_ready) {
        detect_shot_snap_t snap;
        memset(&snap, 0, sizeof snap);
        snap.ch5             = s_cur.mic_only_triggered ? NULL : s_snap_ch5;
        snap.ch7             = s_snap_ch7;
        snap.len             = (!s_cur.mic_only_triggered && s_snap_ok) ? s_cur.snap_meta.valid_samples : 0u;
        snap.mic_len         = s_snap_ok ? s_cur.snap_meta.valid_samples : 0u;
        snap.rate_hz         = s_cur.snap_meta.rate_hz;
        snap.decim           = s_cur.snap_meta.decim;
        snap.lapped          = s_cur.snap_meta.lapped;
        snap.hw_err          = !s_snap_ok || s_cur.snap_meta.hw_err;
        snap.conv_err        = s_cur.snap_meta.conv_err;
        snap.t_snap_us       = s_cur.snap_meta.t_snap_us;
        snap.t_newest_min_us = s_cur.snap_meta.t_newest_min_us;
        snap.t_newest_max_us = s_cur.snap_meta.t_newest_max_us;

        if (s_cur.mic_only_triggered || s_cur.mic_backup_triggered) {
            // 1.72-B / 1.74: Acoustic trigger (either genuine beam-off MIC_ONLY or
            // optical-priority MIC_BACKUP after grace_us expired). Refine immutable
            // pre-BURST ch7 snapshot (A9) and build the configured acoustic schedule.
            const bool is_only = s_cur.mic_only_triggered;
            const uint64_t t_ref0 = time_us_64();
            refine_shot_mic(&snap, 0);
            stage_end(&s_cur_stage.refine_us, t_ref0);
            s_cur.refined.quality     = is_only ? (uint16_t)DQ_MIC_ONLY : (uint16_t)DQ_MIC_BACKUP;
            s_cur.refined.sat_history = (uint8_t)DETECT_SAT_HIST_NOT_APPLICABLE;
            s_cur.refined.speed_valid = false;
            s_cur.refined.speed_mps   = 0.0f;
            s_cur.hand                = s_cfg.hand;
            s_cur.pattern_mode        = (s_cur.mic_backup_pat == SHOT_MIC_PAT_CUSTOM)
                                      ? STROBE_PAT_CUSTOM : s_cfg.pattern_mode;
            s_cur.clip_mode           = s_cfg.clip_mode;
            s_cur.clip_max_pct        = s_cfg.clip_max_pct;
            s_cur.clip_derate_pct     = s_cfg.clip_derate_pct;
            s_cur.lut_bin             = STROBE_LUT_NO_BIN;
            s_cur.lut_flags           = STROBE_LUT_F_OK;
            s_cur.used_fallback       = !is_only;
            s_cur.profile_requested   = mic_pat_to_prof_req(s_cur.mic_backup_pat);
            s_cur.first_delay_time_ref = (uint8_t)SHOT_DELAY_REF_MIC_ONSET;
            const uint64_t t_pln0 = time_us_64();
            const bool mic_pat_ok = build_mic_backup_profile(s_cur.mic_backup_pat,
                                                             &s_cur.profile, &s_cur.frame_plan);
            if (!mic_pat_ok) {
                stage_end(&s_cur_stage.plan_us, t_pln0);
                s_cur.profile_executed = (uint8_t)SHOT_PROF_EXEC_NONE;
                if (s_cur.mic_backup_pat == SHOT_MIC_PAT_CUSTOM) {
                    s_cur.lut_flags       = STROBE_LUT_F_CUSTOM_INVALID;
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_CUSTOM_REFUSED;
                }
                if (s_shot_live) strobe_live_burst_abort();
                end_shot(SHOT_END_REFUSED);
                return;
            }
            // Fixed PIV is the same driver schedule as the optical fallback;
            // retain the requested club separately. Both fixed and putter
            // plans carry MOVIE_MODE outdoors, so use the actual planner choice.
            s_cur.profile_executed   = (s_cur.frame_plan.frame_count > 1u &&
                                        s_cur.mic_backup_pat != SHOT_MIC_PAT_PUTTER)
                                     ? (uint8_t)SHOT_PROF_EXEC_UPSTREAM_DRIVER
                                     : mic_pat_to_prof_exec(s_cur.mic_backup_pat);
            s_cur.fallback_reason    = is_only ? (uint8_t)SHOT_FB_NONE
                                               : (uint8_t)SHOT_FB_MIC_BACKUP_GRACE;
            // The streaming onset pre-dates the service pass which accepted
            // it. Report onset-to-camera, not acceptance-to-camera, latency.
            s_plan_t_fall_ref_us     = s_cur.det_ev.t_last_fall_est_us;
            if (s_cur.trigger_latency_us != UINT32_MAX)
                s_plan_t_fall_ref_us -= s_cur.trigger_latency_us;
            s_plan_has_deadline      = false;
            s_plan_target_fire_us    = 0u;
            s_cur.req.strobe         = true;
            s_cur.cam_req.timeout_us = s_cfg.cam_timeout_us;
            sync_cam_hold_from_frame_plan();
            stage_end(&s_cur_stage.plan_us, t_pln0);
            s_plan_ready             = true;
        } else if (s_fast_path_shot) {
            // 1.87 (FW-4): Fast-Path optical SHORT bypass. ARMED snapshot and
            // detect_shot_refine_event() were skipped (snap_us=0, refine_us=0);
            // ADC_MODE_BURST is already filling its 200 us safety baseline.
            // Use live event-observed sat_history (generation-bound) and O(1)
            // precomputed multi-frame schedule lookup, then enforce 100% of
            // live-strobe validation, watch-plan, and budget safety checks.
            const uint64_t t_pln0 = time_us_64();
            const uint8_t ev_sat_hist = s_cur.det_ev.sat_history;
            shot_mf_lut_ensure();
            bool fast_ok = false;

            if (ev_sat_hist == (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN) {
                float v_cmp = (SHOT_CMP_K_SCHMITT * detect_path_mm() * 1000.0f) /
                              (float)s_cur.det_ev.cmp_transit_us;
                // Never publish a bin clamp as a measured speed. In range
                // this is only a nominal estimate; leave both bounds zero.
                if (v_cmp >= SHOT_FAST_V_MIN_MPS && v_cmp <= SHOT_FAST_V_MAX_MPS) {
                    s_cur.refined.speed_mps = v_cmp;
                    s_cur.refined.speed_valid = true;
                }
                if (!isfinite(v_cmp) || v_cmp < SHOT_FAST_V_MIN_MPS) v_cmp = SHOT_FAST_V_MIN_MPS;
                else if (v_cmp > SHOT_FAST_V_MAX_MPS) v_cmp = SHOT_FAST_V_MAX_MPS;

                fast_ok = strobe_mf_lut_lookup(&s_mf_lut, false, v_cmp,
                                               &s_cur.profile, &s_cur.frame_plan);
                if (!fast_ok) {
                    fast_ok = plan_piv_auto(false, v_cmp, &s_cur.profile, &s_cur.frame_plan);
                }
                if (fast_ok &&
                    strobe_validate_live_profile(&s_cur.profile, (uint32_t)STROBE_SW_MAX_US) != STROBE_BURST_OK) {
                    fast_ok = false;
                }
                if (!fast_ok) {
                    stage_end(&s_cur_stage.plan_us, t_pln0);
                    s_cur.profile_executed = (uint8_t)SHOT_PROF_EXEC_NONE;
                    if (s_shot_live) strobe_live_burst_abort();
                    end_shot(SHOT_END_REFUSED);
                    return;
                }
                s_cur.used_fallback        = false;
                s_cur.fallback_reason      = (uint8_t)SHOT_FB_NONE;
                s_cur.profile_executed     = (uint8_t)SHOT_PROF_EXEC_SHORT;

                s_plan_t_fall_ref_us  = s_cur.det_ev.t_last_fall_est_us;
                s_plan_has_deadline   = false;
                s_plan_target_fire_us = 0u;
                strobe_first_delay_t fd0 = strobe_compute_first_delay(
                    v_cmp, s_proto.x_exit_mm, s_cfg.x_ref_mm,
                    STROBE_LUT_READINESS_US, s_proto.lut_delay_us, 0u, 0u);
                if (fd0.valid) {
                    s_plan_has_deadline = true;
                    if (fd0.late) {
                        s_plan_target_fire_us = (s_plan_t_fall_ref_us >= (uint64_t)fd0.late_us)
                                              ? (s_plan_t_fall_ref_us - (uint64_t)fd0.late_us) : 0u;
                    } else {
                        s_plan_target_fire_us = s_plan_t_fall_ref_us + (uint64_t)fd0.first_delay_us;
                    }
                }
            } else {
                const bool is_clipped = (ev_sat_hist == (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED);
                fast_ok = strobe_mf_lut_lookup(&s_mf_lut, true, 0.0f,
                                               &s_cur.profile, &s_cur.frame_plan);
                if (!fast_ok) {
                    fast_ok = plan_piv_auto(true, 0.0f, &s_cur.profile, &s_cur.frame_plan);
                }
                if (fast_ok &&
                    strobe_validate_live_profile(&s_cur.profile, (uint32_t)STROBE_SW_MAX_US) != STROBE_BURST_OK) {
                    fast_ok = false;
                }
                if (!fast_ok) {
                    stage_end(&s_cur_stage.plan_us, t_pln0);
                    s_cur.profile_executed = (uint8_t)SHOT_PROF_EXEC_NONE;
                    if (s_shot_live) strobe_live_burst_abort();
                    end_shot(SHOT_END_REFUSED);
                    return;
                }
                s_cur.used_fallback        = true;
                s_cur.profile_executed     = (uint8_t)SHOT_PROF_EXEC_UPSTREAM_DRIVER;
                s_cur.fallback_reason      = is_clipped ? (uint8_t)SHOT_FB_SATURATED_CLIP
                                                        : (uint8_t)SHOT_FB_SAT_HISTORY_UNKNOWN;
                s_plan_t_fall_ref_us       = s_cur.det_ev.t_last_fall_est_us;
                s_plan_has_deadline        = false;
                s_plan_target_fire_us      = 0u;
            }

            s_cur.req.strobe         = true;
            s_cur.cam_req.timeout_us = s_cfg.cam_timeout_us;
            sync_cam_hold_from_frame_plan();
            stage_end(&s_cur_stage.plan_us, t_pln0);
            s_plan_ready             = true;
        } else {
        // 1.74 (Rev 06): Verify event saturation history belongs to the active
        // armed ring generation (zero cross-generation leakage on disarm/rearm).
        if (s_armed_ring_gen != 0u && s_cur.det_ev.sat_ring_gen != s_armed_ring_gen) {
            s_cur.det_ev.sat_history     = (uint8_t)DETECT_SAT_HIST_UNKNOWN;
            s_cur.det_ev.adc_sat_samples = DETECT_SAT_COUNT_UNKNOWN;
        }
        // V130-F6 + V131-F3: Bind refinement to the feasible fall interval against
        // the conservative [t_newest_min_us, t_newest_max_us] ch5 sample time range.
        const uint64_t t_ref0 = time_us_64();
        (void)detect_shot_refine_event(&snap, &s_cur.det_ev, detect_path_mm(), &s_cur.refined);
        if (s_cur.det_ev.sat_ring_gen != 0u && s_cur.det_ev.sat_ring_gen == s_armed_ring_gen &&
            s_cur.det_ev.sat_history != (uint8_t)DETECT_SAT_HIST_UNKNOWN) {
            s_cur.evidence_flags |= SHOT_EV_RING_GEN_BOUND_SAT;
        }

        // 1.87 (FW-4): Defer diagnostic-only mic onset scoring on immutable
        // s_snap_ch7[] until post-burst SHOT_LOGGING / publish_current_shot()
        // (s_snap_ch7[] is untouched during CAM_WAIT/FIRING; zero impact on
        // trigger-to-launch latency; skipped when mic_diag==off).
        if (s_cfg.mic_diag) {
            const uint64_t t_new = (snap.t_newest_max_us > 0u &&
                                    snap.t_newest_max_us >= snap.t_newest_min_us)
                ? (snap.t_newest_min_us + (snap.t_newest_max_us - snap.t_newest_min_us) / 2u)
                : snap.t_snap_us;
            const uint64_t t_fall = s_cur.det_ev.t_last_fall_est_us
                ? s_cur.det_ev.t_last_fall_est_us
                : ((s_cur.det_ev.t_last_fall_max_us >= s_cur.det_ev.t_last_fall_min_us)
                   ? (s_cur.det_ev.t_last_fall_min_us +
                      (s_cur.det_ev.t_last_fall_max_us - s_cur.det_ev.t_last_fall_min_us) / 2u)
                   : s_cur.det_ev.t_last_fall_min_us);
            // The snapshot brackets ch5[0]. In {1,2,5,7}, ch7[0] is one raw
            // 2-us slot later, including after pair averaging. Preserve the sign
            // if the guarded snapshot head is older than the optical fall.
            const int64_t slot_us = 1000000 / ADC_RATE_MAX_HZ;
            const uint64_t mag = t_new >= t_fall ? t_new - t_fall : t_fall - t_new;
            const int64_t d = mag > (uint64_t)(INT64_MAX - slot_us) ? INT64_MAX - slot_us : (int64_t)mag;
            const int64_t ref_age_us = (t_new >= t_fall ? d : -d) + slot_us;
            s_deferred_mic_snap       = snap;
            s_deferred_mic_ref_age_us = ref_age_us;
            s_deferred_mic_pending    = true;
        }
        stage_end(&s_cur_stage.refine_us, t_ref0);

        const uint64_t t_pln0 = time_us_64();
        s_cur.hand                 = s_cfg.hand;
        s_cur.pattern_mode         = s_cfg.pattern_mode;
        s_cur.profile_requested    = opt_mode_to_prof_req(s_cfg.pattern_mode);
        s_cur.first_delay_time_ref = (uint8_t)SHOT_DELAY_REF_OPTICAL_FALL;
        s_cur.clip_mode            = s_cfg.clip_mode;
        s_cur.clip_max_pct         = s_cfg.clip_max_pct;
        s_cur.clip_derate_pct      = s_cfg.clip_derate_pct;
        s_cur.lut_bin              = STROBE_LUT_NO_BIN;
        s_cur.lut_flags            = STROBE_LUT_F_OK;

        uint32_t first_slot_offset_us = 0u;
        bool plan_ok = false;
        const bool is_saturated = ((s_cur.refined.quality & DQ_SATURATED) != 0u) ||
                                  (s_cur.refined.sat_history == (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED);
        const bool sat_unknown  = (s_cur.refined.sat_history == (uint8_t)DETECT_SAT_HIST_UNKNOWN);
        if (sat_unknown) {
            s_cur.interval_rejected = true;
        }

        // 1.74 (Rev 07): Defense-in-depth strict optical CUSTOM validation at final use.
        // If optical CUSTOM is selected but its profile is empty/invalid, REFUSE
        // unconditionally (ZERO silent substitution to D4 driver!). When CUSTOM IS
        // valid, apply the normal saturation & interval-consistency safety policy
        // below (deliberate safety fallback records distinct req/exec/fallback_reason).
        if (s_cfg.pattern_mode == STROBE_PAT_CUSTOM && !shot_custom_valid()) {
            stage_end(&s_cur_stage.plan_us, t_pln0);
            s_cur.lut_flags        = STROBE_LUT_F_CUSTOM_INVALID;
            s_cur.profile_executed = (uint8_t)SHOT_PROF_EXEC_NONE;
            s_cur.fallback_reason  = (uint8_t)SHOT_FB_CUSTOM_REFUSED;
            if (s_shot_live) strobe_live_burst_abort();
            end_shot(SHOT_END_REFUSED);
            return;
        }
        if (is_saturated) {
            // Saturated-shot planning policy:
            //   - Always mark interval_rejected = true so Protocol 5 LINK_SHOT_F_UNCERTAIN
            //     remains 1 (a clipped 4:1 flank estimate is never a certified interval).
            //   - Default SHOT_CLIP_FALLBACK uses the fixed D4/D8 driver fallback.
            //   - SHOT_CLIP_HYBRID uses a derated 4:1 plan only when speed_valid &&
            //     clip_frac <= clip_max_pct; SHOT_CLIP_ESTIMATE whenever speed_valid.
            //   - No speed-based delay on saturated shots. PIV still observes
            //     CAM_PIV_MIN_FIRST_US at the camera launch boundary.
            s_cur.interval_rejected = true;
            bool allow_clip_plan = false;
            if (s_cur.refined.speed_valid && s_cfg.clip_mode == SHOT_CLIP_ESTIMATE) {
                allow_clip_plan = true;
            } else if (s_cur.refined.speed_valid && s_cfg.clip_mode == SHOT_CLIP_HYBRID &&
                       s_cur.refined.adc_clip_frac_q8 > 0u) {
                allow_clip_plan = ((uint32_t)s_cur.refined.adc_clip_frac_q8 * 100u <=
                                   (uint32_t)s_cfg.clip_max_pct * 256u);
            }
            if (allow_clip_plan) {
                const float v_plan = s_cur.refined.speed_mps *
                                     (float)(100u - (uint32_t)s_cfg.clip_derate_pct) / 100.0f;
                if (isfinite(v_plan) && v_plan > 0.0f) {
                    plan_ok = plan_optical_for_speed(v_plan, false, true, NULL);
                }
            }
        } else if (s_cur.refined.speed_valid && !sat_unknown) {
            // Single-stage planning (N1: ordering overlaps refine + pattern
            // planning with ADC_MODE_BURST's measured 200 us baseline startup).
            plan_ok = plan_optical_for_speed(s_cur.refined.speed_mps, true, false,
                                             &first_slot_offset_us);
        } else if (!sat_unknown && s_cfg.pattern_mode == STROBE_PAT_UPSTREAM) {
            // Deliberate speed-independent upstream selection (driver or putter).
            plan_ok = plan_optical_for_speed(30.0f, false, false, NULL);
            if (plan_ok) s_cur.fallback_reason = (uint8_t)SHOT_FB_DELIBERATE_UPSTREAM;
        }

        if (!plan_ok) {
            bool low_putt = false;
            bool window_clip_putt = false;
            bool short_slow_chip = false;
            float v_cmp_putt = 2.5f;
            memset(&s_cur.frame_plan, 0, sizeof s_cur.frame_plan);
            s_cur.frame_plan.bg_frame_index = 0xFFu;
            // 1.74/1.75 (Rev 06): Slow-putter and slow-chip fallbacks require
            // KNOWN_CLEAN saturation history; OBSERVED_CLIPPED and UNKNOWN both
            // take the conservative upstream driver fallback.
            if (!is_saturated && !sat_unknown &&
                s_cur.refined.sat_history == (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN) {
                const strobe_pattern_mode_t m = optical_planning_mode();
                if (m == STROBE_PAT_LUT && s_cur.refined.speed_valid) {
                    low_putt = (s_cur.refined.speed_mps >= s_proto.putter_vmin &&
                                s_cur.refined.speed_mps < s_proto.putter_vmax);
                    if (low_putt) v_cmp_putt = s_cur.refined.speed_mps;
                } else if ((m == STROBE_PAT_LUT || m == STROBE_PAT_SHORT) &&
                           !s_cur.refined.speed_valid &&
                           (s_cur.refined.quality & (DQ_NO_ADC | DQ_RING_LAPPED)) == 0u) {
                    const bool win_clip = (s_cur.refined.quality & DQ_WINDOW_CLIP) != 0u;
                    const bool short_slow = (!win_clip &&
                                             m == STROBE_PAT_SHORT &&
                                             s_cur.det_ev.cmp_transit_us >= 5000u);
                    const float path_mm = detect_path_mm();
                    const bool short_cmp_piv = (!win_clip && !short_slow &&
                                                s_proto.piv_mode != 0u &&
                                                m == STROBE_PAT_SHORT &&
                                                s_cur.det_ev.cmp_transit_us >= 750u &&
                                                s_cur.det_ev.cmp_transit_us < 5000u &&
                                                path_mm > 0.0f);
                    if ((win_clip || short_slow) &&
                        s_cur.det_ev.cmp_transit_us > 0u &&
                        path_mm > 0.0f) {
                        // 1.73/1.74/1.75/1.81: Genuinely unsaturated (KNOWN_CLEAN) slow putt --
                        // either exceeding the 30.72 ms ARMED snapshot ring (DQ_WINDOW_CLIP) or
                        // non-clipped in SHORT mode with cmp_transit_us >= 5 ms -- routes via
                        // Schmitt transit width to the putter schedule (87 fps movie in
                        // piv_mode=1, 6-pulse in piv_mode=0). Keep WINDOW_CLIP_PUTTER distinct.
                        const float v_cmp = (path_mm * 1000.0f) /
                                            (float)s_cur.det_ev.cmp_transit_us;
                        if (isfinite(v_cmp) &&
                            v_cmp >= s_proto.putter_vmin * 0.4f &&
                            v_cmp < s_proto.putter_vmax) {
                            low_putt = true;
                            window_clip_putt = win_clip;
                            v_cmp_putt = v_cmp < STROBE_PIV_V_MIN_MPS ? STROBE_PIV_V_MIN_MPS : v_cmp;
                        }
                    }
                    if ((short_slow || short_cmp_piv) && !low_putt) {
                        // 1.75/1.80/1.81 (FW-2) + 1.83: Non-clipped SHORT fallback:
                        // - cmp_transit_us >= 5 ms: slow wedge-chip @ 10 m/s;
                        // - 750 <= cmp_transit_us < 5000 us (piv_mode=1): calibrated
                        //   k_schmitt = 1.584 speed-adaptive PIV clamped to [10, 80] m/s.
                        bool chip_ok = false;
                        if (short_cmp_piv) {
                            float v_cmp_fast = (SHOT_CMP_K_SCHMITT * path_mm * 1000.0f) /
                                               (float)s_cur.det_ev.cmp_transit_us;
                            if (isfinite(v_cmp_fast)) {
                                if (v_cmp_fast < SHOT_FAST_V_MIN_MPS) v_cmp_fast = SHOT_FAST_V_MIN_MPS;
                                else if (v_cmp_fast > SHOT_FAST_V_MAX_MPS) v_cmp_fast = SHOT_FAST_V_MAX_MPS;
                                chip_ok = plan_piv_auto(false, v_cmp_fast,
                                                        &s_cur.profile, &s_cur.frame_plan);
                            }
                        } else if (s_proto.piv_mode != 0u) {
                            chip_ok = plan_piv_auto(false, 10.0f, &s_cur.profile, &s_cur.frame_plan);
                        } else {
                            shot_fill_pattern_cfg(&s_pat_cfg, STROBE_PAT_SHORT);
                            chip_ok = (strobe_build_pattern(&s_pat_cfg, 10.0f, &s_pat_res) == STROBE_PLAN_OK);
                            if (chip_ok) s_cur.profile = s_pat_res.profile;
                        }
                        if (chip_ok) {
                            s_cur.used_fallback    = true;
                            s_cur.lut_bin          = STROBE_LUT_NO_BIN;
                            s_cur.profile_executed = (uint8_t)SHOT_PROF_EXEC_SHORT;
                            s_cur.fallback_reason  = (uint8_t)SHOT_FB_SPEED_INVALID;
                            short_slow_chip        = true;
                        }
                    }
                }
            }
            if (!short_slow_chip) {
                bool fb_ok = false;
                if (s_proto.piv_mode != 0u && s_cfg.pattern_mode != STROBE_PAT_CUSTOM) {
                    fb_ok = plan_piv_auto(!low_putt, v_cmp_putt, &s_cur.profile, &s_cur.frame_plan);
                } else {
                    const strobe_upstream_kind_t fb_kind = low_putt ? STROBE_UPSTREAM_PUTTER : STROBE_UPSTREAM_DRIVER;
                    const uint32_t fb_w = low_putt ? s_proto.putter_w : s_proto.driver_w;
                    fb_ok = (strobe_build_upstream(fb_kind, fb_w, &s_cur.profile) == STROBE_BURST_OK);
                }
                if (!fb_ok) {
                    stage_end(&s_cur_stage.plan_us, t_pln0);
                    s_cur.profile_executed = (uint8_t)SHOT_PROF_EXEC_NONE;
                    if (s_shot_live) strobe_live_burst_abort();
                    end_shot(SHOT_END_REFUSED);
                    return;
                }
                s_cur.used_fallback    = true;
                s_cur.lut_bin          = STROBE_LUT_NO_BIN;
                s_cur.profile_executed = low_putt ? (uint8_t)SHOT_PROF_EXEC_UPSTREAM_PUTTER
                                                  : (uint8_t)SHOT_PROF_EXEC_UPSTREAM_DRIVER;
                if (is_saturated) {
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_SATURATED_CLIP;
                } else if (sat_unknown) {
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_SAT_HISTORY_UNKNOWN;
                } else if (window_clip_putt) {
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_WINDOW_CLIP_PUTTER;
                } else if (s_cur.interval_rejected) {
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_INTERVAL_UNCERTAIN;
                } else if (!s_cur.refined.speed_valid) {
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_SPEED_INVALID;
                } else if (s_cur.lut_flags & STROBE_LUT_F_MISSING) {
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_LUT_MISSING_BIN;
                } else {
                    s_cur.fallback_reason = (uint8_t)SHOT_FB_LUT_FLAGGED_BIN;
                }
            }
        }

        s_plan_t_fall_ref_us = s_cur.det_ev.t_last_fall_est_us;
        s_plan_has_deadline   = false;
        s_plan_target_fire_us = 0u;
        if (!is_saturated && s_cur.refined.speed_valid && !s_cur.used_fallback) {
            strobe_first_delay_t fd0 = strobe_compute_first_delay(
                s_cur.refined.speed_mps, s_proto.x_exit_mm, s_cfg.x_ref_mm,
                STROBE_LUT_READINESS_US, s_proto.lut_delay_us,
                first_slot_offset_us, 0u);
            if (fd0.valid) {
                s_plan_has_deadline = true;
                if (fd0.late) {
                    s_plan_target_fire_us = (s_plan_t_fall_ref_us >= (uint64_t)fd0.late_us)
                                          ? (s_plan_t_fall_ref_us - (uint64_t)fd0.late_us) : 0u;
                } else {
                    s_plan_target_fire_us = s_plan_t_fall_ref_us + (uint64_t)fd0.first_delay_us;
                }
            }
        }

        s_cur.req.strobe         = true;
        s_cur.cam_req.timeout_us = s_cfg.cam_timeout_us;
        sync_cam_hold_from_frame_plan();
        stage_end(&s_cur_stage.plan_us, t_pln0);
        s_plan_ready             = true;
        }
    }

    // F6: In live mode, bound total ADC_MODE_BURST / +5V_IN blackout <= 32,000 us:
    //   1. Slow balls whose target_fire_us is far in the future dwell in ADC_MODE_IDLE
    //      (keeping +5V_IN fresh!) until target_fire_us - STROBE_LIVE_IDLE_PRE_FIRE_US.
    //   2. Once in BURST and RING_WAIT ready, clamp cam_timeout_us to the remaining
    //      32 ms budget minus freeze_rel_us (refusing before emission if < CAM_TIMEOUT_MIN_US).
    if (s_shot_live) {
        strobe_watch_plan_t wp;
        const uint64_t t_wp0 = time_us_64();
        const bool wp_ok = strobe_live_watch_plan(s_cur.profile.t_rise_us, s_cur.profile.width_us,
                                                  s_cur.profile.gap_us, s_cur.profile.count,
                                                  strobe_profile_duration_us(&s_cur.profile),
                                                  STROBE_LIVE_WATCH_MAX_US, &wp);
        stage_end(&s_cur_stage.plan_us, t_wp0);
        if (!wp_ok) {
            if (s_live_burst_started) strobe_live_burst_abort();
            s_live_burst_started = false;
            end_shot(SHOT_END_REFUSED);
            return;
        }

        // Keep pre-fire dwell inside the exact post-reserve budget
        // (31,500 - freeze_rel_us - 1,000 us) so any restart with remaining
        // time R in (STROBE_LIVE_PRE_US, pre_fire_us] satisfies rem_pre <= max_cam
        // (d_ring cancels on both sides) without excluding (200, 300] us windows.
        uint32_t pre_fire_us = (uint32_t)STROBE_LIVE_IDLE_PRE_FIRE_US;
        const uint32_t cam_margin = s_proto.cam_margin_us;
        const uint32_t burst_budget_after_margin =
            ((uint32_t)STROBE_LIVE_BURST_HARD_STOP_US >
             wp.freeze_rel_us + cam_margin)
            ? ((uint32_t)STROBE_LIVE_BURST_HARD_STOP_US - wp.freeze_rel_us -
               cam_margin)
            : 0u;
        if (pre_fire_us > burst_budget_after_margin) {
            pre_fire_us = burst_budget_after_margin;
        }

        const uint64_t now_a = time_us_64();
        if (s_plan_has_deadline && s_plan_target_fire_us > now_a &&
            (s_plan_target_fire_us - now_a) > (uint64_t)CAM_FIRST_DELAY_MAX_US) {
            if (s_live_burst_started) {
                strobe_live_burst_abort();
                s_live_burst_started = false;
            }
            s_cur.plan_err  = CAM_PLAN_FIRST_DELAY;
            s_cur.cam_start = CAM_START_DELAY_EXCEEDS_TIMEOUT;
            end_shot(SHOT_END_REFUSED);
            return;
        }

        const uint32_t eff_cam_cap = (s_cur.cam_req.timeout_us > 200u)
                                   ? (s_cur.cam_req.timeout_us - 200u) : 0u;
        if (s_plan_has_deadline && s_plan_target_fire_us > now_a + pre_fire_us) {
            const uint64_t rem_to_fire = s_plan_target_fire_us - now_a;
            const uint32_t burst_rem   = s_live_burst_started ? strobe_live_burst_remaining_us() : 0u;
            const bool need_dwell_for_budget = !s_live_burst_started ||
                (rem_to_fire + (uint64_t)wp.freeze_rel_us + (uint64_t)cam_margin >
                 (uint64_t)burst_rem);
            if (need_dwell_for_budget) s_plan_dwell = DWELL_FOR_BUDGET;
            // A short explicit timeout alone must not recycle a speculative
            // BURST. It also must not disable independent F6 budget staging.
            const bool need_dwell_for_cam =
                s_cur.cam_req.timeout_us >= (uint32_t)STROBE_LIVE_IDLE_PRE_FIRE_US &&
                rem_to_fire > (uint64_t)eff_cam_cap;

            if (!s_live_burst_started) {
                // Begin gathering the non-blocking IDLE supply-motion witness while
                // still dwelling so revalidation at the actual transition succeeds
                // on the first eligible tick inside (STROBE_LIVE_PRE_US, pre_fire_us].
                if (s_live_burst_need_5vin_refresh && !adc_ring_nb_stop_pending()) {
                    const adc_supply_health_t st = adc_5vin_reentry_poll(&s_reentry_probe);
                    if (st == ADC_SUPPLY_UNHEALTHY) {
                        s_live_burst_need_5vin_refresh = false;
                        end_shot(SHOT_END_ABORTED);
                        return;
                    }
                }
                if (past_deadline()) {
                    s_live_burst_need_5vin_refresh = false;
                    end_shot(SHOT_END_ABORTED);
                }
                goto stay_analysing; // dwell non-blockingly in ADC_MODE_ARMED / IDLE (+5V_IN fresh!)
            }
            if (need_dwell_for_budget ||
                (need_dwell_for_cam && rem_to_fire >= (uint64_t)pre_fire_us + 1500u)) {
                // Waiting can shorten the camera delay, but cannot repair an ADC
                // budget deficit: the hard-stop runway shrinks by the same amount.
                // Release that capture now. Re-entry requires *observed* fresh
                // supply and room for a new baseline, not an assumed 1.5 ms gap.
                strobe_live_burst_abort();
                strobe_live_set_shot_armed(true);
                s_live_burst_started = false;
                s_live_burst_need_5vin_refresh = true;
                s_reentry_probe.t_us = 0u;
                if (past_deadline()) {
                    strobe_live_set_shot_armed(false);
                    s_live_burst_need_5vin_refresh = false;
                    end_shot(SHOT_END_ABORTED);
                }
                goto stay_analysing;
            }
            if (need_dwell_for_cam) {
                // Short dwell (< 1.5 ms) inside the EXISTING BURST without extending
                // its <= 31.5 ms hard stop or booking charge before camera admission.
                strobe_ring_wait_t rw_d = timed_ring_poll();
                if (rw_d == STROBE_RING_FAIL) {
                    s_live_burst_started = false;
                    end_shot(SHOT_END_ABORTED);
                    return;
                }
                if (past_deadline()) {
                    strobe_live_burst_abort();
                    s_live_burst_started = false;
                    end_shot(SHOT_END_ABORTED);
                }
                goto stay_analysing;
            }
        }

        if (!s_live_burst_started) {
            if (adc_ring_nb_stop_pending()) {
                if (past_deadline()) {
                    s_live_burst_need_5vin_refresh = false;
                    end_shot(SHOT_END_ABORTED);
                }
                goto stay_analysing;
            }
            if (s_live_burst_need_5vin_refresh) {
                // Do not turn a missed re-prime window into a knowingly late flash.
                if (s_plan_target_fire_us <= time_us_64() + (uint64_t)STROBE_LIVE_PRE_US) {
                    end_shot(SHOT_END_REFUSED);
                    return;
                }
                const adc_supply_health_t st = adc_5vin_reentry_poll(&s_reentry_probe);
                if (st != ADC_SUPPLY_HEALTHY) {
                    if (st == ADC_SUPPLY_UNHEALTHY || past_deadline()) {
                        s_live_burst_need_5vin_refresh = false;
                        end_shot(SHOT_END_ABORTED);
                    }
                    goto stay_analysing;
                }
                s_live_burst_need_5vin_refresh = false;
            }
            if (!timed_burst_begin()) {
                end_shot(SHOT_END_ABORTED);
                return;
            }
            s_live_burst_started = true;
        }

        strobe_ring_wait_t rw = timed_ring_poll();
        if (rw == STROBE_RING_WAIT) {
            if (past_deadline()) {
                strobe_live_burst_abort();
                s_live_burst_started = false;
                end_shot(SHOT_END_ABORTED);
            }
            goto stay_analysing;
        }
        if (rw == STROBE_RING_FAIL) {
            s_live_burst_started = false;
            end_shot(SHOT_END_ABORTED);
            return;
        }

        // Clamp live camera timeout strictly within remaining <= 32 ms BURST budget,
        // reserving s_proto.cam_margin_us (default 1000 us) of launch headroom so
        // setup overhead between arm and trigger launch never trips the launch check.
        const uint32_t rem_burst = strobe_live_burst_remaining_us();
        const uint32_t max_cam   = (rem_burst > wp.freeze_rel_us + cam_margin)
                                 ? (rem_burst - wp.freeze_rel_us - cam_margin) : 0u;
        if (max_cam < CAM_TIMEOUT_MIN_US) {
            strobe_live_burst_abort();
            s_live_burst_started = false;
            s_cur.strobe.valid   = true;
            s_cur.strobe.live    = true;
            s_cur.strobe.outcome = STROBE_RUN_REFUSED;
            s_cur.strobe.refusal = STROBE_REFUSE_ADC;
            end_shot(SHOT_END_REFUSED);
            return;
        }
        if (s_cur.cam_req.timeout_us > max_cam) {
            s_cur.cam_req.timeout_us = max_cam;
        }

        // Fail closed BEFORE strobe_gated_arm_profile_live() books live charge if
        // the remaining deadline exceeds the effective camera timeout or max delay.
        if (s_plan_has_deadline) {
            const uint64_t now_pre = time_us_64();
            if (s_plan_dwell == DWELL_FOR_CAMERA && now_pre >= s_plan_target_fire_us) {
                strobe_live_burst_abort();
                s_live_burst_started = false;
                end_shot(SHOT_END_REFUSED); // missed the camera window; still unbooked
                return;
            }
            if (s_plan_target_fire_us > now_pre) {
                const uint64_t rem_pre = s_plan_target_fire_us - now_pre;
                uint64_t max_d = (uint64_t)s_cur.cam_req.timeout_us;
                if (max_d > (uint64_t)CAM_FIRST_DELAY_MAX_US) max_d = (uint64_t)CAM_FIRST_DELAY_MAX_US;
                if (rem_pre > max_d) {
                    // The baseline is ready; this does not mean the camera
                    // must start now. If the F6-staged capture can cover the
                    // absolute target, keep the same BURST/stop alarm, without
                    // booking. Recheck live supervision and max_cam next tick.
                    if (s_plan_dwell != DWELL_NONE && rem_pre <= max_cam &&
                        rem_pre <= CAM_FIRST_DELAY_MAX_US && !past_deadline()) {
                        s_plan_dwell = DWELL_FOR_CAMERA;
                        goto stay_analysing;
                    }
                    strobe_live_burst_abort();
                    s_live_burst_started = false;
                    s_cur.plan_err  = (rem_pre > (uint64_t)CAM_FIRST_DELAY_MAX_US)
                                    ? CAM_PLAN_FIRST_DELAY : CAM_PLAN_TIMEOUT;
                    s_cur.cam_start = CAM_START_DELAY_EXCEEDS_TIMEOUT;
                    end_shot(SHOT_END_REFUSED);
                    return;
                }
            }
        }
    } else {
        // Dry mode: dwell non-blockingly in SHOT_ANALYSING when a representable
        // skipped-slot / travel deadline exceeds the configured camera timeout
        // window (keeping explicit short-timeout controls < 800 us such as V133-F4
        // and unrepresentable > CAM_FIRST_DELAY_MAX_US schedules reaching refusal).
        const uint64_t now_d = time_us_64();
        const uint32_t dry_cam_cap = (s_cur.cam_req.timeout_us > 200u)
                                   ? (s_cur.cam_req.timeout_us - 200u) : 0u;
        if (s_plan_has_deadline && s_plan_target_fire_us > now_d &&
            s_cur.cam_req.timeout_us >= (uint32_t)STROBE_LIVE_IDLE_PRE_FIRE_US) {
            const uint64_t rem_d = s_plan_target_fire_us - now_d;
            if (rem_d <= (uint64_t)CAM_FIRST_DELAY_MAX_US && rem_d > (uint64_t)dry_cam_cap) {
                if (past_deadline()) {
                    end_shot(SHOT_END_ABORTED);
                }
                goto stay_analysing;
            }
        }
    }

    // Check the effective timeout AFTER live budget clamping but BEFORE
    // booking any charge: a shorter window cannot expose frame 0 safely.
    if (s_cur.frame_plan.frame_count > 1u && s_cur.cam_req.timeout_us < CAM_PIV_MIN_FIRST_US) {
        if (s_live_burst_started) strobe_live_burst_abort();
        s_live_burst_started = false;
        s_cur.plan_err = CAM_PLAN_TIMEOUT;
        s_cur.cam_start = CAM_START_DELAY_EXCEEDS_TIMEOUT;
        end_shot(SHOT_END_REFUSED);
        return;
    }

    // V131-F6: Arm the gated strobe (non-blocking direct FIFO push + pre-armed
    // hardware burst stop) BEFORE reading the trigger-boundary clock.
    const uint64_t t_ac0 = time_us_64();
    const bool armed_ok = s_shot_live
        ? strobe_gated_arm_profile_live(&s_cur.profile,
                                        s_cur.cam_req.timeout_us,
                                        &s_cur.strobe)
        : strobe_gated_arm_profile(&s_cur.profile,
                                   s_cur.cam_req.timeout_us + CAM_ENGINE_MARGIN_US,
                                   &s_cur.strobe);
    shot_end_t ac_fail = SHOT_END_NONE;
    uint32_t actual_delay_us = 0u;
    bool     actual_late     = false;
    uint64_t t_trig_launch   = 0u;
    if (!armed_ok) {
        s_cur.gate = s_cur.strobe.gate;
        if (s_cur.gate == STROBE_GATE_OPENED) {
            fault_raise(FAULT_INTERNAL);
            ac_fail = SHOT_END_ENGINE;
        } else if (s_shot_live && s_cur.strobe.outcome == STROBE_RUN_NO_ADC) {
            ac_fail = SHOT_END_ABORTED;
        } else {
            ac_fail = SHOT_END_REFUSED;
        }
    } else if (s_shot_live && !strobe_gated_budget_ok_at_launch(s_cur.cam_req.timeout_us)) {
        // F1: Validate capture budget right at actual camera trigger launch so a
        // pre-camera pause (or already-expired hardware stop alarm) NEVER starts
        // the camera with insufficient watch time remaining!
        s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
        ac_fail = SHOT_END_ABORTED;
    } else {
        s_cur.plan_err = CAM_PLAN_OK;
        cam_multi_t cm;
        const cam_multi_t *cm_ptr = NULL;
        if (s_cur.frame_plan.frame_count > 1u) {
            cm.frame_count  = s_cur.frame_plan.frame_count;
            cm.hold0_us     = s_cur.frame_plan.hold0_us;
            cm.gap_us       = s_cur.frame_plan.frame_gap_us;
            cm.hold_rest_us = s_cur.frame_plan.hold_rest_us;
            cm_ptr          = &cm;
        }
        s_cur.cam_start = camera_start_multi_for_deadline(
            s_cur.cam_req.timeout_us, s_cur.cam_req.hold_us, cm_ptr, clock_get_hz(clk_sys),
            s_plan_has_deadline, s_plan_target_fire_us,
            s_shot_live ? shot_live_pre_enable_ok : NULL,
            s_shot_live ? (void *)&s_cur.cam_req.timeout_us : NULL,
            &s_cur.plan_err, &actual_delay_us, &actual_late, &t_trig_launch);
        if (s_cur.plan_err != CAM_PLAN_OK || s_cur.cam_start != CAM_START_OK) {
            s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
            if (s_cur.gate == STROBE_GATE_OPENED) {
                fault_raise(FAULT_INTERNAL);
                ac_fail = SHOT_END_ENGINE;
            } else if (s_cur.cam_start == CAM_START_CAPTURE_EXPIRED) {
                ac_fail = SHOT_END_ABORTED;
            } else {
                ac_fail = SHOT_END_REFUSED;
            }
        } else if (s_shot_live &&
                   !strobe_gated_budget_ok_after_launch(s_cur.cam_req.timeout_us, t_trig_launch)) {
            // Revalidate the live capture now, but measure the whole handshake + watch
            // from the trigger, not from this check. Once the handshake times out no
            // new FIRE is possible, even if this foreground read was delayed.
            stop_engines();
            ac_fail = SHOT_END_ABORTED;
        }
    }
    // Use the same IRQ-masked launch timestamp as analysis_us. An interrupt
    // after camera enable, the post-launch budget check and any subsequent
    // teardown are not launch latency. Pre-launch refusals have no timestamp.
    stage_end_at(&s_cur_stage.arm_cam_us, t_ac0, t_trig_launch ? t_trig_launch : time_us_64());
    if (ac_fail != SHOT_END_NONE) {
        end_shot(ac_fail);
        return;
    }

    s_cur.first_delay_us         = actual_delay_us;
    s_cur.cam_req.first_delay_us = actual_delay_us;
    s_cur.late                   = actual_late;
    s_cur.analysis_us            = (t_trig_launch >= s_plan_t_fall_ref_us &&
                                    (t_trig_launch - s_plan_t_fall_ref_us) <= UINT32_MAX)
                                 ? (uint32_t)(t_trig_launch - s_plan_t_fall_ref_us) : UINT32_MAX;
    s_stage_tracking             = false;

    camera_poll(&s_cur.cam);
    enter(SHOT_CAM_WAIT, s_cur.cam_req.timeout_us + CAM_ENGINE_MARGIN_US);
    return;

stay_analysing:
    if (s_state == SHOT_ANALYSING && s_stage_tracking) {
        s_stage_last_exit_us = time_us_64();
    }
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void step_triggered(void) {
    // Quench beam immediately (< 1 us SIO) for optical/backup modes; in genuine
    // beam-off MIC_ONLY mode the detection beam is already OFF throughout.
    if (!s_cur.mic_only_triggered) {
        beam_enable(false);
    }
    stage_reset_cur(true);
    s_ch5_cursor.synced    = false;
    s_deferred_mic_pending = false;
    s_fast_path_shot       = shot_fast_path_eligible();
    s_plan_ready           = false;
    s_plan_dwell           = DWELL_NONE;
    s_live_burst_need_5vin_refresh = false;

    if (s_fast_path_shot) {
        // 1.87 (FW-4): Fast-Path optical bypass -- skip ARMED snapshot & FWHM
        // refinement completely so ADC_MODE_BURST starts filling its 200 us
        // safety baseline immediately on shared s_ring[] with zero snapshot delay.
        s_snap_ok = false;
        bind_fast_optical_event();
        if (s_shot_live) {
            if (!power_rails_ready() || fault_current() != FAULT_NONE || !strobe_live_armed()) {
                adc_engine_ensure_idle_nb();
                strobe_live_burst_abort();
                s_live_burst_started = false;
                end_shot(SHOT_END_ABORTED);
                return;
            }
            if (!timed_burst_begin()) {
                s_live_burst_started = false;
                end_shot(SHOT_END_ABORTED);
                return;
            }
            s_live_burst_started = true;
            enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + STROBE_LIVE_RING_TIMEOUT_US + 5000u);
            s_stage_last_exit_us = time_us_64();
            return;
        }
        adc_engine_ensure_idle_nb();
        enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + 5000u);
        s_stage_last_exit_us = time_us_64();
        return;
    }

    // V130-F2 (Option B): ARMED is 4-ch @ 125 ksps/ch (ADC_RATE_MAX_HZ / 4).
    // Take immutable ARMED snapshot BEFORE changing the ADC mode (A9).
    const uint64_t t_now = time_us_64();
    size_t need;
    if (s_cur.mic_only_triggered) {
        need = SHOT_MIC_ONLY_SNAP_GROUPS;
    } else if (s_cur.mic_backup_triggered) {
        const uint64_t span_us = (uint64_t)s_cur.mic_grace_us + 2000u;
        need = (size_t)((span_us * (uint64_t)(ADC_RATE_MAX_HZ / 4u) + 999999ull) / 1000000ull);
        if (need < 256u) need = 256u;
    } else {
        const uint64_t age_max_us = (t_now >= s_cur.det_ev.t_last_fall_min_us)
                                  ? (t_now - s_cur.det_ev.t_last_fall_min_us)
                                  : (s_cur.det_ev.age_us + s_cur.det_ev.fall_uncertainty_us);
        need = detect_shot_needed_samples(
            s_cur.det_ev.cmp_transit_us, s_cur.det_ev.fragments,
            age_max_us, ADC_RATE_MAX_HZ / 4u);
    }
    const size_t copy_groups = need < DETECT_SHOT_COPY_MAX_GROUPS ? need : DETECT_SHOT_COPY_MAX_GROUPS;
    const bool copy_ch7 = s_cur.mic_only_triggered || s_cur.mic_backup_triggered ||
                          s_cfg.mic_diag || (s_cfg.mic_mode != SHOT_MIC_OFF);
    const uint64_t t_snap0 = time_us_64();
    s_snap_ok = adc_armed_snapshot(copy_groups,
                                   s_cur.mic_only_triggered ? NULL : s_snap_ch5,
                                   copy_ch7 ? s_snap_ch7 : NULL,
                                   DETECT_SHOT_SNAP_MAX_SAMPLES,
                                   &s_cur.snap_meta);
    stage_end(&s_cur_stage.snap_us, t_snap0);
    if (copy_groups < need && s_snap_ok) s_cur.snap_meta.truncated = true;
    if ((s_cur.mic_only_triggered || s_cur.mic_backup_triggered) &&
        s_snap_ok && !s_cur.snap_meta.hw_err && !s_cur.snap_meta.lapped) {
        s_cur.evidence_flags |= SHOT_EV_MIC_RING_PRESERVED;
    }

    if (s_shot_live) {
        if (!power_rails_ready() || fault_current() != FAULT_NONE || !strobe_live_armed()) {
            adc_engine_ensure_idle_nb();
            strobe_live_burst_abort();
            s_live_burst_started = false;
            end_shot(SHOT_END_ABORTED);
            return;
        }
        // F6 + V152-F2 + 1.78: Overlap the 200 us 500 ksps ADC0 BURST baseline
        // fill with pre-launch refinement + planning through 2500 us of Schmitt width
        // (not FWHM). Slower passes stay in 4-ch ARMED through any dwell.
        // step_analysing() releases an early BURST on a budget deficit or
        // long camera wait and requires fresh +5V_IN before re-entry.
        if (s_cur.det_ev.cmp_transit_us > SHOT_LIVE_BURST_OVERLAP_MAX_CMP_US) {
            s_live_burst_started = false;
            enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + STROBE_LIVE_RING_TIMEOUT_US + 5000u);
            s_stage_last_exit_us = time_us_64();
            return;
        }
        if (!timed_burst_begin()) {
            s_live_burst_started = false;
            end_shot(SHOT_END_ABORTED);
            return;
        }
        s_live_burst_started = true;
        enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + STROBE_LIVE_RING_TIMEOUT_US + 5000u);
        s_stage_last_exit_us = time_us_64();
        return;
    }

    // Dry WP3: return ADC to IDLE non-blockingly; shot keeps exclusive ADC ownership until SHOT_IDLE.
    // Bounded SHOT_ANALYSING deadline (Audit SHOT-01) covers pre-launch dwell for skipped-slot LUTs.
    adc_engine_ensure_idle_nb();
    enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + 5000u);
    s_stage_last_exit_us = time_us_64();
}

// 1.72-D: Lightweight O(1) idle ch7 mat-tap / ball-drop tap-to-wake tracker.
// Reads strictly retired ch7 samples from the already-running ADC_MODE_IDLE
// ring via adc_ring_view() (no DMA changes or additional sample buffers).
static void step_idle_mic_tap(void) {
    if (!power_rails_ready() || adc_engine_mode() != ADC_MODE_IDLE ||
        !adc_ring_running() || adc_engine_bench_capture_active()) {
        s_idle_mic_have_gen = false;
        return;
    }
    adc_ring_view_t v;
    if (!adc_ring_view(ADC_CH_MIC, &v) || v.stride != 4u || v.rate_hz == 0u ||
        v.valid_samples == 0u) {
        s_idle_mic_have_gen = false;
        return;
    }
    // Exact monotonic retired group count matching active_ring_newest_of() for
    // slot 3 (ch7) across all w % 4 alignments (v.newest == group retired - 1).
    const uint64_t retired =
        (v.taken_total >= (uint64_t)ADC_RING_INFLIGHT_WORDS + (uint64_t)v.stride)
        ? ((v.taken_total - (uint64_t)ADC_RING_INFLIGHT_WORDS) / (uint64_t)v.stride)
        : 0u;
    if (retired == 0u) return;

    if (!s_idle_mic_have_gen || v.gen != s_idle_mic_gen ||
        retired < s_idle_mic_last_retired) {
        ensure_proto_init();
        const detect_mic_cfg_t tcfg = {
            .min_dev     = s_proto.tap_min_dev,
            .rise_max_us = s_proto.tap_rise_us,
            .snr_mult    = s_proto.tap_snr,
        };
        (void)detect_mic_tracker_init(&s_idle_tap_tracker, &tcfg);
        s_idle_mic_gen          = v.gen;
        s_idle_mic_last_retired = retired;
        s_idle_mic_read_us      = v.taken_us;
        s_idle_mic_have_gen     = true;
        return;
    }

    // taken_total is a lower bound: an unobserved whole DMA lap can alias
    // to a small positive index advance or even to zero (also on the smaller
    // handoff ring). Do not bridge that interval to qualify a sharp rise.
    const uint64_t lap_us = (uint64_t)(v.mask + 1u) * (1000000u / ADC_RATE_MAX_HZ);
    if (v.taken_us - s_idle_mic_read_us >= lap_us) {
        s_idle_mic_last_retired = retired;
        s_idle_mic_read_us = v.taken_us;
        detect_mic_tracker_note_overrun(&s_idle_tap_tracker);
        return;
    }
    const uint64_t new_groups = retired - s_idle_mic_last_retired;
    if (new_groups < 64u) return; // batch >= 512 us; no ring copy on shorter intervals
    s_idle_mic_read_us = v.taken_us;

    size_t to_read = (new_groups > (uint64_t)SHOT_LIVE_SETTLE_WIN_SAMPLES)
                   ? (size_t)SHOT_LIVE_SETTLE_WIN_SAMPLES : (size_t)new_groups;
    if (to_read > v.valid_samples) to_read = v.valid_samples;
    if (to_read == 0u) return;

    const bool skipped = (new_groups > (uint64_t)to_read);
    for (size_t i = 0u; i < to_read; i++) {
        const size_t k = (to_read - 1u) - i; // chronological oldest-first
        s_snap_ch5[i] = v.base[(v.newest - k * (size_t)v.stride) & v.mask];
    }
    if (!adc_ring_view_valid(&v, to_read - 1u)) {
        s_idle_mic_last_retired = retired;
        detect_mic_tracker_note_overrun(&s_idle_tap_tracker);
        return;
    }
    if (skipped) {
        detect_mic_tracker_note_overrun(&s_idle_tap_tracker);
    }
    const uint64_t first_group = retired - (uint64_t)to_read;
    s_idle_mic_last_retired = retired;

    const uint64_t span_us = ((uint64_t)(to_read - 1u) * 1000000ull) / (uint64_t)v.rate_hz;
    const uint64_t t_first = (v.taken_us >= span_us) ? (v.taken_us - span_us) : 0u;
    detect_mic_onset_t tap_ev;
    if (detect_mic_tracker_feed_batch(&s_idle_tap_tracker, s_snap_ch5, to_read,
                                      first_group, t_first, v.rate_hz, &tap_ev)) {
        const uint32_t t_now_ms = now_ms();
        if (!s_mic_tap_have_last ||
            (uint32_t)(t_now_ms - s_mic_tap_last_ms) >= (uint32_t)s_proto.tap_debounce_ms) {
            s_mic_tap_seq++;
            s_mic_tap_last_ms   = t_now_ms;
            s_mic_tap_last_peak = tap_ev.peak_dev;
            s_mic_tap_have_last = true;
        }
    }
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void finalize_shot_evidence(shot_result_t *s) {
    if (!s) return;
    if (s->mic.clipped) {
        s->evidence_flags |= SHOT_EV_MIC_CLIPPED;
    }
    const bool live_emitted = (s->strobe.live && s->strobe.live_fired);
    if (live_emitted) {
        s->evidence_flags |= SHOT_EV_LIVE_FIRED;
        const strobe_live_shot_t *ls = strobe_live_last();
        if (s_shot_wave_gen != strobe_live_wave_gen() && ls && ls->valid) {
            if (ls->covered)      s->evidence_flags |= SHOT_EV_READBACK_COVERED;
            if (ls->load_matched) s->evidence_flags |= SHOT_EV_LOAD_MATCHED;
            strobe_gated_copy_peak_ma(s->pulse_peak_ma);
        }
    }
    uint16_t w_mask = 0u, u_mask = 0u;
    uint8_t  nw = 0u, nu = 0u;
    if (!s->test && live_emitted) {
        const uint32_t np = (s->profile.count <= STROBE_PROFILE_MAX_PULSES)
                          ? s->profile.count : STROBE_PROFILE_MAX_PULSES;
        for (uint32_t i = 0u; i < np; i++) {
            if (s->pulse_peak_ma[i] == STROBE_PEAK_MA_UNWATCHED) {
                u_mask |= (uint16_t)(1u << i);
                nu++;
            } else if ((s->evidence_flags & SHOT_EV_READBACK_COVERED) &&
                       s->profile.t_rise_us[i] < STROBE_LIVE_WATCH_MAX_US) {
                w_mask |= (uint16_t)(1u << i);
                nw++;
            }
        }
    }
    s->watched_pulse_mask   = w_mask;
    s->unwatched_pulse_mask = u_mask;
    s->n_pulses_watched     = nw;
    s->n_pulses_unwatched   = nu;

    if (s->test || s->probe || s->mic_only_triggered || s->mic_backup_triggered) {
        s->speed_quality_code = (uint8_t)SHOT_SPEED_Q_NA_NON_OPTICAL;
    } else if (s->refined.speed_valid) {
        if ((s->refined.quality & DQ_SATURATED) != 0u ||
            s->refined.sat_history == (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED) {
            s->speed_quality_code = (uint8_t)SHOT_SPEED_Q_CLIPPED_ESTIMATE;
        } else if (s->interval_rejected) {
            s->speed_quality_code = (uint8_t)SHOT_SPEED_Q_UNCERTAIN_INTERVAL;
        } else {
            s->speed_quality_code = (uint8_t)SHOT_SPEED_Q_CERTIFIED_OPTICAL;
            s->evidence_flags |= SHOT_EV_SPEED_CERTIFIED;
        }
    } else {
        s->speed_quality_code = (uint8_t)SHOT_SPEED_Q_UNAVAILABLE;
    }

    if (!s->pulses_fired && !live_emitted && s->end != SHOT_END_FIRED) {
        s->profile_executed = (uint8_t)SHOT_PROF_EXEC_NONE;
    }
    if (s->end == SHOT_END_REFUSED) {
        s->profile_executed = (uint8_t)SHOT_PROF_EXEC_NONE;
    }
    if (s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED && !s->test && !s->probe) {
        s->sup_session_id  = s_sup.sup_session_id;
        s->attempt_gen     = s_sup.attempt_gen;
        s->evidence_flags |= SHOT_EV_SUPERVISED;
    }
}

// Supervised cancellation/fault can finish a detected shot without passing
// through SHOT_LOGGING. Publish the same sequence-bound evidence on both paths.
static void publish_current_shot(void) {
    if (s_deferred_mic_pending) {
        s_deferred_mic_pending = false;
        refine_shot_mic(&s_deferred_mic_snap, s_deferred_mic_ref_age_us);
    }
    s_cur.seq = ++s_seq;
    if (!s_cur.t_ms) s_cur.t_ms = now_ms();
    s_cur.test = s_test;
    finalize_shot_evidence(&s_cur);
    s_last = s_cur;
    s_last_stage = s_cur_stage;
    s_last_stage.seq = s_cur.seq;
    s_stage_tracking = false;
    s_have_last = true;
}

static bool ms_reached(uint32_t now, uint32_t deadline) {
    return (int32_t)(now - deadline) >= 0;
}

static uint32_t ms_remaining(uint32_t now, uint32_t deadline) {
    const int32_t rem = (int32_t)(deadline - now);
    return (rem > 0) ? (uint32_t)rem : 0u;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void sup_terminate(shot_sup_term_t reason) {
    if (s_state != SHOT_IDLE) {
        if (shot_busy()) {
            if (s_state != SHOT_LOGGING) {
                stop_engines();
                if (s_shot_live) strobe_live_burst_abort();
                s_cur.end      = SHOT_END_ABORTED;
                s_cur.ended_in = s_state;
            }
            if (!s_test) {
                publish_current_shot();
                if (s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED && !s_cur.probe) {
                    s_sup.bound_shot_seq = s_cur.seq;
                    s_last_shot_end_ms = now_ms();
                    s_have_last_shot_end = true;
                }
            }
            // Active-session CANCEL bypasses the legacy wildcard abort.
            // Normal completion reaches sup_terminate already in IDLE.
            if (reason == SHOT_SUP_TERM_CANCELLED_BY_OWNER) panel_clear_shot_trigger();
            release_shot_hw_idle_nb();
            s_test = false;
        } else {
            disarm_armed_to_idle(SHOT_DISARM_SUPERVISED_END,
                                 (s_state == SHOT_ARMED) ? s_adc_fsm.base_code : 0u);
        }
    }
    if (beam_enabled()) beam_enable(false);
    strobe_live_disarm(); // zero even a legacy, non-LIVE gate setpoint
    gpio_put(PIN_SYSTEM_READY, 0);
    // The trigger selection belonged to this session, not a later legacy arm.
    s_cfg.mic_mode = (shot_mic_mode_t)s_sup.prior_mic_mode;
    s_cfg.mic_diag = s_cfg.mic_mode != SHOT_MIC_OFF;
    s_cfg.mic_backup_pat = (shot_mic_backup_pat_t)s_sup.prior_mic_pat;
    s_sup.state          = (uint8_t)SHOT_SUP_TERMINAL;
    s_sup.term_reason    = (uint8_t)reason;
    s_sup.auth_nonce     = 0u;
    s_sup.confirming_now = false;
}

static shot_sup_term_t sup_term_for_shot_end(shot_end_t e) {
    switch (e) {
        case SHOT_END_FIRED:
        case SHOT_END_HANDSHAKE:   return SHOT_SUP_TERM_SHOT_COMPLETED;
        case SHOT_END_REFUSED:     return SHOT_SUP_TERM_SHOT_REFUSED;
        case SHOT_END_CAM_TIMEOUT: return SHOT_SUP_TERM_SHOT_CAM_TIMEOUT;
        default:                   return SHOT_SUP_TERM_SHOT_ABORTED_OR_ENGINE;
    }
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void shot_sup_step(void) {
    if (s_sup.state == (uint8_t)SHOT_SUP_IDLE || s_sup.state == (uint8_t)SHOT_SUP_TERMINAL) {
        return;
    }
    if (!safe_state_pi_uart_connected()) {
        sup_terminate(SHOT_SUP_TERM_TRANSPORT_DISCONNECTED);
        return;
    }
    if (!power_rails_ready() || fault_current() != FAULT_NONE) {
        sup_terminate(fault_current() == FAULT_CAM_TIMEOUT
                      ? SHOT_SUP_TERM_SHOT_CAM_TIMEOUT
                      : SHOT_SUP_TERM_FAULT_LATCHED);
        return;
    }
    const uint32_t now = now_ms();
    if (ms_reached(now, s_sup.t_hard_exp_ms)) {
        sup_terminate(SHOT_SUP_TERM_SESSION_TTL_EXPIRED);
        return;
    }
    if (ms_reached(now, s_sup.t_lease_exp_ms)) {
        sup_terminate(SHOT_SUP_TERM_OWNER_SILENT);
        return;
    }
    if ((s_sup.state == (uint8_t)SHOT_SUP_CALIBRATING ||
         s_sup.state == (uint8_t)SHOT_SUP_WAIT_CONFIRM) &&
        ms_reached(now, s_sup.t_phase_exp_ms)) {
        sup_terminate(SHOT_SUP_TERM_PHASE_EXPIRED);
        return;
    }
    if (s_sup.state == (uint8_t)SHOT_SUP_WAIT_CONFIRM &&
        s_sup.kind == (uint8_t)SHOT_SUP_KIND_LIVE_ONCE &&
        !strobe_live_armed()) {
        sup_terminate(SHOT_SUP_TERM_MANUAL_LIVE_LOST);
        return;
    }
    if (s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED) {
        if (s_sup.kind == (uint8_t)SHOT_SUP_KIND_LIVE_ONCE && !strobe_live_armed()) {
            sup_terminate(SHOT_SUP_TERM_MANUAL_LIVE_LOST);
            return;
        }
        if (s_state == SHOT_IDLE) {
            if (s_sup.bound_shot_seq != 0u && s_have_last && s_last.seq == s_sup.bound_shot_seq) {
                sup_terminate(sup_term_for_shot_end(s_last.end));
            } else {
                sup_terminate(SHOT_SUP_TERM_ARM_DISARMED_AUTO);
            }
            return;
        }
    }
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void step_mic_only(bool settling, uint64_t now_s) {
    const bool strobe_ok = s_shot_live
                         ? (strobe_live_armed() && strobe_live_shot_hold_ok())
                         : (!strobe_live_armed() && strobe_dry_gate_ready());
    if (beam_enabled()) {
        s_beam_seen_on_armed = true;
        beam_enable(false);
        if (s_shot_live) strobe_live_disarm();
    }
    if (!power_rails_ready() || fault_current() != FAULT_NONE || !strobe_ok ||
        camera_busy() || camera_trigger_is_high() || s_beam_seen_on_armed ||
        adc_engine_mode() != ADC_MODE_ARMED || !adc_ring_running()) {
        disarm_armed_to_idle(settling ? SHOT_DISARM_SETTLE_HOLD_LOST : SHOT_DISARM_ARMED_HOLD_LOST, 0u);
        return;
    }
    if (settling) {
        if (now_s >= s_settle_deadline_us) {
            disarm_armed_to_idle(SHOT_DISARM_MIC_WARMUP_TIMEOUT, 0u);
            return;
        }
    } else {
        gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);
    }
    for (unsigned iter = 0u; iter < 4u; iter++) {
        if (!s_ch5_cursor.synced) {
            const uint32_t arm_gen = s_ch5_cursor.gen;
            if (!adc_armed_cursor_sync(&s_ch5_cursor) || s_ch5_cursor.gen != arm_gen) {
                disarm_armed_to_idle(SHOT_DISARM_ARMED_HW_ERR, 0u);
                return;
            }
        }
        adc_armed_ch5_batch_t batch;
        const bool read_ok = adc_armed_read_ch5_ch7_since(
            &s_ch5_cursor, NULL, s_snap_ch7, SHOT_LIVE_SETTLE_WIN_SAMPLES, &batch);
        if (!read_ok) {
            if (batch.hw_err) {
                disarm_armed_to_idle(SHOT_DISARM_ARMED_HW_ERR, 0u);
            } else if (batch.overrun) {
                s_armed_mic_had_overrun = true;
                if (s_mic_only_use_stalta) {
                    detect_mic_stalta_live_note_overrun(&s_mic_stalta_live, &s_mic_stalta);
                } else {
                    detect_mic_stalta_note_overrun(&s_mic_stalta);
                    detect_mic_tracker_note_overrun(&s_mic_tracker);
                }
            }
            return;
        }
        if (batch.count == 0u) {
            if (batch.more_pending) continue;
            return;
        }
        const uint64_t t_ch7 = batch.t_first_min_us +
            (batch.t_first_max_us - batch.t_first_min_us) / 2u + 2u;
        if (settling) {
            bool det_ready = false;
            if (s_mic_only_use_stalta) {
                (void)detect_mic_stalta_live_feed_batch(&s_mic_stalta_live, &s_mic_stalta,
                                                        s_snap_ch7, batch.count,
                                                        batch.first_group, t_ch7,
                                                        batch.rate_hz, NULL);
                // A queued batch may contain a transient after qualification.
                // Check the quiet tail at the head of the stream before sync.
                det_ready = s_mic_stalta_live.ready && !batch.more_pending;
            } else {
                detect_mic_stalta_feed_batch(&s_mic_stalta, s_snap_ch7, batch.count,
                                             batch.first_group);
                (void)detect_mic_tracker_feed_batch(&s_mic_tracker, s_snap_ch7, batch.count,
                                                    batch.first_group, t_ch7, batch.rate_hz, NULL);
                det_ready = s_mic_tracker.ready;
            }
            if (det_ready && (!s_shot_live || live_pacing_ready())) {
                // The oldest warmup batch can qualify readiness with older
                // DMA groups still queued. A pre-READY impact must not be
                // accepted by the next ARMED pass.
                if (!adc_armed_cursor_sync(&s_ch5_cursor) ||
                    s_ch5_cursor.gen != s_armed_ring_gen) {
                    disarm_armed_to_idle(SHOT_DISARM_ARMED_HW_ERR, 0u);
                    return;
                }
                detect_mic_stalta_live_arm_sync(s_mic_only_use_stalta ? &s_mic_stalta_live : NULL,
                                                &s_mic_stalta);
                if (!s_mic_only_use_stalta) {
                    detect_mic_tracker_note_overrun(&s_mic_tracker); // retain quiet bias; require a new edge
                }
                const uint64_t wu_ms = (now_s >= s_phase_start_us)
                                     ? ((now_s - s_phase_start_us) / 1000ull) : 0u;
                s_last_warmup_ms   = (wu_ms <= UINT32_MAX) ? (uint32_t)wu_ms : UINT32_MAX;
                s_last_recovery_ms = s_have_last_shot_end
                                   ? (uint32_t)(now_ms() - s_last_shot_end_ms) : UINT32_MAX;
                s_phase_start_us   = now_s;
                gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);
                enter(SHOT_ARMED, 0u);
                return;
            }
        } else {
            detect_mic_onset_t mon;
            bool fired = false;
            if (s_mic_only_use_stalta) {
                fired = detect_mic_stalta_live_feed_batch(&s_mic_stalta_live, &s_mic_stalta,
                                                          s_snap_ch7, batch.count,
                                                          batch.first_group, t_ch7,
                                                          batch.rate_hz, &mon);
            } else {
                detect_mic_stalta_feed_batch(&s_mic_stalta, s_snap_ch7, batch.count,
                                             batch.first_group);
                fired = detect_mic_tracker_feed_batch(&s_mic_tracker, s_snap_ch7, batch.count,
                                                      batch.first_group, t_ch7, batch.rate_hz, &mon);
            }
            if (fired) {
                const uint64_t now_m = time_us_64();
                detect_mic_stalta_summary_t mic_sum;
                // MIC_ONLY's reference edge is the decision at now_m, not
                // the end of a possibly backlogged DMA batch. Use the same
                // 8 us group clock as summarize(). The passive wire HIT stays
                // at 3x even when a lower threshold caused the live trigger.
                const uint64_t age_g = now_m > t_ch7 ? (now_m - t_ch7) / 8u : 0u;
                const uint64_t last = (uint64_t)batch.count - 1u;
                detect_mic_stalta_summarize(&s_mic_stalta, batch.first_group +
                                            (age_g > last ? age_g : last), &mic_sum);
                memset(&s_cur, 0, sizeof s_cur);
                init_cur_provenance_defaults();
                s_cur.mic_stalta = mic_sum;
                s_mic_onset = mon;
                record_streaming_onset(now_m);
                clear_mic_latch();
                s_cur.lut_bin                    = STROBE_LUT_NO_BIN;
                s_cur.t_ms                       = now_ms();
                s_cur.mic_only_triggered         = true;
                s_cur.mic_backup_pat             = s_cfg.mic_backup_pat;
                s_cur.trigger_mode_req           = (uint8_t)SHOT_MIC_ONLY;
                s_cur.trigger_source             = (uint8_t)SHOT_TRIG_SRC_MIC_ONLY;
                s_cur.mic_decision               = (uint8_t)SHOT_MIC_DEC_MIC_ONLY_TRIGGERED;
                s_cur.arm_beam_cfg_pm            = s_arm_beam_cfg_pm;
                s_cur.arm_beam_applied_pm        = 0u;
                s_cur.trig_beam_applied_pm       = 0u;
                s_cur.warmup_ms                  = s_last_warmup_ms;
                s_cur.recovery_ms                = s_last_recovery_ms;
                s_cur.trigger_latency_us         = (now_m >= mon.t_onset_us && (now_m - mon.t_onset_us) <= UINT32_MAX)
                                                 ? (uint32_t)(now_m - mon.t_onset_us) : UINT32_MAX;
                s_cur.evidence_flags            |= SHOT_EV_MIC_WARMUP_OK;
                if (s_beam_seen_on_armed) s_cur.evidence_flags |= SHOT_EV_BEAM_EVER_ON_ARMED;
                s_cur.det_ev.t_first_fall_min_us = now_m;
                s_cur.det_ev.t_first_fall_max_us = now_m;
                s_cur.det_ev.t_last_fall_min_us  = now_m;
                s_cur.det_ev.t_last_fall_max_us  = now_m;
                s_cur.det_ev.t_last_fall_est_us  = now_m;
                s_cur.det_ev.t_ref_us            = now_m;
                s_cur.det_ev.sat_history         = (uint8_t)DETECT_SAT_HIST_NOT_APPLICABLE;
                s_cur.det_ev.adc_sat_samples     = DETECT_SAT_COUNT_UNKNOWN;
                gpio_put(PIN_SYSTEM_READY, 0);
                enter(SHOT_TRIGGERED, 0u);
                step_triggered();
                return;
            }
        }
        if (!batch.more_pending) return;
    }
}

void shot_step(void) {
    irq_pulse_service();
    shot_sup_step();
    if (s_state != SHOT_ARMED || !pi_lines_allowed()) {
        gpio_put(PIN_SYSTEM_READY, 0);
    }

    // Keep the beam-off invariant after leaving the MIC_ONLY sampling loop,
    // including dry camera handshakes (which have no live interlock).
    if (shot_busy() && s_state != SHOT_LOGGING && s_cur.mic_only_triggered && beam_enabled()) {
        beam_enable(false);
        s_cur.evidence_flags |= SHOT_EV_BEAM_EVER_ON_ARMED;
        if (s_state == SHOT_CAM_WAIT || s_state == SHOT_FIRING) stop_engines();
        if (s_shot_live) {
            strobe_live_burst_abort();
            strobe_live_disarm();
        }
        end_shot(SHOT_END_ABORTED);
        return;
    }

    switch (s_state) {

    case SHOT_IDLE:
        step_idle_mic_tap();
        break;

    case SHOT_SETTLING: {
        gpio_put(PIN_SYSTEM_READY, 0);
        const uint64_t now_s = time_us_64();

        // 1.74 (Scope C): Genuine beam-off acoustic-only bounded mic warmup.
        if (s_armed_trig_mode == SHOT_MIC_ONLY) {
            step_mic_only(true, now_s);
            break;
        }

        // F7 + F8 (tightened in 1.69 for tau = 0.653 s HPF + post-strobe bounce):
        // Non-blocking monitored optical baseline settling in HPF_TRACK.
        // Detector stays disarmed and PIN_SYSTEM_READY stays 0 until BOTH the
        // minimum dwell (250 ms) AND SHOT_LIVE_SETTLE_REQ_CONSEC (3) consecutive
        // 100 ms-spaced ch5 windows prove flat baseline stability (step drift <= 6
        // codes / 100 ms, 300 ms total span <= 12 codes, p2p <= 64 codes), or
        // cleanly disarms at 10.0 s max timeout with a self-explaining disarm record.
        const bool ok = s_shot_live &&
                        power_rails_ready() && fault_current() == FAULT_NONE &&
                        strobe_live_armed() && strobe_live_shot_hold_ok() &&
                        !camera_busy() && !camera_trigger_is_high() &&
                        beam_optically_active() &&
                        detect_hpf_mode() == HPF_TRACK &&
                        gpio_get_out_level(PIN_HPF_TOGGLE) == HPF_SEL_TRACK &&
                        adc_engine_mode() == ADC_MODE_ARMED && adc_ring_running();
        if (!ok || now_s >= s_settle_deadline_us) {
            record_disarm(!ok ? SHOT_DISARM_SETTLE_HOLD_LOST : SHOT_DISARM_SETTLE_TIMEOUT, 0u);
            beam_enable(false);
            adc_engine_set_shot_owned(false);
            adc_engine_ensure_idle_nb();
            if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
            strobe_live_set_shot_armed(false);
            s_shot_live = false;
            s_armed_hpf = HPF_TRACK;
            s_armed_ring_gen = 0u;
            s_idle_mic_have_gen = false;
            // A live OFF during optical settling disarms here, before a
            // subsequent shot disarm (now an IDLE no-op) can clear the ring.
            panel_clear_shot_trigger();
            enter(SHOT_IDLE, 0u);
            break;
        }
        if (now_s >= s_settle_next_us) {
            s_settle_next_us = now_s + SHOT_LIVE_SETTLE_STEP_US;
            adc_armed_snap_meta_t smeta;
            const bool snap_ok = adc_armed_snapshot(SHOT_LIVE_SETTLE_WIN_SAMPLES,
                                                    s_snap_ch5, NULL,
                                                    SHOT_LIVE_SETTLE_WIN_SAMPLES,
                                                    &smeta);
            if (!snap_ok || smeta.valid_samples < SHOT_LIVE_SETTLE_WIN_SAMPLES ||
                smeta.hw_err || smeta.conv_err || smeta.lapped) {
                s_settle_have_prev = false;
                s_settle_consec    = 0u;
                break;
            }
            uint32_t sum = 0u;
            uint16_t vmin = 4095u, vmax = 0u;
            for (size_t i = 0u; i < SHOT_LIVE_SETTLE_WIN_SAMPLES; i++) {
                uint16_t v = s_snap_ch5[i] & 0x0FFFu;
                sum += v;
                if (v < vmin) vmin = v;
                if (v > vmax) vmax = v;
            }
            const uint32_t mean_v = sum / SHOT_LIVE_SETTLE_WIN_SAMPLES;
            const uint16_t p2p    = (uint16_t)(vmax - vmin);
            s_diag_last_drift = !s_diag_have_settle_mean ? 0u :
                (uint16_t)(mean_v >= s_diag_last_mean
                        ? mean_v - s_diag_last_mean : s_diag_last_mean - mean_v);
            s_diag_have_settle_mean = true;
            s_diag_last_mean = (uint16_t)mean_v;
            s_diag_last_p2p  = p2p;
            // 1.72-A: Reject noisy OR rail-pegged/out-of-range baselines
            // (e.g. post-strobe ch5 flat at 4095 where drift==0 and p2p==0) so
            // SHOT_SETTLING keeps waiting within settle_max_ms until
            // ch5 decays off the rail instead of failing detect_adc_init().
            if ((uint32_t)p2p > (uint32_t)s_proto.settle_p2p ||
                !detect_adc_thresholds_valid((uint16_t)mean_v,
                                             s_cfg.thr_high_delta,
                                             s_cfg.thr_low_delta)) {
                s_settle_have_prev = false;
                s_settle_consec    = 0u;
                break;
            }
            if (!s_settle_have_prev) {
                s_settle_means[0]  = (uint16_t)mean_v;
                s_settle_have_prev = true;
                s_settle_consec    = 0u;
                break;
            }
            const uint32_t req_consec = (uint32_t)s_proto.settle_consec;
            const uint32_t prev_mean = s_settle_means[s_settle_consec];
            const uint32_t drift = (mean_v >= prev_mean)
                                 ? (mean_v - prev_mean)
                                 : (prev_mean - mean_v);
            if (drift <= (uint32_t)s_proto.settle_drift) {
                if (s_settle_consec < req_consec) {
                    s_settle_consec++;
                    s_settle_means[s_settle_consec] = (uint16_t)mean_v;
                } else {
                    for (uint32_t i = 0u; i < req_consec; i++) {
                        s_settle_means[i] = s_settle_means[i + 1u];
                    }
                    s_settle_means[req_consec] = (uint16_t)mean_v;
                }
            } else {
                s_settle_means[0] = (uint16_t)mean_v;
                s_settle_consec   = 0u;
            }
            if (s_settle_consec >= req_consec) {
                uint16_t mmin = s_settle_means[0], mmax = s_settle_means[0];
                for (uint32_t i = 1u; i <= req_consec; i++) {
                    if (s_settle_means[i] < mmin) mmin = s_settle_means[i];
                    if (s_settle_means[i] > mmax) mmax = s_settle_means[i];
                }
                if ((uint32_t)(mmax - mmin) <= (uint32_t)s_proto.settle_span) {
                    const detect_adc_cfg_t acfg = {
                        .min_transit_us = s_cfg.min_transit_us,
                        .quiet_us       = s_cfg.quiet_us,
                        .blocked_max_us = s_proto.blocked_max_us,
                        .thr_high_delta = s_cfg.thr_high_delta,
                        .thr_low_delta  = s_cfg.thr_low_delta,
                        .drift_blocks   = s_proto.drift_blocks,
                        .check_drift    = (s_armed_hpf == HPF_HOLD),
                    };
                    if (!detect_adc_init(&s_adc_fsm, &acfg, (uint16_t)mean_v) ||
                        !detect_hpf_set(s_armed_hpf) ||
                        !adc_armed_cursor_sync(&s_ch5_cursor)) {
                        disarm_armed_to_idle(SHOT_DISARM_SETTLE_ADC_INIT, (uint16_t)mean_v);
                        break;
                    }
                    detect_adc_set_ring_gen(&s_adc_fsm, s_ch5_cursor.gen);
                    s_armed_ring_gen   = s_ch5_cursor.gen;
                    const uint64_t wu_ms = (now_s >= s_phase_start_us)
                                         ? ((now_s - s_phase_start_us) / 1000ull) : 0u;
                    s_last_warmup_ms   = (wu_ms <= UINT32_MAX) ? (uint32_t)wu_ms : UINT32_MAX;
                    s_last_recovery_ms = s_have_last_shot_end
                                       ? (uint32_t)(now_ms() - s_last_shot_end_ms) : UINT32_MAX;
                    s_phase_start_us   = now_s;
                    init_armed_mic_tracker();
                    shot_mf_lut_ensure();
                    gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);
                    enter(SHOT_ARMED, 0u);
                }
            }
        }
        break;
    }

    case SHOT_ARMED: {
        // 1.74 (Scope C): Genuine beam-off acoustic-only SHOT_ARMED loop.
        // Zero optical ch5 processing, zero beam-on tolerance, immediate trigger on
        // first qualified sharp ch7 transient (no optical grace delay).
        if (s_armed_trig_mode == SHOT_MIC_ONLY) {
            step_mic_only(false, 0u);
            if (s_state == SHOT_ANALYSING) step_analysing();
            break;
        }

        // V131-F5 + V132-F1 + V133-F1 + WP5 + Option B + Upgrade A: Beam off,
        // zero carrier duty/compare, HPF leaving configured s_armed_hpf,
        // manually asserted camera trigger, strobe dry/live hold condition loss,
        // or ARMED ADC ring exit immediately disarms and drops READY.
        const bool strobe_ok = s_shot_live
                             ? (strobe_live_armed() && strobe_live_shot_hold_ok())
                             : (!strobe_live_armed() && strobe_dry_gate_ready());
        const hpf_mode_t expected_hpf = (s_armed_hpf == HPF_HOLD) ? HPF_HOLD : HPF_TRACK;
        const bool expected_sel = ((expected_hpf == HPF_HOLD) ? HPF_SEL_HOLD : HPF_SEL_TRACK) != 0;
        if (!power_rails_ready() || fault_current() != FAULT_NONE || !strobe_ok ||
            camera_busy() || camera_trigger_is_high() ||
            !beam_optically_active() || detect_hpf_mode() != expected_hpf ||
            gpio_get_out_level(PIN_HPF_TOGGLE) != expected_sel ||
            adc_engine_mode() != ADC_MODE_ARMED || !adc_ring_running()) {
            disarm_armed_to_idle(SHOT_DISARM_ARMED_HOLD_LOST, s_adc_fsm.base_code);
            break;
        }
        s_beam_seen_on_armed = true;
        gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);

        // Option B (1.67) + 1.74 BSS hygiene: Drain newly arrived ch5 samples in
        // bounded 256-sample batches ping-ponging inside unused s_snap_ch5[0..511].
        for (unsigned iter = 0u; iter < 4u; iter++) {
            // The baseline and HPF hold belong to the generation bound at arm.
            // A lap within it may re-sync; never carry that baseline to a new one.
            if (!s_ch5_cursor.synced) {
                const uint32_t arm_gen = s_ch5_cursor.gen;
                if (!adc_armed_cursor_sync(&s_ch5_cursor) || s_ch5_cursor.gen != arm_gen) {
                    disarm_armed_to_idle(SHOT_DISARM_ARMED_HW_ERR, s_adc_fsm.base_code);
                    break;
                }
            }
            adc_armed_ch5_batch_t batch;
            // A failed/lapped read can write dst before rejecting it. Alternate
            // between two 256-sample halves of s_snap_ch5 so even that failure
            // preserves the last good diagnostic window. s_snap_ch5 isn't a
            // snapshot until TRIGGERED.
            _Static_assert(DETECT_SHOT_SNAP_MAX_SAMPLES >= 2u * SHOT_LIVE_SETTLE_WIN_SAMPLES,
                           "armed ping-pong batches must fit in s_snap_ch5");
            uint16_t *dst = (s_diag_armed_batch == &s_snap_ch5[0])
                          ? &s_snap_ch5[SHOT_LIVE_SETTLE_WIN_SAMPLES] : &s_snap_ch5[0];
            const bool want_mic_backup = (s_cfg.mic_mode == SHOT_MIC_BACKUP);
            const bool want_mic_stream = (s_cfg.mic_mode != SHOT_MIC_OFF);
            uint16_t *ch7_dst = want_mic_stream ? s_snap_ch7 : NULL;
            const bool read_ok = adc_armed_read_ch5_ch7_since(
                &s_ch5_cursor, dst, ch7_dst, SHOT_LIVE_SETTLE_WIN_SAMPLES, &batch);
            if (!read_ok) {
                if (batch.hw_err) {
                    disarm_armed_to_idle(SHOT_DISARM_ARMED_HW_ERR, s_adc_fsm.base_code);
                } else if (batch.overrun || batch.conv_err) {
                    detect_adc_note_overrun(&s_adc_fsm);
                    if (want_mic_stream) {
                        detect_mic_stalta_note_overrun(&s_mic_stalta);
                    }
                    if (want_mic_backup) {
                        // Missing ch5 evidence cannot certify an optical miss.
                        s_armed_mic_had_overrun = true;
                        clear_mic_latch();
                        detect_mic_tracker_note_overrun(&s_mic_tracker);
                    }
                }
                break;
            }
            if (batch.count == 0u) {
                if (batch.more_pending) continue;
                break;
            }

            s_diag_armed_batch = dst;
            s_diag_armed_count = batch.count;
            if (want_mic_backup) {
                // One 2-us slot from ch5 to ch7; both use the same retired
                // 8-us group clock. Compare edges on that clock, not the time
                // the superloop happened to drain this batch.
                const uint64_t t_ch7 = batch.t_first_min_us +
                    (batch.t_first_max_us - batch.t_first_min_us) / 2u + 2u;
                detect_mic_onset_t mon;
                if (detect_mic_tracker_feed_batch(&s_mic_tracker, ch7_dst, batch.count,
                        batch.first_group, t_ch7, batch.rate_hz, &mon) && !s_mic_armed_latch) {
                    s_mic_armed_latch = true;
                    s_mic_onset = mon;
                    s_mic_first_late_group = mon.onset_group + (s_cfg.mic_grace_us + 2u + 7u) / 8u;
                }
            }
            detect_shot_event_t ev;
            // After a prolonged outage no old latch is in range. Use the
            // full cursor before feeding ch5 so even an epoch-tag wrap during
            // the outage cannot resurrect old mic evidence.
            if (want_mic_stream && !s_adc_fsm.have_prev && s_adc_fsm.overruns &&
                batch.first_group - s_adc_fsm.expected_group >= DETECT_MIC_STALTA_LOOKBACK_G) {
                detect_mic_stalta_init(&s_mic_stalta);
                detect_mic_stalta_note_overrun(&s_mic_stalta);
            }
            size_t consumed = 0u;
            const detect_adc_step_t step = detect_adc_feed_batch(
                &s_adc_fsm, dst, batch.count,
                batch.first_group, batch.t_first_min_us, batch.t_first_max_us,
                batch.rate_hz, &ev, &consumed);
            const bool optical_won = step == DSHOT_ADC_EMITTED &&
                (!s_mic_armed_latch || s_adc_fsm.emitted_start_group < s_mic_first_late_group);
            uint64_t now_opt = 0u;
            if (optical_won) {
                // Keep the wire timestamp at the actual state transition.
                // Passive mic and beam telemetry belong to analysis, not detection.
                gpio_put(PIN_SYSTEM_READY, 0);
                now_opt = time_us_64();
                enter(SHOT_TRIGGERED, 0u);
            }
            if (want_mic_stream && consumed > 0u) {
                // Quiet confirmation can span batches, restart in the deadband,
                // or merge a re-crossing. Snapshot on each candidate's last
                // actual falling group, not at confirmation or from a wall-clock
                // bracket. A candidate lasts < 65536 groups even at max settings.
                const size_t fall = (uint16_t)(s_adc_fsm.last_fall_group_lo - batch.first_group);
                size_t fed = 0u;
                if ((step == DSHOT_ADC_EMITTED || s_adc_fsm.state == DSHOT_ADC_QUIET_WAIT) &&
                    fall < consumed) {
                    fed = fall + 1u;
                    detect_mic_stalta_feed_batch(&s_mic_stalta, ch7_dst, fed, batch.first_group);
                    // s_cur is unused while SHOT_ARMED; stage pre-fall summary in place (0 B extra BSS).
                    detect_mic_stalta_summarize(&s_mic_stalta, batch.first_group + fall, &s_cur.mic_stalta);
                }
                if (fed < consumed && step == DSHOT_ADC_NONE) {
                    detect_mic_stalta_feed_batch(&s_mic_stalta, ch7_dst + fed, consumed - fed,
                                                 batch.first_group + fed);
                }
            }
            if (step == DSHOT_ADC_DRIFT_FAULT) {
                // Owner-confirmed 1.70 drift policy (HPF_HOLD only): cleanly disarm to SHOT_IDLE.
                disarm_armed_to_idle(SHOT_DISARM_ARMED_DRIFT_FAULT, s_adc_fsm.base_code);
                break;
            }
            if (optical_won) {
                // Optical pass began before expiry (possibly finished after).
                const bool had_mic = s_mic_armed_latch;
                const detect_mic_stalta_summary_t mic_at_fall = s_cur.mic_stalta;
                memset(&s_cur, 0, sizeof s_cur);
                init_cur_provenance_defaults();
                if (want_mic_stream) s_cur.mic_stalta = mic_at_fall;
                if (had_mic && s_mic_onset.onset_group < s_adc_fsm.expected_group) {
                    record_streaming_onset(ev.t_last_fall_est_us);
                }
                clear_mic_latch();
                s_cur.lut_bin              = STROBE_LUT_NO_BIN;
                s_cur.t_ms                 = now_ms();
                s_cur.det_ev               = ev;
                s_cur.trigger_mode_req     = (uint8_t)s_armed_trig_mode;
                s_cur.trigger_source       = (uint8_t)SHOT_TRIG_SRC_OPTICAL;
                if (s_armed_trig_mode == SHOT_MIC_OFF) {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_OFF;
                } else if (s_armed_trig_mode == SHOT_MIC_LOG) {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_DIAG_LOG_ONLY;
                } else if (had_mic) {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_OPTICAL_IN_GRACE;
                } else if (s_armed_mic_had_overrun) {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_OVERRUN_CANCELLED;
                } else if (s_mic_tracker.conv_err) {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_CONV_ERR_REJECTED;
                } else if (s_mic_tracker.slow_rejected > 0u) {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_SLOW_REJECTED;
                } else if (!s_mic_tracker.ready) {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_NOT_READY;
                } else {
                    s_cur.mic_decision = (uint8_t)SHOT_MIC_DEC_OPTICAL_BEFORE_GRACE;
                }
                s_cur.arm_beam_cfg_pm      = s_arm_beam_cfg_pm;
                s_cur.arm_beam_applied_pm  = s_arm_beam_applied_pm;
                s_cur.trig_beam_applied_pm = shot_beam_applied_duty_permille();
                if (s_arm_beam_on)        s_cur.evidence_flags |= SHOT_EV_ARM_BEAM_EN;
                if (beam_enabled())       s_cur.evidence_flags |= SHOT_EV_TRIG_BEAM_EN;
                if (s_beam_seen_on_armed) s_cur.evidence_flags |= SHOT_EV_BEAM_EVER_ON_ARMED;
                if (want_mic_backup && s_mic_tracker.ready) s_cur.evidence_flags |= SHOT_EV_MIC_WARMUP_OK;
                s_cur.warmup_ms            = s_last_warmup_ms;
                s_cur.recovery_ms          = s_last_recovery_ms;
                s_cur.trigger_latency_us   = (now_opt >= ev.t_last_fall_est_us &&
                                              (now_opt - ev.t_last_fall_est_us) <= UINT32_MAX)
                                           ? (uint32_t)(now_opt - ev.t_last_fall_est_us) : UINT32_MAX;
                step_triggered();
                if (s_state == SHOT_ANALYSING) step_analysing();
                break;
            }
            if (step == DSHOT_ADC_EMITTED) break; // late optical event: acoustic winner
            if (!batch.more_pending) break;
        }

        // 1.72-B: Fire acoustic backup if grace_us expired with no optical pass
        // (deferring while ch5 is mid-pulse so an active optical pass finishes).
        if (s_state == SHOT_ARMED && s_cfg.mic_mode == SHOT_MIC_BACKUP && s_mic_armed_latch) {
            const uint64_t now_m = time_us_64();
            const bool opt_active = (s_adc_fsm.state == DSHOT_ADC_IN_PULSE ||
                                     s_adc_fsm.state == DSHOT_ADC_QUIET_WAIT);
            if (s_adc_fsm.have_prev && s_adc_fsm.expected_group > s_mic_first_late_group &&
                !(opt_active && s_adc_fsm.pulse_start_group < s_mic_first_late_group)) {
                const uint64_t t_onset_saved = s_mic_onset.t_onset_us;
                memset(&s_cur, 0, sizeof s_cur);
                init_cur_provenance_defaults();
                record_streaming_onset(now_m);
                clear_mic_latch();
                s_cur.lut_bin              = STROBE_LUT_NO_BIN;
                s_cur.t_ms                 = now_ms();
                s_cur.mic_backup_triggered = true;
                s_cur.mic_backup_pat       = s_cfg.mic_backup_pat;
                s_cur.mic_grace_us         = s_cfg.mic_grace_us;
                s_cur.trigger_mode_req     = (uint8_t)SHOT_MIC_BACKUP;
                s_cur.trigger_source       = (uint8_t)SHOT_TRIG_SRC_MIC_BACKUP;
                s_cur.mic_decision         = (uint8_t)SHOT_MIC_DEC_BACKUP_GRACE_EXPIRED;
                s_cur.arm_beam_cfg_pm      = s_arm_beam_cfg_pm;
                s_cur.arm_beam_applied_pm  = s_arm_beam_applied_pm;
                s_cur.trig_beam_applied_pm = shot_beam_applied_duty_permille();
                if (s_arm_beam_on)        s_cur.evidence_flags |= SHOT_EV_ARM_BEAM_EN;
                if (beam_enabled())       s_cur.evidence_flags |= SHOT_EV_TRIG_BEAM_EN;
                if (s_beam_seen_on_armed) s_cur.evidence_flags |= SHOT_EV_BEAM_EVER_ON_ARMED;
                if (s_mic_tracker.ready)  s_cur.evidence_flags |= SHOT_EV_MIC_WARMUP_OK;
                s_cur.warmup_ms            = s_last_warmup_ms;
                s_cur.recovery_ms          = s_last_recovery_ms;
                s_cur.trigger_latency_us   = (now_m >= t_onset_saved && (now_m - t_onset_saved) <= UINT32_MAX)
                                           ? (uint32_t)(now_m - t_onset_saved) : UINT32_MAX;
                s_cur.det_ev.t_first_fall_min_us = now_m;
                s_cur.det_ev.t_first_fall_max_us = now_m;
                s_cur.det_ev.t_last_fall_min_us  = now_m;
                s_cur.det_ev.t_last_fall_max_us  = now_m;
                s_cur.det_ev.t_last_fall_est_us  = now_m;
                s_cur.det_ev.t_ref_us            = now_m;
                s_cur.det_ev.sat_history         = (uint8_t)DETECT_SAT_HIST_NOT_APPLICABLE;
                s_cur.det_ev.adc_sat_samples     = DETECT_SAT_COUNT_UNKNOWN;
                gpio_put(PIN_SYSTEM_READY, 0);
                enter(SHOT_TRIGGERED, 0u);
                step_triggered();
                if (s_state == SHOT_ANALYSING) step_analysing();
            }
        }
        break;
    }

    case SHOT_TRIGGERED:
        step_triggered();
        break;

    case SHOT_ANALYSING:
        step_analysing();
        break;

    case SHOT_CAM_WAIT:
        step_cam_wait();
        break;

    case SHOT_FIRING:
        step_firing();
        break;

    case SHOT_LOGGING: {
        publish_current_shot();
        const bool was_sup_shot = (s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED) &&
                                  !s_test && !s_cur.probe;
        if (was_sup_shot) {
            s_sup.bound_shot_seq = s_cur.seq;
        }
        if (!s_test) {
            if (s_shot_live) {
                strobe_live_set_shot_armed(false);
                s_shot_live = false;
            }
            s_live_burst_started = false;
            s_armed_hpf = HPF_TRACK;
            s_armed_ring_gen = 0u;
            memset(&s_adc_fsm, 0, sizeof s_adc_fsm);
            adc_engine_set_shot_owned(false);
            adc_engine_ensure_idle_nb();
            if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
            s_idle_mic_have_gen = false;
            if (s_cur.probe) {
                // Measure cooldown no earlier than emission, not just from the
                // request (stereo readiness and thus FIRE latency can vary).
                s_last_probe_us = time_us_64();
            } else {
                s_last_shot_end_ms   = now_ms();
                s_have_last_shot_end = true;
                irq_pulse_start();
            }
        }
        // Always return to SHOT_IDLE; never auto-rearm.
        enter(SHOT_IDLE, 0u);
        s_test = false;
        // 1.74 (Scope B): Autonomously complete supervised single-shot teardown
        // (manual LIVE OFF, beam OFF, READY=0, SUP_TERMINAL) without waiting for
        // any final host message!
        if (was_sup_shot) {
            sup_terminate(sup_term_for_shot_end(s_last.end));
        }
        break;
    }

    case SHOT_ABORT:
    default:
        stop_engines();
        if (s_shot_live) strobe_live_burst_abort();
        end_shot(SHOT_END_ABORTED);
        break;
    }

    // Re-check supervised post-transition termination (e.g. auto-disarm from SETTLING/ARMED).
    if (s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED && s_state == SHOT_IDLE) {
        shot_sup_step();
    }
}

bool shot_last(shot_result_t *out) {
    if (!s_have_last || !out) return false;
    *out = s_last;
    return true;
}

const shot_result_t *shot_last_ref(void) {
    return s_have_last ? &s_last : NULL;
}

const shot_stage_timing_t *shot_last_stage_timing(void) {
    return (s_have_last && !s_last.test && s_last_stage.seq == s_last.seq) ? &s_last_stage : NULL;
}

// ---------------------------------------------------------------------------
// 1.74: Firmware-Owned Supervised Single-Detected-Shot Lifecycle API (Scope B)
// ---------------------------------------------------------------------------

void shot_set_boot_session(uint32_t boot_session_id) {
    s_sup.boot_session_id = boot_session_id ? boot_session_id : 0x5A170001u;
}

uint32_t shot_boot_session(void) {
    if (s_sup.boot_session_id == 0u) s_sup.boot_session_id = 0x5A170001u;
    return s_sup.boot_session_id;
}

void shot_sup_on_transport_disconnect(void) {
    if (s_sup.state != (uint8_t)SHOT_SUP_IDLE && s_sup.state != (uint8_t)SHOT_SUP_TERMINAL) {
        sup_terminate(SHOT_SUP_TERM_TRANSPORT_DISCONNECTED);
    }
}

static uint32_t next_auth_nonce(void) {
    uint32_t x = s_sup.boot_session_id ^ (s_sup.sup_session_id * 0x9E3779B1u) ^
                 (s_sup.attempt_gen * 0x85EBCA6Bu) ^ (uint32_t)time_us_64();
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    if (x == 0u) x = 0xA5A55A5Au;
    return x;
}

static bool sup_cal_proof_current(void) {
    const strobe_cal_t *cal = strobe_cal_last();
    return strobe_live_armed() && strobe_live_shot_may_arm() == STROBE_OK &&
           strobe_live_session_cap() > 0u && cal && cal->valid && cal->confirm_ok &&
           cal->res == STROBE_CAL_RES_SOLVED && cal->solved_level > 0u &&
           strobe_gate_level() == cal->solved_level;
}

void shot_sup_cal_failed(void) {
    if (shot_sup_calibrating()) sup_terminate(SHOT_SUP_TERM_CAL_FAILED);
}

void shot_sup_get_status(shot_sup_status_t *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    // Read-only! Never refreshes owner lease or advances authorization,
    // while ensuring any already-expired active session reflects its true state.
    shot_sup_step();

    strobe_info_t si;
    strobe_info(&si);
    const uint32_t now = now_ms();
    const uint16_t b_cfg = shot_beam_cfg_duty_permille();
    const uint16_t b_app = shot_beam_applied_duty_permille();
    const bool ready_pin = gpio_get_out_level(PIN_SYSTEM_READY) || gpio_get(PIN_SYSTEM_READY);
    const bool cam_hi    = camera_trigger_is_high();
    const bool busy_now  = shot_busy();

    uint16_t hw = 0u;
    if (power_rails_ready())            hw |= SHOT_SUP_HW_RAILS_READY;
    if (power_pi_present())             hw |= SHOT_SUP_HW_PI_PRESENT_FSM;
    if (power_pi_3v3_sensed())          hw |= SHOT_SUP_HW_PI_3V3_SENSED;
    if (si.live)                        hw |= SHOT_SUP_HW_STROBE_LIVE;
    if (si.snap.gate_nonzero || si.gate_level != 0u || si.gate_hw_level != 0u)
                                        hw |= SHOT_SUP_HW_STROBE_GATE_NZ;
    if (si.pulse_pin_pad)               hw |= SHOT_SUP_HW_STROBE_PULSE_HI;
    if (si.snap.pulse_limit_defeated)   hw |= SHOT_SUP_HW_GPIO27_DEFEATED;
    if (beam_enabled())                 hw |= SHOT_SUP_HW_BEAM_ENABLED;
    if (ready_pin)                      hw |= SHOT_SUP_HW_READY_PIN;
    if (cam_hi)                         hw |= SHOT_SUP_HW_CAM_TRIG_HIGH;
    if (busy_now)                       hw |= SHOT_SUP_HW_SHOT_BUSY;
    if (pitrac_watchdog_enabled())      hw |= SHOT_SUP_HW_WDOG_ARMED;

    const bool safe_off = (s_state == SHOT_IDLE) && !busy_now &&
                          !si.live && (si.gate_level == 0u) && (si.gate_hw_level == 0u) &&
                          ((hw & (SHOT_SUP_HW_STROBE_GATE_NZ | SHOT_SUP_HW_STROBE_PULSE_HI |
                                  SHOT_SUP_HW_GPIO27_DEFEATED | SHOT_SUP_HW_BEAM_ENABLED |
                                  SHOT_SUP_HW_READY_PIN | SHOT_SUP_HW_CAM_TRIG_HIGH)) == 0u) &&
                          (b_app == 0u);

    uint8_t af = 0u;
    if (s_sup.cal_proven)                                     af |= SHOT_SUP_AF_CAL_PROVEN;
    if (s_sup.state == (uint8_t)SHOT_SUP_WAIT_CONFIRM && !s_sup.auth_consumed && s_sup.auth_nonce != 0u)
                                                              af |= SHOT_SUP_AF_CONFIRM_PENDING;
    if (s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED)          af |= SHOT_SUP_AF_AUTH_ACTIVE;
    if (s_sup.auth_consumed)                                  af |= SHOT_SUP_AF_AUTH_CONSUMED;
    if (shot_custom_valid())                                  af |= SHOT_SUP_AF_CUSTOM_VALID;
    if (s_custom_restore_blocked)                             af |= SHOT_SUP_AF_CUSTOM_RBLK;
    if ((s_state == SHOT_SETTLING || s_state == SHOT_ARMED) &&
        s_mic_tracker.initialized && s_mic_tracker.ready)     af |= SHOT_SUP_AF_MIC_READY;
    if (safe_off)                                             af |= SHOT_SUP_AF_SAFE_OFF_PROVEN;

    const bool active = (s_sup.state == (uint8_t)SHOT_SUP_CALIBRATING ||
                         s_sup.state == (uint8_t)SHOT_SUP_WAIT_CONFIRM ||
                         s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED);

    out->ext_version          = SHOT_SUP_EXT_VERSION;
    out->boot_session_id      = shot_boot_session();
    out->sup_session_id       = s_sup.sup_session_id;
    out->attempt_gen          = s_sup.attempt_gen;
    out->sup_state            = s_sup.state;
    out->sup_kind             = s_sup.kind;
    out->req_trigger_mode     = s_sup.req_trigger_mode;
    out->terminal_reason      = s_sup.term_reason;
    out->auth_flags           = af;
    out->hw_state_flags       = hw;
    out->power_state          = (uint8_t)power_fsm_state();
    out->fault_code           = (uint8_t)fault_current();
    out->shot_state           = (uint8_t)s_state;
    out->shot_disarm_reason   = (uint8_t)s_last_disarm.reason;
    out->strobe_live_exit     = (uint8_t)si.live_exit;
    out->strobe_gate_cmd      = si.gate_level;
    out->strobe_gate_hw       = si.gate_hw_level;
    out->beam_cfg_duty_pm     = b_cfg;
    out->beam_applied_duty_pm = b_app;
    out->uptime_ms            = now;
    out->lease_rem_ms         = active ? ms_remaining(now, s_sup.t_lease_exp_ms)
                              : (s_sup.state == (uint8_t)SHOT_SUP_TERMINAL ? 0u : UINT32_MAX);
    out->phase_rem_ms         = s_sup.state == SHOT_SUP_AUTHORIZED ? UINT32_MAX
                              : active ? ms_remaining(now, s_sup.t_phase_exp_ms)
                              : (s_sup.state == (uint8_t)SHOT_SUP_TERMINAL ? 0u : UINT32_MAX);
    out->ttl_rem_ms           = active ? ms_remaining(now, s_sup.t_hard_exp_ms)
                              : (s_sup.state == (uint8_t)SHOT_SUP_TERMINAL ? 0u : UINT32_MAX);
    out->bound_shot_seq       = s_sup.bound_shot_seq;
    out->auth_nonce           = (s_sup.state == (uint8_t)SHOT_SUP_WAIT_CONFIRM && !s_sup.auth_consumed)
                              ? s_sup.auth_nonce : 0u;
}

static shot_sup_err_t sup_finish_rsp(shot_sup_err_t err, shot_sup_outcome_t outcome,
                                     shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st) {
    if (out_outcome) *out_outcome = outcome;
    if (out_st) shot_sup_get_status(out_st);
    return err;
}

shot_sup_err_t shot_sup_begin(const shot_sup_begin_req_t *req,
                              shot_sup_outcome_t *out_outcome,
                              shot_sup_status_t *out_st) {
    shot_sup_step();
    shot_sup_err_t err = SHOT_SUP_E_PARAM_RANGE;
    if (!req) goto refused;
    if (req->ext_version != SHOT_SUP_EXT_VERSION) { err = SHOT_SUP_E_UNSUPPORTED_VERSION; goto refused; }
    if ((req->sup_kind != (uint8_t)SHOT_SUP_KIND_DRY_ONCE &&
         req->sup_kind != (uint8_t)SHOT_SUP_KIND_LIVE_ONCE) ||
        req->req_trigger_mode >= (uint8_t)SHOT_MIC__COUNT ||
        (req->req_mic_pat != 0xFFu && req->req_mic_pat >= (uint8_t)SHOT_MIC_PAT__COUNT)) {
        err = SHOT_SUP_E_UNSUPPORTED_MODE; goto refused;
    }
    if (req->boot_session_id != shot_boot_session()) { err = SHOT_SUP_E_BOOT_MISMATCH; goto refused; }
    if ((s_sup.state != (uint8_t)SHOT_SUP_IDLE && s_sup.state != (uint8_t)SHOT_SUP_TERMINAL) ||
        s_state != SHOT_IDLE || s_sup.sup_session_id == UINT32_MAX) {
        err = SHOT_SUP_E_STATE; goto refused;
    }
    if (req->req_flags != 0u ||
        req->owner_lease_ms < SHOT_SUP_LEASE_MIN_MS || req->owner_lease_ms > SHOT_SUP_LEASE_MAX_MS ||
        req->confirm_timeout_ms < SHOT_SUP_CONFIRM_MIN_MS || req->confirm_timeout_ms > SHOT_SUP_CONFIRM_MAX_MS ||
        req->session_ttl_ms < SHOT_SUP_TTL_MIN_MS || req->session_ttl_ms > SHOT_SUP_TTL_MAX_MS ||
        req->owner_lease_ms > req->session_ttl_ms ||
        (req->sup_kind == (uint8_t)SHOT_SUP_KIND_LIVE_ONCE
         ? (req->cal_timeout_ms < SHOT_SUP_CAL_MIN_MS || req->cal_timeout_ms > SHOT_SUP_CAL_MAX_MS)
         : (req->cal_timeout_ms != 0u))) {
        err = SHOT_SUP_E_PARAM_RANGE; goto refused;
    }
    if (!power_rails_ready() || fault_current() != FAULT_NONE ||
        camera_busy() || camera_trigger_is_high() ||
        adc_engine_bench_capture_active() || detect_armed() ||
        !safe_state_pi_uart_connected() || strobe_live_armed() || !strobe_dry_gate_ready()) {
        err = SHOT_SUP_E_PRECONDITION; goto refused;
    }

    const shot_mic_mode_t trig_mode = (shot_mic_mode_t)req->req_trigger_mode;
    const shot_mic_backup_pat_t mic_pat = (req->req_mic_pat != 0xFFu)
                                        ? (shot_mic_backup_pat_t)req->req_mic_pat
                                        : s_cfg.mic_backup_pat;
    if (trig_mode != SHOT_MIC_ONLY) {
        if (s_custom_restore_blocked ||
            (s_cfg.pattern_mode == STROBE_PAT_CUSTOM && !shot_custom_valid())) {
            err = SHOT_SUP_E_CUSTOM_INVALID; goto refused;
        }
        if (req->sup_kind == SHOT_SUP_KIND_DRY_ONCE ? !beam_optically_active()
            : (beam_enabled() || !beam_level() || !(beam_duty() > 0.0f))) {
            err = SHOT_SUP_E_DUTY_MISMATCH; goto refused;
        }
    }
    if ((trig_mode == SHOT_MIC_BACKUP || trig_mode == SHOT_MIC_ONLY) &&
        mic_pat == SHOT_MIC_PAT_CUSTOM && !shot_custom_valid()) {
        err = SHOT_SUP_E_CUSTOM_INVALID; goto refused;
    }
    if (trig_mode == SHOT_MIC_ONLY) {
        if (beam_enabled()) { err = SHOT_SUP_E_DUTY_MISMATCH; goto refused; }
        strobe_profile_t chk;
        if (!build_mic_backup_profile(mic_pat, &chk, NULL)) { err = SHOT_SUP_E_CUSTOM_INVALID; goto refused; }
    }

    // Apply requested mode/mic pattern into runtime shot config.
    s_sup.prior_mic_mode = (uint8_t)s_cfg.mic_mode;
    s_sup.prior_mic_pat = (uint8_t)s_cfg.mic_backup_pat;
    normalize_mic_mode(trig_mode, trig_mode != SHOT_MIC_OFF, &s_cfg.mic_mode, &s_cfg.mic_diag);
    s_cfg.mic_backup_pat = mic_pat;

    const uint32_t now = now_ms();
    ++s_sup.sup_session_id;
    s_sup.attempt_gen++;
    s_sup.kind               = req->sup_kind;
    s_sup.req_trigger_mode   = req->req_trigger_mode;
    s_sup.req_mic_pat        = (uint8_t)mic_pat;
    s_sup.term_reason        = (uint8_t)SHOT_SUP_TERM_NONE;
    s_sup.bound_shot_seq     = 0u;
    s_sup.cal_proven         = false;
    s_sup.auth_consumed      = false;
    s_sup.confirming_now     = false;
    s_sup.owner_lease_ms     = req->owner_lease_ms;
    s_sup.confirm_timeout_ms = req->confirm_timeout_ms;
    s_sup.t_hard_exp_ms      = now + req->session_ttl_ms;
    s_sup.t_lease_exp_ms     = now + req->owner_lease_ms;

    if (req->sup_kind == (uint8_t)SHOT_SUP_KIND_LIVE_ONCE) {
        s_sup.state          = (uint8_t)SHOT_SUP_CALIBRATING;
        s_sup.t_phase_exp_ms = now + req->cal_timeout_ms;
        s_sup.auth_nonce     = 0u; // calibration is NOT authorization
    } else {
        s_sup.state          = (uint8_t)SHOT_SUP_WAIT_CONFIRM;
        s_sup.t_phase_exp_ms = now + req->confirm_timeout_ms;
        s_sup.auth_nonce     = next_auth_nonce();
    }
    return sup_finish_rsp(SHOT_SUP_OK, SHOT_SUP_OUT_ACCEPTED, out_outcome, out_st);
refused:
    return sup_finish_rsp(err, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
}

static shot_sup_err_t sup_check_owner(uint8_t ext_ver, uint32_t boot_id, uint32_t sup_id) {
    if (ext_ver != SHOT_SUP_EXT_VERSION) return SHOT_SUP_E_UNSUPPORTED_VERSION;
    if (boot_id != shot_boot_session())  return SHOT_SUP_E_BOOT_MISMATCH;
    if (sup_id == 0u || sup_id != s_sup.sup_session_id) return SHOT_SUP_E_SESSION_MISMATCH;
    return SHOT_SUP_OK;
}

static bool sup_is_expired_terminal(void) {
    return s_sup.state == (uint8_t)SHOT_SUP_TERMINAL &&
           (s_sup.term_reason == (uint8_t)SHOT_SUP_TERM_PHASE_EXPIRED ||
            s_sup.term_reason == (uint8_t)SHOT_SUP_TERM_OWNER_SILENT ||
            s_sup.term_reason == (uint8_t)SHOT_SUP_TERM_SESSION_TTL_EXPIRED);
}

shot_sup_err_t shot_sup_cal_done(uint8_t ext_ver, uint32_t boot_id, uint32_t sup_id,
                                 shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st) {
    shot_sup_step();
    shot_sup_err_t oe = sup_check_owner(ext_ver, boot_id, sup_id);
    if (oe != SHOT_SUP_OK) return sup_finish_rsp(oe, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    if (sup_is_expired_terminal()) {
        return sup_finish_rsp(SHOT_SUP_E_EXPIRED, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    if (s_sup.state != (uint8_t)SHOT_SUP_CALIBRATING ||
        s_sup.kind != (uint8_t)SHOT_SUP_KIND_LIVE_ONCE) {
        return sup_finish_rsp(SHOT_SUP_E_STATE, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    if (!sup_cal_proof_current()) {
        return sup_finish_rsp(SHOT_SUP_E_CAL_NOT_PROVEN, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    const uint32_t now = now_ms();
    s_sup.cal_proven     = true;
    s_sup.state          = (uint8_t)SHOT_SUP_WAIT_CONFIRM;
    s_sup.auth_nonce     = next_auth_nonce();
    s_sup.t_phase_exp_ms = now + s_sup.confirm_timeout_ms;
    return sup_finish_rsp(SHOT_SUP_OK, SHOT_SUP_OUT_ACCEPTED, out_outcome, out_st);
}

shot_sup_err_t shot_sup_confirm(const shot_sup_confirm_req_t *req,
                                shot_sup_outcome_t *out_outcome,
                                shot_sup_status_t *out_st) {
    shot_sup_step();
    shot_sup_err_t err = SHOT_SUP_E_PARAM_RANGE;
    if (!req) goto refused;
    err = sup_check_owner(req->ext_version, req->boot_session_id, req->sup_session_id);
    if (err != SHOT_SUP_OK) goto refused;
    if (s_sup.auth_consumed) { err = SHOT_SUP_E_DUPLICATE_AUTH; goto refused; }
    if (sup_is_expired_terminal()) { err = SHOT_SUP_E_EXPIRED; goto refused; }
    if (s_sup.state != (uint8_t)SHOT_SUP_WAIT_CONFIRM) { err = SHOT_SUP_E_STATE; goto refused; }
    if (req->auth_nonce == 0u || req->auth_nonce != s_sup.auth_nonce) { err = SHOT_SUP_E_DUPLICATE_AUTH; goto refused; }
    if (req->req_trigger_mode != s_sup.req_trigger_mode) { err = SHOT_SUP_E_UNSUPPORTED_MODE; goto refused; }
    if (req->req_live != (uint8_t)(s_sup.kind == (uint8_t)SHOT_SUP_KIND_LIVE_ONCE) ||
        s_cfg.mic_mode != (shot_mic_mode_t)s_sup.req_trigger_mode ||
        s_cfg.mic_backup_pat != (shot_mic_backup_pat_t)s_sup.req_mic_pat ||
        (req->req_pattern_mode != 0xFFu && req->req_pattern_mode != (uint8_t)s_cfg.pattern_mode) ||
        (req->req_mic_pat != 0xFFu && req->req_mic_pat != (uint8_t)s_cfg.mic_backup_pat)) {
        err = SHOT_SUP_E_STATE; goto refused;
    }
    // Beam duty attestation (closes Review 05 at the firmware boundary & proves beam-off MIC_ONLY).
    if (s_sup.req_trigger_mode == (uint8_t)SHOT_MIC_ONLY) {
        if (req->expected_beam_duty_pm != 0u || beam_enabled()) { err = SHOT_SUP_E_DUTY_MISMATCH; goto refused; }
    } else {
        const uint16_t actual_pm = (s_sup.kind == (uint8_t)SHOT_SUP_KIND_LIVE_ONCE)
                                 ? beam_compare_permille()
                                 : shot_beam_applied_duty_permille();
        const uint32_t diff_pm = (actual_pm > req->expected_beam_duty_pm)
                               ? (uint32_t)(actual_pm - req->expected_beam_duty_pm)
                               : (uint32_t)(req->expected_beam_duty_pm - actual_pm);
        if (req->expected_beam_duty_pm > 250u || actual_pm == 0xFFFFu || diff_pm > 1u) {
            err = SHOT_SUP_E_DUTY_MISMATCH; goto refused;
        }
    }
    if (!arm_required_profiles_valid()) { err = SHOT_SUP_E_CUSTOM_INVALID; goto refused; }
    if (req->req_live && !sup_cal_proof_current()) {
        sup_terminate(SHOT_SUP_TERM_CAL_FAILED);
        err = SHOT_SUP_E_CAL_NOT_PROVEN; goto refused;
    }

    // Consume single-use auth_nonce atomically BEFORE arming.
    s_sup.auth_nonce     = 0u;
    s_sup.auth_consumed  = true;
    s_sup.confirming_now = true;
    const bool armed = (s_sup.kind == (uint8_t)SHOT_SUP_KIND_LIVE_ONCE)
                     ? shot_arm_live() : shot_arm(true);
    s_sup.confirming_now = false;

    if (!armed) {
        sup_terminate(SHOT_SUP_TERM_SHOT_REFUSED);
        err = SHOT_SUP_E_ARM_REFUSED; goto refused;
    }
    s_sup.state          = (uint8_t)SHOT_SUP_AUTHORIZED;
    s_sup.t_phase_exp_ms = s_sup.t_hard_exp_ms;
    return sup_finish_rsp(SHOT_SUP_OK, SHOT_SUP_OUT_ACCEPTED, out_outcome, out_st);
refused:
    return sup_finish_rsp(err, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
}

shot_sup_err_t shot_sup_heartbeat(uint8_t ext_ver, uint32_t boot_id, uint32_t sup_id,
                                  shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st) {
    shot_sup_step();
    shot_sup_err_t oe = sup_check_owner(ext_ver, boot_id, sup_id);
    if (oe != SHOT_SUP_OK) return sup_finish_rsp(oe, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    if (s_sup.state == (uint8_t)SHOT_SUP_TERMINAL) {
        return sup_finish_rsp(SHOT_SUP_E_EXPIRED, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    if (s_sup.state == (uint8_t)SHOT_SUP_IDLE) {
        return sup_finish_rsp(SHOT_SUP_E_STATE, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    const uint32_t now = now_ms();
    const uint32_t cand = now + s_sup.owner_lease_ms;
    // Never extend past unextendable hard session TTL!
    s_sup.t_lease_exp_ms = ms_reached(cand, s_sup.t_hard_exp_ms) ? s_sup.t_hard_exp_ms : cand;
    return sup_finish_rsp(SHOT_SUP_OK, SHOT_SUP_OUT_ACCEPTED, out_outcome, out_st);
}

shot_sup_err_t shot_sup_cancel(uint8_t ext_ver, uint32_t boot_id, uint32_t sup_id,
                               shot_sup_outcome_t *out_outcome, shot_sup_status_t *out_st) {
    shot_sup_step();
    if (ext_ver != SHOT_SUP_EXT_VERSION) {
        return sup_finish_rsp(SHOT_SUP_E_UNSUPPORTED_VERSION, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    if (boot_id != 0u && boot_id != shot_boot_session()) {
        return sup_finish_rsp(SHOT_SUP_E_BOOT_MISMATCH, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    const bool active = (s_sup.state == (uint8_t)SHOT_SUP_CALIBRATING ||
                         s_sup.state == (uint8_t)SHOT_SUP_WAIT_CONFIRM ||
                         s_sup.state == (uint8_t)SHOT_SUP_AUTHORIZED);
    if (sup_id != 0u && sup_id != s_sup.sup_session_id) {
        return sup_finish_rsp(SHOT_SUP_E_SESSION_MISMATCH, SHOT_SUP_OUT_REFUSED, out_outcome, out_st);
    }
    if (active) {
        sup_terminate(SHOT_SUP_TERM_CANCELLED_BY_OWNER);
        return sup_finish_rsp(SHOT_SUP_OK, SHOT_SUP_OUT_ACCEPTED, out_outcome, out_st);
    }
    // A retry naming a completed session cannot stop a later legacy shot.
    // Only the explicit wildcard emergency stop owns unrelated outputs.
    if (sup_id != 0u)
        return sup_finish_rsp(SHOT_SUP_OK, SHOT_SUP_OUT_COMPLETED_IDEMPOTENT, out_outcome, out_st);
    if (s_state != SHOT_IDLE) {
        if (shot_busy()) {
            stop_engines();
            if (s_shot_live) strobe_live_burst_abort();
            adc_engine_set_shot_owned(false);
            adc_engine_ensure_idle_nb();
            if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
            if (s_shot_live) strobe_live_set_shot_armed(false);
            s_shot_live = false;
            panel_clear_shot_trigger();
            enter(SHOT_IDLE, 0u);
        } else {
            (void)shot_arm(false);
        }
    }
    if (beam_enabled()) beam_enable(false);
    camera_safe_off();
    strobe_live_disarm();
    gpio_put(PIN_SYSTEM_READY, 0);
    return sup_finish_rsp(SHOT_SUP_OK, SHOT_SUP_OUT_COMPLETED_IDEMPOTENT, out_outcome, out_st);
}
