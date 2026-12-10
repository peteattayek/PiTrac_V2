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
#include "power_fsm.h"
#include "safe_state.h"
#include "strobe.h"
#include "strobe_lut.h"
#include "strobe_profile.h"

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"
#include <math.h>
#include <string.h>

static shot_state_t      s_state = SHOT_IDLE;
static uint64_t          s_deadline_us;      // for the current state; 0 = none
static uint32_t          s_seq;
static bool              s_test;             // the shot in progress is a test shot
static bool              s_shot_live;        // current armed/in-flight detected shot is LIVE (WP5)
static bool              s_live_burst_started; // F6: ADC_MODE_BURST started for current live shot
static bool              s_live_burst_need_5vin_refresh; // F1: require fresh IDLE +5V_IN after aborting premature fast BURST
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
static uint64_t          s_settle_deadline_us; // F7: hard max settle timeout (SHOT_LIVE_SETTLE_MAX_US)
static bool              s_settle_have_prev;   // F7: have previous stable window mean
static uint16_t          s_settle_means[SHOT_LIVE_SETTLE_REQ_CONSEC + 1u]; // sliding 300 ms flat-run means
static uint32_t          s_settle_consec;      // F7: consecutive stable 100 ms intervals (0..REQ_CONSEC)
static uint16_t          s_diag_last_mean;     // latest ch5 window mean for disarm diagnostics
static uint16_t          s_diag_last_p2p;      // latest ch5 window p2p for disarm diagnostics
static uint16_t          s_diag_last_drift;    // latest drift metric for disarm diagnostics
static bool              s_diag_have_settle_mean;
static uint16_t         *s_diag_armed_batch;   // last nonempty successful ARMED read
static size_t            s_diag_armed_count;
static shot_disarm_info_t s_last_disarm;       // most recent disarm diagnostic snapshot
static uint16_t          s_settle_ch5[SHOT_LIVE_SETTLE_WIN_SAMPLES]; // static BSS (reused for ARMED ch5 batch reads)
static shot_cfg_t        s_cfg;
static hpf_mode_t        s_armed_hpf = HPF_TRACK; // bound at arm, immutable while armed
static detect_adc_fsm_t  s_adc_fsm;
static adc_armed_cursor_t s_ch5_cursor;
static bool              s_snap_ok;
static bool              s_irq_high;
static uint64_t          s_irq_end_us;
static shot_result_t     s_cur;              // the shot in progress
static shot_result_t     s_last;
static bool              s_have_last;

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
    }
    s_deadline_us = deadline_us ? time_us_64() + deadline_us : 0u;
}

static bool past_deadline(void) { return s_deadline_us && time_us_64() > s_deadline_us; }

const char *shot_state_name(shot_state_t s) {
    return (s < SHOT__COUNT && k_names[s]) ? k_names[s] : "?";
}
shot_state_t shot_state(void) { return s_state; }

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

const char *shot_clip_mode_name(shot_clip_mode_t m) {
    switch (m) {
        case SHOT_CLIP_FALLBACK: return "fallback";
        case SHOT_CLIP_HYBRID:   return "hybrid";
        case SHOT_CLIP_ESTIMATE: return "estimate";
        default:                 return "?";
    }
}

const char *shot_disarm_reason_name(shot_disarm_reason_t r) {
    switch (r) {
        case SHOT_DISARM_NONE:              return "none";
        case SHOT_DISARM_USER:              return "USER";
        case SHOT_DISARM_SETTLE_TIMEOUT:    return "SETTLE_TIMEOUT";
        case SHOT_DISARM_SETTLE_HOLD_LOST:  return "SETTLE_HOLD_LOST";
        case SHOT_DISARM_SETTLE_ADC_INIT:   return "SETTLE_ADC_INIT";
        case SHOT_DISARM_ARMED_DRIFT_FAULT: return "ARMED_DRIFT_FAULT";
        case SHOT_DISARM_ARMED_HOLD_LOST:   return "ARMED_HOLD_LOST";
        case SHOT_DISARM_ARMED_HW_ERR:      return "ARMED_HW_ERR";
        default:                            return "?";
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
}

static bool runtime_cfg_valid(const shot_runtime_cfg_t *rt) {
    if (!rt) return false;
    if (!detect_adc_thresholds_valid(0u, rt->thr_high_delta, rt->thr_low_delta)) return false;
    if (rt->cam_timeout_us < CAM_TIMEOUT_MIN_US || rt->cam_timeout_us > CAM_TIMEOUT_MAX_US) return false;
    if (rt->armed_hpf_mode != HPF_TRACK && rt->armed_hpf_mode != HPF_HOLD) return false;
    if (rt->clip_mode >= SHOT_CLIP__COUNT) return false;
    if (rt->clip_max_pct > SHOT_CLIP_MAX_PCT_LIMIT) return false;
    if (rt->clip_derate_pct > SHOT_CLIP_DERATE_PCT_LIMIT) return false;
    return true;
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
    dst->mic_diag        = rt->mic_diag;
}

void shot_set_runtime_cfg(const shot_runtime_cfg_t *rt) {
    if (s_state != SHOT_IDLE || !runtime_cfg_valid(rt)) return;
    shot_apply_runtime_cfg(&s_cfg, rt);
}

// Apply the non-persisted threshold/timeout controls without altering other fields.
void shot_set_runtime_options(uint16_t high, uint16_t low, uint32_t timeout_us) {
    if (s_state != SHOT_IDLE || !detect_adc_thresholds_valid(0u, high, low) ||
        timeout_us < CAM_TIMEOUT_MIN_US || timeout_us > CAM_TIMEOUT_MAX_US) return;
    s_cfg.thr_high_delta = high;
    s_cfg.thr_low_delta = low;
    s_cfg.cam_timeout_us = timeout_us;
}

void shot_set_cfg(const shot_cfg_t *c) {
    // V132-N1: Refuse config mutations while a shot is armed or in flight so
    // s_adc_fsm.cfg and s_cfg never diverge mid-arm.
    if (s_state != SHOT_IDLE) return;
    shot_cfg_t v;
    shot_cfg_default(&v);
    if (c) {
        if (isfinite(c->x_ref_mm) && c->x_ref_mm >= 1.0f && c->x_ref_mm <= 100.0f)
            v.x_ref_mm = c->x_ref_mm;
        if (c->quiet_us >= 10u && c->quiet_us <= DETECT_SHOT_QUIET_US_MAX)
            v.quiet_us = c->quiet_us;
        if (c->min_transit_us >= 10u && c->min_transit_us <= 5000u)
            v.min_transit_us = c->min_transit_us;
        if (c->hand < STROBE_HAND__COUNT)
            v.hand = c->hand;
        if (c->pattern_mode < STROBE_PAT__COUNT)
            v.pattern_mode = c->pattern_mode;
        if (c->cam_timeout_us >= CAM_TIMEOUT_MIN_US && c->cam_timeout_us <= CAM_TIMEOUT_MAX_US)
            v.cam_timeout_us = c->cam_timeout_us;
        if (detect_adc_thresholds_valid(0u, c->thr_high_delta, c->thr_low_delta)) {
            v.thr_high_delta = c->thr_high_delta;
            v.thr_low_delta  = c->thr_low_delta;
        }
        if (c->armed_hpf_mode == HPF_TRACK || c->armed_hpf_mode == HPF_HOLD)
            v.armed_hpf_mode = c->armed_hpf_mode;
        if (c->clip_mode < SHOT_CLIP__COUNT)
            v.clip_mode = c->clip_mode;
        if (c->clip_max_pct <= SHOT_CLIP_MAX_PCT_LIMIT)
            v.clip_max_pct = c->clip_max_pct;
        if (c->clip_derate_pct <= SHOT_CLIP_DERATE_PCT_LIMIT)
            v.clip_derate_pct = c->clip_derate_pct;
        v.mic_diag = c->mic_diag;
        v.custom = c->custom;
    }
    s_cfg = v;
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

void shot_init(void) {
    s_state = SHOT_IDLE;
    s_deadline_us = 0u;
    s_seq = 0;
    s_have_last = false;
    s_snap_ok = false;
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
    s_armed_hpf = HPF_TRACK;
    memset(&s_adc_fsm, 0, sizeof s_adc_fsm);
    memset(&s_ch5_cursor, 0, sizeof s_ch5_cursor);
    memset(&s_cur, 0, sizeof s_cur);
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

static void disarm_armed_to_idle(shot_disarm_reason_t reason, uint16_t base_code) {
    if (s_shot_live) beam_enable(false);
    gpio_put(PIN_SYSTEM_READY, 0);
    record_disarm(reason, base_code);
    adc_engine_set_shot_owned(false);
    adc_engine_ensure_idle_nb();
    if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
    if (s_shot_live) strobe_live_set_shot_armed(false);
    s_shot_live         = false;
    s_armed_hpf         = HPF_TRACK;
    s_ch5_cursor.synced = false;
    enter(SHOT_IDLE, 0u);
}

bool shot_armed_live(void) {
    return s_state != SHOT_IDLE && !s_test && s_shot_live;
}

bool shot_arm(bool on) {
    if (on) {
        if (s_state != SHOT_IDLE) return false;
        // Dry-only preconditions: rail up, no fault, beam enabled with nonzero
        // carrier compare/duty, strobe NOT in live mode, dry gate provably zero,
        // camera idle, no bench capture owning ADC, no bench detect SM.
        if (!power_rails_ready() || fault_current() != FAULT_NONE) return false;
        if (!beam_optically_active() || strobe_live_armed() || !strobe_dry_gate_ready() ||
            camera_busy() || camera_trigger_is_high()) return false;
        if (adc_engine_bench_capture_active()) return false;
        // V131-F5: Refuse before touching HPF if a bench SM already owns detect.
        if (detect_armed()) return false;

        // Option B (1.67): Capture a settled, flat pre-ball ch5 baseline from
        // the running ADC_MODE_IDLE ring BEFORE asserting HPF_HOLD or entering
        // ADC_MODE_ARMED (never latching mid-ball or blinded).
        uint16_t base_code = 0u;
        uint16_t base_p2p  = 0u;
        if (!adc_idle_ch5_baseline(NULL, SHOT_LIVE_SETTLE_WIN_SAMPLES,
                                   &base_code, &base_p2p) ||
            base_p2p > SHOT_LIVE_SETTLE_MAX_P2P_CODES) {
            return false;
        }

        const hpf_mode_t prev_hpf = detect_hpf_mode();
        const hpf_mode_t want_hpf = (s_cfg.armed_hpf_mode == HPF_HOLD) ? HPF_HOLD : HPF_TRACK;
        const detect_adc_cfg_t acfg = {
            .min_transit_us = s_cfg.min_transit_us,
            .quiet_us       = s_cfg.quiet_us,
            .thr_high_delta = s_cfg.thr_high_delta,
            .thr_low_delta  = s_cfg.thr_low_delta,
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

        s_test            = false;
        s_shot_live       = false;
        s_armed_hpf       = want_hpf;
        s_phase_start_us  = time_us_64();
        s_diag_last_mean  = base_code;
        s_diag_last_p2p   = base_p2p;
        s_diag_last_drift = 0u;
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
    if (was_live) beam_enable(false);  // beam off BEFORE releasing live shot-arm hold
    gpio_put(PIN_SYSTEM_READY, 0);
    record_disarm(SHOT_DISARM_USER, disarm_base);
    adc_engine_set_shot_owned(false);
    adc_engine_set_mode(ADC_MODE_IDLE);
    if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
    if (was_live) strobe_live_set_shot_armed(false);
    s_shot_live         = false;
    s_armed_hpf         = HPF_TRACK;
    s_ch5_cursor.synced = false;
    enter(SHOT_IDLE, 0u);
    return true;
}

bool shot_arm_live(void) {
    if (s_state != SHOT_IDLE) return false;
    if (!power_rails_ready() || fault_current() != FAULT_NONE) return false;
    if (camera_busy() || camera_trigger_is_high()) return false;
    if (adc_engine_bench_capture_active() || detect_armed()) return false;
    if (beam_level() == 0u || !(beam_duty() > 0.0f)) return false;
    if (strobe_live_shot_may_arm() != STROBE_OK) return false;

    const hpf_mode_t prev_hpf = detect_hpf_mode();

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
    s_live_burst_started = false;
    s_live_burst_need_5vin_refresh = false;
    s_phase_start_us     = now_us;
    s_settle_next_us     = now_us + SHOT_LIVE_SETTLE_MIN_US;
    s_settle_deadline_us = now_us + SHOT_LIVE_SETTLE_MAX_US;
    s_settle_have_prev   = false;
    memset(s_settle_means, 0, sizeof s_settle_means);
    s_settle_consec      = 0u;
    s_diag_have_settle_mean = false;
    s_diag_last_mean     = 0u;
    s_diag_last_p2p      = 0u;
    s_diag_last_drift    = 0u;
    gpio_put(PIN_SYSTEM_READY, 0);
    enter(SHOT_SETTLING, 0u);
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
    // V131-F1: Never allocate a 584 B shot_result_t on Core 0's stack.
    // When busy or invalid, write the refusal record directly to s_last without
    // disturbing an in-flight s_cur.
    if (!req || s_state != SHOT_IDLE || camera_busy()) {
        memset(&s_last, 0, sizeof s_last);
        s_last.test      = true;
        s_last.end       = SHOT_END_REFUSED;
        s_last.lut_bin   = STROBE_LUT_NO_BIN;
        if (req) s_last.req = *req;
        s_last.cam_start = CAM_START_BUSY;
        s_last.seq       = ++s_seq;
        s_last.t_ms      = now_ms();
        s_last.ended_in  = s_state;
        s_have_last      = true;
        if (out) *out = s_last;
        return false;
    }

    // s_state == SHOT_IDLE: s_cur is idle and safe to populate in place.
    memset(&s_cur, 0, sizeof s_cur);
    s_cur.test    = true;
    s_cur.end     = SHOT_END_REFUSED;
    s_cur.lut_bin = STROBE_LUT_NO_BIN;
    s_cur.req     = *req;

    // The handshake's hold covers the whole burst: it starts 4-5 us after FIRE
    // and ends before its IRQ0, which strobe_burst_duration_us() already counts.
    s_cur.cam_req.first_delay_us = req->first_delay_us;
    s_cur.cam_req.timeout_us     = req->timeout_us;
    s_cur.cam_req.hold_us        = req->strobe
                                 ? strobe_burst_duration_us(&req->burst) + CAM_HOLD_MARGIN_US
                                 : req->hold_us;
    cam_plan_t plan;
    s_cur.plan_err = cam_plan_make(&s_cur.cam_req, clock_get_hz(clk_sys), &plan);
    if (s_cur.plan_err != CAM_PLAN_OK) goto refused;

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
    if (out) *out = s_cur;
    return true;

refused:
    // Logged like any other shot, so `cam` shows the last refusal too.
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
        // The burst is over; the hold still runs (by CAM_HOLD_MARGIN_US). Wait.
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
    strobe_first_delay_t fd = strobe_compute_first_delay(
        speed_mps, STROBE_EXIT_CENTER_MM, s_cfg.x_ref_mm,
        STROBE_LUT_READINESS_US, STROBE_LUT_DELAY_US,
        first_slot_offset_us, 0u);
    if (!fd.valid) return false;
    *target_out = fd.late ? -(int64_t)fd.late_us : (int64_t)fd.first_delay_us;
    return true;
}

static bool plan_interval_consistent(const strobe_pattern_cfg_t *pcfg,
                                     const detect_shot_refined_t *ref,
                                     const strobe_pattern_result_t *nom,
                                     uint8_t *bad_flags_out) {
    if (!pcfg || !ref || !nom) return false;
    const float v_lo  = ref->speed_lo_mps;
    const float v_hi  = ref->speed_hi_mps;
    const float v_nom = ref->speed_mps;
    if (!isfinite(v_lo) || !isfinite(v_hi) || v_lo <= 0.0f ||
        v_lo > v_nom || v_nom > v_hi) {
        return false;
    }

    static strobe_pattern_result_t probe;
    const uint32_t max_wdiff_us  = 10u;
    const int64_t  max_tdiff_us  = 200;

    uint32_t off_lo = nom->first_slot_offset_us;
    uint32_t off_hi = nom->first_slot_offset_us;
    size_t   first_slot_idx = 0u;

    // 1. Pulse-shape equivalence across [v_lo, v_hi] for speed-dependent modes
    //    (UPSTREAM and CUSTOM have fixed pulse shapes, but STILL undergo step 2
    //    launch-time equivalence below; V141-F1).
    if (pcfg->mode == STROBE_PAT_LUT) {
        if (nom->used_fallback || nom->lut_bin > STROBE_LUT_BIN_MAX) return false;
        const double blo_d = floor((double)v_lo);
        const double bhi_d = floor((double)v_hi);
        if (blo_d < 0.0 || bhi_d > (double)STROBE_LUT_BIN_MAX) return false;

        const uint32_t bin_lo = (uint32_t)blo_d;
        const uint32_t bin_hi = (uint32_t)bhi_d;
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
            double v_eval = (double)b + 0.5;
            if (v_eval < (double)v_lo) v_eval = (double)v_lo;
            if (v_eval > (double)v_hi) v_eval = (double)v_hi;
            if (strobe_build_pattern(pcfg, (float)v_eval, &probe) != STROBE_PLAN_OK ||
                probe.used_fallback || probe.profile.count != nom->profile.count) {
                return false;
            }
        }

        if (strobe_build_pattern(pcfg, v_lo, &probe) != STROBE_PLAN_OK ||
            probe.used_fallback || probe.profile.count != nom->profile.count) {
            return false;
        }
        off_lo = probe.first_slot_offset_us;
        if (strobe_build_pattern(pcfg, v_hi, &probe) != STROBE_PLAN_OK ||
            probe.used_fallback || probe.profile.count != nom->profile.count) {
            return false;
        }
        off_hi = probe.first_slot_offset_us;
    } else if (pcfg->mode == STROBE_PAT_SHORT || pcfg->mode == STROBE_PAT_MIXED) {
        if (strobe_build_pattern(pcfg, v_lo, &probe) != STROBE_PLAN_OK ||
            probe.profile.count != nom->profile.count) {
            return false;
        }
        off_lo = probe.first_slot_offset_us;
        for (uint32_t i = 0u; i < nom->profile.count; i++) {
            const uint32_t wa = probe.profile.width_us[i];
            const uint32_t wb = nom->profile.width_us[i];
            if (((wa >= wb) ? (wa - wb) : (wb - wa)) > max_wdiff_us) return false;
        }
        if (strobe_build_pattern(pcfg, v_hi, &probe) != STROBE_PLAN_OK ||
            probe.profile.count != nom->profile.count) {
            return false;
        }
        off_hi = probe.first_slot_offset_us;
        for (uint32_t i = 0u; i < nom->profile.count; i++) {
            const uint32_t wa = probe.profile.width_us[i];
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

    const double travel_coeff = ((double)STROBE_EXIT_CENTER_MM - (double)s_cfg.x_ref_mm) * 1000.0;
    const double slot_coeff   = (pcfg->mode == STROBE_PAT_LUT)
                              ? (double)strobe_lut_slot_pos_um(first_slot_idx) : 0.0;
    if (slot_coeff > 0.0 && travel_coeff < 0.0) {
        const double comb = travel_coeff + slot_coeff;
        const double base = (double)STROBE_LUT_READINESS_US + (double)STROBE_LUT_DELAY_US;
        const double c1   = base + comb / (double)v_lo;
        const double c2   = base + comb / (double)v_hi;
        if (!isfinite(c1) || !isfinite(c2)) return false;
        const double c_min_lo = nextafter(nextafter((c1 < c2) ? c1 : c2, -HUGE_VAL), -HUGE_VAL);
        const double c_max_hi = nextafter(nextafter((c1 > c2) ? c1 : c2,  HUGE_VAL),  HUGE_VAL);
        const int64_t t_min_bound = (int64_t)ceil(c_min_lo - 1.0);
        const int64_t t_max_bound = (int64_t)floor(c_max_hi + 1.0);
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

static void step_analysing(void) {
    if (!power_rails_ready() || fault_current() != FAULT_NONE ||
        (s_shot_live ? !strobe_live_armed() : strobe_live_armed())) {
        if (s_shot_live) strobe_live_burst_abort();
        end_shot(SHOT_END_ABORTED);
        return;
    }

    // Fast-shot overlap fix (1.69): when step_triggered() initiated
    // strobe_live_burst_begin() (cmp_transit_us <= 1500 us), finish the ~2-20 us
    // non-blocking ARMED->BURST DMA stop and confirm ADC0 BURST has started
    // writing samples via strobe_live_ring_poll() BEFORE running synchronous
    // refine + mic + plan so the 200 us baseline fill genuinely overlaps Core 0
    // analysis (restoring D2(A) instead of stalling BURST entry behind analysis).
    if (s_shot_live && s_live_burst_started && !s_plan_ready) {
        strobe_ring_wait_t rw = strobe_live_ring_poll(&s_cur.strobe);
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
            return;
        }
    }

    // D2(A) overlap: in live mode, ADC_MODE_BURST is already filling its 100-sample
    // (200 us) baseline while refine + pattern planning run on the immutable BSS copy.
    if (!s_plan_ready) {
        detect_shot_snap_t snap;
        memset(&snap, 0, sizeof snap);
        snap.ch5             = s_snap_ch5;
        snap.ch7             = s_snap_ch7;
        snap.len             = s_snap_ok ? s_cur.snap_meta.valid_samples : 0u;
        snap.mic_len         = s_snap_ok ? s_cur.snap_meta.valid_samples : 0u;
        snap.rate_hz         = s_cur.snap_meta.rate_hz;
        snap.decim           = s_cur.snap_meta.decim;
        snap.lapped          = s_cur.snap_meta.lapped;
        snap.hw_err          = !s_snap_ok || s_cur.snap_meta.hw_err;
        snap.conv_err        = s_cur.snap_meta.conv_err;
        snap.t_snap_us       = s_cur.snap_meta.t_snap_us;
        snap.t_newest_min_us = s_cur.snap_meta.t_newest_min_us;
        snap.t_newest_max_us = s_cur.snap_meta.t_newest_max_us;

        // V130-F6 + V131-F3: Bind refinement to the feasible fall interval against
        // the conservative [t_newest_min_us, t_newest_max_us] ch5 sample time range.
        (void)detect_shot_refine_event(&snap, &s_cur.det_ev, detect_path_mm(), &s_cur.refined);

        // Diagnostic-only mic onset scoring on immutable s_snap_ch7[] (O(N), O(1)
        // stack; never vetoes optical triggers; skipped completely when mic_diag==off).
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
            (void)detect_shot_refine_mic(&snap, ref_age_us, &s_cur.mic);
        }

        s_cur.hand            = s_cfg.hand;
        s_cur.pattern_mode    = s_cfg.pattern_mode;
        s_cur.clip_mode       = s_cfg.clip_mode;
        s_cur.clip_max_pct    = s_cfg.clip_max_pct;
        s_cur.clip_derate_pct = s_cfg.clip_derate_pct;
        s_cur.lut_bin         = STROBE_LUT_NO_BIN;
        s_cur.lut_flags       = STROBE_LUT_F_OK;

        static strobe_pattern_cfg_t    pcfg;
        static strobe_pattern_result_t pres;
        uint32_t first_slot_offset_us = 0u;
        bool plan_ok = false;
        const bool is_saturated = (s_cur.refined.quality & DQ_SATURATED) != 0u;

        // Saturated-shot planning policy:
        //   - Always mark interval_rejected = true so Protocol 5 LINK_SHOT_F_UNCERTAIN
        //     remains 1 (a clipped 4:1 flank estimate is never a certified interval).
        //   - Default SHOT_CLIP_FALLBACK uses the fixed D4/D8 driver fallback.
        //   - SHOT_CLIP_HYBRID uses a derated 4:1 plan only when speed_valid &&
        //     clip_frac <= clip_max_pct; SHOT_CLIP_ESTIMATE whenever speed_valid.
        //   - First-pulse speed-based delay stays conservative (delay_us = 0) on
        //     all saturated shots regardless of clip_mode.
        if (is_saturated) {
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
                const float v_plan = (float)((double)s_cur.refined.speed_mps *
                                     (double)(100u - (uint32_t)s_cfg.clip_derate_pct) / 100.0);
                if (isfinite(v_plan) && v_plan > 0.0f) {
                    strobe_pattern_cfg_default(&pcfg, s_cfg.pattern_mode);
                    pcfg.hand = s_cfg.hand;
                    if (s_cfg.pattern_mode == STROBE_PAT_CUSTOM) {
                        pcfg.custom = s_cfg.custom;
                    }
                    if (strobe_build_pattern(&pcfg, v_plan, &pres) == STROBE_PLAN_OK) {
                        s_cur.profile        = pres.profile;
                        s_cur.lut_bin        = (!pres.used_fallback && pres.lut_bin <= STROBE_LUT_BIN_MAX)
                                             ? (uint8_t)pres.lut_bin : (uint8_t)STROBE_LUT_NO_BIN;
                        s_cur.lut_flags      = pres.lut_flags;
                        s_cur.used_fallback  = pres.used_fallback;
                        // CUSTOM and UPSTREAM are explicit, speed-independent vectors.
                        s_cur.clip_plan_used = !pres.used_fallback && pcfg.mode != STROBE_PAT_CUSTOM &&
                                               pcfg.mode != STROBE_PAT_UPSTREAM;
                        if (s_cur.clip_plan_used) s_cur.clip_plan_speed_mps = v_plan;
                        plan_ok              = true;
                    } else {
                        s_cur.lut_flags = pres.lut_flags;
                    }
                }
            }
        } else if (s_cur.refined.speed_valid) {
            // Single-stage planning (N1: ordering overlaps refine + pattern
            // planning with ADC_MODE_BURST's measured 200 us baseline startup,
            // while profile encoding runs at arm time; worst-case ARM CPU time
            // of refine/plan/encode is unmeasured pending Board 5 bench checks).
            strobe_pattern_cfg_default(&pcfg, s_cfg.pattern_mode);
            pcfg.hand = s_cfg.hand;
            if (s_cfg.pattern_mode == STROBE_PAT_CUSTOM) {
                pcfg.custom = s_cfg.custom;
            }
            if (strobe_build_pattern(&pcfg, s_cur.refined.speed_mps, &pres) == STROBE_PLAN_OK) {
                uint8_t interval_bad_flags = STROBE_LUT_F_OK;
                if (!pres.used_fallback &&
                    !plan_interval_consistent(&pcfg, &s_cur.refined, &pres, &interval_bad_flags)) {
                    s_cur.lut_flags         = (interval_bad_flags != STROBE_LUT_F_OK)
                                            ? interval_bad_flags : pres.lut_flags;
                    s_cur.interval_rejected = true;
                } else {
                    s_cur.profile        = pres.profile;
                    s_cur.lut_bin        = (!pres.used_fallback && pres.lut_bin <= STROBE_LUT_BIN_MAX)
                                         ? (uint8_t)pres.lut_bin : (uint8_t)STROBE_LUT_NO_BIN;
                    s_cur.lut_flags      = pres.lut_flags;
                    s_cur.used_fallback  = pres.used_fallback;
                    first_slot_offset_us = pres.first_slot_offset_us;
                    plan_ok              = true;
                }
            } else {
                s_cur.lut_flags = pres.lut_flags;
            }
        }

        if (!plan_ok) {
            if (strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US,
                                      &s_cur.profile) != STROBE_BURST_OK) {
                if (s_shot_live) strobe_live_burst_abort();
                end_shot(SHOT_END_REFUSED);
                return;
            }
            s_cur.used_fallback = true;
            s_cur.lut_bin       = STROBE_LUT_NO_BIN;
        }

        s_plan_t_fall_ref_us = s_cur.det_ev.t_last_fall_est_us;
        s_plan_has_deadline   = false;
        s_plan_target_fire_us = 0u;
        if (!is_saturated && s_cur.refined.speed_valid && !s_cur.used_fallback) {
            strobe_first_delay_t fd0 = strobe_compute_first_delay(
                s_cur.refined.speed_mps, STROBE_EXIT_CENTER_MM, s_cfg.x_ref_mm,
                STROBE_LUT_READINESS_US, STROBE_LUT_DELAY_US,
                first_slot_offset_us, 0u);
            if (fd0.valid) {
                s_plan_has_deadline   = true;
                s_plan_target_fire_us = s_plan_t_fall_ref_us + (uint64_t)fd0.first_delay_us;
            }
        }

        s_cur.req.strobe         = true;
        s_cur.cam_req.timeout_us = s_cfg.cam_timeout_us;
        s_cur.cam_req.hold_us    = strobe_profile_duration_us(&s_cur.profile) + CAM_HOLD_MARGIN_US;
        s_plan_ready             = true;
    }

    // F6: In live mode, bound total ADC_MODE_BURST / +5V_IN blackout <= 32,000 us:
    //   1. Slow balls whose target_fire_us is far in the future dwell in ADC_MODE_IDLE
    //      (keeping +5V_IN fresh!) until target_fire_us - STROBE_LIVE_IDLE_PRE_FIRE_US.
    //   2. Once in BURST and RING_WAIT ready, clamp cam_timeout_us to the remaining
    //      32 ms budget minus freeze_rel_us (refusing before emission if < CAM_TIMEOUT_MIN_US).
    if (s_shot_live) {
        strobe_watch_plan_t wp;
        if (!strobe_live_watch_plan(s_cur.profile.t_rise_us, s_cur.profile.width_us,
                                    s_cur.profile.gap_us, s_cur.profile.count,
                                    strobe_profile_duration_us(&s_cur.profile),
                                    STROBE_LIVE_WATCH_MAX_US, &wp)) {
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
        const uint32_t burst_budget_after_margin =
            ((uint32_t)STROBE_LIVE_BURST_HARD_STOP_US >
             wp.freeze_rel_us + SHOT_LIVE_CAM_BUDGET_MARGIN_US)
            ? ((uint32_t)STROBE_LIVE_BURST_HARD_STOP_US - wp.freeze_rel_us -
               SHOT_LIVE_CAM_BUDGET_MARGIN_US)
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
                (rem_to_fire + (uint64_t)wp.freeze_rel_us + (uint64_t)SHOT_LIVE_CAM_BUDGET_MARGIN_US >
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
                return; // dwell non-blockingly in ADC_MODE_ARMED / IDLE (+5V_IN fresh!)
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
                return;
            }
            if (need_dwell_for_cam) {
                // Short dwell (< 1.5 ms) inside the EXISTING BURST without extending
                // its <= 31.5 ms hard stop or booking charge before camera admission.
                strobe_ring_wait_t rw_d = strobe_live_ring_poll(&s_cur.strobe);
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
                return;
            }
        }

        if (!s_live_burst_started) {
            if (adc_ring_nb_stop_pending()) {
                if (past_deadline()) {
                    s_live_burst_need_5vin_refresh = false;
                    end_shot(SHOT_END_ABORTED);
                }
                return;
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
                    return;
                }
                s_live_burst_need_5vin_refresh = false;
            }
            if (!strobe_live_burst_begin(&s_cur.strobe)) {
                end_shot(SHOT_END_ABORTED);
                return;
            }
            s_live_burst_started = true;
        }

        strobe_ring_wait_t rw = strobe_live_ring_poll(&s_cur.strobe);
        if (rw == STROBE_RING_WAIT) {
            if (past_deadline()) {
                strobe_live_burst_abort();
                s_live_burst_started = false;
                end_shot(SHOT_END_ABORTED);
            }
            return;
        }
        if (rw == STROBE_RING_FAIL) {
            s_live_burst_started = false;
            end_shot(SHOT_END_ABORTED);
            return;
        }

        // Clamp live camera timeout strictly within remaining <= 32 ms BURST budget,
        // reserving SHOT_LIVE_CAM_BUDGET_MARGIN_US (1000 us) of launch headroom so
        // setup overhead between arm and trigger launch never trips the launch check.
        const uint32_t rem_burst = strobe_live_burst_remaining_us();
        const uint32_t max_cam   = (rem_burst > wp.freeze_rel_us + SHOT_LIVE_CAM_BUDGET_MARGIN_US)
                                 ? (rem_burst - wp.freeze_rel_us - SHOT_LIVE_CAM_BUDGET_MARGIN_US) : 0u;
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
                        return;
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
                return;
            }
        }
    }

    // V131-F6: Arm the gated strobe (non-blocking direct FIFO push + pre-armed
    // hardware burst stop) BEFORE reading the trigger-boundary clock.
    const bool armed_ok = s_shot_live
        ? strobe_gated_arm_profile_live(&s_cur.profile,
                                        s_cur.cam_req.timeout_us,
                                        &s_cur.strobe)
        : strobe_gated_arm_profile(&s_cur.profile,
                                   s_cur.cam_req.timeout_us + CAM_ENGINE_MARGIN_US,
                                   &s_cur.strobe);
    if (!armed_ok) {
        s_cur.gate = s_cur.strobe.gate;
        if (s_cur.gate == STROBE_GATE_OPENED) {
            fault_raise(FAULT_INTERNAL);
            end_shot(SHOT_END_ENGINE);
        } else if (s_shot_live && s_cur.strobe.outcome == STROBE_RUN_NO_ADC) {
            end_shot(SHOT_END_ABORTED);
        } else {
            end_shot(SHOT_END_REFUSED);
        }
        return;
    }

    // F1: Validate capture budget right at actual camera trigger launch so a
    // pre-camera pause (or already-expired hardware stop alarm) NEVER starts
    // the camera with insufficient watch time remaining!
    if (s_shot_live && !strobe_gated_budget_ok_at_launch(s_cur.cam_req.timeout_us)) {
        s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
        end_shot(SHOT_END_ABORTED);
        return;
    }

    uint32_t actual_delay_us = 0u;
    bool     actual_late     = false;
    uint64_t t_trig_launch   = 0u;
    s_cur.plan_err  = CAM_PLAN_OK;
    s_cur.cam_start = camera_start_for_deadline(
        s_cur.cam_req.timeout_us, s_cur.cam_req.hold_us, clock_get_hz(clk_sys),
        s_plan_has_deadline, s_plan_target_fire_us,
        s_shot_live ? shot_live_pre_enable_ok : NULL,
        s_shot_live ? (void *)&s_cur.cam_req.timeout_us : NULL,
        &s_cur.plan_err, &actual_delay_us, &actual_late, &t_trig_launch);
    if (s_cur.plan_err != CAM_PLAN_OK || s_cur.cam_start != CAM_START_OK) {
        s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
        if (s_cur.gate == STROBE_GATE_OPENED) {
            fault_raise(FAULT_INTERNAL);
            end_shot(SHOT_END_ENGINE);
        } else if (s_cur.cam_start == CAM_START_CAPTURE_EXPIRED) {
            end_shot(SHOT_END_ABORTED);
        } else {
            end_shot(SHOT_END_REFUSED);
        }
        return;
    }

    // Revalidate the live capture now, but measure the whole handshake + watch
    // from the trigger, not from this check. Once the handshake times out no
    // new FIRE is possible, even if this foreground read was delayed.
    if (s_shot_live &&
        !strobe_gated_budget_ok_after_launch(s_cur.cam_req.timeout_us, t_trig_launch)) {
        stop_engines();
        end_shot(SHOT_END_ABORTED);
        return;
    }

    s_cur.first_delay_us         = actual_delay_us;
    s_cur.cam_req.first_delay_us = actual_delay_us;
    s_cur.late                   = actual_late;
    s_cur.analysis_us            = (t_trig_launch >= s_plan_t_fall_ref_us &&
                                    (t_trig_launch - s_plan_t_fall_ref_us) <= UINT32_MAX)
                                 ? (uint32_t)(t_trig_launch - s_plan_t_fall_ref_us) : UINT32_MAX;

    camera_poll(&s_cur.cam);
    enter(SHOT_CAM_WAIT, s_cur.cam_req.timeout_us + CAM_ENGINE_MARGIN_US);
}

static void step_triggered(void) {
    // Quench beam immediately (< 1 us SIO), then take the immutable ARMED
    // snapshot BEFORE changing the ADC mode (ARCHITECTURE.md A9).
    beam_enable(false);
    s_ch5_cursor.synced = false;

    // V130-F2 (Option B): ARMED is 4-ch @ 125 ksps/ch (ADC_RATE_MAX_HZ / 4).
    // V130-F6: Size the snapshot from the full feasible fall-age upper bound at
    // trigger time (includes fall_uncertainty_us and elapsed offset).
    const uint64_t t_now = time_us_64();
    const uint64_t age_max_us = (t_now >= s_cur.det_ev.t_last_fall_min_us)
                              ? (t_now - s_cur.det_ev.t_last_fall_min_us)
                              : (s_cur.det_ev.age_us + s_cur.det_ev.fall_uncertainty_us);
    const size_t need = detect_shot_needed_samples(
        s_cur.det_ev.cmp_transit_us, s_cur.det_ev.fragments,
        age_max_us, ADC_RATE_MAX_HZ / 4u);
    const size_t copy_groups = need < DETECT_SHOT_COPY_MAX_GROUPS ? need : DETECT_SHOT_COPY_MAX_GROUPS;
    s_snap_ok = adc_armed_snapshot(copy_groups, s_snap_ch5, s_snap_ch7,
                                   DETECT_SHOT_SNAP_MAX_SAMPLES,
                                   &s_cur.snap_meta);
    if (copy_groups < need && s_snap_ok) s_cur.snap_meta.truncated = true;
    s_plan_ready = false;
    s_plan_dwell = DWELL_NONE;
    s_live_burst_need_5vin_refresh = false;

    if (s_shot_live) {
        if (!power_rails_ready() || fault_current() != FAULT_NONE || !strobe_live_armed()) {
            adc_engine_ensure_idle_nb();
            strobe_live_burst_abort();
            s_live_burst_started = false;
            end_shot(SHOT_END_ABORTED);
            return;
        }
        // F6 + V152-F2: For slow balls (cmp_transit_us > 1500 us -> travel > ~3 ms),
        // keep the healthy 4-channel ADC_MODE_ARMED ring running continuously during
        // pre-fire dwell (identical {1,2,5,7} 125 ksps/ch layout -> +5V_IN ch1 stays
        // FRESH with ZERO unprotected ch1 stop!) until target_fire_us - 800 us, when
        // strobe_live_burst_begin() arms its <= 31,500 us pre-BURST recovery alarm.
        // Fast balls switch to BURST immediately so refine() + plan() overlap the
        // 200 us RING_WAIT (D2(A)).
        if (s_cur.det_ev.cmp_transit_us > 1500u) {
            s_live_burst_started = false;
            enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + STROBE_LIVE_RING_TIMEOUT_US + 5000u);
            return;
        }
        if (!strobe_live_burst_begin(&s_cur.strobe)) {
            s_live_burst_started = false;
            end_shot(SHOT_END_ABORTED);
            return;
        }
        s_live_burst_started = true;
        enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + STROBE_LIVE_RING_TIMEOUT_US + 5000u);
        return;
    }

    // Dry WP3: return ADC to IDLE non-blockingly; shot keeps exclusive ADC ownership until SHOT_IDLE.
    // Bounded SHOT_ANALYSING deadline (Audit SHOT-01) covers pre-launch dwell for skipped-slot LUTs.
    adc_engine_ensure_idle_nb();
    enter(SHOT_ANALYSING, CAM_FIRST_DELAY_MAX_US + 5000u);
}

void shot_step(void) {
    irq_pulse_service();
    if (s_state != SHOT_ARMED || !pi_lines_allowed()) {
        gpio_put(PIN_SYSTEM_READY, 0);
    }

    switch (s_state) {

    case SHOT_IDLE:
        break;

    case SHOT_SETTLING: {
        // F7 + F8 (tightened in 1.69 for tau = 0.653 s HPF + post-strobe bounce):
        // Non-blocking monitored optical baseline settling in HPF_TRACK.
        // Detector stays disarmed and PIN_SYSTEM_READY stays 0 until BOTH the
        // minimum dwell (250 ms) AND SHOT_LIVE_SETTLE_REQ_CONSEC (3) consecutive
        // 100 ms-spaced ch5 windows prove flat baseline stability (step drift <= 6
        // codes / 100 ms, 300 ms total span <= 12 codes, p2p <= 64 codes), or
        // cleanly disarms at 10.0 s max timeout with a self-explaining disarm record.
        gpio_put(PIN_SYSTEM_READY, 0);
        const bool ok = s_shot_live &&
                        power_rails_ready() && fault_current() == FAULT_NONE &&
                        strobe_live_armed() && strobe_live_shot_hold_ok() &&
                        !camera_busy() && !camera_trigger_is_high() &&
                        beam_optically_active() &&
                        detect_hpf_mode() == HPF_TRACK &&
                        gpio_get_out_level(PIN_HPF_TOGGLE) == HPF_SEL_TRACK &&
                        adc_engine_mode() == ADC_MODE_ARMED && adc_ring_running();
        const uint64_t now_s = time_us_64();
        if (!ok || now_s >= s_settle_deadline_us) {
            record_disarm(!ok ? SHOT_DISARM_SETTLE_HOLD_LOST : SHOT_DISARM_SETTLE_TIMEOUT, 0u);
            beam_enable(false);
            adc_engine_set_shot_owned(false);
            adc_engine_ensure_idle_nb();
            if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
            strobe_live_set_shot_armed(false);
            s_shot_live = false;
            s_armed_hpf = HPF_TRACK;
            enter(SHOT_IDLE, 0u);
            break;
        }
        if (now_s >= s_settle_next_us) {
            s_settle_next_us = now_s + SHOT_LIVE_SETTLE_STEP_US;
            adc_armed_snap_meta_t smeta;
            const bool snap_ok = adc_armed_snapshot(SHOT_LIVE_SETTLE_WIN_SAMPLES,
                                                    s_settle_ch5, NULL,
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
                uint16_t v = s_settle_ch5[i] & 0x0FFFu;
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
            if ((uint32_t)p2p > SHOT_LIVE_SETTLE_MAX_P2P_CODES) {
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
            const uint32_t prev_mean = s_settle_means[s_settle_consec];
            const uint32_t drift = (mean_v >= prev_mean)
                                 ? (mean_v - prev_mean)
                                 : (prev_mean - mean_v);
            if (drift <= SHOT_LIVE_SETTLE_MAX_DRIFT_CODES) {
                if (s_settle_consec < SHOT_LIVE_SETTLE_REQ_CONSEC) {
                    s_settle_consec++;
                    s_settle_means[s_settle_consec] = (uint16_t)mean_v;
                } else {
                    for (uint32_t i = 0u; i < SHOT_LIVE_SETTLE_REQ_CONSEC; i++) {
                        s_settle_means[i] = s_settle_means[i + 1u];
                    }
                    s_settle_means[SHOT_LIVE_SETTLE_REQ_CONSEC] = (uint16_t)mean_v;
                }
            } else {
                s_settle_means[0] = (uint16_t)mean_v;
                s_settle_consec   = 0u;
            }
            if (s_settle_consec >= SHOT_LIVE_SETTLE_REQ_CONSEC) {
                uint16_t mmin = s_settle_means[0], mmax = s_settle_means[0];
                for (uint32_t i = 1u; i <= SHOT_LIVE_SETTLE_REQ_CONSEC; i++) {
                    if (s_settle_means[i] < mmin) mmin = s_settle_means[i];
                    if (s_settle_means[i] > mmax) mmax = s_settle_means[i];
                }
                if ((uint32_t)(mmax - mmin) <= SHOT_LIVE_SETTLE_MAX_SPAN_CODES) {
                    const detect_adc_cfg_t acfg = {
                        .min_transit_us = s_cfg.min_transit_us,
                        .quiet_us       = s_cfg.quiet_us,
                        .thr_high_delta = s_cfg.thr_high_delta,
                        .thr_low_delta  = s_cfg.thr_low_delta,
                        .check_drift    = (s_armed_hpf == HPF_HOLD),
                    };
                    if (!detect_adc_init(&s_adc_fsm, &acfg, (uint16_t)mean_v) ||
                        !detect_hpf_set(s_armed_hpf) ||
                        !adc_armed_cursor_sync(&s_ch5_cursor)) {
                        disarm_armed_to_idle(SHOT_DISARM_SETTLE_ADC_INIT, (uint16_t)mean_v);
                        break;
                    }
                    s_phase_start_us = now_s;
                    gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);
                    enter(SHOT_ARMED, 0u);
                }
            }
        }
        break;
    }

    case SHOT_ARMED: {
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
        gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);

        // Option B (1.67): Drain newly arrived ch5 samples incrementally in
        // bounded 256-sample batches (reusing static s_settle_ch5[], max 4
        // batches = 1024 samples per shot_step(), strictly non-blocking).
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
            // between existing buffers so even that failure preserves the last
            // good diagnostic window. s_snap_ch5 isn't a snapshot until TRIGGERED.
            uint16_t *dst = (s_diag_armed_batch == s_settle_ch5) ? s_snap_ch5 : s_settle_ch5;
            _Static_assert(DETECT_SHOT_SNAP_MAX_SAMPLES >= SHOT_LIVE_SETTLE_WIN_SAMPLES,
                           "armed batch must fit in both buffers");
            const bool read_ok = adc_armed_read_ch5_since(
                &s_ch5_cursor, dst, SHOT_LIVE_SETTLE_WIN_SAMPLES, &batch);
            if (!read_ok) {
                if (batch.hw_err) {
                    disarm_armed_to_idle(SHOT_DISARM_ARMED_HW_ERR, s_adc_fsm.base_code);
                } else if (batch.overrun || batch.conv_err) {
                    detect_adc_note_overrun(&s_adc_fsm);
                }
                break;
            }
            if (batch.count == 0u) {
                if (batch.more_pending) continue;
                break;
            }

            s_diag_armed_batch = dst;
            s_diag_armed_count = batch.count;
            detect_shot_event_t ev;
            const detect_adc_step_t step = detect_adc_feed_batch(
                &s_adc_fsm, dst, batch.count,
                batch.first_group, batch.t_first_min_us, batch.t_first_max_us,
                batch.rate_hz, &ev, NULL);
            if (step == DSHOT_ADC_DRIFT_FAULT) {
                // Owner-confirmed 1.70 drift policy (HPF_HOLD only): cleanly disarm to SHOT_IDLE.
                disarm_armed_to_idle(SHOT_DISARM_ARMED_DRIFT_FAULT, s_adc_fsm.base_code);
                break;
            }
            if (step == DSHOT_ADC_EMITTED) {
                memset(&s_cur, 0, sizeof s_cur);
                s_cur.lut_bin = STROBE_LUT_NO_BIN;
                s_cur.t_ms    = now_ms();
                s_cur.det_ev  = ev;
                gpio_put(PIN_SYSTEM_READY, 0);
                enter(SHOT_TRIGGERED, 0u);
                step_triggered();
                if (s_state == SHOT_ANALYSING) step_analysing();
                break;
            }
            if (!batch.more_pending) break;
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

    case SHOT_LOGGING:
        s_cur.seq  = ++s_seq;
        if (!s_cur.t_ms) s_cur.t_ms = now_ms();
        s_cur.test = s_test;
        s_last = s_cur;
        s_have_last = true;
        if (!s_test) {
            if (s_shot_live) {
                strobe_live_set_shot_armed(false);
                s_shot_live = false;
            }
            s_live_burst_started = false;
            s_armed_hpf = HPF_TRACK;
            adc_engine_set_shot_owned(false);
            adc_engine_ensure_idle_nb();
            if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
            irq_pulse_start();
        }
        // Always return to SHOT_IDLE; never auto-rearm without beam + HPF settle.
        enter(SHOT_IDLE, 0u);
        s_test = false;
        break;

    case SHOT_ABORT:
    default:
        stop_engines();
        if (s_shot_live) strobe_live_burst_abort();
        end_shot(SHOT_END_ABORTED);
        break;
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
