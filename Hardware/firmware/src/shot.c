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
static shot_cfg_t        s_cfg;
static detect_shot_fsm_t s_det_fsm;
static uint64_t          s_trig_us;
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
};

static uint32_t now_ms(void) { return to_ms_since_boot(get_absolute_time()); }

// Enter a state with a deadline (0: none). Audit SHOT-01: every state that
// waits on hardware has one, so a stuck engine ends the shot instead of the
// sequencer sitting in CAM_WAIT forever with the trigger high.
static void enter(shot_state_t s, uint32_t deadline_us) {
    s_state = s;
    s_deadline_us = deadline_us ? time_us_64() + deadline_us : 0u;
}

static bool past_deadline(void) { return s_deadline_us && time_us_64() > s_deadline_us; }

const char *shot_state_name(shot_state_t s) {
    return (s < SHOT__COUNT && k_names[s]) ? k_names[s] : "?";
}
shot_state_t shot_state(void) { return s_state; }

bool shot_busy(void) { return s_state != SHOT_IDLE && s_state != SHOT_ARMED; }

const char *shot_end_text(shot_end_t e) {
    switch (e) {
        case SHOT_END_NONE:            return "none";
        case SHOT_END_FIRED:           return "FIRED: handshake complete, dry burst complete";
        case SHOT_END_HANDSHAKE:       return "HANDSHAKE: complete, no burst asked for";
        case SHOT_END_CAM_TIMEOUT:     return "CAM_TIMEOUT: trigger dropped, nothing fired, fault latched";
        case SHOT_END_REFUSED:         return "REFUSED: nothing was driven";
        case SHOT_END_ABORTED:         return "ABORTED: the rail went down, safe-off, or a fault latched mid-shot";
        case SHOT_END_ENGINE:          return "ENGINE FAULT: a PIO engine misbehaved; everything stopped, INTERNAL fault latched";
        case SHOT_END_NOT_IMPLEMENTED: return "NOT IMPLEMENTED: a detected pass has no ball speed yet; nothing timed or fired";
    }
    return "?";
}

void shot_cfg_default(shot_cfg_t *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->x_ref_mm       = STROBE_EXIT_CENTER_MM;
    out->quiet_us       = DETECT_SHOT_QUIET_US_DEFAULT;
    out->min_transit_us = DETECT_SHOT_MIN_TRANSIT_US_DEFAULT;
    out->hand           = STROBE_HAND_RH;
    out->pattern_mode   = STROBE_PAT_LUT;
    out->cam_timeout_us = SHOT_CAM_TIMEOUT_DEFAULT;
}

const shot_cfg_t *shot_cfg(void) { return &s_cfg; }

void shot_set_cfg(const shot_cfg_t *c) {
    // V132-N1: Refuse config mutations while a shot is armed or in flight so
    // s_det_fsm.cfg and s_cfg never diverge mid-arm.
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
    s_trig_us = 0u;
    shot_cfg_default(&s_cfg);
    detect_shot_init(&s_det_fsm, NULL);
    memset(&s_cur, 0, sizeof s_cur);
    adc_engine_set_shot_owned(false);
    gpio_put(PIN_SYSTEM_READY, 0);
    irq_pulse_clear();
}

// V132-F1: Treat an effectively dark beam (slices disabled, PWM compare 0, or
// zero duty) as not optically ready without modifying locked src/beam.c.
static bool beam_optically_active(void) {
    return beam_enabled() && beam_level() > 0u && beam_duty() > 0.0f;
}

bool shot_arm(bool on) {
    if (on) {
        if (s_state != SHOT_IDLE) return false;
        // Dry-only Checkpoint 2 preconditions: rail up, no fault, beam enabled
        // with nonzero carrier compare/duty (operator ensures demodulator/HPF
        // settling), strobe not in live mode, camera idle, no bench capture owning ADC.
        if (!power_rails_ready() || fault_current() != FAULT_NONE) return false;
        if (!beam_optically_active() || strobe_live_armed() || !strobe_dry_gate_ready() ||
            camera_busy() || camera_trigger_is_high()) return false;
        if (adc_engine_bench_capture_active()) return false;
        // V131-F5: Refuse before touching HPF if a bench SM already owns detect.
        if (detect_armed()) return false;

        const hpf_mode_t prev_hpf = detect_hpf_mode();

        // ARMED means the baseline is FROZEN (HPF_HOLD).
        if (!detect_hpf_set(HPF_HOLD)) return false;

        detect_shot_cfg_t dcfg = {
            .min_transit_us = s_cfg.min_transit_us,
            .quiet_us       = s_cfg.quiet_us,
        };
        detect_shot_init(&s_det_fsm, &dcfg);
        if (!detect_arm_shot(true, &s_det_fsm)) {
            if (power_rails_ready()) detect_hpf_set(prev_hpf);
            return false;
        }

        // V130-F3: Claim exclusive ADC ownership and verify ADC_MODE_ARMED ring
        // actually started (ring_start() refuses an unsafe DMA channel). Roll
        // back HPF, detector, ADC mode, and PIN_SYSTEM_READY on failure.
        adc_engine_set_shot_owned(true);
        adc_engine_set_mode(ADC_MODE_ARMED);
        if (adc_engine_mode() != ADC_MODE_ARMED || !adc_ring_running()) {
            adc_engine_set_shot_owned(false);
            detect_arm_shot(false, &s_det_fsm);
            adc_engine_set_mode(ADC_MODE_IDLE);
            if (power_rails_ready()) detect_hpf_set(prev_hpf);
            gpio_put(PIN_SYSTEM_READY, 0);
            return false;
        }

        s_test = false;
        gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);
        enter(SHOT_ARMED, 0u);
        return true;
    }

    // V130-F4: Disarming from SHOT_IDLE must NOT tear down a bench-owned detect SM.
    if (s_state == SHOT_IDLE) {
        gpio_put(PIN_SYSTEM_READY, 0);
        return true;
    }
    if (shot_busy()) return false;     // a shot in flight finishes first
    detect_arm_shot(false, &s_det_fsm);
    adc_engine_set_shot_owned(false);
    adc_engine_set_mode(ADC_MODE_IDLE);
    if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
    gpio_put(PIN_SYSTEM_READY, 0);
    enter(SHOT_IDLE, 0u);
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
    cam_run_state_t c = camera_poll(&s_cur.cam);
    strobe_gated_t  g = STROBE_GATED_IDLE;
    if (s_cur.req.strobe) g = strobe_gated_poll(&s_cur.strobe);

    switch (c) {
    case CAM_RUN_READY:
    case CAM_RUN_DONE: {
        // Both strobes seen: FIRE is given or due. FIRING's deadline is the latest
        // the trigger can still be up, plus the margin.
        uint32_t hz = s_cur.cam.plan.sys_hz;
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

    // The strobe engine ended while the camera still waits: the rail, safe-off
    // or a fault took it down. Nothing may continue.
    if (s_cur.req.strobe && g == STROBE_GATED_FINISHED) {
        stop_engines();
        end_shot(s_cur.strobe.outcome == STROBE_RUN_ABORT_POWER ||
                 s_cur.strobe.outcome == STROBE_RUN_ABORT_FAULT ||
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

    strobe_gated_t g = strobe_gated_poll(&s_cur.strobe);

    // The camera has finished its hold -- so it passed its FIRE long ago -- and
    // the gate is still shut: the FIRE did not reach the strobe engine.
    if (c == CAM_RUN_DONE && g == STROBE_GATED_HELD) { engine_fault(); return; }

    if (g == STROBE_GATED_FINISHED) {
        strobe_run_t o = s_cur.strobe.outcome;
        if (o == STROBE_RUN_ABORT_POWER || o == STROBE_RUN_ABORT_FAULT) {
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
                              ? ((double)first_slot_idx * (double)STROBE_LUT_SPACING_UM) : 0.0;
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

static void step_analysing(void) {
    if (!power_rails_ready() || fault_current() != FAULT_NONE || strobe_live_armed()) {
        end_shot(SHOT_END_ABORTED);
        return;
    }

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

    s_cur.hand         = s_cfg.hand;
    s_cur.pattern_mode = s_cfg.pattern_mode;
    s_cur.lut_bin      = STROBE_LUT_NO_BIN;
    s_cur.lut_flags    = STROBE_LUT_F_OK;

    uint32_t first_slot_offset_us = 0u;
    bool plan_ok = false;

    if (s_cur.refined.speed_valid) {
        // V130-N1: Single-stage dry WP3 rehearsal uses require_slot0 = false so
        // raw CONTROLLER.json LUT bins (including non-9 us slot 0 and skipped
        // slot 0) rehearse directly; WP5 two-stage live fast-start enforces D5/D8.
        static strobe_pattern_cfg_t pcfg;
        strobe_pattern_cfg_default(&pcfg, s_cfg.pattern_mode);
        pcfg.hand = s_cfg.hand;
        if (s_cfg.pattern_mode == STROBE_PAT_CUSTOM) {
            pcfg.custom = s_cfg.custom;
        }
        static strobe_pattern_result_t pres;
        if (strobe_build_pattern(&pcfg, s_cur.refined.speed_mps, &pres) == STROBE_PLAN_OK) {
            uint8_t interval_bad_flags = STROBE_LUT_F_OK;
            if (!pres.used_fallback &&
                !plan_interval_consistent(&pcfg, &s_cur.refined, &pres, &interval_bad_flags)) {
                // V141-N1: Preserve genuine table flags (if an attainable bin was
                // missing/invalid, report its flags; if every attainable bin was valid
                // and refusal was shape/timing uncertainty, keep pres.lut_flags = 0x00
                // and flag interval_rejected instead of overloading STROBE_LUT_F_MISSING).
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
            s_cur.lut_flags      = pres.lut_flags;
        }
    }

    // Owner decision (Checkpoint 2): when speed is invalid or pattern build fails,
    // use the D4 upstream PiTrac driver fallback and report full DQ_* quality.
    // V130-N2 + V141-N1: Preserve distinct failure flags (STROBE_LUT_F_CUSTOM_INVALID
    // for bad CUSTOM, actual table flags for missing/invalid LUT entries, and
    // interval_rejected with lut_flags == 0x00 for shape/timing uncertainty refusals).
    if (!plan_ok) {
        if (strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US,
                                  &s_cur.profile) != STROBE_BURST_OK) {
            end_shot(SHOT_END_REFUSED);
            return;
        }
        s_cur.used_fallback = true;
        s_cur.lut_bin       = STROBE_LUT_NO_BIN;
    }

    // V131-F6: Arm the dry gated strobe (DMA prefill + gate verification) BEFORE
    // reading the trigger-boundary clock and computing remaining first_delay_us,
    // so variable setup latency before camera_start() is subtracted honestly.
    s_cur.req.strobe         = true;
    s_cur.cam_req.timeout_us = s_cfg.cam_timeout_us;
    s_cur.cam_req.hold_us    = strobe_profile_duration_us(&s_cur.profile) + CAM_HOLD_MARGIN_US;

    if (!strobe_gated_arm_profile(&s_cur.profile,
                                  s_cur.cam_req.timeout_us + CAM_ENGINE_MARGIN_US,
                                  &s_cur.strobe)) {
        s_cur.gate = s_cur.strobe.gate;
        if (s_cur.gate == STROBE_GATE_OPENED) {
            fault_raise(FAULT_INTERNAL);
            end_shot(SHOT_END_ENGINE);
        } else {
            end_shot(SHOT_END_REFUSED);
        }
        return;
    }

    // V132-F4: Compute the absolute fire deadline anchored to the physical ball-
    // exit reference instant (`t_fall_ref_us` = midpoint of the bounded fall
    // interval [t_last_fall_min_us, t_last_fall_max_us], falling back to
    // s_trig_us only when no fall interval was supplied) and carry it all the
    // way into camera_start_for_deadline(), which performs all slow setup first
    // and computes/loads D inside an IRQ-masked bracket right at PIO trigger rise.
    bool     has_deadline   = false;
    uint64_t target_fire_us = 0u;
    const uint64_t t_fall_ref_us = (s_cur.det_ev.t_last_fall_max_us >= s_cur.det_ev.t_last_fall_min_us &&
                                    s_cur.det_ev.t_last_fall_max_us > 0u)
        ? (s_cur.det_ev.t_last_fall_min_us +
           (s_cur.det_ev.t_last_fall_max_us - s_cur.det_ev.t_last_fall_min_us) / 2u)
        : s_trig_us;

    if (s_cur.refined.speed_valid && !s_cur.used_fallback) {
        strobe_first_delay_t fd0 = strobe_compute_first_delay(
            s_cur.refined.speed_mps, STROBE_EXIT_CENTER_MM, s_cfg.x_ref_mm,
            STROBE_LUT_READINESS_US, STROBE_LUT_DELAY_US,
            first_slot_offset_us, 0u);
        if (fd0.valid) {
            has_deadline   = true;
            target_fire_us = t_fall_ref_us + (uint64_t)fd0.first_delay_us;
        }
    }

    uint32_t actual_delay_us = 0u;
    bool     actual_late     = false;
    uint64_t t_trig_launch   = 0u;
    s_cur.plan_err  = CAM_PLAN_OK;
    s_cur.cam_start = camera_start_for_deadline(
        s_cur.cam_req.timeout_us, s_cur.cam_req.hold_us, clock_get_hz(clk_sys),
        has_deadline, target_fire_us,
        &s_cur.plan_err, &actual_delay_us, &actual_late, &t_trig_launch);
    if (s_cur.plan_err != CAM_PLAN_OK || s_cur.cam_start != CAM_START_OK) {
        s_cur.gate = strobe_gated_cancel(&s_cur.strobe);
        if (s_cur.gate == STROBE_GATE_OPENED) {
            fault_raise(FAULT_INTERNAL);
            end_shot(SHOT_END_ENGINE);
        } else {
            end_shot(SHOT_END_REFUSED);
        }
        return;
    }

    s_cur.first_delay_us         = actual_delay_us;
    s_cur.cam_req.first_delay_us = actual_delay_us;
    s_cur.late                   = actual_late;
    s_cur.analysis_us            = (t_trig_launch >= t_fall_ref_us &&
                                    (t_trig_launch - t_fall_ref_us) <= UINT32_MAX)
                                 ? (uint32_t)(t_trig_launch - t_fall_ref_us) : UINT32_MAX;

    camera_poll(&s_cur.cam);
    enter(SHOT_CAM_WAIT, s_cur.cam_req.timeout_us + CAM_ENGINE_MARGIN_US);
}

static void step_triggered(void) {
    // Quench beam and disarm comparator immediately (< 1 us SIO), then take
    // the immutable ARMED snapshot BEFORE changing the ADC mode (A9).
    beam_enable(false);
    detect_arm_shot(false, &s_det_fsm);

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
    s_snap_ok = adc_armed_snapshot(need, s_snap_ch5, s_snap_ch7,
                                   DETECT_SHOT_SNAP_MAX_SAMPLES,
                                   &s_cur.snap_meta);

    // Snapshot complete: return ADC to IDLE (dry WP3); shot keeps exclusive ADC
    // ownership until SHOT_IDLE so bench ADC commands cannot race a shot in flight.
    adc_engine_set_mode(ADC_MODE_IDLE);
    enter(SHOT_ANALYSING, 0u);
}

void shot_step(void) {
    irq_pulse_service();
    if (s_state != SHOT_ARMED || !pi_lines_allowed()) {
        gpio_put(PIN_SYSTEM_READY, 0);
    }

    switch (s_state) {

    case SHOT_IDLE:
        break;

    case SHOT_ARMED: {
        // V131-F5 + V132-F1 + V133-F1: Beam off, zero carrier duty/compare, HPF
        // leaving HOLD, manually asserted camera trigger, or nonzero/unsettled
        // strobe gate immediately disarms and drops READY.
        if (!power_rails_ready() || fault_current() != FAULT_NONE || strobe_live_armed() ||
            !strobe_dry_gate_ready() || camera_busy() || camera_trigger_is_high() ||
            !beam_optically_active() || detect_hpf_mode() != HPF_HOLD ||
            gpio_get_out_level(PIN_HPF_TOGGLE) != HPF_SEL_HOLD) {
            detect_arm_shot(false, &s_det_fsm);
            adc_engine_set_shot_owned(false);
            adc_engine_set_mode(ADC_MODE_IDLE);
            if (power_rails_ready()) detect_hpf_set(HPF_TRACK);
            gpio_put(PIN_SYSTEM_READY, 0);
            enter(SHOT_IDLE, 0u);
            break;
        }
        gpio_put(PIN_SYSTEM_READY, pi_lines_allowed() ? 1 : 0);

        detect_shot_event_t ev;
        if (detect_shot_step(&s_det_fsm, &ev)) {
            memset(&s_cur, 0, sizeof s_cur);
            s_cur.lut_bin = STROBE_LUT_NO_BIN;
            s_cur.t_ms    = now_ms();
            s_cur.det_ev  = ev;
            s_trig_us     = time_us_64();
            gpio_put(PIN_SYSTEM_READY, 0);
            enter(SHOT_TRIGGERED, 0u);
            step_triggered();
            step_analysing();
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
            adc_engine_set_shot_owned(false);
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
