// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// detect_shot.c -- see detect_shot.h. Pure C11, no SDK headers.

#include "detect_shot.h"
#include "board.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BASELINE_SAMPLES_RAW 256u

static bool add_u64_checked(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b) return false;
    *out = a + b;
    return true;
}

void detect_shot_cfg_default(detect_shot_cfg_t *cfg) {
    if (!cfg) return;
    cfg->min_transit_us = DETECT_SHOT_MIN_TRANSIT_US_DEFAULT;
    cfg->quiet_us       = DETECT_SHOT_QUIET_US_DEFAULT;
}

void detect_shot_init(detect_shot_fsm_t *fsm, const detect_shot_cfg_t *cfg) {
    if (!fsm) return;
    memset(fsm, 0, sizeof(*fsm));
    if (cfg) {
        fsm->cfg = *cfg;
    } else {
        detect_shot_cfg_default(&fsm->cfg);
    }
    if (fsm->cfg.quiet_us > DETECT_SHOT_QUIET_US_MAX)
        fsm->cfg.quiet_us = DETECT_SHOT_QUIET_US_MAX;
}

void detect_shot_reset(detect_shot_fsm_t *fsm) {
    if (!fsm) return;
    fsm->state               = DSHOT_IDLE;
    fsm->t_first_fall_min_us = 0u;
    fsm->t_first_fall_max_us = 0u;
    fsm->t_last_fall_min_us  = 0u;
    fsm->t_last_fall_max_us  = 0u;
    fsm->obs_last_min_us     = 0u;
    fsm->obs_last_max_us     = 0u;
    fsm->t_last_active_us    = 0u;
    fsm->t_quiet_arm_us      = 0u;
    fsm->cmp_transit_us      = 0u;
    fsm->raw_ticks           = 0u;
    fsm->max_low_upper_us    = 0u;
    fsm->fragments           = 0u;
    fsm->quiet_armed         = false;
}

void detect_shot_pio_width_bounds(uint32_t pio_ticks,
                                  uint32_t *w_min_us,
                                  uint32_t *w_max_us) {
    const uint32_t lo = (pio_ticks <= UINT32_MAX - DETECT_PIO_WIDTH_MIN_EXTRA_US)
                      ? (pio_ticks + DETECT_PIO_WIDTH_MIN_EXTRA_US) : UINT32_MAX;
    const uint32_t hi = (pio_ticks <= UINT32_MAX - DETECT_PIO_WIDTH_MAX_EXTRA_US)
                      ? (pio_ticks + DETECT_PIO_WIDTH_MAX_EXTRA_US) : UINT32_MAX;
    if (w_min_us) *w_min_us = lo;
    if (w_max_us) *w_max_us = hi;
}

void detect_shot_fall_bounds_from_fifo(uint64_t t_empty_us,
                                       uint64_t t_read_us,
                                       uint64_t *t_fall_min_us,
                                       uint64_t *t_fall_max_us) {
    uint64_t lo, hi;
    if (t_empty_us > t_read_us) {
        // Preserve inversion so detect_shot_feed_word() fails closed.
        lo = t_empty_us;
        hi = t_read_us;
    } else {
        lo = (t_empty_us > (uint64_t)DETECT_PIO_PUSH_DELAY_MAX_US)
           ? (t_empty_us - (uint64_t)DETECT_PIO_PUSH_DELAY_MAX_US) : 0u;
        hi = t_read_us;
    }
    if (t_fall_min_us) *t_fall_min_us = lo;
    if (t_fall_max_us) *t_fall_max_us = hi;
}

static void start_candidate(detect_shot_fsm_t *fsm,
                            uint64_t t_fall_min_us, uint64_t t_fall_max_us,
                            uint32_t pio_ticks, uint32_t w_min_us) {
    fsm->state               = DSHOT_QUIET_WAIT;
    fsm->t_first_fall_min_us = t_fall_min_us;
    fsm->t_first_fall_max_us = t_fall_max_us;
    fsm->t_last_fall_min_us  = t_fall_min_us;
    fsm->t_last_fall_max_us  = t_fall_max_us;
    fsm->obs_last_min_us     = t_fall_min_us;
    fsm->obs_last_max_us     = t_fall_max_us;
    fsm->t_last_active_us    = 0u;
    fsm->t_quiet_arm_us      = 0u;
    fsm->cmp_transit_us      = w_min_us;
    fsm->raw_ticks           = pio_ticks;
    fsm->max_low_upper_us    = 0u;
    fsm->fragments           = 1u;
    fsm->quiet_armed         = false;
}

static void enter_ambiguous(detect_shot_fsm_t *fsm,
                            uint64_t t_lo_us, uint64_t t_hi_us) {
    const uint64_t lo = (t_lo_us <= t_hi_us) ? t_lo_us : t_hi_us;
    const uint64_t hi = (t_lo_us <= t_hi_us) ? t_hi_us : t_lo_us;
    const bool was_idle = (fsm->state == DSHOT_IDLE);
    fsm->state               = DSHOT_AMBIGUOUS;
    fsm->ambiguous_dropped++;
    fsm->t_first_fall_min_us = 0u;
    fsm->t_first_fall_max_us = 0u;
    fsm->t_quiet_arm_us      = 0u;
    fsm->cmp_transit_us      = 0u;
    fsm->raw_ticks           = 0u;
    fsm->max_low_upper_us    = 0u;
    fsm->fragments           = 0u;
    fsm->quiet_armed         = false;
    if (was_idle) {
        fsm->t_last_fall_min_us = lo;
        fsm->t_last_fall_max_us = hi;
        fsm->obs_last_min_us    = lo;
        fsm->obs_last_max_us    = hi;
    } else {
        if (hi > fsm->t_last_fall_max_us) fsm->t_last_fall_max_us = hi;
        if (lo > fsm->t_last_fall_min_us && lo <= fsm->t_last_fall_max_us)
            fsm->t_last_fall_min_us = lo;
        if (hi > fsm->obs_last_max_us) fsm->obs_last_max_us = hi;
        if (lo > fsm->obs_last_min_us && lo <= fsm->obs_last_max_us)
            fsm->obs_last_min_us = lo;
    }
    if (fsm->t_last_active_us <= fsm->t_last_fall_max_us) fsm->t_last_active_us = 0u;
}

static void emit_candidate(detect_shot_fsm_t *fsm, uint64_t now_us,
                           uint64_t age_us, detect_shot_event_t *out) {
    fsm->seq++;
    if (out) {
        out->seq                 = fsm->seq;
        out->t_first_fall_min_us = fsm->t_first_fall_min_us;
        out->t_first_fall_max_us = fsm->t_first_fall_max_us;
        out->t_last_fall_min_us  = fsm->t_last_fall_min_us;
        out->t_last_fall_max_us  = fsm->t_last_fall_max_us;
        out->fall_uncertainty_us = (fsm->t_last_fall_max_us >= fsm->t_last_fall_min_us)
                                 ? (fsm->t_last_fall_max_us - fsm->t_last_fall_min_us) : 0u;
        out->t_ref_us            = now_us;
        out->t_last_fall_est_us  = fsm->t_last_fall_min_us + out->fall_uncertainty_us / 2u;
        out->age_us              = age_us;
        out->cmp_transit_us      = fsm->cmp_transit_us;
        out->raw_ticks           = fsm->raw_ticks;
        out->max_low_upper_us    = fsm->max_low_upper_us;
        out->fragments           = fsm->fragments;
        out->adc_sat_samples         = DETECT_SAT_COUNT_UNKNOWN;
        out->sat_history             = (uint8_t)DETECT_SAT_HIST_UNKNOWN;
        out->pre_edge_baseline_valid = 0u;
        out->pre_edge_baseline       = 0u;
        out->sat_ring_gen            = 0u;
    }
}

detect_shot_feed_t detect_shot_feed_word(detect_shot_fsm_t *fsm,
                                         uint64_t t_fall_min_us,
                                         uint64_t t_fall_max_us,
                                         uint32_t pio_ticks,
                                         detect_shot_event_t *closed_out) {
    if (!fsm) return DSHOT_FEED_AMBIGUOUS;

    // Inverted observation interval cannot prove separation or proximity: fail closed.
    if (t_fall_min_us > t_fall_max_us) {
        enter_ambiguous(fsm, t_fall_max_us, t_fall_min_us);
        return DSHOT_FEED_AMBIGUOUS;
    }

    // V126-F1 + V127-F3: Cycle-accurate 1 MHz-sampled HIGH envelope span bounds
    // from src/detect.pio (equal to physical HIGH for contiguous pulses):
    //   w_min_us = pio_ticks       (exact lower bound on sampled HIGH envelope)
    //   w_max_u64 = pio_ticks + 2  (conservative upper bound, exact over integer us)
    const uint32_t w_min_us  = pio_ticks;
    const uint64_t w_max_u64 = (uint64_t)pio_ticks + (uint64_t)DETECT_PIO_WIDTH_MAX_EXTRA_US;

    if (fsm->state == DSHOT_IDLE) {
        start_candidate(fsm, t_fall_min_us, t_fall_max_us, pio_ticks, w_min_us);
        return DSHOT_FEED_NONE;
    }

    // V126-F2: Monotonic observer endpoints are required; any regression in
    // either raw endpoint (a2 < obs_last_min or b2 < obs_last_max) fails closed.
    if (t_fall_min_us < fsm->obs_last_min_us || t_fall_max_us < fsm->obs_last_max_us) {
        enter_ambiguous(fsm, t_fall_min_us, t_fall_max_us);
        return DSHOT_FEED_AMBIGUOUS;
    }

    // V126-F2: Chronological feasibility against the PROPAGATED feasible lower
    // bound e1 = fsm->t_last_fall_min_us: fragment 2 must finish at or after
    // e1 + W_min(n2) for any ordered history (L >= 0) to exist.
    uint64_t min_fall2 = 0u;
    if (!add_u64_checked(fsm->t_last_fall_min_us, (uint64_t)w_min_us, &min_fall2) ||
        t_fall_max_us < min_fall2) {
        enter_ambiguous(fsm, t_fall_min_us, t_fall_max_us);
        return DSHOT_FEED_AMBIGUOUS;
    }
    const uint64_t feas_min2 = (t_fall_min_us > min_fall2) ? t_fall_min_us : min_fall2;

    // V125-F2 + V126-F1: Sound closed-interval bounds on physical LOW gap
    // L = t2 - H2 - t1 over t1 in [e1, f1], t2 in [a2, b2], H2 in [W_min, W_max]:
    //   L_min = max(0, a2 - W_max - f1)  -- uses MAX HIGH to prove separation
    //   L_max = b2 - W_min - e1          -- uses MIN HIGH to prove chatter
    uint64_t lo_sub = 0u;
    const bool     lo_ok = add_u64_checked(fsm->t_last_fall_max_us, w_max_u64, &lo_sub);
    const uint64_t l_min = (lo_ok && t_fall_min_us > lo_sub) ? (t_fall_min_us - lo_sub) : 0u;
    const uint64_t l_max = t_fall_max_us - min_fall2;

    // Case 1: Proven separated (every possible physical LOW >= quiet_us).
    if (l_min >= (uint64_t)fsm->cfg.quiet_us) {
        detect_shot_feed_t res = DSHOT_FEED_NONE;
        if (fsm->state == DSHOT_QUIET_WAIT) {
            if (fsm->cmp_transit_us < fsm->cfg.min_transit_us) {
                fsm->glitches_rejected++;
            } else {
                const uint64_t age_us = (t_fall_max_us >= fsm->t_last_fall_max_us)
                                      ? (t_fall_max_us - fsm->t_last_fall_max_us) : 0u;
                emit_candidate(fsm, t_fall_max_us, age_us, closed_out);
                res = DSHOT_FEED_EMITTED;
            }
        }
        start_candidate(fsm, t_fall_min_us, t_fall_max_us, pio_ticks, w_min_us);
        return res;
    }

    // Case 2: Proven chatter (clean candidate AND every possible physical LOW < quiet_us).
    // Propagate feasible lower bound e2 = max(a2, e1 + W_min(n2)) into subsequent words!
    if (fsm->state == DSHOT_QUIET_WAIT && l_max < (uint64_t)fsm->cfg.quiet_us) {
        const uint32_t low32 = (l_max > UINT32_MAX) ? UINT32_MAX : (uint32_t)l_max;
        if (low32 > fsm->max_low_upper_us) fsm->max_low_upper_us = low32;
        fsm->t_last_fall_min_us = feas_min2;
        fsm->t_last_fall_max_us = t_fall_max_us;
        fsm->obs_last_min_us    = t_fall_min_us;
        fsm->obs_last_max_us    = t_fall_max_us;
        fsm->quiet_armed        = false;
        fsm->t_quiet_arm_us     = 0u;
        if (fsm->t_last_active_us <= t_fall_max_us) fsm->t_last_active_us = 0u;
        if (fsm->cmp_transit_us <= UINT32_MAX - w_min_us)
            fsm->cmp_transit_us += w_min_us;
        else
            fsm->cmp_transit_us = UINT32_MAX;
        if (fsm->raw_ticks <= UINT32_MAX - pio_ticks)
            fsm->raw_ticks += pio_ticks;
        else
            fsm->raw_ticks = UINT32_MAX;
        if (fsm->fragments < UINT16_MAX) fsm->fragments++;
        return DSHOT_FEED_NONE;
    }

    // Case 3: Ambiguous (L_min < quiet_us <= L_max, or already DSHOT_AMBIGUOUS).
    // Fail closed: do NOT accumulate fragments toward a shot.
    enter_ambiguous(fsm, t_fall_min_us, t_fall_max_us);
    return DSHOT_FEED_AMBIGUOUS;
}

void detect_shot_note_overflow(detect_shot_fsm_t *fsm, uint64_t now_us) {
    if (!fsm) return;
    enter_ambiguous(fsm, now_us, now_us);
}

bool detect_shot_poll_bounded(detect_shot_fsm_t *fsm,
                              uint64_t t_pc_min_us,
                              uint64_t t_obs_max_us,
                              bool pio_active,
                              detect_shot_event_t *out) {
    if (!fsm || fsm->state == DSHOT_IDLE) return false;

    // Inverted bracket timestamps (clock rollback): disarm defensively.
    if (t_pc_min_us > t_obs_max_us) {
        fsm->quiet_armed    = false;
        fsm->t_quiet_arm_us = 0u;
        return false;
    }

    // V128-F1: Finalization uses PIO-domain activity evidence (`pio_active` =
    // sm_pc != prog_offset + 1, i.e., SM not parked at `wait 1 pin 0`) rather
    // than raw GPIO46 samples that can land inside sub-1 us LOW notches while
    // the PIO is still counting HIGH. Any active SM observation cancels any
    // in-progress quiet confirmation wait and advances t_last_active_us using
    // the conservative upper bound `t_obs_max_us`.
    if (pio_active) {
        if (t_obs_max_us > fsm->t_last_active_us) fsm->t_last_active_us = t_obs_max_us;
        fsm->quiet_armed    = false;
        fsm->t_quiet_arm_us = 0u;
        return false;
    }

    // Anchor the quiet-idle span at or after both the latest possible falling
    // edge and the latest active SM observation.
    const uint64_t quiet_anchor = (fsm->t_last_active_us > fsm->t_last_fall_max_us)
                                ? fsm->t_last_active_us : fsm->t_last_fall_max_us;
    if (t_pc_min_us < quiet_anchor) {
        fsm->quiet_armed    = false;
        fsm->t_quiet_arm_us = 0u;
        return false;
    }

    // V127-F2 + V128-F1 + V131-F4: Observing pio_active == false (with RX FIFO
    // empty and RXSTALL clear checked AFTER reading SM PC) at t_pc_1 <=
    // t_quiet_arm_us (upper bound on first idle bracket) and again at t_pc_2 >=
    // t_pc_min_us (lower bound sampled BEFORE second pio_sm_get_pc) with no
    // drained word or overflow in between proves uninterrupted PIO-domain
    // silence of at least `t_pc_min_us - t_quiet_arm_us`. Require >= quiet_us +
    // DETECT_PIO_QUIET_MARGIN_US (2 us). Any clock rollback re-arms defensively.
    if (!fsm->quiet_armed || t_pc_min_us < fsm->t_quiet_arm_us) {
        fsm->quiet_armed    = true;
        fsm->t_quiet_arm_us = t_obs_max_us;
        return false;
    }
    const uint64_t need_idle_us = (uint64_t)fsm->cfg.quiet_us
                                + (uint64_t)DETECT_PIO_QUIET_MARGIN_US;
    if ((t_pc_min_us - fsm->t_quiet_arm_us) < need_idle_us) {
        return false;
    }

    const uint64_t elapsed = (t_obs_max_us >= fsm->t_last_fall_max_us)
                           ? (t_obs_max_us - fsm->t_last_fall_max_us) : 0u;

    if (fsm->state == DSHOT_AMBIGUOUS) {
        detect_shot_reset(fsm);
        return false;
    }

    // Quiet window confirmed on a clean candidate. Reject short glitches.
    if (fsm->cmp_transit_us < fsm->cfg.min_transit_us) {
        fsm->glitches_rejected++;
        detect_shot_reset(fsm);
        return false;
    }

    emit_candidate(fsm, t_obs_max_us, elapsed, out);
    detect_shot_reset(fsm);
    return true;
}

bool detect_shot_poll(detect_shot_fsm_t *fsm, uint64_t now_us, bool pio_active,
                      detect_shot_event_t *out) {
    return detect_shot_poll_bounded(fsm, now_us, now_us, pio_active, out);
}

// ---------------------------------------------------------------------------
// Option B (1.67): Pure-C11 Software Schmitt-Trigger FSM on ADC5 (ch5)
// ---------------------------------------------------------------------------

bool detect_adc_thresholds_valid(uint16_t base_code,
                                 uint16_t thr_high_delta,
                                 uint16_t thr_low_delta) {
    if (thr_low_delta < DETECT_ADC_THR_LOW_MIN) return false;
    if (thr_high_delta > DETECT_ADC_THR_HIGH_MAX) return false;
    if ((uint32_t)thr_high_delta < (uint32_t)thr_low_delta + DETECT_ADC_HYST_MIN) return false;
    if ((uint32_t)base_code + (uint32_t)thr_high_delta >= (uint32_t)DETECT_SAT_CODE) return false;
    return true;
}

void detect_adc_cfg_default(detect_adc_cfg_t *cfg) {
    if (!cfg) return;
    cfg->min_transit_us = DETECT_SHOT_MIN_TRANSIT_US_DEFAULT;
    cfg->quiet_us       = DETECT_SHOT_QUIET_US_DEFAULT;
    cfg->blocked_max_us = DETECT_ADC_BLOCKED_MAX_US;
    cfg->thr_high_delta = DETECT_ADC_THR_HIGH_DEFAULT;
    cfg->thr_low_delta  = DETECT_ADC_THR_LOW_DEFAULT;
    cfg->drift_blocks   = DETECT_ADC_DRIFT_BLOCKS;
    cfg->check_drift    = true;
}

static void adc_clear_candidate(detect_adc_fsm_t *fsm) {
    fsm->pulse_peak          = 0u;
    fsm->fragments           = 0u;
    fsm->active_high_ns      = 0u;
    fsm->max_low_upper_us    = 0u;
    fsm->pulse_start_group   = 0u;
    fsm->quiet_start_group   = 0u;
    fsm->seg_start_group     = 0u;
    fsm->rise_lead_ns        = 0u;
    fsm->fall_est_us         = 0u;
    fsm->t_first_fall_min_us = 0u;
    fsm->t_first_fall_max_us = 0u;
    fsm->t_last_fall_min_us      = 0u;
    fsm->t_last_fall_max_us      = 0u;
    fsm->pulse_sat_samples       = 0u;
    fsm->pulse_pre_edge_baseline = 0u;
    fsm->pulse_history_clean     = false;
    fsm->quiet_run_active        = false;
}

static void adc_reset_drift(detect_adc_fsm_t *fsm) {
    fsm->idle_blk_sum    = 0u;
    fsm->idle_blk_n      = 0u;
    fsm->idle_drift_blks = 0u;
    fsm->quiet_blk_sum   = 0u;
    fsm->quiet_blk_n     = 0u;
}

static void adc_resync_idle(detect_adc_fsm_t *fsm) {
    adc_clear_candidate(fsm);
    adc_reset_drift(fsm);
    // No quiet evidence across a lost stream or a blocked-beam interval.
    fsm->quiet_have_prev = false;
    fsm->pre_edge_baseline = fsm->base_code;
    fsm->state = DSHOT_ADC_IDLE;
}

bool detect_adc_init(detect_adc_fsm_t *fsm, const detect_adc_cfg_t *cfg, uint16_t base_code) {
    if (!fsm) return false;
    memset(fsm, 0, sizeof(*fsm));

    detect_adc_cfg_t c;
    if (cfg) {
        c = *cfg;
    } else {
        detect_adc_cfg_default(&c);
    }
    if (c.quiet_us > DETECT_SHOT_QUIET_US_MAX) c.quiet_us = DETECT_SHOT_QUIET_US_MAX;
    if (c.blocked_max_us == 0u) c.blocked_max_us = DETECT_ADC_BLOCKED_MAX_US;
    if (c.blocked_max_us < DETECT_ADC_BLOCKED_MAX_US_MIN ||
        c.blocked_max_us > DETECT_ADC_BLOCKED_MAX_US_MAX ||
        !detect_adc_transit_window_ok(c.min_transit_us, c.blocked_max_us)) {
        return false;
    }
    if (c.drift_blocks == 0u) c.drift_blocks = DETECT_ADC_DRIFT_BLOCKS;
    if (c.drift_blocks < DETECT_ADC_DRIFT_BLOCKS_MIN ||
        c.drift_blocks > DETECT_ADC_DRIFT_BLOCKS_MAX) {
        return false;
    }
    if (!detect_adc_thresholds_valid(base_code, c.thr_high_delta, c.thr_low_delta)) {
        return false;
    }

    fsm->cfg               = c;
    fsm->base_code         = base_code;
    fsm->pre_edge_baseline = base_code;
    fsm->thr_high          = (uint16_t)(base_code + c.thr_high_delta);
    fsm->thr_low           = (uint16_t)(base_code + c.thr_low_delta);
    fsm->state             = DSHOT_ADC_SYNC_QUIET;
    fsm->initialized       = true;
    return true;
}

void detect_adc_set_ring_gen(detect_adc_fsm_t *fsm, uint32_t ring_gen) {
    if (!fsm) return;
    fsm->ring_gen = ring_gen;
}

void detect_adc_note_overrun(detect_adc_fsm_t *fsm) {
    if (!fsm || !fsm->initialized) return;
    fsm->overruns++;
    adc_clear_candidate(fsm);
    adc_reset_drift(fsm);
    fsm->have_prev = false;
    fsm->state     = DSHOT_ADC_SYNC_QUIET;
}

// Nominal times use linear interpolation on the sample grid, not differences
// of wall-clock bracket midpoints (which can change between DMA batches).
static uint32_t adc_cross_offset_ns(uint16_t num, uint16_t den, uint32_t rate_hz) {
    const uint64_t d = (uint64_t)den * rate_hz;
    return (uint32_t)(((uint64_t)num * 1000000000u) / d);
}

static void adc_start_segment(detect_adc_fsm_t *fsm, uint64_t group, uint16_t v, uint32_t rate_hz) {
    fsm->seg_start_group = group;
    fsm->rise_lead_ns = adc_cross_offset_ns((uint16_t)(v - fsm->thr_high),
                                           (uint16_t)(v - fsm->v_prev), rate_hz);
}

detect_adc_step_t detect_adc_feed_batch(detect_adc_fsm_t *fsm,
                                        const uint16_t *samples,
                                        size_t count,
                                        uint64_t first_group,
                                        uint64_t t_first_min_us,
                                        uint64_t t_first_max_us,
                                        uint32_t rate_hz,
                                        detect_shot_event_t *ev_out,
                                        size_t *consumed_out) {
    if (consumed_out) *consumed_out = 0u;
    if (!fsm || !fsm->initialized || count == 0u) return DSHOT_ADC_NONE;
    if (!samples || rate_hz == 0u || t_first_min_us > t_first_max_us) {
        detect_adc_note_overrun(fsm);
        return DSHOT_ADC_NONE;
    }

    // Group continuity guard: any gap between batches fails closed on any
    // in-progress candidate and forces fresh quiet sync before arming again.
    if (fsm->have_prev && first_group != fsm->expected_group) {
        detect_adc_note_overrun(fsm);
    }

    const uint16_t drift_limit = (uint16_t)(((uint32_t)fsm->cfg.thr_low_delta * 3u) / 4u);
    const uint32_t us_per_group = ((1000000u % rate_hz) == 0u) ? (1000000u / rate_hz) : 0u;

    for (size_t k = 0u; k < count; k++) {
        const uint16_t raw = samples[k];
        if (raw & 0x8000u) {
            detect_adc_note_overrun(fsm);
            if (consumed_out) *consumed_out = k + 1u;
            return DSHOT_ADC_NONE;
        }
        const uint16_t v = raw & 0x0FFFu;
        const uint64_t g_k = first_group + (uint64_t)k;
        const uint64_t off_min = us_per_group
                               ? ((uint64_t)k * (uint64_t)us_per_group)
                               : (((uint64_t)k * 1000000ull) / (uint64_t)rate_hz);
        const uint64_t off_max = us_per_group
                               ? off_min
                               : (((uint64_t)k * 1000000ull + (uint64_t)rate_hz - 1ull) / (uint64_t)rate_hz);
        uint64_t t_k_min = 0u, t_k_max = 0u;
        if (!add_u64_checked(t_first_min_us, off_min, &t_k_min) ||
            !add_u64_checked(t_first_max_us, off_max, &t_k_max)) {
            detect_adc_note_overrun(fsm);
            if (consumed_out) *consumed_out = k + 1u;
            return DSHOT_ADC_NONE;
        }

        switch (fsm->state) {
        case DSHOT_ADC_SYNC_QUIET:
            if (v <= fsm->thr_low) adc_resync_idle(fsm);
            break;

        case DSHOT_ADC_IDLE:
            if (v >= fsm->thr_high) {
                adc_clear_candidate(fsm);
                adc_reset_drift(fsm);
                fsm->pulse_pre_edge_baseline = fsm->pre_edge_baseline;
                fsm->state                   = DSHOT_ADC_IN_PULSE;
                fsm->pulse_start_group       = g_k;
                adc_start_segment(fsm, g_k, v, rate_hz);
                fsm->pulse_peak              = v;
                fsm->fragments               = 1u;
                fsm->pulse_history_clean     = true;
                fsm->pulse_sat_samples       = (v >= DETECT_SAT_CODE) ? 1u : 0u;
            } else {
                // 1.82: Double-buffered quiet baseline tracking (runs regardless of
                // check_drift). Accumulate only while v <= thr_low; any rising-foot
                // sample resets the partial block. Require a repeat within two
                // codes, preferring the adjacent block. Alternating ripple can
                // recur two blocks back; promote only the matched block, not
                // an intervening spike. A rising skirt matches neither.
                if (v <= fsm->thr_low) {
                    fsm->quiet_blk_sum += (uint32_t)v;
                    fsm->quiet_blk_n++;
                    if (fsm->quiet_blk_n >= DETECT_ADC_DRIFT_BLOCK_SAMPLES) {
                        const uint16_t q_mean = (uint16_t)(
                            (fsm->quiet_blk_sum + (DETECT_ADC_DRIFT_BLOCK_SAMPLES / 2u)) /
                            DETECT_ADC_DRIFT_BLOCK_SAMPLES);
                        fsm->quiet_blk_sum = 0u;
                        fsm->quiet_blk_n   = 0u;
                        if (!fsm->quiet_have_prev) {
                            fsm->quiet_prev_mean = q_mean;
                            fsm->quiet_have_prev = true;
                        }
                        if (abs((int)q_mean - fsm->quiet_prev_mean) <= 2) {
                            fsm->pre_edge_baseline = fsm->quiet_prev_mean;
                        } else if (abs((int)q_mean - fsm->quiet_older_mean) <= 2) {
                            fsm->pre_edge_baseline = fsm->quiet_older_mean;
                        }
                        fsm->quiet_older_mean = fsm->quiet_prev_mean;
                        fsm->quiet_prev_mean = q_mean;
                    }
                } else {
                    fsm->quiet_blk_sum = 0u;
                    fsm->quiet_blk_n   = 0u;
                }
                if (fsm->cfg.check_drift) {
                    fsm->idle_blk_sum += (uint32_t)v;
                    fsm->idle_blk_n++;
                    if (fsm->idle_blk_n >= DETECT_ADC_DRIFT_BLOCK_SAMPLES) {
                        const uint16_t blk_mean = (uint16_t)(fsm->idle_blk_sum / fsm->idle_blk_n);
                        const uint16_t diff     = (blk_mean >= fsm->base_code)
                                                ? (uint16_t)(blk_mean - fsm->base_code)
                                                : (uint16_t)(fsm->base_code - blk_mean);
                        fsm->idle_blk_sum = 0u;
                        fsm->idle_blk_n   = 0u;
                        if (diff >= drift_limit) {
                            fsm->idle_drift_blks++;
                            if (fsm->idle_drift_blks >= fsm->cfg.drift_blocks) {
                                fsm->drift_faults++;
                                fsm->v_prev         = v;
                                fsm->t_prev_min_us  = t_k_min;
                                fsm->t_prev_max_us  = t_k_max;
                                fsm->expected_group = g_k + 1u;
                                fsm->have_prev      = true;
                                if (consumed_out) *consumed_out = k + 1u;
                                return DSHOT_ADC_DRIFT_FAULT;
                            }
                        } else {
                            fsm->idle_drift_blks = 0u;
                        }
                    }
                }
            }
            break;

        case DSHOT_ADC_IN_PULSE: {
            if (v > fsm->pulse_peak) fsm->pulse_peak = v;
            if (v >= DETECT_SAT_CODE && fsm->pulse_sat_samples < UINT32_MAX) {
                fsm->pulse_sat_samples++;
            }
            const uint64_t dg_pulse = g_k - fsm->pulse_start_group;
            const uint64_t span_us  = us_per_group
                                    ? (dg_pulse * (uint64_t)us_per_group)
                                    : ((dg_pulse * 1000000ull) / (uint64_t)rate_hz);
            if (span_us > (uint64_t)fsm->cfg.blocked_max_us) {
                fsm->blocked_discarded++;
                adc_clear_candidate(fsm);
                adc_reset_drift(fsm);
                fsm->state             = DSHOT_ADC_BLOCKED_WAIT;
                fsm->quiet_run_active  = (v <= fsm->thr_low);
                fsm->quiet_start_group = g_k;
                break;
            }
            if (v <= fsm->thr_low) {
                // No bound on analog curvature is known. A linear point
                // estimate is useful for scheduling, but only the adjacent
                // sample brackets enclose *all* feasible physical crossings.
                const uint64_t f_min = fsm->t_prev_min_us, f_max = t_k_max;
                if (f_max < f_min || g_k <= fsm->seg_start_group) {
                    detect_adc_note_overrun(fsm);
                    if (consumed_out) *consumed_out = k + 1u;
                    return DSHOT_ADC_NONE;
                }
                const uint32_t off_ns = adc_cross_offset_ns((uint16_t)(fsm->v_prev - fsm->thr_low),
                                                           (uint16_t)(fsm->v_prev - v), rate_hz);
                const uint32_t off = (off_ns + 500u) / 1000u; // nearest us for scheduling only
                const uint64_t prev_mid = f_min + (fsm->t_prev_max_us - f_min) / 2u;
                fsm->fall_est_us = (prev_mid <= f_max && off <= f_max - prev_mid) ? prev_mid + off : f_max;
                // Floor each contribution in nanoseconds. Rounding each edge
                // to microseconds before merging can manufacture a qualifying
                // width from a train of sub-minimum chatter fragments.
                const uint64_t seg_dur = ((g_k - fsm->seg_start_group - 1u) * 1000000000u) / rate_hz
                                       + fsm->rise_lead_ns + off_ns;
                const uint32_t seg32 = (seg_dur > UINT32_MAX) ? UINT32_MAX : (uint32_t)seg_dur;
                if (fsm->active_high_ns <= UINT32_MAX - seg32)
                    fsm->active_high_ns += seg32;
                else
                    fsm->active_high_ns = UINT32_MAX;

                if (fsm->fragments == 1u) {
                    fsm->t_first_fall_min_us = f_min;
                    fsm->t_first_fall_max_us = f_max;
                }
                fsm->t_last_fall_min_us = f_min;
                fsm->t_last_fall_max_us = f_max;
                fsm->last_fall_group_lo = (uint16_t)g_k;
                fsm->quiet_run_active   = true;
                fsm->quiet_start_group  = g_k;
                fsm->state              = DSHOT_ADC_QUIET_WAIT;
            }
            break;
        }

        case DSHOT_ADC_QUIET_WAIT: {
            const uint64_t dg_pulse = g_k - fsm->pulse_start_group;
            const uint64_t span_us  = us_per_group
                                    ? (dg_pulse * (uint64_t)us_per_group)
                                    : ((dg_pulse * 1000000ull) / (uint64_t)rate_hz);
            // An already-ended pass does not become a blockage merely because
            // its configured quiet confirmation extends past the pulse ceiling.
            if (span_us > (uint64_t)fsm->cfg.blocked_max_us &&
                (!fsm->quiet_run_active || v > fsm->thr_low)) {
                fsm->blocked_discarded++;
                adc_clear_candidate(fsm);
                adc_reset_drift(fsm);
                fsm->state             = DSHOT_ADC_BLOCKED_WAIT;
                fsm->quiet_run_active  = (v <= fsm->thr_low);
                fsm->quiet_start_group = g_k;
                break;
            }
            if (v >= fsm->thr_high) {
                // Seamlessly merge re-crossing back into the active pulse.
                const uint64_t low_u = (t_k_max > fsm->t_last_fall_min_us)
                                     ? (t_k_max - fsm->t_last_fall_min_us) : 0u;
                const uint32_t low32 = (low_u > UINT32_MAX) ? UINT32_MAX : (uint32_t)low_u;
                if (low32 > fsm->max_low_upper_us) fsm->max_low_upper_us = low32;
                if (fsm->fragments < UINT16_MAX) fsm->fragments++;
                if (v > fsm->pulse_peak) fsm->pulse_peak = v;
                if (v >= DETECT_SAT_CODE && fsm->pulse_sat_samples < UINT32_MAX) {
                    fsm->pulse_sat_samples++;
                }
                adc_start_segment(fsm, g_k, v, rate_hz);
                fsm->quiet_run_active = false;
                fsm->state            = DSHOT_ADC_IN_PULSE;
            } else if (v > fsm->thr_low) {
                // Deadband sample interrupts uninterrupted <= thr_low quiet confirmation.
                fsm->quiet_run_active = false;
            } else {
                if (!fsm->quiet_run_active) {
                    fsm->quiet_run_active  = true;
                    fsm->quiet_start_group = g_k;
                }
                const uint64_t dg_quiet = g_k - fsm->quiet_start_group;
                const uint64_t q_us     = us_per_group
                                        ? (dg_quiet * (uint64_t)us_per_group)
                                        : ((dg_quiet * 1000000ull) / (uint64_t)rate_hz);
                if (q_us >= (uint64_t)fsm->cfg.quiet_us) {
                    const uint32_t active_us = fsm->active_high_ns / 1000u;
                    if (active_us < fsm->cfg.min_transit_us) {
                        fsm->glitches_rejected++;
                        adc_clear_candidate(fsm);
                        adc_reset_drift(fsm);
                        fsm->state = DSHOT_ADC_IDLE;
                    } else {
                        fsm->seq++;
                        fsm->emitted_start_group = fsm->pulse_start_group;
                        if (ev_out) {
                            const uint64_t age_us = (t_k_max >= fsm->t_last_fall_max_us)
                                                  ? (t_k_max - fsm->t_last_fall_max_us) : 0u;
                            ev_out->seq                 = fsm->seq;
                            ev_out->t_first_fall_min_us = fsm->t_first_fall_min_us;
                            ev_out->t_first_fall_max_us = fsm->t_first_fall_max_us;
                            ev_out->t_last_fall_min_us  = fsm->t_last_fall_min_us;
                            ev_out->t_last_fall_max_us  = fsm->t_last_fall_max_us;
                            ev_out->t_last_fall_est_us  = fsm->fall_est_us;
                            ev_out->fall_uncertainty_us =
                                (fsm->t_last_fall_max_us >= fsm->t_last_fall_min_us)
                                ? (fsm->t_last_fall_max_us - fsm->t_last_fall_min_us) : 0u;
                            ev_out->t_ref_us            = t_k_max;
                            ev_out->age_us              = age_us;
                            ev_out->cmp_transit_us      = active_us;
                            ev_out->raw_ticks           = 0u; // no PIO observation on the ADC path
                            ev_out->max_low_upper_us    = fsm->max_low_upper_us;
                            ev_out->fragments           = fsm->fragments;
                            {
                                const uint16_t sat16 = (fsm->pulse_sat_samples >= 0xFFFEu)
                                                     ? 0xFFFEu : (uint16_t)fsm->pulse_sat_samples;
                                ev_out->adc_sat_samples = fsm->pulse_history_clean
                                                        ? sat16 : DETECT_SAT_COUNT_UNKNOWN;
                                if (fsm->pulse_sat_samples >= 2u) {
                                    ev_out->sat_history = (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED;
                                } else if (fsm->pulse_history_clean) {
                                    ev_out->sat_history = (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN;
                                } else {
                                    ev_out->sat_history = (uint8_t)DETECT_SAT_HIST_UNKNOWN;
                                }
                                ev_out->pre_edge_baseline_valid = 1u;
                                ev_out->pre_edge_baseline       = fsm->pulse_pre_edge_baseline;
                                ev_out->sat_ring_gen            = fsm->ring_gen;
                            }
                        }
                        adc_clear_candidate(fsm);
                        adc_reset_drift(fsm);
                        fsm->state          = DSHOT_ADC_IDLE;
                        fsm->v_prev         = v;
                        fsm->t_prev_min_us  = t_k_min;
                        fsm->t_prev_max_us  = t_k_max;
                        fsm->expected_group = g_k + 1u;
                        fsm->have_prev      = true;
                        if (consumed_out) *consumed_out = k + 1u;
                        return DSHOT_ADC_EMITTED;
                    }
                }
            }
            break;
        }

        case DSHOT_ADC_BLOCKED_WAIT:
            if (v <= fsm->thr_low) {
                if (!fsm->quiet_run_active) {
                    fsm->quiet_run_active  = true;
                    fsm->quiet_start_group = g_k;
                }
                const uint64_t dg_blk = g_k - fsm->quiet_start_group;
                const uint64_t q_us   = us_per_group
                                      ? (dg_blk * (uint64_t)us_per_group)
                                      : ((dg_blk * 1000000ull) / (uint64_t)rate_hz);
                if (q_us >= (uint64_t)fsm->cfg.quiet_us) {
                    adc_resync_idle(fsm);
                }
            } else {
                fsm->quiet_run_active = false;
            }
            break;
        }

        fsm->v_prev         = v;
        fsm->t_prev_min_us  = t_k_min;
        fsm->t_prev_max_us  = t_k_max;
        fsm->expected_group = g_k + 1u;
        fsm->have_prev      = true;
    }

    if (consumed_out) *consumed_out = count;
    return DSHOT_ADC_NONE;
}

// ---------------------------------------------------------------------------
// Snapshot-based ADC5 refinement
// ---------------------------------------------------------------------------

// V124-F6: Keep sample-offset conversion in full 64-bit width so 32-bit targets
// (RP2354B: sizeof(size_t) == 4) cannot silently truncate a multi-hour age_us
// modulo 2^32 into a fresh snapshot index.
static uint64_t us_to_samples_u64(uint64_t us, uint32_t rate_hz) {
    if (rate_hz == 0u) return 0u;
    if (us > UINT64_MAX / (uint64_t)rate_hz) return UINT64_MAX;
    return (us * (uint64_t)rate_hz) / 1000000u;
}

size_t detect_shot_needed_samples(uint32_t cmp_transit_us, uint16_t fragments,
                                  uint64_t age_us, uint32_t raw_rate_hz) {
    if (raw_rate_hz == 0u) return 0u;
    uint64_t n_span = us_to_samples_u64(cmp_transit_us, raw_rate_hz);
    if (n_span < 4u) n_span = 4u;
    uint64_t k_fall = us_to_samples_u64(age_us, raw_rate_hz);
    uint64_t guard  = (fragments > 1u) ? n_span : (n_span / 2u);
    uint64_t k_hi = 0u, base_k = 0u, total = 0u;
    if (!add_u64_checked(k_fall, n_span, &k_hi) ||
        !add_u64_checked(k_hi, guard, &k_hi) ||
        !add_u64_checked(k_hi, n_span, &base_k) ||
        !add_u64_checked(base_k, (uint64_t)BASELINE_SAMPLES_RAW + 16u, &total))
        return SIZE_MAX;
    return (total > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)total;
}

static uint32_t s_last_scan_ops;

uint32_t detect_shot_last_scan_ops(void) {
    return s_last_scan_ops;
}

static inline uint16_t read_ch5(const uint16_t *ch5, size_t idx, uint32_t *scan_ops) {
    (*scan_ops)++;
    return ch5[idx];
}

static inline uint16_t med3_u16(uint16_t a, uint16_t b, uint16_t c) {
    if (a > b) { uint16_t t = a; a = b; b = t; }
    if (b > c) { uint16_t t = b; b = c; c = t; }
    if (a > b) { uint16_t t = a; a = b; b = t; }
    return b;
}

// Smooth piecewise-linear flank membership weight in [0, 1]:
//   - Upper ramp: 0 at v >= pk_med - top_lo (flat peak cap / noise margin),
//     ramping linearly to 1 at v <= pk_med - top_hi.
//   - Lower ramp: 1 at v >= thr_625, ramping linearly to 0 over lo_ramp below thr_625.
static float flank_band_weight(uint16_t v, uint16_t pk_med,
                               uint16_t top_lo, uint16_t top_hi,
                               uint16_t thr_625, float lo_ramp) {
    float wu = 1.0f;
    if (v >= pk_med) {
        wu = 0.0f;
    } else {
        const uint16_t below_pk = (uint16_t)(pk_med - v);
        if (below_pk <= top_lo) {
            wu = 0.0f;
        } else if (below_pk < top_hi && top_hi > top_lo) {
            wu = (float)(below_pk - top_lo) / (float)(top_hi - top_lo);
        }
    }
    if (wu <= 0.0f) return 0.0f;

    float wl = 1.0f;
    if (v < thr_625) {
        const float below_lo = (float)(thr_625 - v);
        wl = (below_lo < lo_ramp && lo_ramp > 0.0f) ? (1.0f - below_lo / lo_ramp) : 0.0f;
    }
    return wu * wl;
}

// V138-F1: Scale-invariant smooth stride-flatness score across one flank
// (`dir < 0` for newer/falling flank [seg_lo .. pk_k-1]; `dir > 0` for
// older/rising flank [pk_k+1 .. seg_hi]). Over stride `d = max(3, round(0.06*span))`,
// each flank pair `(j, j + dir*d)` contributes `min(wb(j), wb(j_out)) * ws(drop)`
// where `ws` ramps linearly from 1 (flat/non-dropping) to 0 at `slope_ref`.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static float flank_flatness_score(const uint16_t *ch5, size_t seg_lo, size_t seg_hi,
                                  size_t pk_k, int dir, size_t stride,
                                  uint16_t pk_med, uint16_t top_lo, uint16_t top_hi,
                                  uint16_t thr_625, float lo_ramp, float slope_ref,
                                  uint32_t *scan_ops) {
    float score = 0.0f;
    if (dir < 0) {
        if (pk_k <= seg_lo + stride) return 0.0f;
        for (size_t j = pk_k - 1u; j >= seg_lo + stride; j--) {
            const uint16_t sj = read_ch5(ch5, j, scan_ops) & 0x0FFFu;
            const uint16_t so = read_ch5(ch5, j - stride, scan_ops) & 0x0FFFu;
            const float wj = flank_band_weight(sj, pk_med, top_lo, top_hi, thr_625, lo_ramp);
            const float wo = flank_band_weight(so, pk_med, top_lo, top_hi, thr_625, lo_ramp);
            const float wb = (wj < wo) ? wj : wo;
            if (wb <= 0.0f) continue;
            const float drop = (float)((int32_t)sj - (int32_t)so);
            float ws = 0.0f;
            if (drop <= 0.0f) {
                ws = 1.0f;
            } else if (drop < slope_ref && slope_ref > 0.0f) {
                ws = 1.0f - drop / slope_ref;
            }
            score += wb * ws;
        }
    } else {
        if (seg_hi <= pk_k + stride) return 0.0f;
        for (size_t j = pk_k + 1u; j + stride <= seg_hi; j++) {
            const uint16_t sj = read_ch5(ch5, j, scan_ops) & 0x0FFFu;
            const uint16_t so = read_ch5(ch5, j + stride, scan_ops) & 0x0FFFu;
            const float wj = flank_band_weight(sj, pk_med, top_lo, top_hi, thr_625, lo_ramp);
            const float wo = flank_band_weight(so, pk_med, top_lo, top_hi, thr_625, lo_ramp);
            const float wb = (wj < wo) ? wj : wo;
            if (wb <= 0.0f) continue;
            const float drop = (float)((int32_t)sj - (int32_t)so);
            float ws = 0.0f;
            if (drop <= 0.0f) {
                ws = 1.0f;
            } else if (drop < slope_ref && slope_ref > 0.0f) {
                ws = 1.0f - drop / slope_ref;
            }
            score += wb * ws;
        }
    }
    return score;
}

// Count samples in the measured L1..L2 band which have made no net descent
// beyond the observed noise. Piggybacks on the existing scans (no extra ADC
// reads); individual ties or small reversals are not themselves a failure.
typedef struct {
    uint16_t anchor;
    size_t   count, longest;
} clip_shelf_t;

static inline void clip_shelf_observe(clip_shelf_t *s, uint16_t v, uint16_t l1,
                                      uint16_t l2, uint16_t noise) {
    if (v < l1 || v > l2) {
        s->count = 0u;
    } else if (!s->count || (uint32_t)v + noise < s->anchor) {
        s->anchor = v;
        s->count = 1u;
    } else {
        if (++s->count > s->longest) s->longest = s->count;
    }
}

static inline bool clip_shelf_ok(size_t samples, float limb_width,
                                 uint16_t level_span, uint16_t noise) {
    if (samples <= 1u) return true;
    // For a Gaussian sampled between 4:1 levels with the required saturation
    // headroom, slope throughout the band is > 1/4 of its mean slope. Allow
    // the anchor deadband, endpoint noise and ADC quantization before vetoing
    // a prolonged shelf. The permitted run grows with slower/wider limbs.
    return (float)(samples - 1u) * (float)level_span <=
           4.0f * limb_width * (2.0f * (float)noise + 2.0f);
}

// Exact 64x64 -> 128-bit product for overflow-free rational compare (zero uldivmod).
static inline void mul_u64_u64(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo) {
    const uint64_t a0 = (uint32_t)a, a1 = a >> 32;
    const uint64_t b0 = (uint32_t)b, b1 = b >> 32;
    const uint64_t p00 = a0 * b0;
    const uint64_t p01 = a0 * b1;
    const uint64_t p10 = a1 * b0;
    const uint64_t p11 = a1 * b1;
    const uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    *lo = (p00 & 0xFFFFFFFFull) | (mid << 32);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

// Exact rational comparison p1/q1 > p2/q2 for positive p1,q1,p2,q2 without
// double or 64-bit overflow.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static bool rational_gt_i64(int64_t p1, int64_t q1, int64_t p2, int64_t q2) {
    uint64_t h1, l1, h2, l2;
    mul_u64_u64((uint64_t)p1, (uint64_t)q2, &h1, &l1);
    mul_u64_u64((uint64_t)p2, (uint64_t)q1, &h2, &l2);
    return (h1 != h2) ? (h1 > h2) : (l1 > l2);
}

// Hardware-VFP positive rational p/q -> float (q <= 4095^2 < 2^24 exact in float;
// p < 2^40 splits into two exact < 2^24 hardware vcvt.f32.u32 terms, bit-identical
// to (float)p with zero __aeabi_l2f library calls).
static inline float pq_to_f32(int64_t p, int64_t q) {
    const uint64_t up = (uint64_t)p;
    const float pf = (up < (1ull << 40))
                   ? ((float)(uint32_t)(up >> 16) * 65536.0f + (float)(uint32_t)(up & 0xFFFFu))
                   : ((float)(uint32_t)(up >> 32) * 4294967296.0f + (float)(uint32_t)up);
    return pf / (float)(uint32_t)q;
}

// Exact IEEE-754 binary32 outward ULP step for positive finite floats (single
// helper replaces out-of-line libm nextafterf calls & inlined boilerplate).
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static float f32_step_pos(float x, int32_t delta) {
    if (!isfinite(x)) return x;
    if (delta < 0 && x <= 0.0f) return x;
    if (delta > 0 && x < 0.0f) return x;
    uint32_t u;
    memcpy(&u, &x, sizeof u);
    if (delta < 0) {
        const uint32_t step = (uint32_t)(-delta);
        u = (u > step) ? (u - step) : 0u;
    } else {
        const uint32_t step = (uint32_t)delta;
        u = (u < 0x7F800000u - step) ? (u + step) : 0x7F800000u;
    }
    memcpy(&x, &u, sizeof x);
    return x;
}

typedef struct {
    size_t   idx;
    uint16_t num, den;
    bool     ok;
} flank_cross_t;

static inline void cross_first(flank_cross_t *c, size_t j, uint16_t prev_s,
                               uint16_t sj, uint16_t thr) {
    if (!c->ok && sj < thr) {
        c->idx = j;
        c->num = (prev_s > sj) ? (uint16_t)(thr - sj) : 0u;
        c->den = (prev_s > sj) ? (uint16_t)(prev_s - sj) : 1u;
        c->ok  = true;
    }
}

static inline void cross_outer(flank_cross_t *c, size_t j, uint16_t prev_s,
                               uint16_t sj, uint16_t thr) {
    if (prev_s >= thr && sj < thr) {
        c->idx = j;
        c->num = (prev_s > sj) ? (uint16_t)(thr - sj) : 0u;
        c->den = (prev_s > sj) ? (uint16_t)(prev_s - sj) : 1u;
        c->ok  = true;
    } else if (sj >= thr) {
        c->ok = false;
    }
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static float cross_to_f32(const flank_cross_t *c, int dir, size_t fallback) {
    if (!c->ok) return (float)fallback;
    const float frac = (float)c->num / (float)c->den;
    return (dir < 0) ? ((float)c->idx + frac) : ((float)c->idx - frac);
}

typedef struct {
    flank_cross_t c2_in, c2, c2_out;
    flank_cross_t cmid;
    flank_cross_t c1_in, c1, c1_out;
    size_t        shelf_longest;
} clip_flank_res_t;

typedef struct {
    uint16_t thr_l1, thr_l1_lo, thr_l1_hi;
    uint16_t thr_lmid;
    uint16_t thr_l2, thr_l2_lo, thr_l2_hi;
    uint16_t flank_rev_tol, dip_tol;
} clip_flank_thr_t;

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void scan_clipped_flank(const uint16_t *ch5, size_t start_k, size_t end_k,
                               size_t seg_bound, int dir, uint16_t pk_v,
                               const clip_flank_thr_t *t, bool *unimodal,
                               uint32_t *scan_ops, clip_flank_res_t *out) {
    memset(out, 0, sizeof *out);
    out->c2_in.idx = out->c2.idx = out->cmid.idx = out->c1_in.idx = out->c1.idx = start_k;
    out->c2_out.idx = out->c1_out.idx = end_k;
    out->c2_in.den = out->c2.den = out->c2_out.den = out->cmid.den = 1u;
    out->c1_in.den = out->c1.den = out->c1_out.den = 1u;

    clip_shelf_t shelf = {0};
    uint16_t run_min = pk_v;
    uint16_t prev_s  = read_ch5(ch5, start_k, scan_ops) & 0x0FFFu;
    size_t j = start_k;
    while ((dir < 0) ? (j > end_k) : (j < end_k)) {
        j = (dir < 0) ? (j - 1u) : (j + 1u);
        const uint16_t sj = read_ch5(ch5, j, scan_ops) & 0x0FFFu;
        clip_shelf_observe(&shelf, sj, t->thr_l1, t->thr_l2, t->flank_rev_tol);
        if ((dir < 0) ? (j >= seg_bound) : (j <= seg_bound)) {
            if (sj < run_min) {
                run_min = sj;
            } else {
                const uint16_t tol = (sj >= t->thr_l1_lo && prev_s <= t->thr_l2_hi)
                                   ? t->flank_rev_tol : t->dip_tol;
                if ((uint32_t)sj > (uint32_t)run_min + (uint32_t)tol) *unimodal = false;
            }
        }
        cross_first(&out->c2_in,  j, prev_s, sj, t->thr_l2_hi);
        cross_first(&out->c2,     j, prev_s, sj, t->thr_l2);
        cross_outer(&out->c2_out, j, prev_s, sj, t->thr_l2_lo);
        cross_first(&out->cmid,   j, prev_s, sj, t->thr_lmid);
        cross_first(&out->c1_in,  j, prev_s, sj, t->thr_l1_hi);
        cross_first(&out->c1,     j, prev_s, sj, t->thr_l1);
        cross_outer(&out->c1_out, j, prev_s, sj, t->thr_l1_lo);
        prev_s = sj;
    }
    out->shelf_longest = shelf.longest;
}

typedef struct {
    flank_cross_t c75, c_in, c50, c_out, c25, c625;
} unclip_flank_res_t;

typedef struct {
    uint16_t thr_75, thr_hi, thr_50, thr_lo, thr_25, thr_625;
    uint16_t dip_tol;
} unclip_flank_thr_t;

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void scan_unclipped_flank(const uint16_t *ch5, size_t pk_k, size_t end_k,
                                 size_t seg_bound, int dir, uint16_t pk_v,
                                 const unclip_flank_thr_t *t, bool *unimodal,
                                 uint32_t *scan_ops, unclip_flank_res_t *out) {
    memset(out, 0, sizeof *out);
    out->c75.idx = out->c_in.idx = out->c50.idx = pk_k;
    out->c_out.idx = out->c25.idx = out->c625.idx = end_k;
    out->c75.den = out->c_in.den = out->c50.den = out->c_out.den = out->c25.den = out->c625.den = 1u;

    uint16_t run_min = pk_v;
    uint16_t prev_s  = pk_v;
    size_t j = pk_k;
    while ((dir < 0) ? (j > end_k) : (j < end_k)) {
        j = (dir < 0) ? (j - 1u) : (j + 1u);
        const uint16_t sj = read_ch5(ch5, j, scan_ops) & 0x0FFFu;
        if ((dir < 0) ? (j >= seg_bound) : (j <= seg_bound)) {
            if (sj < run_min) run_min = sj;
            else if ((uint32_t)sj > (uint32_t)run_min + (uint32_t)t->dip_tol) *unimodal = false;
        }
        cross_first(&out->c75,   j, prev_s, sj, t->thr_75);
        cross_first(&out->c_in,  j, prev_s, sj, t->thr_hi);
        cross_first(&out->c50,   j, prev_s, sj, t->thr_50);
        cross_outer(&out->c_out, j, prev_s, sj, t->thr_lo);
        cross_first(&out->c25,   j, prev_s, sj, t->thr_25);
        cross_first(&out->c625,  j, prev_s, sj, t->thr_625);
        prev_s = sj;
    }
}

// Exact comparisons of fractional sample crossings (idx + num/den or
// idx - num/den, den > 0) against wide uint64_t bounds without 24-bit float
// rounding of the 64-bit boundary.
static inline bool frac_add_lt_u64(size_t idx, uint16_t num, uint16_t den, uint64_t bound) {
    if ((uint64_t)idx >= bound) return false;
    const uint64_t gap = bound - (uint64_t)idx;
    if (gap > 0xFFFFu) return true;
    return (uint64_t)num < gap * (uint64_t)den;
}

static inline bool frac_add_gt_u64(size_t idx, uint16_t num, uint16_t den, uint64_t bound) {
    if ((uint64_t)idx > bound) return true;
    const uint64_t gap = bound - (uint64_t)idx;
    if (gap > 0xFFFFu) return false;
    return (uint64_t)num > gap * (uint64_t)den;
}

static inline bool frac_sub_lt_u64(size_t idx, uint16_t num, uint16_t den, uint64_t bound) {
    if ((uint64_t)idx < bound) return true;
    const uint64_t gap = (uint64_t)idx - bound;
    if (gap > 0xFFFFu) return false;
    return (uint64_t)num > gap * (uint64_t)den;
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static bool rational_width_pq(const flank_cross_t *r, const flank_cross_t *f,
                              int64_t *p_out, int64_t *q_out) {
    if (!r->ok || !f->ok || r->den == 0u || f->den == 0u || r->idx < f->idx) return false;
    const int64_t q = (int64_t)r->den * (int64_t)f->den;
    const int64_t p = ((int64_t)r->idx - (int64_t)f->idx) * q
                    - (int64_t)r->num * (int64_t)f->den
                    - (int64_t)f->num * (int64_t)r->den;
    if (p <= 0) return false;
    *p_out = p;
    *q_out = q;
    return true;
}

static uint16_t refine_interval(const detect_shot_snap_t *snap,
                                uint32_t cmp_transit_us,
                                uint16_t fragments,
                                uint64_t age_min_us,
                                uint64_t age_max_us,
                                float path_mm,
                                const detect_shot_event_t *ev,
                                detect_shot_refined_t *out) {
    s_last_scan_ops = 0u;
    if (!out) return DQ_NO_ADC;
    memset(out, 0, sizeof(*out));

    // V130-N2: Preserve DQ_CHATTER for multi-fragment passes even on DQ_NO_ADC.
    const uint16_t chatter_bit = (fragments > 1u) ? DQ_CHATTER : DQ_OK;

    if (!snap || !snap->ch5 || snap->len < 8u || snap->rate_hz == 0u ||
        snap->hw_err || snap->conv_err) {
        out->quality = (uint16_t)(chatter_bit | DQ_NO_ADC);
        return out->quality;
    }

    uint16_t q = chatter_bit;
    if (snap->lapped) q |= DQ_RING_LAPPED;

    if (age_min_us > age_max_us) {
        out->quality = (uint16_t)(q | DQ_NO_CROSSING);
        return out->quality;
    }

    const size_t   depth   = snap->len;
    const uint64_t depth64 = (uint64_t)depth;

    uint64_t n_span64 = us_to_samples_u64(cmp_transit_us, snap->rate_hz);
    if (n_span64 < 4u) n_span64 = 4u;

    const uint64_t k_fall_min64 = us_to_samples_u64(age_min_us, snap->rate_hz);
    const uint64_t k_fall_max64 = us_to_samples_u64(age_max_us, snap->rate_hz);
    const uint64_t guard64      = (fragments > 1u) ? n_span64 : (n_span64 / 2u);
    uint64_t base_n64 = (snap->decim >= 2u) ? (BASELINE_SAMPLES_RAW / snap->decim) : BASELINE_SAMPLES_RAW;
    if (base_n64 < 16u) base_n64 = 16u;

    uint64_t k_lo64     = (k_fall_min64 > guard64) ? (k_fall_min64 - guard64) : 0u;
    uint64_t k_hi64     = 0u;
    uint64_t base_k64   = 0u;
    uint64_t need_end64 = 0u;
    const bool overflow = !add_u64_checked(k_fall_max64, n_span64, &k_hi64)
                       || !add_u64_checked(k_hi64, guard64, &k_hi64)
                       || !add_u64_checked(k_hi64, n_span64, &base_k64)
                       || !add_u64_checked(base_k64, base_n64, &need_end64);

    // V124-F6 + V124-N4: Compare wide 64-bit offsets against depth64 BEFORE
    // narrowing to size_t, using exact half-open bound (base_k + base_n <= depth).
    // Option B slow-ball full-ring layout: when a slow low-threshold Schmitt
    // pulse (e.g. 4.2 m/s Bin 4, ~20 ms) fits with a full 256-sample pre-ball
    // baseline inside the guarded ARMED shot snapshot and only the
    // generous 2.5*n_span spacer exceeded depth, place baseline at the oldest
    // 256 samples [depth - base_n, depth) and require the excursion to return
    // below exc_floor strictly before base_k (otherwise DQ_WINDOW_CLIP).
    size_t k_lo = 0u, k_hi = 0u, base_k = 0u, base_n = 0u;
    bool   compact_full_ring = false;
    bool   use_pre_edge_base = false;
    uint64_t compact_need64 = 0u;
    const bool compact_ok = !overflow && depth64 >= DETECT_SHOT_COPY_MAX_GROUPS &&
                            k_lo64 < depth64 &&
                            add_u64_checked(k_fall_max64, n_span64, &compact_need64) &&
                            add_u64_checked(compact_need64, base_n64, &compact_need64) &&
                            compact_need64 <= depth64;
    if (overflow || need_end64 > depth64) {
        if (compact_ok) {
            compact_full_ring = true;
            base_n = (size_t)base_n64;
            base_k = depth - base_n;
            k_lo   = (size_t)k_lo64;
            k_hi   = (base_k > 0u) ? (base_k - 1u) : 0u;
            if (k_lo > k_hi) k_lo = k_hi;
        } else {
            q |= DQ_WINDOW_CLIP;
            // If even the search window start lies past the snapshot (stale event),
            // fail closed instead of inspecting clamped tail samples.
            if (overflow || k_lo64 >= depth64) {
                out->quality = (uint16_t)(q | DQ_NO_CROSSING);
                return out->quality;
            }
            k_lo   = (size_t)k_lo64;
            k_hi   = (k_hi64 >= depth64) ? (depth - 1u) : (size_t)k_hi64;
            if (k_lo > k_hi) k_lo = k_hi;
            if (ev && ev->pre_edge_baseline_valid) {
                // 1.82: Use the pre-rise quiet baseline latched by the ADC FSM
                // instead of sampling tail words sitting inside the slow bump.
                use_pre_edge_base = true;
            } else {
                base_k = k_hi;
                base_n = (depth > k_hi + 1u) ? (depth - k_hi - 1u) : 1u;
                if (base_n > BASELINE_SAMPLES_RAW) base_n = BASELINE_SAMPLES_RAW;
            }
        }
    } else {
        k_lo   = (size_t)k_lo64;
        k_hi   = (size_t)k_hi64;
        base_k = (size_t)base_k64;
        base_n = (size_t)base_n64;
    }

    // V139-N1 + V140-N1: Exact snap->ch5[] read counter published on EVERY exit path.
    uint32_t scan_ops  = 0u;
    uint16_t baseline  = 0u;
    uint16_t base_span = 0u;

    if (use_pre_edge_base) {
        baseline = (ev->pre_edge_baseline <= 4095u) ? ev->pre_edge_baseline : 4095u;
    } else {
        // Defense-in-depth against callers passing raw ring words with bit 15
        // (ADC conversion error / unwritten poison) set without setting conv_err.
        // Track empirical baseline spread (base_max - base_min) for the noise-floor
        // unimodality tolerance below (V134-F1).
        uint32_t sum      = 0u;
        uint16_t base_min = 0x0FFFu;
        uint16_t base_max = 0u;
        for (size_t i = 0; i < base_n && (base_k + i) < depth; i++) {
            const uint16_t raw = read_ch5(snap->ch5, base_k + i, &scan_ops);
            if (raw & 0x8000u) {
                s_last_scan_ops = scan_ops;
                out->quality = (uint16_t)(chatter_bit | DQ_NO_ADC);
                return out->quality;
            }
            const uint16_t v = raw & 0x0FFFu;
            sum += (uint32_t)v;
            if (v < base_min) base_min = v;
            if (v > base_max) base_max = v;
        }
        size_t actual_base_n = (base_k + base_n <= depth) ? base_n : (depth - base_k);
        baseline  = (uint16_t)(sum / (actual_base_n ? actual_base_n : 1u));
        base_span = (actual_base_n > 0u && base_max >= base_min)
                  ? (uint16_t)(base_max - base_min) : 0u;
        if (compact_full_ring && ev && ev->pre_edge_baseline_valid) {
            const uint16_t pre_base = (ev->pre_edge_baseline <= 4095u)
                                    ? ev->pre_edge_baseline : 4095u;
            // Beyond 25 ms even a bright pulse can lift the tail mean by
            // less than 16 codes. Require agreement within the quiet-block
            // tolerance there, retaining the normal compact margin otherwise.
            const unsigned margin = cmp_transit_us > 25000u ? 2u : 16u;
            if (baseline > pre_base + margin) {
                q |= DQ_WINDOW_CLIP;
                compact_full_ring = false;
                baseline  = pre_base;
                base_span = 0u;
                k_hi = (k_hi64 >= depth64) ? (depth - 1u) : (size_t)k_hi64;
                if (k_lo > k_hi) k_lo = k_hi;
            }
        }
    }

    // V131-F3 + V132-F2: Separate search padding [k_lo, k_hi] from identity /
    // acceptance, and evaluate every candidate excursion above baseline
    // INDEPENDENTLY of the global maximum peak. A taller nearby bump must never
    // raise the half-height threshold and hide a valid competing excursion.
    // Option B: 0.40 * n_span on the older side accommodates low-threshold
    // Schmitt triggers (thr_low = 90 codes = 2-3% of bright peaks, where 50%
    // crossing sits up to ~0.32 * n_span older than the falling thr_low edge)
    // while keeping newer-side decoy rejection (0.20 * n_span) unchanged.
    const uint64_t fall_tol_lo64 = (n_span64 / 5u > 4u) ? (n_span64 / 5u) : 4u;
    const uint64_t fall_tol_hi64 = (fragments > 1u)
                                 ? ((n_span64 / 2u > 4u) ? (n_span64 / 2u) : 4u)
                                 : (((n_span64 * 2u) / 5u > 4u) ? ((n_span64 * 2u) / 5u) : 4u);
    const uint64_t fall_lo64     = (k_fall_min64 > fall_tol_lo64)
                                 ? (k_fall_min64 - fall_tol_lo64) : 0u;
    uint64_t       fall_hi64     = 0u;
    if (!add_u64_checked(k_fall_max64, fall_tol_hi64, &fall_hi64)) {
        s_last_scan_ops = scan_ops;
        out->quality = (uint16_t)(q | DQ_NO_CROSSING);
        return out->quality;
    }

    // Defense-in-depth: fail closed if any sample in [k_lo, k_hi] has bit 15
    // (ADC conversion-error / unwritten-ring poison) set. Also count saturated
    // samples across [k_lo, k_hi] so DQ_SATURATED and adc_sat_samples are
    // reported even if heavy clipping prevents a valid crossing.
    uint16_t win_window_sat = 0u;
    for (size_t k = k_lo; k <= k_hi; k++) {
        const uint16_t raw = read_ch5(snap->ch5, k, &scan_ops);
        if (raw & 0x8000u) {
            s_last_scan_ops = scan_ops;
            memset(out, 0, sizeof(*out));
            out->quality = (uint16_t)(chatter_bit | DQ_NO_ADC);
            return out->quality;
        }
        if ((raw & 0x0FFFu) >= DETECT_SAT_CODE) win_window_sat++;
    }
    if (win_window_sat >= 2u) q |= DQ_SATURATED;
    // Reaching this point (not merely having a snapshot) proves the rail
    // scan ran. Bad timestamps can reject the event before a single read.
    out->sat_history = (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN;
    out->adc_baseline    = baseline;
    out->adc_sat_samples = win_window_sat;

    // V131-F3..V140-F2 + V140-N1: Strictly O(N) connected-excursion unimodality,
    // observed crossing-uncertainty bracketing (ZERO unobserved j == 0 reflection),
    // and smooth flank-flatness detector (total snap->ch5[] reads <= 6 * N):
    //   1. Partition [k_lo, k_hi] into disjoint maximal connected excursions
    //      [seg_lo, seg_hi] above the noise floor (baseline + exc_margin), computing
    //      both raw peak `pk_v` and 3-sample median peak `pk_med` in one pass.
    //   2. Compute crossing thresholds from robust median peak `h_med = pk_med - baseline`,
    //      and require ALL FOUR crossings (`f_in`, `f_out`, `r_in`, `r_out`) for bounds across
    //      `[thr_lo, thr_hi]` (`thr_eps = max(base_span/2 + 4, h_med/256)`) to be
    //      OBSERVED inside the snapshot. Export `[adc_transit_lo_ns, adc_transit_hi_ns]`
    //      and `[speed_lo_mps, speed_hi_mps]` into shot.c plan selection (V140-F1).
    //   3. Also enforce symmetric unimodality (`dip_tol`), tight quartile/tail proportions,
    //      width-spread cap (`0.08*w_inner + 1.5`), and smooth stride-flatness.
    const uint16_t exc_margin = (base_span > 8u)
                              ? ((base_span < 32u) ? base_span : 32u) : 8u;
    const uint16_t exc_floor  = (baseline <= (uint16_t)(4095u - exc_margin))
                              ? (uint16_t)(baseline + exc_margin) : 4095u;
    const uint16_t dip_tol    = ((uint32_t)base_span * 2u > 16u)
                              ? (((uint32_t)base_span * 2u < 64u)
                                 ? (uint16_t)(base_span * 2u) : 64u)
                              : 16u;
    const uint16_t top_lo     = ((uint32_t)base_span + 4u > 20u)
                              ? (((uint32_t)base_span + 4u < 40u)
                                 ? (uint16_t)(base_span + 4u) : 40u)
                              : 20u;
    const uint16_t top_hi     = (uint16_t)(top_lo + 6u);
    const uint16_t slope_floor = (base_span > 16u) ? base_span : 16u;

    uint32_t eligible_count  = 0u;
    bool     ambiguous       = false;
    uint16_t rej_mask        = 0u;
    uint16_t max_scan_peak   = 0u;
    bool     win_clipped     = false;
    uint16_t win_peak        = 0u;
    size_t   win_peak_k      = k_lo;
    size_t   win_seg_hi      = k_lo;
    uint16_t win_sat         = 0u;
    uint16_t win_sat_span    = 0u;
    float    win_sat_mid_f   = 0.0f;
    float    win_rise_f      = 0.0f;
    float    win_fall_f      = 0.0f;
    float    win_span_f      = 0.0f;
    size_t   win_rise_idx    = k_lo;
    uint16_t win_rise_num    = 0u;
    uint16_t win_rise_den    = 1u;
    int64_t  win_p50         = 0, win_q50  = 1;
    int64_t  win_pin         = 0, win_qin  = 1;
    int64_t  win_pout        = 0, win_qout = 1;

    size_t k = k_lo;
    while (k <= k_hi) {
        const uint16_t s0 = read_ch5(snap->ch5, k, &scan_ops) & 0x0FFFu;
        if (s0 <= exc_floor) {
            k++;
            continue;
        }

        const size_t seg_lo = k;
        size_t   pk_k       = k;
        uint16_t pk_v       = s0;
        uint16_t pk_med     = 0u;
        uint16_t prev2      = s0;
        uint16_t prev1      = s0;
        size_t   seg_len    = 1u;
        uint16_t seg_sat    = (s0 >= DETECT_SAT_CODE) ? 1u : 0u;
        size_t   sat_lo     = k;
        size_t   sat_hi     = k;
        bool     have_sat   = (s0 >= DETECT_SAT_CODE);
        bool     sat_dipped = false;
        bool     sat_broken = false;
        k++;
        while (k <= k_hi) {
            const uint16_t sk = read_ch5(snap->ch5, k, &scan_ops) & 0x0FFFu;
            if (sk <= exc_floor) break;
            if (sk > pk_v) {
                pk_v = sk;
                pk_k = k;
            }
            if (seg_len >= 2u) {
                const uint16_t m3 = med3_u16(prev2, prev1, sk);
                if (m3 > pk_med) pk_med = m3;
            }
            prev2 = prev1;
            prev1 = sk;
            seg_len++;
            if (sk >= DETECT_SAT_CODE) {
                if (!have_sat) {
                    sat_lo   = k;
                    have_sat = true;
                } else if (sat_dipped) {
                    sat_broken = true;
                }
                sat_hi = k;
                seg_sat++;
            } else if (have_sat &&
                       (uint32_t)sk + (uint32_t)dip_tol < (uint32_t)DETECT_SAT_CODE) {
                sat_dipped = true;
            }
            k++;
        }
        const size_t seg_hi = k - 1u;
        if (k <= k_hi) k++; // already inspected snap->ch5[k] <= exc_floor
        if (seg_len < 3u) pk_med = pk_v;
        if (pk_v > max_scan_peak) max_scan_peak = pk_v;

        const uint16_t h_med = (pk_med > baseline) ? (uint16_t)(pk_med - baseline) : 0u;
        if (h_med < dip_tol) continue;

        // Option B (1.67): Clipped-flank 4:1 Gaussian FWHM recovery whenever an
        // excursion saturates (>= 2 samples >= DETECT_SAT_CODE). Uses two intact
        // unclipped flank levels L1 and L2 = 4 * L1:
        //   FWHM = sqrt((w1^2 - w2^2) / 2)
        // Retain DQ_SATURATED. The crossing brackets below check the quality
        // of the diagnostic fit; they do not bound an unobserved peak.
        if (seg_sat >= 2u) {
            static const uint16_t k_clip_l1[3] = { 800u, 600u, 400u };
            uint16_t l1_delta = 0u, l2_delta = 0u, eps1 = 0u, eps2 = 0u;
            for (size_t li = 0u; li < 3u; li++) {
                const uint16_t cand_l1 = k_clip_l1[li];
                const uint16_t cand_l2 = (uint16_t)(cand_l1 * 4u);
                const uint16_t ce_b    = (uint16_t)(base_span / 2u + 4u);
                const uint16_t ce1_h   = (uint16_t)(cand_l1 / 128u);
                const uint16_t ce2_h   = (uint16_t)(cand_l2 / 128u);
                const uint16_t ce1     = (ce_b > ce1_h) ? ce_b : ce1_h;
                const uint16_t ce2     = (ce_b > ce2_h) ? ce_b : ce2_h;
                if ((uint32_t)baseline + (uint32_t)cand_l2 + (uint32_t)ce2 <=
                        (uint32_t)(DETECT_SAT_CODE - 192u) &&
                    (uint32_t)cand_l1 > (uint32_t)exc_margin + (uint32_t)ce1 + 16u) {
                    l1_delta = cand_l1;
                    l2_delta = cand_l2;
                    eps1     = ce1;
                    eps2     = ce2;
                    break;
                }
            }
            if (l1_delta == 0u) {
                // Insufficient headroom below DETECT_SAT_CODE: if excursion falls
                // inside the feasible fall band, mark ambiguous so we fail closed.
                if ((uint64_t)seg_lo <= fall_hi64 && (uint64_t)sat_lo >= fall_lo64) {
                    eligible_count++;
                    ambiguous = true;
                    rej_mask |= DETECT_REJ_WIDTHS_FAIL;
                }
                continue;
            }

            const uint16_t thr_l1    = (uint16_t)(baseline + l1_delta);
            const uint16_t thr_l2    = (uint16_t)(baseline + l2_delta);
            // Scale limb reversal tolerance to empirical baseline peak-to-peak
            // noise (0 on noiseless waves, capped at 24 codes) so genuine limb
            // reversals fail closed while real 125 ksps slow clipped balls with
            // normal +/-2..4 code SAR noise do not suffer 100% false rejection.
            const uint16_t flank_rev_tol = (base_span < 24u) ? base_span : 24u;
            const clip_flank_thr_t ct = {
                .thr_l1        = thr_l1,
                .thr_l1_lo     = (uint16_t)(thr_l1 - eps1),
                .thr_l1_hi     = (uint16_t)(thr_l1 + eps1),
                .thr_lmid      = (uint16_t)(baseline + l1_delta * 2u),
                .thr_l2        = thr_l2,
                .thr_l2_lo     = (uint16_t)(thr_l2 - eps2),
                .thr_l2_hi     = (uint16_t)(thr_l2 + eps2),
                .flank_rev_tol = flank_rev_tol,
                .dip_tol       = dip_tol,
            };

            bool unimodal = !sat_broken;

            // Newer-side (falling flank) scan: sat_lo down to fall_scan_lo.
            const size_t fall_scan_lo = (seg_lo > k_lo) ? (seg_lo - 1u) : k_lo;
            clip_flank_res_t cf;
            scan_clipped_flank(snap->ch5, sat_lo, fall_scan_lo, seg_lo, -1,
                               pk_v, &ct, &unimodal, &scan_ops, &cf);

            if (!cf.c1.ok ||
                frac_add_lt_u64(cf.c1.idx, cf.c1.num, cf.c1.den, fall_lo64) ||
                frac_add_gt_u64(cf.c1.idx, cf.c1.num, cf.c1.den, fall_hi64)) {
                continue;
            }

            // Older-side (rising flank) scan: sat_hi up to rise_scan_hi.
            const size_t rise_scan_hi = (seg_hi < k_hi) ? (seg_hi + 1u) : k_hi;
            clip_flank_res_t cr;
            scan_clipped_flank(snap->ch5, sat_hi, rise_scan_hi, seg_hi, +1,
                               pk_v, &ct, &unimodal, &scan_ops, &cr);

            const float f2_f   = cross_to_f32(&cf.c2,   -1, sat_lo);
            const float fmid_f = cross_to_f32(&cf.cmid, -1, sat_lo);
            const float f1_f   = cross_to_f32(&cf.c1,   -1, sat_lo);
            const float r2_f   = cross_to_f32(&cr.c2,   +1, sat_hi);
            const float rmid_f = cross_to_f32(&cr.cmid, +1, sat_hi);
            const float r1_f   = cross_to_f32(&cr.c1,   +1, sat_hi);

            eligible_count++;
            int64_t p1 = 0, q1 = 1, p1_in = 0, q1_in = 1, p1_out = 0, q1_out = 1;
            int64_t p2 = 0, q2 = 1, p2_in = 0, q2_in = 1, p2_out = 0, q2_out = 1;
            int64_t pmid = 0, qmid = 1;
            const bool c_ok =
                unimodal &&
                (f1_f < fmid_f) && (fmid_f < f2_f) && (r2_f < rmid_f) && (rmid_f < r1_f) &&
                ((f2_f - f1_f) >= 2.0f) && ((r1_f - r2_f) >= 2.0f) &&
                clip_shelf_ok(cf.shelf_longest, f2_f - f1_f, (uint16_t)(l2_delta - l1_delta), flank_rev_tol) &&
                clip_shelf_ok(cr.shelf_longest, r1_f - r2_f, (uint16_t)(l2_delta - l1_delta), flank_rev_tol) &&
                rational_width_pq(&cr.c1,     &cf.c1,     &p1,     &q1) &&
                rational_width_pq(&cr.c1_in,  &cf.c1_in,  &p1_in,  &q1_in) &&
                rational_width_pq(&cr.c1_out, &cf.c1_out, &p1_out, &q1_out) &&
                rational_width_pq(&cr.c2,     &cf.c2,     &p2,     &q2) &&
                rational_width_pq(&cr.c2_in,  &cf.c2_in,  &p2_in,  &q2_in) &&
                rational_width_pq(&cr.c2_out, &cf.c2_out, &p2_out, &q2_out) &&
                rational_width_pq(&cr.cmid,   &cf.cmid,   &pmid,   &qmid);

            float fwhm_f = 0.0f, fwhm_lo_f = 0.0f, fwhm_hi_f = 0.0f;
            const float sat_mid_f = 0.5f * ((float)sat_lo + (float)sat_hi);
            if (!c_ok) {
                ambiguous = true;
                rej_mask |= unimodal ? DETECT_REJ_WIDTHS_FAIL : DETECT_REJ_NOT_UNIMODAL;
            } else {
                if (rational_gt_i64(p1_in,  q1_in,  p1, q1)) { p1_in  = p1; q1_in  = q1; }
                if (rational_gt_i64(p1,     q1,     p1_out, q1_out)) { p1_out = p1; q1_out = q1; }
                if (rational_gt_i64(p2_in,  q2_in,  p2, q2)) { p2_in  = p2; q2_in  = q2; }
                if (rational_gt_i64(p2,     q2,     p2_out, q2_out)) { p2_out = p2; q2_out = q2; }

                const float w1_f    = pq_to_f32(p1, q1);
                const float w1_lo_f = f32_step_pos(pq_to_f32(p1_in,  q1_in),  -2);
                const float w1_hi_f = f32_step_pos(pq_to_f32(p1_out, q1_out), +2);
                const float w2_f    = pq_to_f32(p2, q2);
                const float w2_lo_f = f32_step_pos(pq_to_f32(p2_in,  q2_in),  -2);
                const float w2_hi_f = f32_step_pos(pq_to_f32(p2_out, q2_out), +2);
                const float wmid_f  = pq_to_f32(pmid, qmid);

                const float rad_nom = 0.5f * (w1_f * w1_f - w2_f * w2_f);
                const float rad_lo  = f32_step_pos(
                    0.5f * (f32_step_pos(w1_lo_f * w1_lo_f, -1) - f32_step_pos(w2_hi_f * w2_hi_f, +1)),
                    -1);
                const float rad_hi  = f32_step_pos(
                    0.5f * (f32_step_pos(w1_hi_f * w1_hi_f, +1) - f32_step_pos(w2_lo_f * w2_lo_f, -1)),
                    +1);

                if (!(w1_lo_f > w2_hi_f) || !(rad_nom > 0.0f) || !(rad_lo > 0.0f) || !(rad_hi > 0.0f)) {
                    ambiguous = true;
                    rej_mask |= DETECT_REJ_WIDTHS_FAIL;
                } else {
                    fwhm_f    = sqrtf(rad_nom);
                    fwhm_lo_f = f32_step_pos(sqrtf(rad_lo), -1);
                    fwhm_hi_f = f32_step_pos(sqrtf(rad_hi), +1);
                    if (fwhm_lo_f > fwhm_f) fwhm_lo_f = fwhm_f;
                    if (fwhm_hi_f < fwhm_f) fwhm_hi_f = fwhm_f;

                    const float df         = f2_f - f1_f;
                    const float dr         = r1_f - r2_f;
                    const float mid1       = 0.5f * (r1_f + f1_f);
                    const float mid2       = 0.5f * (r2_f + f2_f);
                    const float delta_sq   = w1_f * w1_f - w2_f * w2_f;
                    const float exp_mid_sq = 0.5f * (w1_f * w1_f + w2_f * w2_f);
                    const float wmid_sq    = wmid_f * wmid_f;

                    if (!isfinite(fwhm_f) || !isfinite(fwhm_lo_f) || !isfinite(fwhm_hi_f) ||
                        !(fwhm_lo_f > 0.0f) ||
                        df > 2.0f * dr + 2.0f || dr > 2.0f * df + 2.0f ||
                        // Board 5 seq 28: normalized midpoint residual 0.0534;
                        // a symmetric clipped linear ramp can exceed 0.15.
                        fabsf(wmid_sq - exp_mid_sq) > 0.08f * delta_sq ||
                        fabsf(mid1 - mid2) > 0.15f * fwhm_f + 2.0f ||
                        fabsf(mid1 - sat_mid_f) > 0.25f * w2_f + 2.0f ||
                        (fwhm_hi_f - fwhm_lo_f) > 0.12f * fwhm_lo_f + 2.0f) {
                        ambiguous = true;
                        rej_mask |= DETECT_REJ_WIDTHS_FAIL;
                    }
                }
            }

            win_clipped   = true;
            win_peak      = pk_v;
            win_peak_k    = (sat_lo + sat_hi) / 2u;
            win_seg_hi    = seg_hi;
            win_sat       = seg_sat;
            win_sat_span  = (uint16_t)(sat_hi - sat_lo + 1u);
            win_sat_mid_f = sat_mid_f;
            win_rise_f    = r1_f;
            win_fall_f    = f1_f;
            win_span_f    = fwhm_f;
            win_rise_idx  = cr.c1.idx;
            win_rise_num  = cr.c1.num;
            win_rise_den  = cr.c1.den;
            continue;
        }

        const uint16_t h_raw = (pk_v > baseline) ? (uint16_t)(pk_v - baseline) : h_med;

        // V139-F1 + V140-F1 + V140-F2 + V142-F1: Derive crossing thresholds from robust
        // median peak `pk_med`, and bracket half-height crossing uncertainty across
        // `[thr_lo, thr_hi]` storing exact integer-index + rational fractions `(idx, num, den)`
        // so widths are 100% translation-invariant with zero pre-subtraction float rounding.
        const uint16_t thr_75      = (uint16_t)(baseline + ((uint32_t)h_med * 3u) / 4u);
        const uint16_t thr_50      = (uint16_t)(baseline + (uint32_t)h_med / 2u);
        const uint16_t thr_25      = (uint16_t)(baseline + (uint32_t)h_med / 4u);
        const uint16_t thr_625     = (uint16_t)(baseline + (uint32_t)h_med / 16u);
        const uint16_t thr_50_raw  = (uint16_t)(baseline + (uint32_t)h_raw / 2u);
        const uint16_t thr_eps_b   = (uint16_t)(base_span / 2u + 4u);
        const uint16_t thr_eps_h   = (uint16_t)((uint32_t)h_med / 256u);
        const uint16_t thr_eps     = (thr_eps_b > thr_eps_h) ? thr_eps_b : thr_eps_h;
        const uint16_t t50_min     = (thr_50 < thr_50_raw) ? thr_50 : thr_50_raw;
        const uint16_t t50_max     = (thr_50 > thr_50_raw) ? thr_50 : thr_50_raw;
        const uint16_t thr_lo      = (t50_min > (uint16_t)(exc_floor + thr_eps))
                                   ? (uint16_t)(t50_min - thr_eps) : exc_floor;
        const uint16_t thr_hi      = ((uint32_t)t50_max + (uint32_t)thr_eps < (uint32_t)pk_v)
                                   ? (uint16_t)(t50_max + thr_eps) : pk_v;
        const float    lo_ramp     = ((float)h_med / 32.0f > 8.0f) ? ((float)h_med / 32.0f) : 8.0f;
        const unclip_flank_thr_t ut = {
            .thr_75  = thr_75,
            .thr_hi  = thr_hi,
            .thr_50  = thr_50,
            .thr_lo  = thr_lo,
            .thr_25  = thr_25,
            .thr_625 = thr_625,
            .dip_tol = dip_tol,
        };

        bool unimodal = true;

        // Newer-side (falling edge) scan: pk_k down to fall_scan_lo.
        const size_t fall_scan_lo = (seg_lo > k_lo) ? (seg_lo - 1u) : k_lo;
        unclip_flank_res_t uf;
        scan_unclipped_flank(snap->ch5, pk_k, fall_scan_lo, seg_lo, -1,
                             pk_v, &ut, &unimodal, &scan_ops, &uf);
        // V140-F2: NEVER extrapolate an unobserved outer crossing (c_out.ok == false)
        // at j == 0; if ch5[0] has not crossed below thr_lo, treat as incomplete!

        // Only inspect the older side if this excursion's falling half-height
        // crossing lies in the feasible fall band [fall_lo64, fall_hi64].
        if (!uf.c50.ok ||
            frac_add_lt_u64(uf.c50.idx, uf.c50.num, uf.c50.den, fall_lo64) ||
            frac_add_gt_u64(uf.c50.idx, uf.c50.num, uf.c50.den, fall_hi64)) {
            continue;
        }

        // Older-side (rising edge) scan: pk_k up to rise_scan_hi.
        const size_t rise_scan_hi = (seg_hi < k_hi) ? (seg_hi + 1u) : k_hi;
        unclip_flank_res_t ur;
        scan_unclipped_flank(snap->ch5, pk_k, rise_scan_hi, seg_hi, +1,
                             pk_v, &ut, &unimodal, &scan_ops, &ur);

        const float f75  = cross_to_f32(&uf.c75,  -1, pk_k);
        const float f50  = cross_to_f32(&uf.c50,  -1, pk_k);
        const float f25  = cross_to_f32(&uf.c25,  -1, fall_scan_lo);
        const float f625 = cross_to_f32(&uf.c625, -1, fall_scan_lo);
        const float r75  = cross_to_f32(&ur.c75,  +1, pk_k);
        const float r50  = cross_to_f32(&ur.c50,  +1, pk_k);
        const float r25  = cross_to_f32(&ur.c25,  +1, rise_scan_hi);
        const float r625 = cross_to_f32(&ur.c625, +1, rise_scan_hi);

        eligible_count++;
        int64_t p50 = 0, q50 = 1, pin = 0, qin = 1, pout = 0, qout = 1;
        // The oldest retained sample may bracket 50% but not thr_lo. For
        // an already window-clipped ADC event, keep the measured FWHM only.
        // Test the observed spread up to r50; never extrapolate an outer
        // crossing or export bounds/speed. Still require the newer outer
        // crossing (V140-F2) and both nominal crossings.
        const bool partial_rise = !ur.c_out.ok && ur.c_out.idx == depth - 1u &&
                                  (q & DQ_WINDOW_CLIP) && ev && ev->pre_edge_baseline_valid;
        const bool widths_ok =
            unimodal &&
            rational_width_pq(&ur.c50,   &uf.c50,   &p50,  &q50) &&
            rational_width_pq(&ur.c_in,  &uf.c_in,  &pin,  &qin) &&
            rational_width_pq(partial_rise ? &ur.c50 : &ur.c_out, &uf.c_out, &pout, &qout);
        if (!widths_ok) {
            ambiguous = true;
            rej_mask |= unimodal ? DETECT_REJ_WIDTHS_FAIL : DETECT_REJ_NOT_UNIMODAL;
        } else {
            // Exact rational containment: pin/qin <= p50/q50 <= pout/qout
            if (rational_gt_i64(pin, qin, p50, q50))   { pin = p50; qin = q50; }
            if (rational_gt_i64(p50, q50, pout, qout)) { pout = p50; qout = q50; }
            const float  span     = pq_to_f32(p50, q50);
            const float  w_in_f   = pq_to_f32(pin, qin);
            const float  w_out_f  = pq_to_f32(pout, qout);
            const float  w_spread = (w_out_f > w_in_f) ? (w_out_f - w_in_f) : 0.0f;
            const float  w_lim    = 0.08f * w_in_f + 1.5f;
            const float  q_lim    = 0.35f * span + 3.0f;
            const float  tail_lim = 0.85f * span + 2.0f;
            const float  flat_lim = 0.16f * span + 3.0f;
            const size_t stride   = (0.06f * span + 0.5f > 3.0f)
                                  ? (size_t)(0.06f * span + 0.5f) : 3u;
            const float slope_scale = 0.60f * (float)h_med * ((float)stride / span);
            const float slope_ref   = (slope_scale > (float)slope_floor)
                                    ? slope_scale : (float)slope_floor;
            const float f_flat = flank_flatness_score(
                snap->ch5, seg_lo, seg_hi, pk_k, -1, stride,
                pk_med, top_lo, top_hi, thr_625, lo_ramp, slope_ref, &scan_ops);
            const float r_flat = flank_flatness_score(
                snap->ch5, seg_lo, seg_hi, pk_k, +1, stride,
                pk_med, top_lo, top_hi, thr_625, lo_ramp, slope_ref, &scan_ops);
            uint16_t shape_rej = 0u;
            if ((f75 - f50) > q_lim || (f50 - f25) > q_lim ||
                (r50 - r75) > q_lim || (r25 - r50) > q_lim) shape_rej |= DETECT_REJ_Q_LIM;
            if ((f50 - f625) > tail_lim || (r625 - r50) > tail_lim) shape_rej |= DETECT_REJ_TAIL_LIM;
            if (w_spread > w_lim)  shape_rej |= DETECT_REJ_W_SPREAD;
            if (f_flat > flat_lim) shape_rej |= DETECT_REJ_F_FLAT;
            if (r_flat > flat_lim) shape_rej |= DETECT_REJ_R_FLAT;
            if (shape_rej != 0u) {
                ambiguous = true;
                rej_mask |= shape_rej;
            }
        }
        win_clipped = false;
        win_peak   = pk_v;
        win_peak_k = pk_k;
        win_seg_hi = seg_hi;
        win_sat    = seg_sat;
        win_sat_span = 0u;
        win_rise_f = r50;
        win_fall_f = f50;
        win_rise_idx = ur.c50.idx;
        win_rise_num = ur.c50.num;
        win_rise_den = ur.c50.den;
        win_p50    = p50;  win_q50  = q50;
        win_pin    = pin;  win_qin  = qin;
        win_pout   = pout; win_qout = partial_rise ? 0 : qout;
    }
    s_last_scan_ops = scan_ops;

    const uint16_t scan_peak_dev = (max_scan_peak > baseline)
                                 ? (uint16_t)(max_scan_peak - baseline) : 0u;
    const bool sat_unclip = ((q & DQ_SATURATED) != 0u) && !win_clipped;

    // A clipped search window cannot be certified by the 50% width of a
    // different, unclipped excursion. Keep SATURATED and use fallback.
    if (eligible_count != 1u || ambiguous || sat_unclip) {
        if (eligible_count == 0u) rej_mask |= DETECT_REJ_ELIG_ZERO;
        if (eligible_count > 1u)  rej_mask |= DETECT_REJ_ELIG_MULTI;
        if (sat_unclip)           rej_mask |= DETECT_REJ_SAT_UNCLIP;
        goto reject_no_crossing;
    }

    if (compact_full_ring && win_seg_hi >= k_hi) {
        q |= DQ_WINDOW_CLIP;
    }

    if (win_sat >= 2u) q |= DQ_SATURATED;
    out->adc_peak        = (win_peak > baseline) ? (uint16_t)(win_peak - baseline) : 0u;
    out->adc_sat_samples = win_sat;

    // V132-F2: Fix index-direction check (in newest-first indices, k_fall_max64
    // is the EARLIEST possible falling edge t_last_fall_min_us, and k_fall_min64
    // is the LATEST possible falling edge t_last_fall_max_us). For a single-
    // fragment pass, the rising crossing must precede the earliest possible
    // falling edge (win_rise_d >= k_fall_max64); for multi-fragment passes it
    // must precede at least the latest possible falling edge (win_rise_d >=
    // k_fall_min64) and its own falling edge.
    const uint64_t rise_bound64 = (fragments == 1u) ? k_fall_max64 : k_fall_min64;
    if (frac_sub_lt_u64(win_rise_idx, win_rise_num, win_rise_den, rise_bound64) ||
        (!win_clipped && (win_p50 <= 0 || win_pin <= 0 || win_pout <= 0))) {
        rej_mask |= DETECT_REJ_RISE_BOUND;
        goto reject_no_crossing;
    }

    // 2^32 is exact in IEEE-754 float; every float < 2^32 is <= 2^32 - 256 <= UINT32_MAX.
    const float u32_cap_f     = 4294967296.0f;
    const float ns_per_sample = 1.0e9f / (float)snap->rate_hz;
    const float span_samples  = win_clipped ? win_span_f : pq_to_f32(win_p50, win_q50);
    const float transit_ns_f  = span_samples * ns_per_sample;
    if (!(transit_ns_f > 0.0f) || !isfinite(transit_ns_f)) {
        rej_mask |= DETECT_REJ_SPAN_BOUND;
        goto reject_no_crossing;
    }
    out->adc_transit_ns = (transit_ns_f >= u32_cap_f)
                        ? UINT32_MAX : (uint32_t)(transit_ns_f + 0.5f);
    const float mid     = (win_rise_f + win_fall_f) * 0.5f;
    const float mid_ref = win_clipped ? win_sat_mid_f : (float)win_peak_k;
    out->adc_asym_q8    = (int16_t)(((mid - mid_ref) / span_samples) * 256.0f);
    if (win_clipped && win_sat_span > 0u) {
        const float clip_q8_f = ((float)win_sat_span / span_samples) * 256.0f;
        if (!isfinite(clip_q8_f) || clip_q8_f <= 0.0f) {
            out->adc_clip_frac_q8 = 0u;
        } else if (clip_q8_f >= (float)UINT16_MAX) {
            out->adc_clip_frac_q8 = UINT16_MAX;
        } else {
            uint32_t rounded = (uint32_t)(clip_q8_f + 0.5f);
            if (rounded == 0u) rounded = 1u;
            out->adc_clip_frac_q8 = (uint16_t)rounded;
        }
    }
    out->quality = q;
    const uint16_t disqualifying =
        (uint16_t)(DQ_NO_CROSSING | DQ_WINDOW_CLIP | DQ_RING_LAPPED | DQ_NO_ADC);
    if (q & DQ_SATURATED) {
        // Identical railed samples can hide different half-height crossings.
        // Report the nominal Gaussian 4:1 estimate only. All four planning
        // endpoints stay zero (unavailable), never a fitted confidence range.
        if (path_mm > 0.0f && isfinite(path_mm) && out->adc_transit_ns > 0u && !(q & disqualifying)) {
            const float nominal = (path_mm * 1.0e6f) / transit_ns_f;
            if (isfinite(nominal) && nominal > 0.0f) {
                out->speed_mps = nominal;
                out->speed_valid = true; // diagnostic value present for Protocol 5
            }
        }
        return out->quality;
    }

    if (!win_qout) return out->quality; // clipped diagnostic only, no outer bracket

    // V141-F2 + V142-F1 + 1.78: Only the observed, unclipped half-height crossings
    // yield a planning interval. Round outward in VFP float through every step
    // (2 ULPs on pq_to_f32 covers both p conversion and division).
    const int32_t ns_ulps  = (snap->rate_hz > 0xFFFFFFu) ? 2 : 1;
    const float ns_lo      = f32_step_pos(ns_per_sample, -ns_ulps);
    const float ns_hi      = f32_step_pos(ns_per_sample, +ns_ulps);
    const float w_in_lo_f  = f32_step_pos(pq_to_f32(win_pin,  win_qin),  -2);
    const float w_out_hi_f = f32_step_pos(pq_to_f32(win_pout, win_qout), +2);
    const float t_lo_ns_f  = f32_step_pos(w_in_lo_f * ns_lo, -1);
    const float t_hi_ns_f  = f32_step_pos(w_out_hi_f * ns_hi, +1);
    const float lo_fl      = floorf(t_lo_ns_f);
    const float hi_ce      = ceilf(t_hi_ns_f);
    out->adc_transit_lo_ns = (lo_fl >= u32_cap_f)
                           ? UINT32_MAX : ((lo_fl < 1.0f) ? 1u : (uint32_t)lo_fl);
    out->adc_transit_hi_ns = (hi_ce >= u32_cap_f)
                           ? UINT32_MAX : (uint32_t)hi_ce;
    if (out->adc_transit_lo_ns > out->adc_transit_ns) out->adc_transit_lo_ns = out->adc_transit_ns;
    if (out->adc_transit_hi_ns < out->adc_transit_ns) out->adc_transit_hi_ns = out->adc_transit_ns;

    if (path_mm > 0.0f && isfinite(path_mm) &&
        out->adc_transit_ns > 0u && out->adc_transit_lo_ns > 0u && out->adc_transit_hi_ns > 0u &&
        transit_ns_f > 0.0f && t_lo_ns_f > 0.0f && t_hi_ns_f > 0.0f &&
        (q & disqualifying) == 0u) {
        const float path_um    = path_mm * 1.0e6f;
        const float path_um_lo = f32_step_pos(path_um, -1);
        const float path_um_hi = f32_step_pos(path_um, +1);
        const float v_nom_f    = path_um / transit_ns_f;
        const float t_hi_u32_f = f32_step_pos((float)out->adc_transit_hi_ns, +1);
        const float t_lo_u32_f = f32_step_pos((float)out->adc_transit_lo_ns, -1);
        const float t_hi_f     = (t_hi_ns_f > t_hi_u32_f) ? t_hi_ns_f : t_hi_u32_f;
        const float t_lo_f     = (t_lo_ns_f < t_lo_u32_f) ? t_lo_ns_f : t_lo_u32_f;
        float       v_lo_f     = f32_step_pos(path_um_lo / t_hi_f, -1);
        float       v_hi_f     = f32_step_pos(path_um_hi / t_lo_f, +1);
        if (isfinite(v_nom_f) && v_nom_f > 0.0f && isfinite(v_lo_f) && v_lo_f > 0.0f &&
            isfinite(v_hi_f) && v_hi_f > 0.0f) {
            if (v_lo_f > v_nom_f) v_lo_f = v_nom_f;
            if (v_hi_f < v_nom_f) v_hi_f = v_nom_f;
            out->speed_mps    = v_nom_f;
            out->speed_lo_mps = v_lo_f;
            out->speed_hi_mps = v_hi_f;
            out->speed_valid  = true;
        }
    }
    return out->quality;

reject_no_crossing:
    out->refine_reject_mask = rej_mask;
    out->reject_peak_dev    = scan_peak_dev;
    out->quality = (uint16_t)(q | DQ_NO_CROSSING);
    return out->quality;
}

static void finalize_sat_history(const detect_shot_event_t *ev, detect_shot_refined_t *out) {
    if (!out) return;
    if (out->quality & DQ_RING_LAPPED) {
        // The rejected DMA copy is not an event witness, even if its
        // overwritten words look clipped. Only the streaming event can
        // retain a positive observation here.
        out->quality &= (uint16_t)~DQ_SATURATED;
        out->adc_sat_samples = 0u;
    }
    const bool snap_sat  = (out->quality & DQ_SATURATED) != 0u;
    const bool snap_loss = (out->quality & (DQ_WINDOW_CLIP | DQ_RING_LAPPED | DQ_NO_ADC)) != 0u;
    const bool ev_clipped = ev && ev->sat_history == (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED;
    const bool ev_clean   = ev && ev->sat_history == (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN;

    if (snap_sat || ev_clipped) {
        out->quality     |= DQ_SATURATED;
        out->sat_history  = (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED;
        if (ev && ev->adc_sat_samples != DETECT_SAT_COUNT_UNKNOWN &&
            ev->adc_sat_samples > out->adc_sat_samples) {
            out->adc_sat_samples = ev->adc_sat_samples;
        }
        if (ev_clipped && !snap_sat) {
            // Event clipped outside the retained snapshot window: revoke any
            // unclipped half-height speed/bounds derived from a truncated flank.
            out->speed_valid       = false;
            out->speed_mps         = 0.0f;
            out->speed_lo_mps      = 0.0f;
            out->speed_hi_mps      = 0.0f;
            out->adc_transit_lo_ns = 0u;
            out->adc_transit_hi_ns = 0u;
        }
        return;
    }

    if (!snap_loss && (ev_clean || out->sat_history == (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN)) {
        out->sat_history = (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN;
        if (ev_clean && ev->adc_sat_samples != DETECT_SAT_COUNT_UNKNOWN &&
            ev->adc_sat_samples > out->adc_sat_samples) {
            out->adc_sat_samples = ev->adc_sat_samples;
        }
        return;
    }

    // Snapshot lost/clipped history (DQ_WINDOW_CLIP | DQ_RING_LAPPED | DQ_NO_ADC):
    // only an unbroken streaming event witness (ev_clean) can certify KNOWN_CLEAN
    // across DQ_WINDOW_CLIP; otherwise saturation history is strictly UNKNOWN.
    if (ev_clean && (out->quality & (DQ_RING_LAPPED | DQ_NO_ADC)) == 0u) {
        out->sat_history = (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN;
        if (ev->adc_sat_samples != DETECT_SAT_COUNT_UNKNOWN) {
            out->adc_sat_samples = ev->adc_sat_samples;
        }
    } else {
        out->sat_history = (uint8_t)DETECT_SAT_HIST_UNKNOWN;
    }
}

uint16_t detect_shot_refine(const detect_shot_snap_t *snap,
                            uint32_t cmp_transit_us,
                            uint16_t fragments,
                            uint64_t age_us,
                            float path_mm,
                            detect_shot_refined_t *out) {
    (void)refine_interval(snap, cmp_transit_us, fragments, age_us, age_us, path_mm, NULL, out);
    finalize_sat_history(NULL, out);
    return out ? out->quality : DQ_NO_ADC;
}

uint16_t detect_shot_refine_event(const detect_shot_snap_t *snap,
                                  const detect_shot_event_t *ev,
                                  float path_mm,
                                  detect_shot_refined_t *out) {
    s_last_scan_ops = 0u;
    if (!out) return DQ_NO_ADC;
    memset(out, 0, sizeof(*out));
    if (!ev) {
        out->quality     = DQ_NO_ADC;
        out->sat_history = (uint8_t)DETECT_SAT_HIST_UNKNOWN;
        return out->quality;
    }

    const uint16_t chatter_bit = (ev->fragments > 1u) ? DQ_CHATTER : DQ_OK;
    if (!snap || !snap->ch5 || snap->len < 8u || snap->rate_hz == 0u ||
        snap->hw_err || snap->conv_err) {
        out->quality = (uint16_t)(chatter_bit | DQ_NO_ADC);
        finalize_sat_history(ev, out);
        return out->quality;
    }

    const uint16_t base_q = (uint16_t)(chatter_bit | (snap->lapped ? DQ_RING_LAPPED : 0u));

    // V130-F6 + V131-F3: Require consistent event/snapshot timestamps and bind
    // to the feasible fall interval against the conservative [t_newest_min_us,
    // t_newest_max_us] ch5[0] time range (falling back to t_snap_us for callers
    // that only populate t_snap_us).
    const uint64_t t_new_min = (snap->t_newest_max_us > 0u) ? snap->t_newest_min_us : snap->t_snap_us;
    const uint64_t t_new_max = (snap->t_newest_max_us > 0u) ? snap->t_newest_max_us : snap->t_snap_us;

    if (ev->t_last_fall_min_us > ev->t_last_fall_max_us ||
        t_new_min > t_new_max ||
        t_new_max < ev->t_last_fall_min_us) {
        out->quality = (uint16_t)(base_q | DQ_NO_CROSSING);
        finalize_sat_history(ev, out);
        return out->quality;
    }

    const uint64_t age_min_us = (t_new_min > ev->t_last_fall_max_us)
                              ? (t_new_min - ev->t_last_fall_max_us) : 0u;
    const uint64_t age_max_us = t_new_max - ev->t_last_fall_min_us;
    const uint64_t uncert_us  = age_max_us - age_min_us;

    // Reject overly wide fall uncertainty (e.g. delayed FIFO drain) where a
    // decoy waveform inside the interval could be mis-associated with the pass.
    const uint64_t cmp_us        = (ev->cmp_transit_us >= 1u) ? (uint64_t)ev->cmp_transit_us : 1u;
    const uint64_t max_uncert_us = (ev->fragments > 1u) ? cmp_us : (cmp_us / 2u);
    if (uncert_us > max_uncert_us) {
        out->quality = (uint16_t)(base_q | DQ_NO_CROSSING);
        finalize_sat_history(ev, out);
        return out->quality;
    }

    (void)refine_interval(snap, ev->cmp_transit_us, ev->fragments,
                          age_min_us, age_max_us, path_mm, ev, out);
    finalize_sat_history(ev, out);
    return out->quality;
}

static uint32_t isqrt_u64(uint64_t n) {
    uint64_t bit = 1ull << 62;
    while (bit > n) bit >>= 2;
    uint64_t res = 0u;
    while (bit != 0u) {
        if (n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)res;
}

#if defined(__GNUC__) && !defined(__clang__)
#define DETECT_SIZE_OPT __attribute__((optimize("Os")))
#else
#define DETECT_SIZE_OPT
#endif

DETECT_SIZE_OPT bool detect_shot_refine_mic_ex(const detect_shot_snap_t *snap,
                               int64_t ref_age_us,
                               uint16_t min_thresh,
                               detect_shot_mic_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->conv_err = snap && snap->conv_err;
    if (min_thresh < DETECT_MIC_ONSET_THRESH_MIN_LO ||
        min_thresh > DETECT_MIC_ONSET_THRESH_MIN_HI) {
        return false;
    }
    if (!snap || !snap->ch7 || snap->mic_len == 0u || snap->mic_len > DETECT_SHOT_SNAP_MAX_SAMPLES ||
        snap->rate_hz == 0u || snap->hw_err || snap->lapped) {
        return false;
    }

    const size_t n = snap->mic_len;
    bool conv_err  = snap->conv_err;

    // Inspect the oldest prefix first (newest-first array -> highest indices).
    // If the prefix is genuinely quiet (<= DETECT_MIC_QUIET_P2P_MAX codes p2p),
    // its mean is the exact quiet DC bias and we only need ONE full pass!
    // Otherwise (impact audio already active at the oldest end), fall back to
    // the AC-centered whole-window mean in a second pass.
    size_t prefix_n = (n <= DETECT_MIC_PREFIX_MIN_SAMPLES) ? n : (n / 8u);
    if (n >= DETECT_MIC_PREFIX_MIN_SAMPLES && prefix_n < DETECT_MIC_PREFIX_MIN_SAMPLES) {
        prefix_n = DETECT_MIC_PREFIX_MIN_SAMPLES;
    }
    if (prefix_n > DETECT_MIC_PREFIX_MAX_SAMPLES) {
        prefix_n = DETECT_MIC_PREFIX_MAX_SAMPLES;
    }
    const size_t pre_start = n - prefix_n;

    uint32_t pre_sum = 0u;
    size_t   pre_n   = 0u;
    uint16_t pre_min = 0x0FFFu;
    uint16_t pre_max = 0u;
    for (size_t k = n; k-- > pre_start; ) {
        const uint16_t raw = snap->ch7[k];
        if (raw & 0x8000u) {
            conv_err = true;
            continue;
        }
        const uint16_t v = raw & 0x0FFFu;
        pre_sum += (uint32_t)v;
        pre_n++;
        if (v < pre_min) pre_min = v;
        if (v > pre_max) pre_max = v;
    }

    uint16_t baseline     = 0u;
    uint16_t onset_thresh = min_thresh;
    if (pre_n >= 8u && pre_max >= pre_min &&
        (uint16_t)(pre_max - pre_min) <= DETECT_MIC_QUIET_P2P_MAX) {
        baseline = (uint16_t)((pre_sum + (uint32_t)(pre_n / 2u)) / (uint32_t)pre_n);
        const uint32_t adapt_thr = (uint32_t)(pre_max - pre_min) * 2u;
        onset_thresh = (adapt_thr > min_thresh)
                     ? (uint16_t)adapt_thr : min_thresh;
    } else {
        uint64_t win_sum = 0u;
        size_t   win_n   = 0u;
        for (size_t k = 0u; k < n; k++) {
            const uint16_t raw = snap->ch7[k];
            if (raw & 0x8000u) {
                conv_err = true;
                continue;
            }
            win_sum += (uint64_t)(raw & 0x0FFFu);
            win_n++;
        }
        if (win_n == 0u) {
            out->conv_err = conv_err;
            return false;
        }
        baseline = (uint16_t)((win_sum + (uint64_t)(win_n / 2u)) / (uint64_t)win_n);
    }

    // Chronological oldest-to-newest scan (k = n - 1 down to 0) for peak_dev,
    // exact integer sum-of-squares, and first onset crossing >= onset_thresh.
    uint16_t peak_dev    = 0u;
    uint64_t sum_sq      = 0u;
    size_t   valid_n     = 0u;
    bool     saw_excursion = false;
    bool     clipped     = false;
    size_t   onset_k     = n;
    for (size_t k = n; k-- > 0u; ) {
        const uint16_t raw = snap->ch7[k];
        if (raw & 0x8000u) {
            conv_err = true;
            continue;
        }
        const uint16_t v   = raw & 0x0FFFu;
        if (v == 0u || v == 4095u) clipped = true;
        const uint16_t dev = (v >= baseline) ? (uint16_t)(v - baseline)
                                             : (uint16_t)(baseline - v);
        if (dev > peak_dev) peak_dev = dev;
        sum_sq += (uint32_t)dev * (uint32_t)dev;
        valid_n++;
        if (!saw_excursion && dev >= onset_thresh) {
            saw_excursion = true;
            // Already active at the first valid word: the onset may predate
            // this capture. A later oscillation is not evidence of its start.
            if (valid_n > 1u) onset_k = k;
        }
    }

    if (valid_n == 0u) {
        out->conv_err = conv_err;
        return false;
    }

    // round(16*sqrt(S/n)) = (floor(sqrt(floor(1024*S/n))) + 1)/2.
    // Do not round the mean square first: that loses half-Q4-step decisions.
    // 1024 * 4096 * 4095^2 < 2^47. Only one division, outside the sample loop.
    const uint64_t ms_x1024 = (1024ull * sum_sq) / valid_n;
    const uint32_t rms_q4 = (isqrt_u64(ms_x1024) + 1u) / 2u;

    out->valid        = true;
    out->conv_err     = conv_err;
    out->clipped      = clipped;
    out->baseline     = baseline;
    out->peak_dev     = peak_dev;
    out->rms_x16      = (uint16_t)rms_q4;
    out->onset_thresh = onset_thresh;
    out->samples      = (valid_n > UINT16_MAX) ? UINT16_MAX : (uint16_t)valid_n;

    if (onset_k < n) {
        const uint64_t rate = snap->rate_hz;
        const int64_t dt = (int64_t)(((uint64_t)onset_k * 1000000u + rate / 2u) / rate);
        // dt <= 4095e6 us even at 1 Hz. Compare before signed subtraction.
        out->onset_lead_us = ref_age_us < dt - INT32_MAX ? INT32_MAX :
                             ref_age_us > dt - INT32_MIN ? INT32_MIN : (int32_t)(dt - ref_age_us);
        out->onset_valid   = true;
    }
    return true;
}

bool detect_shot_refine_mic(const detect_shot_snap_t *snap,
                            int64_t ref_age_us,
                            detect_shot_mic_t *out) {
    return detect_shot_refine_mic_ex(snap, ref_age_us, DETECT_MIC_ONSET_THRESH_MIN, out);
}

// ---------------------------------------------------------------------------
// 1.72-B / 1.72-D: O(1)-state, O(1)-stack streaming ch7 mic onset tracker.
// ---------------------------------------------------------------------------

DETECT_SIZE_OPT bool detect_mic_cfg_valid(const detect_mic_cfg_t *cfg) {
    if (!cfg) return false;
    if (cfg->min_dev < DETECT_MIC_STREAM_MIN_DEV_MIN ||
        cfg->min_dev > DETECT_MIC_STREAM_MIN_DEV_MAX) return false;
    if (cfg->snr_mult < DETECT_MIC_STREAM_SNR_MIN ||
        cfg->snr_mult > DETECT_MIC_STREAM_SNR_MAX) return false;
    if (cfg->rise_max_us < DETECT_MIC_STREAM_RISE_MAX_MIN ||
        cfg->rise_max_us > DETECT_MIC_STREAM_RISE_MAX_MAX) return false;
    return true;
}

void detect_mic_cfg_default(detect_mic_cfg_t *cfg) {
    if (!cfg) return;
    cfg->min_dev     = DETECT_MIC_STREAM_MIN_DEV_DEFAULT;
    cfg->snr_mult    = DETECT_MIC_STREAM_SNR_DEFAULT;
    cfg->rise_max_us = DETECT_MIC_STREAM_RISE_MAX_DEFAULT;
}

static void mic_update_thresholds(detect_mic_tracker_t *tr) {
    // Round the configured SNR floor upward. A threshold beyond the ADC
    // range intentionally inhibits onsets; noisy input must not lower it.
    uint32_t snr_thr = ((uint32_t)tr->cfg.snr_mult * (uint32_t)tr->quiet_rms_q4 + 15u) / 16u;
    uint32_t tp = (snr_thr > (uint32_t)tr->cfg.min_dev) ? snr_thr : (uint32_t)tr->cfg.min_dev;
    if (tp < DETECT_MIC_STREAM_MIN_DEV_MIN) tp = DETECT_MIC_STREAM_MIN_DEV_MIN;
    if (tp > UINT16_MAX) tp = UINT16_MAX;
    tr->thr_peak = (uint16_t)tp;

    // Paired-guard invariant: 4 <= thr_pre <= thr_peak / 2 < thr_peak for all
    // admissible min_dev in [12, 2000], snr_mult in [3, 32], quiet_rms >= 0
    // (and >= 16 whenever thr_peak >= 64).
    uint32_t pre_a = tp / 4u;
    uint32_t pre_b = (3u * (uint32_t)tr->quiet_rms_q4 + 8u) / 16u;
    uint32_t pre   = (pre_a > pre_b) ? pre_a : pre_b;
    if (pre < 4u) pre = 4u;
    if (pre > tp / 2u) pre = tp / 2u;
    tr->thr_pre = (uint16_t)pre;
}

static void mic_reset_block(detect_mic_tracker_t *tr) {
    tr->blk_n      = 0u;
    tr->blk_min    = 4095u;
    tr->blk_max    = 0u;
    tr->blk_sum    = 0u;
    tr->blk_sum_sq = 0u;
}

DETECT_SIZE_OPT bool detect_mic_tracker_init(detect_mic_tracker_t *tr, const detect_mic_cfg_t *cfg) {
    if (!tr) return false;
    memset(tr, 0, sizeof(*tr));
    detect_mic_cfg_t c;
    if (cfg) {
        c = *cfg;
    } else {
        detect_mic_cfg_default(&c);
    }
    if (!detect_mic_cfg_valid(&c)) return false;

    tr->cfg         = c;
    tr->state       = (uint8_t)DMIC_IDLE;
    tr->dc_mean_q4  = (uint16_t)(2048u * 16u);
    tr->initialized = true;
    mic_reset_block(tr);
    mic_update_thresholds(tr);
    return true;
}

DETECT_SIZE_OPT void detect_mic_tracker_note_overrun(detect_mic_tracker_t *tr) {
    if (!tr || !tr->initialized) return;
    tr->state         = (uint8_t)DMIC_SYNC_QUIET;
    tr->quiet_run     = 0u;
    tr->have_expected = false;
    mic_reset_block(tr);
}

static uint16_t iir_shift_u16(uint16_t cur, uint16_t target, unsigned shift) {
    if (target == cur) return cur;
    if (target > cur) {
        uint32_t d = (uint32_t)(target - cur) >> shift;
        if (d == 0u) d = 1u;
        return (uint16_t)(cur + d);
    }
    uint32_t d = (uint32_t)(cur - target) >> shift;
    if (d == 0u) d = 1u;
    return (uint16_t)(cur - d);
}

DETECT_SIZE_OPT static void mic_finish_block(detect_mic_tracker_t *tr) {
    const uint64_t n      = (uint64_t)DETECT_MIC_STREAM_BLOCK_SAMPLES;
    const uint64_t sum    = (uint64_t)tr->blk_sum;
    const uint64_t lhs    = n * tr->blk_sum_sq;
    const uint64_t rhs    = sum * sum;
    const uint64_t var_nu = (lhs >= rhs) ? (lhs - rhs) : 0u;
    // 1024 * var = 1024 * var_nu / (256 * 256) = var_nu / 64.
    const uint32_t rms_q4 = (isqrt_u64(var_nu >> 6) + 1u) / 2u;
    const uint16_t rms16  = (rms_q4 > 65520u) ? 65520u : (uint16_t)rms_q4;
    const uint16_t dc_q4  = (uint16_t)((tr->blk_sum * 16u + (DETECT_MIC_STREAM_BLOCK_SAMPLES / 2u)) /
                                       DETECT_MIC_STREAM_BLOCK_SAMPLES);
    const uint16_t p2p    = (tr->blk_max >= tr->blk_min) ? (uint16_t)(tr->blk_max - tr->blk_min) : 0u;

    if (!tr->ready) {
        // Warmup accepts any non-impact block: quiet (p2p <= min_dev) OR steady
        // non-impulsive room noise (crest factor <= 4.0 and max_dev <= blk_thr)
        // so low min_dev (down to 12 codes) still calibrates cleanly in noisy
        // rooms while skipping active bangs during arming.
        const uint16_t blk_dc  = (uint16_t)((dc_q4 + 8u) / 16u);
        const uint16_t dev_hi  = (tr->blk_max >= blk_dc) ? (uint16_t)(tr->blk_max - blk_dc) : 0u;
        const uint16_t dev_lo  = (blk_dc >= tr->blk_min) ? (uint16_t)(blk_dc - tr->blk_min) : 0u;
        const uint16_t max_dev = (dev_hi >= dev_lo) ? dev_hi : dev_lo;
        const uint32_t snr_blk = ((uint32_t)tr->cfg.snr_mult * (uint32_t)rms16 + 15u) / 16u;
        const uint32_t blk_thr = (snr_blk > (uint32_t)tr->cfg.min_dev) ? snr_blk : (uint32_t)tr->cfg.min_dev;
        const bool steady_ok   = ((uint32_t)max_dev <= blk_thr) &&
                                 ((uint32_t)max_dev * 16u <= 4u * (uint32_t)rms16);
        const bool bias_ok     = (blk_dc >= DETECT_MIC_QUIET_BIAS_MIN &&
                                  blk_dc <= DETECT_MIC_QUIET_BIAS_MAX);
        if (bias_ok && (p2p <= tr->cfg.min_dev || steady_ok)) {
            if (tr->warmup_blocks == 0u) {
                tr->dc_mean_q4   = dc_q4;
                tr->quiet_rms_q4 = rms16;
            } else {
                tr->dc_mean_q4   = iir_shift_u16(tr->dc_mean_q4, dc_q4, 2u);
                tr->quiet_rms_q4 = iir_shift_u16(tr->quiet_rms_q4, rms16, 2u);
            }
            tr->warmup_blocks++;
            if (tr->warmup_blocks >= DETECT_MIC_STREAM_WARMUP_BLOCKS) {
                tr->ready = true;
            }
            mic_update_thresholds(tr);
        }
    } else if (tr->state == (uint8_t)DMIC_IDLE) {
        // Freeze baseline and quiet floor whenever the block is disturbed so
        // slow ramps or loud noise bursts never mask real transients.
        const uint16_t dc_cur  = (uint16_t)((tr->dc_mean_q4 + 8u) / 16u);
        const uint16_t blk_dc  = (uint16_t)((dc_q4 + 8u) / 16u);
        const uint16_t dc_diff = (blk_dc >= dc_cur) ? (uint16_t)(blk_dc - dc_cur)
                                                    : (uint16_t)(dc_cur - blk_dc);
        if ((uint32_t)p2p < 2u * (uint32_t)tr->thr_pre && dc_diff < tr->thr_pre) {
            tr->dc_mean_q4   = iir_shift_u16(tr->dc_mean_q4, dc_q4, 4u);
            tr->quiet_rms_q4 = iir_shift_u16(tr->quiet_rms_q4, rms16, 3u);
            mic_update_thresholds(tr);
        }
    }
    mic_reset_block(tr);
}

DETECT_SIZE_OPT bool detect_mic_tracker_feed_batch(detect_mic_tracker_t *tr,
                                   const uint16_t *raw_samples,
                                   size_t count,
                                   uint64_t first_group,
                                   uint64_t t_first_us,
                                   uint32_t rate_hz,
                                   detect_mic_onset_t *onset_out) {
    if (!tr || !tr->initialized || !raw_samples || count == 0u || rate_hz == 0u) {
        return false;
    }
    if (tr->have_expected && first_group != tr->expected_group) {
        detect_mic_tracker_note_overrun(tr);
    }

    bool emitted = false;
    for (size_t k = 0u; k < count; k++) {
        const uint64_t g_k = first_group + (uint64_t)k;
        const uint16_t raw = raw_samples[k];
        if (raw & 0x8000u) {
            tr->conv_err = true;
            detect_mic_tracker_note_overrun(tr);
            tr->expected_group = g_k + 1u;
            tr->have_expected  = true;
            continue;
        }
        const uint16_t v = raw & 0x0FFFu;

        // Accumulate 256-sample quiet stats block.
        tr->blk_sum    += (uint32_t)v;
        tr->blk_sum_sq += (uint64_t)v * (uint64_t)v;
        if (v < tr->blk_min) tr->blk_min = v;
        if (v > tr->blk_max) tr->blk_max = v;
        tr->blk_n++;

        if (tr->ready) {
            const uint16_t base = (uint16_t)((tr->dc_mean_q4 + 8u) / 16u);
            const uint16_t dev  = (v >= base) ? (uint16_t)(v - base) : (uint16_t)(base - v);
            if (dev > tr->max_dev) tr->max_dev = dev;
            const uint64_t t_k  = t_first_us + (((uint64_t)k * 1000000ull) / (uint64_t)rate_hz);

            switch ((detect_mic_state_t)tr->state) {
            case DMIC_SYNC_QUIET:
                if (dev < tr->thr_pre) tr->state = (uint8_t)DMIC_IDLE;
                break;
            case DMIC_IDLE:
                if (dev >= tr->thr_peak) {
                    // Instant sharp impact (0 us pre->peak rise).
                    tr->onsets++;
                    tr->last_peak_dev = dev;
                    tr->state         = (uint8_t)DMIC_COOLDOWN_QUIET;
                    tr->quiet_run     = 0u;
                    if (!emitted) {
                        emitted = true;
                        if (onset_out) {
                            onset_out->t_onset_us    = t_k;
                            onset_out->onset_group   = g_k;
                            onset_out->baseline      = base;
                            onset_out->peak_dev      = dev;
                            onset_out->quiet_rms_x16 = tr->quiet_rms_q4;
                            onset_out->thr_peak      = tr->thr_peak;
                            onset_out->rise_us       = 0u;
                            onset_out->clipped       = (v == 0u || v == 4095u);
                        }
                    }
                } else if (dev >= tr->thr_pre) {
                    tr->state            = (uint8_t)DMIC_RISING;
                    tr->rise_start_group = g_k;
                    tr->rise_start_us    = t_k;
                    tr->quiet_run        = 0u;
                }
                break;

            case DMIC_RISING: {
                const uint64_t rise_us = (g_k >= tr->rise_start_group)
                    ? (((g_k - tr->rise_start_group) * 1000000ull) / (uint64_t)rate_hz)
                    : (uint64_t)tr->cfg.rise_max_us + 1u;
                if (dev >= tr->thr_peak) {
                    if (rise_us <= (uint64_t)tr->cfg.rise_max_us) {
                        tr->onsets++;
                        tr->last_peak_dev = dev;
                        tr->state         = (uint8_t)DMIC_COOLDOWN_QUIET;
                        tr->quiet_run     = 0u;
                        if (!emitted) {
                            emitted = true;
                            if (onset_out) {
                                onset_out->t_onset_us    = tr->rise_start_us;
                                onset_out->onset_group   = tr->rise_start_group;
                                onset_out->baseline      = base;
                                onset_out->peak_dev      = dev;
                                onset_out->quiet_rms_x16 = tr->quiet_rms_q4;
                                onset_out->thr_peak      = tr->thr_peak;
                                onset_out->rise_us       = (uint16_t)rise_us;
                                onset_out->clipped       = (v == 0u || v == 4095u);
                            }
                        }
                    } else {
                        tr->slow_rejected++;
                        tr->state     = (uint8_t)DMIC_COOLDOWN_QUIET;
                        tr->quiet_run = 0u;
                    }
                } else if (rise_us > (uint64_t)tr->cfg.rise_max_us) {
                    tr->slow_rejected++;
                    tr->state     = (uint8_t)DMIC_COOLDOWN_QUIET;
                    tr->quiet_run = 0u;
                } else if (dev < tr->thr_pre) {
                    tr->quiet_run++;
                    if (tr->quiet_run >= DETECT_MIC_STREAM_QUIET_RESET_N) {
                        tr->state     = (uint8_t)DMIC_IDLE;
                        tr->quiet_run = 0u;
                    }
                } else {
                    tr->quiet_run = 0u;
                }
                break;
            }

            case DMIC_COOLDOWN_QUIET:
            default:
                if (emitted && onset_out) {
                    if (dev > onset_out->peak_dev) {
                        onset_out->peak_dev = dev;
                        tr->last_peak_dev   = dev;
                    }
                    if (v == 0u || v == 4095u) onset_out->clipped = true;
                }
                if (dev < tr->thr_pre) {
                    tr->quiet_run++;
                    if (tr->quiet_run >= DETECT_MIC_STREAM_COOLDOWN_N) {
                        tr->state     = (uint8_t)DMIC_IDLE;
                        tr->quiet_run = 0u;
                    }
                } else {
                    tr->quiet_run = 0u;
                }
                break;
            }
        }

        if (tr->blk_n >= DETECT_MIC_STREAM_BLOCK_SAMPLES) {
            mic_finish_block(tr);
        }

        tr->expected_group = g_k + 1u;
        tr->have_expected  = true;
    }
    return emitted;
}

// ---------------------------------------------------------------------------
// 1.83: Passive ~224 ms streaming O(1) causal STA/LTA + peak latch on ch7.
// ---------------------------------------------------------------------------

#define STALTA_SF_PEND_OVERRUN 0x10u
#define STALTA_WARMUP          4096u

// The ring retires every latch within 32768 groups, so unsigned 16-bit
// differences distinguish expired and future samples even across wrap.
_Static_assert(DETECT_MIC_STALTA_LOOKBACK_G <= 32768u, "STA/LTA history too short");

DETECT_SIZE_OPT void detect_mic_stalta_init(detect_mic_stalta_t *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

DETECT_SIZE_OPT void detect_mic_stalta_note_overrun(detect_mic_stalta_t *st) {
    if (!st) return;
    st->state_flags |= STALTA_SF_PEND_OVERRUN;
}

static bool stalta_step_sample(detect_mic_stalta_t *st,
                               uint16_t raw,
                               uint32_t g,
                               uint16_t *dc_out,
                               uint16_t *dev_out,
                               uint16_t *stalta_q8_out,
                               bool *clipped_out) {
    const uint8_t ep = (uint8_t)(g >> DETECT_MIC_STALTA_EPOCH_SHIFT);
    const uint8_t si = ep & (DETECT_MIC_STALTA_SLOTS - 1u);
    detect_mic_stalta_slot_t *sl = &st->slots[si];
    // Retire on the group clock even for a whole epoch of bit-15 errors.
    // A discontinuity spanning multiple epochs may skip a slot entirely.
    if (ep != st->epoch_lo) {
        if ((uint8_t)(ep - st->epoch_lo) >= DETECT_MIC_STALTA_SLOTS) {
            memset(st->slots, 0, sizeof(st->slots));
            st->state_flags &= STALTA_SF_PEND_OVERRUN;
            st->epoch_lo = ep;
        } else {
            do {
                st->epoch_lo++;
                memset(&st->slots[st->epoch_lo & (DETECT_MIC_STALTA_SLOTS - 1u)], 0, sizeof(*sl));
            } while (st->epoch_lo != ep);
        }
        if ((uint16_t)(g - st->clip_group_lo) >= 32768u)
            st->state_flags = (uint8_t)(st->state_flags & ~DETECT_MIC_STALTA_F_CLIPPED);
        if ((uint16_t)(g - st->overrun_group_lo) >= 32768u)
            st->state_flags = (uint8_t)(st->state_flags & ~DETECT_MIC_STALTA_F_OVERRUN);
    }
    if (st->state_flags & STALTA_SF_PEND_OVERRUN) {
        st->overrun_group_lo = (uint16_t)g;
        st->state_flags = (uint8_t)((st->state_flags & ~STALTA_SF_PEND_OVERRUN) |
                                     DETECT_MIC_STALTA_F_OVERRUN);
    }
    if (raw & 0x8000u) return false;
    const uint16_t s = raw & 0x0FFFu;

    if (st->warm_freeze == 0u) st->dc_q12 = (uint32_t)s << 12;

    const uint16_t dc     = (uint16_t)((st->dc_q12 + 2048u) >> 12);
    const uint16_t dev    = (s >= dc) ? (uint16_t)(s - dc) : (uint16_t)(dc - s);
    const uint32_t dev_q4 = (uint32_t)dev << 4;
    st->sta_q10 += dev_q4 - (st->sta_q10 >> 6);

    const bool warmed = (st->warm_freeze >= STALTA_WARMUP);
    uint16_t stalta_q8 = 0u;
    bool update_slow = true;
    if (!warmed) {
        st->lta_q16 += dev_q4;
        st->warm_freeze++;
    } else {
        const uint32_t lta_q10 = st->lta_q16 >> 6;
        const uint32_t denom   = (lta_q10 > 512u) ? lta_q10 : 512u;
        const uint32_t q8      = (st->sta_q10 << 8) / denom;
        stalta_q8 = (q8 > 65535u) ? 65535u : (uint16_t)q8;
        const bool high = (st->sta_q10 > (denom << 1));
        if (high && st->warm_freeze < STALTA_WARMUP + 4096u) {
            st->warm_freeze++;
            update_slow = false;
        } else {
            if (!high) st->warm_freeze = STALTA_WARMUP;
            st->lta_q16 += dev_q4 - (st->lta_q16 >> 12);
        }
    }
    if (update_slow) {
        st->dc_q12 = st->dc_q12 + (uint32_t)s - (st->dc_q12 >> 12);
    }

    const bool clipped = (s <= DETECT_MIC_STALTA_CLIP_LO || s >= DETECT_MIC_STALTA_CLIP_HI);
    if (clipped) {
        st->clip_group_lo = (uint16_t)g;
        st->state_flags |= DETECT_MIC_STALTA_F_CLIPPED;
    }
    if (dev >= sl->peak_dev) {
        sl->peak_dev = dev;
        sl->peak_group_lo = (uint16_t)g;
    }
    if (warmed && stalta_q8 > sl->max_stalta_q8) {
        sl->max_stalta_q8 = stalta_q8;
        sl->stalta_group_lo = (uint16_t)g;
    }
    if (dc_out)        *dc_out        = dc;
    if (dev_out)       *dev_out       = dev;
    if (stalta_q8_out) *stalta_q8_out = stalta_q8;
    if (clipped_out)   *clipped_out   = clipped;
    return true;
}

DETECT_SIZE_OPT void detect_mic_stalta_feed_batch(detect_mic_stalta_t *st,
                                                  const uint16_t *raw_samples,
                                                  size_t count,
                                                  uint64_t first_group) {
    if (!st || !raw_samples || count == 0u) return;

    const uint32_t g0 = (uint32_t)first_group;
    for (size_t k = 0u; k < count; k++) {
        (void)stalta_step_sample(st, raw_samples[k], g0 + (uint32_t)k, NULL, NULL, NULL, NULL);
    }
}

DETECT_SIZE_OPT bool detect_mic_stalta_live_cfg_valid(const detect_mic_stalta_live_cfg_t *cfg) {
    if (!cfg) return false;
    return cfg->thr_q8 >= DETECT_MIC_STALTA_THR_Q8_MIN &&
           cfg->thr_q8 <= DETECT_MIC_STALTA_THR_Q8_MAX &&
           cfg->min_dev >= DETECT_MIC_STALTA_MIN_DEV_MIN &&
           cfg->min_dev <= DETECT_MIC_STALTA_MIN_DEV_MAX;
}

DETECT_SIZE_OPT void detect_mic_stalta_live_cfg_default(detect_mic_stalta_live_cfg_t *cfg) {
    if (!cfg) return;
    cfg->thr_q8  = DETECT_MIC_STALTA_THR_Q8_DEFAULT;
    cfg->min_dev = DETECT_MIC_STALTA_MIN_DEV_DEFAULT;
}

DETECT_SIZE_OPT bool detect_mic_stalta_live_init(detect_mic_stalta_live_t *lv,
                                                 detect_mic_stalta_t *st,
                                                 const detect_mic_stalta_live_cfg_t *cfg) {
    if (!lv || !st) return false;
    detect_mic_stalta_live_cfg_t use;
    if (cfg) {
        if (!detect_mic_stalta_live_cfg_valid(cfg)) return false;
        use = *cfg;
    } else {
        detect_mic_stalta_live_cfg_default(&use);
    }
    memset(lv, 0, sizeof(*lv));
    lv->cfg         = use;
    lv->initialized = true;
    detect_mic_stalta_init(st);
    return true;
}

DETECT_SIZE_OPT void detect_mic_stalta_live_arm_sync(detect_mic_stalta_live_t *lv,
                                                     detect_mic_stalta_t *st) {
    if (lv && lv->initialized) {
        lv->quiet_n     = 0u;
        lv->quiet_sum_sq = 0u;
        lv->cur_peak    = 0u;
        lv->prev_peak   = 0u;
        lv->have_bucket = false;
        lv->sync_quiet  = true;
    }
    if (st) {
        // Clear pre-READY warmup epoch latches so arming transients do not pollute
        // post-trigger LINK_SHOT_FRAMES telemetry, while keeping warmed dc/lta intact.
        memset(st->slots, 0, sizeof(st->slots));
        st->state_flags = 0u;
        // Tracker warmup can finish in the middle of an impact. Do not carry
        // its fast envelope across the cursor discontinuity either.
        if (!lv) st->sta_q10 = 0u;
    }
}

DETECT_SIZE_OPT void detect_mic_stalta_live_note_overrun(detect_mic_stalta_live_t *lv,
                                                         detect_mic_stalta_t *st) {
    if (st) detect_mic_stalta_note_overrun(st);
    if (lv && lv->initialized) {
        lv->quiet_tail  = 0u;
        lv->quiet_n     = 0u;
        lv->quiet_sum_sq = 0u;
        lv->cur_peak    = 0u;
        lv->prev_peak   = 0u;
        lv->have_bucket = false;
        lv->sync_quiet  = true;
    }
}

DETECT_SIZE_OPT bool detect_mic_stalta_live_feed_batch(detect_mic_stalta_live_t *lv,
                                                       detect_mic_stalta_t *st,
                                                       const uint16_t *raw_samples,
                                                       size_t count,
                                                       uint64_t first_group,
                                                       uint64_t t_first_us,
                                                       uint32_t rate_hz,
                                                       detect_mic_onset_t *onset_out) {
    if (!lv || !st || !raw_samples || count == 0u || !lv->initialized || rate_hz == 0u) {
        return false;
    }

    bool emitted = false;
    for (size_t k = 0u; k < count; k++) {
        const uint64_t g64 = first_group + (uint64_t)k;
        uint16_t dc = 0u, dev = 0u, stalta_q8 = 0u;
        bool clipped = false;
        if (!stalta_step_sample(st, raw_samples[k], (uint32_t)g64,
                                &dc, &dev, &stalta_q8, &clipped)) {
            lv->conv_err = true;
            lv->quiet_tail = 0u;
            lv->quiet_n = 0u;
            lv->quiet_sum_sq = 0u;
            if (!onset_out) lv->ready = false;
            continue;
        }

        // 2-slot 64-sample (~0.512..1.024 ms) sliding peak so AC zero-crossings
        // mid-click do not mask a real putt transient as STA integrates past thr_q8.
        const uint32_t bkt = (uint32_t)(g64 >> 6);
        if (!lv->have_bucket) {
            lv->last_bucket = bkt;
            lv->cur_peak    = dev;
            lv->prev_peak   = 0u;
            lv->have_bucket = true;
        } else if (bkt != lv->last_bucket) {
            if (bkt == lv->last_bucket + 1u) {
                lv->prev_peak = lv->cur_peak;
                lv->cur_peak  = dev;
            } else {
                lv->prev_peak = 0u;
                lv->cur_peak  = dev;
            }
            lv->last_bucket = bkt;
        } else if (dev > lv->cur_peak) {
            lv->cur_peak = dev;
        }
        const uint16_t peak_1ms = (lv->cur_peak > lv->prev_peak) ? lv->cur_peak : lv->prev_peak;

        const bool bias_ok   = (dc >= DETECT_MIC_QUIET_BIAS_MIN && dc <= DETECT_MIC_QUIET_BIAS_MAX);
        const bool is_warmed = (st->warm_freeze >= STALTA_WARMUP);
        const bool is_quiet  = is_warmed && (st->warm_freeze == STALTA_WARMUP) &&
                               (stalta_q8 < lv->cfg.thr_q8) && (dev < lv->cfg.min_dev);

        // STA and LTA are mean absolute deviations, NOT the Q4 RMS reported
        // by `shot mic` and LINK_SHOT_MIC. For 256 samples sqrt(sum(dev^2))
        // is already RMS * 16. Even 256 * 4095^2 fits in uint32_t.
        if (bias_ok && is_quiet) {
            lv->quiet_sum_sq += (uint32_t)dev * dev;
            if (++lv->quiet_n == 256u) {
                lv->quiet_rms_x16 = (uint16_t)isqrt_u64(lv->quiet_sum_sq);
                lv->quiet_n = 0u;
                lv->quiet_sum_sq = 0u;
            }
        } else {
            lv->quiet_n = 0u;
            lv->quiet_sum_sq = 0u;
        }

        if (!onset_out || !lv->ready) {
            // Readiness is a condition at the arm boundary, not a latch
            // that survives subsequent noise in this batch or a pacing wait.
            if (!is_warmed) {
                if (bias_ok && dev < lv->cfg.min_dev) lv->warm_samples++;
                lv->quiet_tail = 0u;
            } else if (bias_ok && is_quiet) {
                if (lv->warm_samples < DETECT_MIC_STALTA_LIVE_WARMUP_N) lv->warm_samples++;
                if (lv->quiet_tail < DETECT_MIC_STALTA_LIVE_QUIET_TAIL_N) lv->quiet_tail++;
            } else {
                lv->quiet_tail = 0u;
            }
            lv->ready = lv->warm_samples >= DETECT_MIC_STALTA_LIVE_WARMUP_N &&
                        lv->quiet_tail >= DETECT_MIC_STALTA_LIVE_QUIET_TAIL_N;
            continue;
        }

        if (dev > lv->max_dev) lv->max_dev = dev;

        if (emitted) {
            if (dev > lv->last_peak_dev) lv->last_peak_dev = dev;
            if (onset_out) {
                if (dev > onset_out->peak_dev) onset_out->peak_dev = dev;
                if (clipped) onset_out->clipped = true;
            }
            continue;
        }

        if (lv->sync_quiet) {
            // A single AC zero crossing is not quiet if the adjoining peak
            // bucket is still loud enough to qualify the next ratio sample.
            if (bias_ok && is_quiet && peak_1ms < lv->cfg.min_dev) {
                lv->sync_quiet = false;
            }
            continue;
        }

        if (stalta_q8 >= lv->cfg.thr_q8 && peak_1ms >= lv->cfg.min_dev) {
            lv->onsets++;
            lv->last_peak_dev = peak_1ms;
            lv->sync_quiet    = true;
            emitted           = true;
            if (onset_out) {
                onset_out->t_onset_us    = t_first_us + ((uint64_t)k * 1000000ull) / (uint64_t)rate_hz;
                onset_out->onset_group   = g64;
                onset_out->baseline      = dc;
                onset_out->peak_dev      = peak_1ms;
                onset_out->quiet_rms_x16 = lv->quiet_rms_x16;
                onset_out->thr_peak      = lv->cfg.min_dev;
                onset_out->rise_us       = 0u;
                onset_out->clipped       = clipped;
            }
        }
    }
    return emitted;
}

DETECT_SIZE_OPT void detect_mic_stalta_summarize(const detect_mic_stalta_t *st,
                                                 uint64_t fall_group,
                                                 detect_mic_stalta_summary_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!st) return;

    const uint16_t end = (uint16_t)fall_group;
    uint8_t flags = st->warm_freeze >= STALTA_WARMUP ? DETECT_MIC_STALTA_F_WARMED : 0u;
    if ((uint16_t)(end - st->clip_group_lo) < DETECT_MIC_STALTA_LOOKBACK_G)
        flags |= st->state_flags & DETECT_MIC_STALTA_F_CLIPPED;
    if ((uint16_t)(end - st->overrun_group_lo) < DETECT_MIC_STALTA_LOOKBACK_G)
        flags |= st->state_flags & DETECT_MIC_STALTA_F_OVERRUN;
    if (st->state_flags & STALTA_SF_PEND_OVERRUN) flags |= DETECT_MIC_STALTA_F_OVERRUN;

    for (uint32_t back = 0u; back < DETECT_MIC_STALTA_SLOTS; back++) {
        const uint32_t si = (st->epoch_lo - back) & (DETECT_MIC_STALTA_SLOTS - 1u);
        const detect_mic_stalta_slot_t *sl = &st->slots[si];
        if (sl->peak_dev > out->peak_dev &&
            (uint16_t)(end - sl->peak_group_lo) < DETECT_MIC_STALTA_LOOKBACK_G)
            out->peak_dev = sl->peak_dev;
        const uint16_t age = (uint16_t)(end - sl->stalta_group_lo);
        if (sl->max_stalta_q8 > out->stalta_q8 && age < DETECT_MIC_STALTA_LOOKBACK_G) {
            out->stalta_q8 = sl->max_stalta_q8;
            out->lead_us = age * 8;
        }
    }

    if (out->stalta_q8 >= DETECT_MIC_STALTA_HIT_Q8) flags |= DETECT_MIC_STALTA_F_HIT;
    out->flags = flags;
}
