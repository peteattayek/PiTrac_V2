// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// detect_shot.c -- see detect_shot.h. Pure C11, no SDK headers.

#include "detect_shot.h"
#include "board.h"

#include <math.h>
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
        out->age_us              = age_us;
        out->cmp_transit_us      = fsm->cmp_transit_us;
        out->raw_ticks           = fsm->raw_ticks;
        out->max_low_upper_us    = fsm->max_low_upper_us;
        out->fragments           = fsm->fragments;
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

bool detect_shot_poll(detect_shot_fsm_t *fsm, uint64_t now_us, bool pio_active,
                      detect_shot_event_t *out) {
    if (!fsm || fsm->state == DSHOT_IDLE) return false;

    // V128-F1: Finalization uses PIO-domain activity evidence (`pio_active` =
    // sm_pc != prog_offset + 1, i.e., SM not parked at `wait 1 pin 0`) rather
    // than raw GPIO46 samples that can land inside sub-1 us LOW notches while
    // the PIO is still counting HIGH. Any active SM observation cancels any
    // in-progress quiet confirmation wait.
    if (pio_active) {
        if (now_us > fsm->t_last_active_us) fsm->t_last_active_us = now_us;
        fsm->quiet_armed    = false;
        fsm->t_quiet_arm_us = 0u;
        return false;
    }

    // Anchor the quiet-idle span at or after both the latest possible falling
    // edge and the latest active SM observation.
    const uint64_t quiet_anchor = (fsm->t_last_active_us > fsm->t_last_fall_max_us)
                                ? fsm->t_last_active_us : fsm->t_last_fall_max_us;
    if (now_us < quiet_anchor) {
        fsm->quiet_armed    = false;
        fsm->t_quiet_arm_us = 0u;
        return false;
    }

    // V127-F2 + V128-F1: Because detect.pio has only one cycle back to
    // `wait 1 pin 0` (through `push noblock`), observing pio_active == false
    // (with RX FIFO empty and RXSTALL clear checked AFTER reading SM PC) at
    // t_quiet_arm_us and again at now_us with no drained word or overflow in
    // between proves the SM stayed parked at `wait 1 pin 0` across the entire
    // interval [t_quiet_arm_us, now_us]. Require duration >= quiet_us +
    // DETECT_PIO_QUIET_MARGIN_US (2 us for floor() truncation + `wait 1` 0.52 us
    // sampling skew). Any clock rollback re-arms defensively.
    if (!fsm->quiet_armed || now_us < fsm->t_quiet_arm_us) {
        fsm->quiet_armed    = true;
        fsm->t_quiet_arm_us = now_us;
        return false;
    }
    const uint64_t need_idle_us = (uint64_t)fsm->cfg.quiet_us
                                + (uint64_t)DETECT_PIO_QUIET_MARGIN_US;
    if ((now_us - fsm->t_quiet_arm_us) < need_idle_us) {
        return false;
    }

    const uint64_t elapsed = (now_us >= fsm->t_last_fall_max_us)
                           ? (now_us - fsm->t_last_fall_max_us) : 0u;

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

    emit_candidate(fsm, now_us, elapsed, out);
    detect_shot_reset(fsm);
    return true;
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

uint16_t detect_shot_refine(const detect_shot_snap_t *snap,
                            uint32_t cmp_transit_us,
                            uint16_t fragments,
                            uint64_t age_us,
                            float path_mm,
                            detect_shot_refined_t *out) {
    if (!out) return DQ_NO_ADC;
    memset(out, 0, sizeof(*out));

    if (!snap || !snap->ch5 || snap->len < 8u || snap->rate_hz == 0u ||
        snap->hw_err || snap->conv_err) {
        out->quality = DQ_NO_ADC;
        return out->quality;
    }

    uint16_t q = DQ_OK;
    if (fragments > 1u) q |= DQ_CHATTER;
    if (snap->lapped)   q |= DQ_RING_LAPPED;

    const size_t   depth   = snap->len;
    const uint64_t depth64 = (uint64_t)depth;

    uint64_t n_span64 = us_to_samples_u64(cmp_transit_us, snap->rate_hz);
    if (n_span64 < 4u) n_span64 = 4u;

    const uint64_t k_fall64 = us_to_samples_u64(age_us, snap->rate_hz);
    const uint64_t guard64  = (fragments > 1u) ? n_span64 : (n_span64 / 2u);
    uint64_t base_n64 = (snap->decim >= 2u) ? (BASELINE_SAMPLES_RAW / snap->decim) : BASELINE_SAMPLES_RAW;
    if (base_n64 < 16u) base_n64 = 16u;

    uint64_t k_lo64     = (k_fall64 > guard64) ? (k_fall64 - guard64) : 0u;
    uint64_t k_hi64     = 0u;
    uint64_t base_k64   = 0u;
    uint64_t need_end64 = 0u;
    const bool overflow = !add_u64_checked(k_fall64, n_span64, &k_hi64)
                       || !add_u64_checked(k_hi64, guard64, &k_hi64)
                       || !add_u64_checked(k_hi64, n_span64, &base_k64)
                       || !add_u64_checked(base_k64, base_n64, &need_end64);

    // V124-F6 + V124-N4: Compare wide 64-bit offsets against depth64 BEFORE
    // narrowing to size_t, using exact half-open bound (base_k + base_n <= depth).
    size_t k_lo = 0u, k_hi = 0u, base_k = 0u, base_n = 0u;
    if (overflow || need_end64 > depth64) {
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
        base_k = k_hi;
        base_n = (depth > k_hi + 1u) ? (depth - k_hi - 1u) : 1u;
        if (base_n > BASELINE_SAMPLES_RAW) base_n = BASELINE_SAMPLES_RAW;
    } else {
        k_lo   = (size_t)k_lo64;
        k_hi   = (size_t)k_hi64;
        base_k = (size_t)base_k64;
        base_n = (size_t)base_n64;
    }

    // Defense-in-depth against callers passing raw ring words with bit 15
    // (ADC conversion error / unwritten poison) set without setting conv_err.
    uint32_t sum = 0u;
    for (size_t i = 0; i < base_n && (base_k + i) < depth; i++) {
        const uint16_t raw = snap->ch5[base_k + i];
        if (raw & 0x8000u) {
            out->quality = DQ_NO_ADC;
            return out->quality;
        }
        sum += (uint32_t)(raw & 0x0FFFu);
    }
    size_t actual_base_n = (base_k + base_n <= depth) ? base_n : (depth - base_k);
    uint16_t baseline = (uint16_t)(sum / (actual_base_n ? actual_base_n : 1u));

    uint16_t peak = 0u;
    size_t   peak_k = k_lo;
    uint16_t sat = 0u;
    for (size_t k = k_lo; k <= k_hi; k++) {
        const uint16_t raw = snap->ch5[k];
        if (raw & 0x8000u) {
            memset(out, 0, sizeof(*out));
            out->quality = DQ_NO_ADC;
            return out->quality;
        }
        uint16_t s = raw & 0x0FFFu;
        if (s >= DETECT_SAT_CODE) sat++;
        if (s > peak) { peak = s; peak_k = k; }
    }
    if (sat >= 2u) q |= DQ_SATURATED;

    out->adc_baseline    = baseline;
    out->adc_peak        = (peak > baseline) ? (uint16_t)(peak - baseline) : 0u;
    out->adc_sat_samples = sat;

    if (peak <= baseline + 8u) {
        out->quality = (uint16_t)(q | DQ_NO_CROSSING);
        return out->quality;
    }

    uint16_t half = (uint16_t)(baseline + (peak - baseline) / 2u);

    size_t rise_k = 0u;
    bool   rise_ok = false;
    for (size_t k = peak_k; k <= k_hi; k++) { // backwards in time
        if ((snap->ch5[k] & 0x0FFFu) < half) { rise_k = k; rise_ok = true; break; }
    }
    size_t fall_k = 0u;
    bool   fall_ok = false;
    for (size_t k = peak_k; k-- > k_lo; ) {   // forwards in time
        if ((snap->ch5[k] & 0x0FFFu) < half) { fall_k = k; fall_ok = true; break; }
    }
    if (!rise_ok || !fall_ok) {
        out->quality = (uint16_t)(q | DQ_NO_CROSSING);
        return out->quality;
    }

    float rise_f = (float)rise_k;
    {
        uint16_t a = snap->ch5[rise_k] & 0x0FFFu;        // below half
        uint16_t b = snap->ch5[rise_k - 1u] & 0x0FFFu;   // above half
        if (b > a) rise_f = (float)rise_k - (float)(half - a) / (float)(b - a);
    }
    float fall_f = (float)fall_k;
    {
        uint16_t a = snap->ch5[fall_k] & 0x0FFFu;        // below half
        uint16_t b = snap->ch5[fall_k + 1u] & 0x0FFFu;   // above half
        if (b > a) fall_f = (float)fall_k + (float)(half - a) / (float)(b - a);
    }

    float span_samples = rise_f - fall_f;
    if (span_samples <= 0.0f) {
        out->quality = (uint16_t)(q | DQ_NO_CROSSING);
        return out->quality;
    }

    double transit_ns_d = (double)span_samples * 1.0e9 / (double)snap->rate_hz;
    out->adc_transit_ns = (transit_ns_d > (double)UINT32_MAX)
                        ? UINT32_MAX
                        : (uint32_t)(transit_ns_d + 0.5);

    float mid = (rise_f + fall_f) * 0.5f;
    out->adc_asym_q8 = (int16_t)(((mid - (float)peak_k) / span_samples) * 256.0f);
    out->quality = q;

    const uint16_t disqualifying =
        (uint16_t)(DQ_NO_CROSSING | DQ_WINDOW_CLIP | DQ_RING_LAPPED | DQ_NO_ADC);
    if (path_mm > 0.0f && isfinite(path_mm) && out->adc_transit_ns > 0u &&
        (q & disqualifying) == 0u) {
        double v_d = ((double)path_mm * 1.0e6) / (double)out->adc_transit_ns;
        if (isfinite(v_d) && v_d > 0.0) {
            out->speed_mps   = (float)v_d;
            out->speed_valid = true;
        }
    }
    return out->quality;
}
