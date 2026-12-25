// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// strobe_profile.c -- see strobe_profile.h. Pure C11, no SDK headers.

#include "strobe_profile.h"
#include "board.h"

#include <math.h>
#include <string.h>

#define PIO_STARTUP_US 3u

// Compile-time invariants matching board.h so limits cannot silently drift.
_Static_assert(STROBE_PROFILE_MAX_PULSES == STROBE_BURST_MAX_PULSES,
               "profile max pulses must match board.h");
_Static_assert(STROBE_D8_PULSE0_US >= STROBE_MIN_WIDTH_US &&
               STROBE_D8_PULSE0_US <= STROBE_SW_MAX_US,
               "D8 default pulse width out of range");
_Static_assert(STROBE_LIVE_WATCH_MAX_US == 28000u,
               "live watched window must stay 28 ms to fit 31.5 ms BURST hard stop with switch + cam margin");
_Static_assert(STROBE_LIVE_SPAN_MAX_US == 150000u,
               "D3 live span limit is 150 ms (WP5)");
_Static_assert(STROBE_LUT_SPACING_UM == STROBE_FREEZE_SPACING_UM,
               "LUT base spacing must match STROBE_FREEZE_SPACING_UM (54000 um)");
_Static_assert(STROBE_LUT_MIN_WIDTH_US == STROBE_D8_PULSE0_US,
               "LUT min active width must match STROBE_D8_PULSE0_US (10 us)");

// Aperiodic non-overlapping physical gap table (micrometers) verified in Pi
// V2PulseMatcher (72/72 subsets exact, 0 shift ties even with mixed widths
// 10/10/35/35/35 us and max_interior_skips = 2).
// First 5 pulses (#0..#4, 4 gaps): positions 0, 54, 114, 210, 268 mm.
static const uint32_t k_nonuniform_gaps_um[STROBE_NONUNIFORM_GAPS_COUNT] = {
    54000u, 60000u, 96000u, 58000u, 82000u, 64000u, 90000u, 56000u, 76000u
};
// 1.73: Runtime-only aperiodic gap override (0 = use compile-time defaults).
static uint32_t s_nonuniform_gaps_um[STROBE_NONUNIFORM_GAPS_COUNT];
static uint8_t  s_nonuniform_gaps_len;

// D4 upstream PiTrac driver & putter start-to-start interval vectors (us).
// Source: PiTracLM/PiTrac main configurations.json (`kStrobePulseVectorDriver`
// and putter vector; SHOT_PATH_PLAN.md 3a D4). Each entry is start-to-start
// wait to the next pulse; 0 ends the list.
static const uint32_t k_upstream_driver_intervals_us[] = {
    700u, 1800u, 3000u, 2200u, 3000u, 7100u, 4000u, 0u
};
static const uint32_t k_upstream_putter_intervals_us[] = {
    5000u, 30000u, 30000u, 30000u, 50000u, 0u
};

static bool speed_valid(float v) {
    return (v >= STROBE_V_MIN_MPS && v <= STROBE_V_MAX_MPS);
}

static bool add_u32_checked(uint32_t a, uint32_t b, uint32_t *out) {
    if (a > UINT32_MAX - b) return false;
    *out = a + b;
    return true;
}

float strobe_profile_charge_mc(const strobe_profile_t *p) {
    if (!p || p->count == 0u || p->count > STROBE_PROFILE_MAX_PULSES) return 0.0f;
    const uint32_t clamp = (uint32_t)STROBE_HW_LIMIT_US;
    double q = 0.0;
    for (uint32_t i = 0; i < p->count; i++) {
        uint32_t eff = p->width_us[i] < clamp ? p->width_us[i] : clamp;
        q += (double)STROBE_TARGET_CURRENT_A * (double)eff / 1000.0;
    }
    return (float)q;
}

static bool profile_charge_over_limit(const strobe_profile_t *p) {
    return (double)strobe_profile_charge_mc(p) > (double)BURST_CHARGE_MAX_MC + 1e-6;
}

uint32_t strobe_profile_duration_us(const strobe_profile_t *p) {
    if (!p || p->count == 0u || p->count > STROBE_PROFILE_MAX_PULSES) return 0u;
    uint32_t total = PIO_STARTUP_US;
    for (uint32_t i = 0; i < p->count; i++) {
        if (!add_u32_checked(total, p->width_us[i], &total)) return UINT32_MAX;
        if (i + 1u < p->count) {
            if (!add_u32_checked(total, p->gap_us[i], &total)) return UINT32_MAX;
        }
    }
    if (!add_u32_checked(total, STROBE_PIO_IRQ_AFTER_LAST_US, &total)) return UINT32_MAX;
    return total;
}

static void profile_finalize_derived(strobe_profile_t *p) {
    if (!p || p->count == 0u || p->count > STROBE_PROFILE_MAX_PULSES) return;
    uint32_t t = 0u;
    for (uint32_t i = 0; i < p->count; i++) {
        p->t_rise_us[i] = t;
        if (i + 1u < p->count) {
            uint32_t step = 0u;
            if (!add_u32_checked(p->width_us[i], p->gap_us[i], &step) ||
                !add_u32_checked(t, step, &t)) {
                t = UINT32_MAX;
            }
        }
    }
    p->gap_us[p->count - 1u] = 0u;
    uint32_t last_end = 0u;
    if (!add_u32_checked(p->t_rise_us[p->count - 1u], p->width_us[p->count - 1u], &last_end))
        last_end = UINT32_MAX;
    p->span_us = last_end;
    p->charge_mc = strobe_profile_charge_mc(p);
}

void strobe_profile_finalize(strobe_profile_t *p) {
    profile_finalize_derived(p);
}

strobe_burst_err_t strobe_validate_profile(const strobe_profile_t *p,
                                           uint32_t max_width_us,
                                           uint32_t max_span_us) {
    if (!p) return STROBE_BURST_COUNT;
    if (p->count < 1u || p->count > STROBE_PROFILE_MAX_PULSES)
        return STROBE_BURST_COUNT;

    uint32_t total = PIO_STARTUP_US;
    for (uint32_t i = 0; i < p->count; i++) {
        if (p->width_us[i] < (uint32_t)STROBE_MIN_WIDTH_US || p->width_us[i] > max_width_us)
            return STROBE_BURST_WIDTH;
        if (!add_u32_checked(total, p->width_us[i], &total))
            return STROBE_BURST_SPAN;
        if (i + 1u < p->count) {
            if (p->gap_us[i] < (uint32_t)STROBE_MIN_GAP_US)
                return STROBE_BURST_GAP;
            if (!add_u32_checked(total, p->gap_us[i], &total))
                return STROBE_BURST_SPAN;
        }
    }
    if (!add_u32_checked(total, STROBE_PIO_IRQ_AFTER_LAST_US, &total))
        return STROBE_BURST_SPAN;
    if (profile_charge_over_limit(p))
        return STROBE_BURST_CHARGE;
    if (total > max_span_us)
        return STROBE_BURST_SPAN;
    return STROBE_BURST_OK;
}

strobe_burst_err_t strobe_validate_live_profile(const strobe_profile_t *p,
                                                uint32_t max_width_us) {
    return strobe_validate_profile(p, max_width_us, (uint32_t)STROBE_LIVE_SPAN_MAX_US);
}

bool strobe_profile_from_burst(const strobe_burst_t *b, strobe_profile_t *out) {
    if (!b || !out || b->count < 1u || b->count > STROBE_PROFILE_MAX_PULSES) return false;
    memset(out, 0, sizeof(*out));
    out->count = b->count;
    for (uint32_t i = 0; i < b->count; i++) {
        out->width_us[i] = b->width_us;
        out->gap_us[i] = (i + 1u < b->count) ? b->gap_us : 0u;
    }
    profile_finalize_derived(out);
    return true;
}

uint32_t strobe_nonuniform_gap_um(size_t gap_idx) {
    if (s_nonuniform_gaps_len >= STROBE_NONUNIFORM_GAPS_MIN) {
        return s_nonuniform_gaps_um[gap_idx % (size_t)s_nonuniform_gaps_len];
    }
    return k_nonuniform_gaps_um[gap_idx % STROBE_NONUNIFORM_GAPS_COUNT];
}

size_t strobe_nonuniform_gap_count(void) {
    return (s_nonuniform_gaps_len >= STROBE_NONUNIFORM_GAPS_MIN)
         ? (size_t)s_nonuniform_gaps_len : (size_t)STROBE_NONUNIFORM_GAPS_COUNT;
}

bool strobe_nonuniform_gaps_set(const uint32_t *gaps_um, size_t count) {
    if (!gaps_um || count < STROBE_NONUNIFORM_GAPS_MIN ||
        count > STROBE_NONUNIFORM_GAPS_COUNT) {
        return false;
    }
    for (size_t i = 0u; i < count; i++) {
        if (gaps_um[i] < STROBE_NONUNIFORM_GAP_MIN_UM ||
            gaps_um[i] > STROBE_NONUNIFORM_GAP_MAX_UM) {
            return false;
        }
    }
    for (size_t i = 0u; i < count; i++) {
        s_nonuniform_gaps_um[i] = gaps_um[i];
    }
    s_nonuniform_gaps_len = (uint8_t)count;
    return true;
}

void strobe_nonuniform_gaps_reset(void) {
    s_nonuniform_gaps_len = 0u;
}

uint32_t strobe_nonuniform_slot_pos_um(size_t slot_idx) {
    uint32_t pos = 0u;
    for (size_t i = 0u; i < slot_idx; i++) {
        uint32_t next = 0u;
        if (!add_u32_checked(pos, strobe_nonuniform_gap_um(i), &next)) return UINT32_MAX;
        pos = next;
    }
    return pos;
}

static strobe_burst_err_t build_profile_from_slots_internal(
    float speed_mps,
    uint32_t uniform_spacing_um,
    const uint32_t *slot_widths_us,
    size_t n_slots,
    strobe_profile_t *out,
    uint32_t *first_slot_offset_us) {
    if (!out || !slot_widths_us || n_slots == 0u)
        return STROBE_BURST_COUNT;
    memset(out, 0, sizeof(*out));
    if (first_slot_offset_us) *first_slot_offset_us = 0u;
    if (!speed_valid(speed_mps)) return STROBE_BURST_COUNT;

    uint32_t abs_rise[STROBE_PROFILE_MAX_PULSES];
    uint32_t n = 0u;
    const double v = (double)speed_mps;

    for (size_t k = 0; k < n_slots; k++) {
        const uint32_t w = slot_widths_us[k];
        if (w == 0u) continue;
        if (n >= STROBE_PROFILE_MAX_PULSES) return STROBE_BURST_COUNT;
        const double pos_um = (uniform_spacing_um != 0u)
                            ? ((double)k * (double)uniform_spacing_um)
                            : (double)strobe_nonuniform_slot_pos_um(k);
        double t_exact = pos_um / v;
        if (!(t_exact >= 0.0 && t_exact <= 1.0e9))
            return STROBE_BURST_SPAN;
        abs_rise[n] = (uint32_t)llround(t_exact);
        out->width_us[n] = w;
        n++;
    }

    if (n == 0u) return STROBE_BURST_COUNT;
    out->count = n;
    const uint32_t t0 = abs_rise[0];
    if (first_slot_offset_us) *first_slot_offset_us = t0;

    for (uint32_t i = 0; i < n; i++) {
        out->t_rise_us[i] = abs_rise[i] - t0;
        if (i + 1u < n) {
            uint32_t period = abs_rise[i + 1u] - abs_rise[i];
            if (period <= out->width_us[i]) return STROBE_BURST_GAP;
            out->gap_us[i] = period - out->width_us[i];
        } else {
            out->gap_us[i] = 0u;
        }
    }
    profile_finalize_derived(out);
    return strobe_validate_profile(out, (uint32_t)STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US);
}

strobe_burst_err_t strobe_profile_from_slots(float speed_mps,
                                             uint32_t spacing_um,
                                             const uint32_t *slot_widths_us,
                                             size_t n_slots,
                                             strobe_profile_t *out,
                                             uint32_t *first_slot_offset_us) {
    if (spacing_um == 0u) return STROBE_BURST_COUNT;
    return build_profile_from_slots_internal(speed_mps, spacing_um, slot_widths_us,
                                             n_slots, out, first_slot_offset_us);
}

strobe_burst_err_t strobe_profile_from_nonuniform_slots(float speed_mps,
                                                        const uint32_t *slot_widths_us,
                                                        size_t n_slots,
                                                        strobe_profile_t *out,
                                                        uint32_t *first_slot_offset_us) {
    return build_profile_from_slots_internal(speed_mps, 0u, slot_widths_us,
                                             n_slots, out, first_slot_offset_us);
}

// Ensure any two-phase live burst (pulses straddling STROBE_LIVE_WATCH_MAX_US)
// preserves >= STROBE_LIVE_TAIL_MIN_SLACK_US between Phase A watch freeze and
// the first Phase B tail pulse by widening only the Phase A -> Phase B gap
// (shifting all tail pulses together so every physical gap stays >= aperiodic).
static strobe_burst_err_t profile_enforce_live_tail_slack(strobe_profile_t *p) {
    if (!p || p->count < 2u || p->count > STROBE_PROFILE_MAX_PULSES) return STROBE_BURST_OK;

    uint32_t n_watched = 0u;
    for (uint32_t i = 0u; i < p->count; i++) {
        if (p->t_rise_us[i] < (uint32_t)STROBE_LIVE_WATCH_MAX_US) n_watched = i + 1u;
        else break;
    }
    if (n_watched == 0u || n_watched >= p->count) return STROBE_BURST_OK;

    const uint32_t last_end = p->t_rise_us[n_watched - 1u] + 4u + p->width_us[n_watched - 1u];
    uint32_t freeze_rel = (uint32_t)STROBE_LIVE_WATCH_MAX_US;
    if (last_end + (uint32_t)STROBE_LIVE_POST_US > freeze_rel) {
        freeze_rel = last_end + (uint32_t)STROBE_LIVE_POST_US;
    }
    const uint32_t min_next_t_rise = freeze_rel + (uint32_t)STROBE_LIVE_TAIL_MIN_SLACK_US - 4u;
    if (p->t_rise_us[n_watched] >= min_next_t_rise) return STROBE_BURST_OK;

    const uint32_t delta = min_next_t_rise - p->t_rise_us[n_watched];
    uint32_t new_gap = 0u;
    if (!add_u32_checked(p->gap_us[n_watched - 1u], delta, &new_gap)) return STROBE_BURST_SPAN;
    p->gap_us[n_watched - 1u] = new_gap;
    profile_finalize_derived(p);
    return strobe_validate_profile(p, (uint32_t)STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US);
}

static size_t encode_profile_with_oh(const strobe_profile_t *p,
                                     uint32_t width_overhead_us,
                                     uint32_t min_width_us,
                                     uint32_t gap_overhead_us,
                                     uint32_t *words,
                                     size_t capacity) {
    if (!p || !words || p->count < 1u || p->count > STROBE_PROFILE_MAX_PULSES) return 0u;
    const size_t needed = 2u * (size_t)p->count + 1u;
    if (capacity < needed) return 0u;

    for (uint32_t i = 0; i < p->count; i++) {
        // Never encode 0 as a width word (0 is the PIO program's end sentinel).
        if (p->width_us[i] < min_width_us || p->width_us[i] <= width_overhead_us) return 0u;
        if (i + 1u < p->count && p->gap_us[i] < gap_overhead_us) return 0u;
    }

    size_t n = 0u;
    for (uint32_t i = 0; i < p->count; i++) {
        words[n++] = p->width_us[i] - width_overhead_us;
        bool last = (i + 1u == p->count);
        words[n++] = last ? 0u : (p->gap_us[i] - gap_overhead_us);
    }
    words[n++] = 0u;
    return n;
}

size_t strobe_encode_profile(const strobe_profile_t *p,
                             uint32_t *words,
                             size_t capacity) {
    return encode_profile_with_oh(p, STROBE_PIO_WIDTH_OVERHEAD_US,
                                  STROBE_PIO_MIN_WIDTH_US,
                                  STROBE_PIO_GAP_OVERHEAD_US, words, capacity);
}

size_t strobe_encode_profile_tail(const strobe_profile_t *p,
                                  uint32_t *words,
                                  size_t capacity) {
    return encode_profile_with_oh(p, STROBE_PIO_TAIL_WIDTH_OVERHEAD_US,
                                  STROBE_PIO_TAIL_MIN_WIDTH_US,
                                  STROBE_PIO_TAIL_GAP_OVERHEAD_US, words, capacity);
}

strobe_burst_err_t strobe_profile_reconcile_stage0(const strobe_profile_t *planned,
                                                   uint32_t actual_pulse0_width_us,
                                                   uint32_t max_width_us,
                                                   uint32_t max_span_us,
                                                   strobe_profile_t *realized_out) {
    if (!planned || !realized_out ||
        planned->count < 1u || planned->count > STROBE_PROFILE_MAX_PULSES)
        return STROBE_BURST_COUNT;
    if (actual_pulse0_width_us < (uint32_t)STROBE_MIN_WIDTH_US ||
        actual_pulse0_width_us > max_width_us)
        return STROBE_BURST_WIDTH;
    if (planned->t_rise_us[0] != 0u)
        return STROBE_BURST_GAP;

    strobe_profile_t r = *planned;
    r.width_us[0] = actual_pulse0_width_us;

    if (r.count >= 2u) {
        // Planned absolute rise times: must be consistent with width_us + gap_us
        // whenever t_rise_us[i] is populated.
        uint32_t sched_t = 0u;
        for (uint32_t i = 0u; i + 1u < r.count; i++) {
            uint32_t step = 0u;
            if (!add_u32_checked(planned->width_us[i], planned->gap_us[i], &step) ||
                !add_u32_checked(sched_t, step, &sched_t))
                return STROBE_BURST_SPAN;
            if (planned->t_rise_us[i + 1u] != 0u && planned->t_rise_us[i + 1u] != sched_t)
                return STROBE_BURST_GAP;
        }
        uint32_t sched_rise1 = 0u;
        if (!add_u32_checked(planned->width_us[0], planned->gap_us[0], &sched_rise1))
            return STROBE_BURST_SPAN;
        if (sched_rise1 <= actual_pulse0_width_us)
            return STROBE_BURST_GAP;
        r.gap_us[0] = sched_rise1 - actual_pulse0_width_us;
    } else {
        r.gap_us[0] = 0u;
    }

    profile_finalize_derived(&r);
    strobe_burst_err_t err = strobe_validate_profile(&r, max_width_us, max_span_us);
    if (err != STROBE_BURST_OK) return err;

    *realized_out = r;
    return STROBE_BURST_OK;
}

size_t strobe_encode_stage0(uint32_t pulse0_width_us, uint32_t *word_out) {
    if (!word_out ||
        pulse0_width_us < (uint32_t)STROBE_MIN_WIDTH_US ||
        pulse0_width_us > (uint32_t)STROBE_SW_MAX_US)
        return 0u;
    *word_out = pulse0_width_us - STROBE_PIO_WIDTH_OVERHEAD_US;
    return 1u;
}

size_t strobe_encode_stage1_abort(uint32_t *words, size_t capacity) {
    if (!words || capacity < 2u) return 0u;
    words[0] = 0u;
    words[1] = 0u;
    return 2u;
}

size_t strobe_encode_stage1(const strobe_profile_t *p,
                            uint32_t actual_pulse0_width_us,
                            uint32_t wait_after_fall_us,
                            uint32_t *words,
                            size_t capacity,
                            strobe_stage1_info_t *info) {
    strobe_stage1_info_t local;
    memset(&local, 0, sizeof local);
    local.err = STROBE_BURST_COUNT;

    if (!p || !words || p->count < 1u || p->count > STROBE_PROFILE_MAX_PULSES) {
        if (info) *info = local;
        return 0u;
    }
    const size_t needed = 2u * (size_t)p->count;
    if (capacity < needed) {
        if (info) *info = local;
        return 0u;
    }

    // Reconcile the planned profile with the width actually emitted in Stage 0
    // (V124-F4) and validate the baseline realized train.
    strobe_profile_t realized;
    strobe_burst_err_t rerr = strobe_profile_reconcile_stage0(
        p, actual_pulse0_width_us, (uint32_t)STROBE_SW_MAX_US,
        STROBE_PROFILE_MAX_SPAN_US, &realized);
    if (rerr != STROBE_BURST_OK) {
        local.err = rerr;
        if (info) *info = local;
        return 0u;
    }

    local.actual_pulse0_us   = actual_pulse0_width_us;
    local.realized_charge_mc = realized.charge_mc;

    size_t n = 0u;
    if (realized.count == 1u) {
        // V126-F4: Single-pulse profile obeys the same 150,000 us dry span cap
        // as multi-pulse. Validate enable->IRQ0 duration BEFORE writing words[]
        // so an overrun returns STROBE_BURST_SPAN with caller output untouched;
        // caller uses strobe_encode_stage1_abort() for safe LOW termination.
        const uint32_t base_dur = strobe_profile_duration_us(&realized);
        uint32_t total_dur = 0u;
        const bool add_ok = add_u32_checked(base_dur, wait_after_fall_us, &total_dur);
        local.realized_duration_us = add_ok ? total_dur : UINT32_MAX;
        if (!add_ok || total_dur > STROBE_PROFILE_MAX_SPAN_US) {
            local.err = STROBE_BURST_SPAN;
            if (info) *info = local;
            return 0u;
        }
        words[n++] = 0u;
        words[n++] = 0u;
        local.err = STROBE_BURST_OK;
        local.word_count = n;
        if (info) *info = local;
        return n;
    }

    // Gap 0: physical LOW time = wait_after_fall_us + gap0_word + 8.
    uint32_t min_total = 0u;
    if (!add_u32_checked(wait_after_fall_us, STROBE_PIO_GAP_OVERHEAD_US, &min_total)) {
        local.err = STROBE_BURST_SPAN;
        if (info) *info = local;
        return 0u;
    }

    uint32_t gap0_word = 0u;
    if (realized.gap_us[0] >= min_total) {
        gap0_word = realized.gap_us[0] - min_total;
        local.late = false;
        local.slip_us = 0u;
        local.actual_gap0_us = realized.gap_us[0];
    } else {
        gap0_word = 0u;
        local.late = true;
        local.actual_gap0_us = min_total;
        local.slip_us = min_total - realized.gap_us[0];
    }
    if (!add_u32_checked(actual_pulse0_width_us, local.actual_gap0_us, &local.actual_rise1_us)) {
        local.err = STROBE_BURST_SPAN;
        if (info) *info = local;
        return 0u;
    }

    // V125-F1: Re-validate the ACTUAL emitted train WITH the realized (possibly
    // slipped) gap0 BEFORE emitting any additional pulse. If late slip pushes the
    // realized duration past STROBE_PROFILE_MAX_SPAN_US (150 ms dry), refuse so
    // the caller can terminate safely LOW via strobe_encode_stage1_abort().
    realized.gap_us[0] = local.actual_gap0_us;
    profile_finalize_derived(&realized);
    local.realized_duration_us = strobe_profile_duration_us(&realized);
    strobe_burst_err_t verr = strobe_validate_profile(
        &realized, (uint32_t)STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US);
    if (verr != STROBE_BURST_OK) {
        local.err = verr;
        if (info) *info = local;
        return 0u;
    }

    local.err = STROBE_BURST_OK;
    words[n++] = gap0_word;

    for (uint32_t i = 1u; i < realized.count; i++) {
        words[n++] = realized.width_us[i] - STROBE_PIO_WIDTH_OVERHEAD_US;
        bool last = (i + 1u == realized.count);
        words[n++] = last ? 0u : (realized.gap_us[i] - STROBE_PIO_GAP_OVERHEAD_US);
    }
    words[n++] = 0u; // sentinel

    local.word_count = n;
    if (info) *info = local;
    return n;
}

strobe_first_delay_t strobe_compute_first_delay(float speed_mps,
                                                float x_exit_mm,
                                                float x_ref_mm,
                                                uint32_t readiness_us,
                                                uint32_t delay_us,
                                                uint32_t first_slot_offset_us,
                                                uint32_t analysis_elapsed_us) {
    strobe_first_delay_t out;
    memset(&out, 0, sizeof out);

    if (!speed_valid(speed_mps) || !isfinite(x_exit_mm) || !isfinite(x_ref_mm))
        return out;

    double travel_us = ((double)x_exit_mm - (double)x_ref_mm) * 1000.0 / (double)speed_mps;
    double target_us = travel_us + (double)readiness_us + (double)delay_us
                     + (double)first_slot_offset_us;
    double remaining = target_us - (double)analysis_elapsed_us;

    if (!isfinite(remaining)) return out;
    out.valid = true;

    if (remaining >= 0.0) {
        if (remaining >= (double)UINT32_MAX) {
            out.first_delay_us = UINT32_MAX;
        } else {
            long long r = llround(remaining);
            out.first_delay_us = (r >= (long long)UINT32_MAX) ? UINT32_MAX : (uint32_t)r;
        }
        out.late = false;
        out.late_us = 0u;
    } else {
        double neg = -remaining;
        out.first_delay_us = 0u;
        out.late = true;
        if (neg >= (double)UINT32_MAX) {
            out.late_us = UINT32_MAX;
        } else {
            long long l = llround(neg);
            out.late_us = (l >= (long long)UINT32_MAX) ? UINT32_MAX : (uint32_t)l;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// 5 Selectable Pattern Modes
// ---------------------------------------------------------------------------

void strobe_pattern_cfg_default(strobe_pattern_cfg_t *cfg, strobe_pattern_mode_t mode) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode            = mode;
    cfg->hand            = STROBE_HAND_RH;
    cfg->require_slot0   = false;
    cfg->force_uniform   = false;
    cfg->spacing_um      = STROBE_FREEZE_SPACING_UM;
    cfg->count           = BURST_PULSES_NOMINAL;
    cfg->short_width_us  = STROBE_D8_PULSE0_US;
    cfg->long_width_us   = 35u;
    cfg->n_short         = 2u;
    cfg->n_long          = 3u;
    cfg->putter_vmin_mps = STROBE_LUT_PUTTER_V_MIN_MPS;
    cfg->putter_vmax_mps = STROBE_LUT_PUTTER_V_MAX_MPS;
    cfg->upstream_kind   = STROBE_UPSTREAM_DRIVER;
}

const char *strobe_pattern_mode_name(strobe_pattern_mode_t m) {
    switch (m) {
        case STROBE_PAT_LUT:      return "lut";
        case STROBE_PAT_SHORT:    return "short";
        case STROBE_PAT_MIXED:    return "mixed";
        case STROBE_PAT_UPSTREAM: return "upstream";
        case STROBE_PAT_CUSTOM:   return "custom";
        default:                  return "?";
    }
}

strobe_burst_err_t strobe_build_upstream(strobe_upstream_kind_t kind,
                                         uint32_t pulse_width_us,
                                         strobe_profile_t *out) {
    if (!out) return STROBE_BURST_COUNT;
    memset(out, 0, sizeof(*out));

    const uint32_t *vec = (kind == STROBE_UPSTREAM_PUTTER)
                        ? k_upstream_putter_intervals_us
                        : k_upstream_driver_intervals_us;
    const size_t n = (kind == STROBE_UPSTREAM_PUTTER)
                   ? (sizeof(k_upstream_putter_intervals_us) / sizeof(uint32_t))
                   : (sizeof(k_upstream_driver_intervals_us) / sizeof(uint32_t));

    if (pulse_width_us < (uint32_t)STROBE_MIN_WIDTH_US ||
        pulse_width_us > (uint32_t)STROBE_SW_MAX_US)
        return STROBE_BURST_WIDTH;

    out->count = (uint32_t)n;
    for (size_t i = 0; i < n; i++) {
        out->width_us[i] = pulse_width_us;
        if (i + 1u < n) {
            if (vec[i] <= pulse_width_us) return STROBE_BURST_GAP;
            out->gap_us[i] = vec[i] - pulse_width_us;
        } else {
            out->gap_us[i] = 0u;
        }
    }
    profile_finalize_derived(out);
    return strobe_validate_profile(out, (uint32_t)STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US);
}

static strobe_plan_err_t build_short_pattern(const strobe_pattern_cfg_t *cfg,
                                             float speed_mps,
                                             strobe_pattern_result_t *res) {
    uint32_t w = cfg->short_width_us;
    if (w == 0u) {
        // Auto blur-budget width = floor(1000 um / v), clamped [5, 100].
        w = (uint32_t)floor((double)STROBE_BLUR_BUDGET_UM / (double)speed_mps + 1e-9);
        if (w > (uint32_t)STROBE_SW_MAX_US) w = (uint32_t)STROBE_SW_MAX_US;
        if (w < (uint32_t)STROBE_MIN_WIDTH_US) w = (uint32_t)STROBE_MIN_WIDTH_US;
    }
    if (w < (uint32_t)STROBE_MIN_WIDTH_US || w > (uint32_t)STROBE_SW_MAX_US) {
        res->burst_err = STROBE_BURST_WIDTH;
        return STROBE_PLAN_OVER_CHARGE;
    }

    const bool use_nonuniform = (cfg->spacing_um == 0u ||
                                 (!cfg->force_uniform &&
                                  cfg->spacing_um == (uint32_t)STROBE_FREEZE_SPACING_UM));
    uint32_t spacing = cfg->spacing_um ? cfg->spacing_um : (uint32_t)STROBE_FREEZE_SPACING_UM;
    uint32_t count = cfg->count ? cfg->count : (uint32_t)BURST_PULSES_NOMINAL;
    if (count > STROBE_PROFILE_MAX_PULSES) count = STROBE_PROFILE_MAX_PULSES;

    // V124-N2: Allow explicit small counts (1..2) to be evaluated directly;
    // BURST_PULSES_MIN only floors automatic shedding from a larger count.
    uint32_t slots[STROBE_PROFILE_MAX_PULSES];
    for (;;) {
        for (uint32_t i = 0; i < count; i++) slots[i] = w;
        strobe_burst_err_t be = use_nonuniform
            ? strobe_profile_from_nonuniform_slots(speed_mps, slots, count,
                                                   &res->profile,
                                                   &res->first_slot_offset_us)
            : strobe_profile_from_slots(speed_mps, spacing, slots, count,
                                        &res->profile,
                                        &res->first_slot_offset_us);
        if (be == STROBE_BURST_OK) {
            be = profile_enforce_live_tail_slack(&res->profile);
        }
        if (be == STROBE_BURST_OK) {
            res->burst_err = STROBE_BURST_OK;
            res->err = STROBE_PLAN_OK;
            return STROBE_PLAN_OK;
        }
        if ((be == STROBE_BURST_CHARGE || be == STROBE_BURST_SPAN) && count > BURST_PULSES_MIN) {
            count--;
            res->shed = true;
            continue;
        }
        res->burst_err = be;
        res->err = STROBE_PLAN_OVER_CHARGE;
        return res->err;
    }
}

static strobe_plan_err_t build_mixed_pattern(const strobe_pattern_cfg_t *cfg,
                                             float speed_mps,
                                             strobe_pattern_result_t *res) {
    uint32_t n_short = cfg->n_short;
    uint32_t n_long  = cfg->n_long;
    if (n_short > STROBE_PROFILE_MAX_PULSES || n_long > STROBE_PROFILE_MAX_PULSES ||
        (n_short + n_long) < 1u || (n_short + n_long) > STROBE_PROFILE_MAX_PULSES) {
        res->burst_err = STROBE_BURST_COUNT;
        res->err = STROBE_PLAN_OVER_CHARGE;
        return res->err;
    }
    uint32_t w_short = cfg->short_width_us ? cfg->short_width_us : STROBE_D8_PULSE0_US;
    uint32_t w_long  = cfg->long_width_us  ? cfg->long_width_us  : 35u;
    const bool use_nonuniform = (cfg->spacing_um == 0u ||
                                 (!cfg->force_uniform &&
                                  cfg->spacing_um == (uint32_t)STROBE_FREEZE_SPACING_UM));
    uint32_t spacing = cfg->spacing_um     ? cfg->spacing_um     : (uint32_t)STROBE_FREEZE_SPACING_UM;

    uint32_t total = n_short + n_long;
    uint32_t slots[STROBE_PROFILE_MAX_PULSES];
    while (total >= BURST_PULSES_MIN || total == n_short + n_long) {
        for (uint32_t i = 0; i < total; i++)
            slots[i] = (i < n_short) ? w_short : w_long;
        strobe_burst_err_t be = use_nonuniform
            ? strobe_profile_from_nonuniform_slots(speed_mps, slots, total,
                                                   &res->profile,
                                                   &res->first_slot_offset_us)
            : strobe_profile_from_slots(speed_mps, spacing, slots, total,
                                        &res->profile,
                                        &res->first_slot_offset_us);
        if (be == STROBE_BURST_OK) {
            be = profile_enforce_live_tail_slack(&res->profile);
        }
        if (be == STROBE_BURST_OK) {
            res->burst_err = STROBE_BURST_OK;
            res->err = STROBE_PLAN_OK;
            return STROBE_PLAN_OK;
        }
        if ((be == STROBE_BURST_CHARGE || be == STROBE_BURST_SPAN) && total > BURST_PULSES_MIN) {
            total--;
            res->shed = true;
            continue;
        }
        res->burst_err = be;
        res->err = STROBE_PLAN_OVER_CHARGE;
        return res->err;
    }
    res->burst_err = STROBE_BURST_CHARGE;
    res->err = STROBE_PLAN_OVER_CHARGE;
    return res->err;
}

strobe_plan_err_t strobe_build_pattern(const strobe_pattern_cfg_t *cfg,
                                       float speed_mps,
                                       strobe_pattern_result_t *out) {
    if (!cfg || !out) return STROBE_PLAN_BAD_SPEED;
    memset(out, 0, sizeof(*out));
    out->lut_bin           = STROBE_LUT_NO_BIN;
    out->lut_attempted_bin = STROBE_LUT_NO_BIN;

    float p_vmin = STROBE_LUT_PUTTER_V_MIN_MPS;
    float p_vmax = STROBE_LUT_PUTTER_V_MAX_MPS;
    if (cfg->mode == STROBE_PAT_LUT) {
        if (cfg->putter_vmin_mps != 0.0f || cfg->putter_vmax_mps != 0.0f) {
            p_vmin = (cfg->putter_vmin_mps != 0.0f) ? cfg->putter_vmin_mps : STROBE_LUT_PUTTER_V_MIN_MPS;
            p_vmax = (cfg->putter_vmax_mps != 0.0f) ? cfg->putter_vmax_mps : STROBE_LUT_PUTTER_V_MAX_MPS;
        }
        if (!isfinite(p_vmin) || !isfinite(p_vmax) || !(p_vmin > 0.0f) ||
            !(p_vmin < p_vmax) || p_vmax > STROBE_V_MAX_MPS) {
            out->err = STROBE_PLAN_BAD_SPEED;
            return out->err;
        }
        const float min_v = (p_vmin < STROBE_V_MIN_MPS) ? p_vmin : STROBE_V_MIN_MPS;
        if (!(speed_mps >= min_v && speed_mps <= STROBE_V_MAX_MPS)) {
            out->err = STROBE_PLAN_BAD_SPEED;
            return out->err;
        }
    } else if (cfg->mode != STROBE_PAT_UPSTREAM && cfg->mode != STROBE_PAT_CUSTOM) {
        if (!speed_valid(speed_mps)) {
            out->err = STROBE_PLAN_BAD_SPEED;
            return out->err;
        }
    }

    switch (cfg->mode) {
    case STROBE_PAT_LUT: {
        uint32_t bin = (uint32_t)floor((double)speed_mps);
        out->lut_attempted_bin = bin;
        const strobe_lut_bin_t *entry = strobe_lut_get(cfg->hand, bin);
        uint8_t flags = entry ? entry->flags : STROBE_LUT_F_MISSING;
        out->lut_flags = flags;

        // 1.72-C / 1.73 / 1.75: Low-speed putts inside [p_vmin, p_vmax) route cleanly
        // to the 6-pulse upstream putter pattern (145 ms span <= 150 ms D3 live
        // limit, 2 watched + 4 Phase B tail pulses with 7 ms slack at 28 ms watch).
        if (speed_mps >= p_vmin && speed_mps < p_vmax) {
            uint32_t pw = cfg->long_width_us ? cfg->long_width_us : STROBE_PUTTER_WIDTH_US;
            out->lut_bin              = STROBE_LUT_NO_BIN;
            out->used_fallback        = true;
            out->first_slot_offset_us = 0u;
            out->burst_err = strobe_build_upstream(STROBE_UPSTREAM_PUTTER, pw, &out->profile);
            out->err = (out->burst_err == STROBE_BURST_OK) ? STROBE_PLAN_OK : STROBE_PLAN_OVER_CHARGE;
            return out->err;
        }

        uint8_t reject_mask = STROBE_LUT_F_HARD_MASK;
        if (cfg->require_slot0) reject_mask |= STROBE_LUT_F_NO_SLOT0;

        if (entry && (flags & reject_mask) == 0u) {
            uint32_t slots[STROBE_LUT_SLOTS];
            for (size_t k = 0; k < STROBE_LUT_SLOTS; k++) slots[k] = entry->width_us[k];
            strobe_burst_err_t be = strobe_profile_from_nonuniform_slots(
                speed_mps, slots, STROBE_LUT_SLOTS,
                &out->profile, &out->first_slot_offset_us);
            if (be == STROBE_BURST_OK) {
                be = profile_enforce_live_tail_slack(&out->profile);
            }
            if (be == STROBE_BURST_OK) {
                out->lut_bin   = bin;
                out->burst_err = STROBE_BURST_OK;
                out->err       = STROBE_PLAN_OK;
                return STROBE_PLAN_OK;
            }
            // Runtime check caught something even if table flags passed -> fall back cleanly.
            out->burst_err = be;
        }

        // lut_bin stays STROBE_LUT_NO_BIN (applied bin); lut_attempted_bin records `bin`.
        out->lut_bin              = STROBE_LUT_NO_BIN;
        out->used_fallback        = true;
        out->first_slot_offset_us = 0u;
        {
            uint32_t fb_w = cfg->short_width_us ? cfg->short_width_us : STROBE_D8_PULSE0_US;
            out->burst_err = strobe_build_upstream(STROBE_UPSTREAM_DRIVER, fb_w, &out->profile);
        }
        out->err = (out->burst_err == STROBE_BURST_OK) ? STROBE_PLAN_OK : STROBE_PLAN_OVER_CHARGE;
        return out->err;
    }

    case STROBE_PAT_SHORT:
        return build_short_pattern(cfg, speed_mps, out);

    case STROBE_PAT_MIXED:
        return build_mixed_pattern(cfg, speed_mps, out);

    case STROBE_PAT_UPSTREAM: {
        uint32_t w = cfg->short_width_us ? cfg->short_width_us : STROBE_D8_PULSE0_US;
        out->burst_err = strobe_build_upstream(cfg->upstream_kind, w, &out->profile);
        out->err = (out->burst_err == STROBE_BURST_OK) ? STROBE_PLAN_OK : STROBE_PLAN_OVER_CHARGE;
        return out->err;
    }

    case STROBE_PAT_CUSTOM: {
        out->profile = cfg->custom;
        profile_finalize_derived(&out->profile);
        out->burst_err = strobe_validate_profile(&out->profile,
                                                 (uint32_t)STROBE_SW_MAX_US,
                                                 STROBE_PROFILE_MAX_SPAN_US);
        if (out->burst_err == STROBE_BURST_OK) {
            out->err = STROBE_PLAN_OK;
        } else {
            out->lut_flags = STROBE_LUT_F_CUSTOM_INVALID;
            out->err       = STROBE_PLAN_INVALID_CUSTOM;
        }
        return out->err;
    }

    default:
        out->err = STROBE_PLAN_BAD_SPEED;
        return out->err;
    }
}

// ---------------------------------------------------------------------------
// 1.80: Unified Multi-Frame 87 fps PIV + +1 Background Frame Planner
// ---------------------------------------------------------------------------

void strobe_multiframe_cfg_default(strobe_multiframe_cfg_t *cfg) {
    if (!cfg) return;
    cfg->gap_us               = STROBE_PIV_GAP_DEFAULT_US;
    cfg->period_us            = STROBE_PIV_PERIOD_DEFAULT_US;
    cfg->fov_mm               = STROBE_PIV_FOV_DEFAULT_MM;
    cfg->pulse_us             = STROBE_PIV_PULSE_DEFAULT_US;
    cfg->pair2_us             = 0u;
    cfg->max_frames           = STROBE_PIV_MAX_FRAMES_DEFAULT;
    cfg->bg_frame             = true;
    cfg->exposure_mode        = (uint8_t)STROBE_PIV_EXP_INDOOR;
    cfg->outdoor_hold_us      = STROBE_PIV_OUTDOOR_HOLD_DEFAULT_US;
    cfg->outdoor_max_hold0_us = STROBE_PIV_OUTDOOR_MAX_HOLD0_DEF_US;
}

void strobe_frame_plan_single(uint32_t hold_us, uint8_t strobe_frames,
                              strobe_frame_plan_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->frame_count    = 1u;
    out->strobe_frames  = strobe_frames > 1u ? 1u : strobe_frames;
    out->bg_frame_index = 0xFFu;
    out->hold0_us       = hold_us;
}

void strobe_multiframe_crossovers(uint32_t period_us,
                                  float *v_extra_f1_out,
                                  float *v_fast_out) {
    uint32_t p = (period_us == 0u) ? (uint32_t)STROBE_PIV_PERIOD_DEFAULT_US : period_us;
    if (p < (uint32_t)STROBE_PIV_CROSSOVER_REF_MIN_US) {
        p = (uint32_t)STROBE_PIV_CROSSOVER_REF_MIN_US;
    }
    const float scale = (float)STROBE_PIV_PERIOD_DEFAULT_US / (float)p;
    if (v_extra_f1_out) *v_extra_f1_out = 12.0f * scale;
    if (v_fast_out)     *v_fast_out     = 18.0f * scale;
}

static bool mf_is_outdoor(const strobe_multiframe_cfg_t *c) {
    return c && c->exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR;
}

static bool mf_cfg_valid(const strobe_multiframe_cfg_t *c) {
    if (!c) return false;
    if (c->exposure_mode > (uint8_t)STROBE_PIV_EXP_OUTDOOR) return false;
    if (c->gap_us < STROBE_PIV_GAP_MIN_US || c->gap_us > STROBE_PIV_GAP_MAX_US) return false;
    if (c->period_us < STROBE_PIV_PERIOD_MIN_US || c->period_us > STROBE_PIV_PERIOD_MAX_US) return false;
    if (c->fov_mm < STROBE_PIV_FOV_MIN_MM || c->fov_mm > STROBE_PIV_FOV_MAX_MM) return false;
    if (c->pulse_us < STROBE_PIV_PULSE_MIN_US || c->pulse_us > STROBE_PIV_PULSE_MAX_US) return false;
    if (c->pair2_us != 0u &&
        (c->pair2_us < STROBE_PIV_PAIR2_MIN_US || c->pair2_us > STROBE_PIV_PAIR2_MAX_US)) {
        return false;
    }
    if (c->max_frames < STROBE_PIV_MAX_FRAMES_MIN || c->max_frames > STROBE_PIV_MAX_FRAMES_MAX) return false;
    if (c->period_us <= c->gap_us + 200u) return false;
    if (mf_is_outdoor(c)) {
        if (c->outdoor_hold_us < STROBE_PIV_OUTDOOR_HOLD_MIN_US ||
            c->outdoor_hold_us > STROBE_PIV_OUTDOOR_HOLD_MAX_US) {
            return false;
        }
        if ((uint32_t)c->outdoor_hold_us >= c->period_us - (uint32_t)STROBE_PIV_GAP_MIN_US) {
            return false;
        }
        if (c->outdoor_max_hold0_us < c->outdoor_hold_us ||
            c->outdoor_max_hold0_us > STROBE_PIV_OUTDOOR_MAX_HOLD0_MAX_US) {
            return false;
        }
    }
    return true;
}

static uint32_t mf_total_cam_us(uint32_t hold0_us, uint32_t period_us, uint8_t fc) {
    return hold0_us + (uint32_t)(fc - 1u) * period_us;
}

static uint32_t mf_round_div(uint32_t um, float v_mps) {
    return (uint32_t)((float)um / v_mps + 0.5f);
}

// Frame holds run from FIRE, but profile timestamps run from GPIO25 rise.
// Allow 4..5 us gate latency plus a microsecond for PIO loop quantization.
#define MF_GATE_MAX_US (STROBE_PIO_GATE_TO_EDGE_US + 1u)
#define MF_CLOSE_US    (15u + MF_GATE_MAX_US + 1u)

// Minimum Phase B rising edge that strictly clears strobe_live_watch_plan()'s
// [28000, freeze_rel + 6000) us tail-slack dead zone (+4 us safety margin).
static uint32_t mf_min_phase_b_rise(const uint32_t *t, const uint32_t *w, uint32_t n) {
    uint32_t last_w = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        if (t[i] < (uint32_t)STROBE_LIVE_WATCH_MAX_US) last_w = i;
        else break;
    }
    const uint32_t last_end = t[last_w] + 4u + w[last_w];
    uint32_t freeze_rel = (uint32_t)STROBE_LIVE_WATCH_MAX_US;
    if (last_end + (uint32_t)STROBE_LIVE_POST_US > freeze_rel) {
        freeze_rel = last_end + (uint32_t)STROBE_LIVE_POST_US;
    }
    return freeze_rel + (uint32_t)STROBE_LIVE_TAIL_MIN_SLACK_US;
}

static strobe_plan_err_t mf_finalize(const strobe_multiframe_cfg_t *cfg,
                                     uint32_t eff_gap_us,
                                     const uint32_t *t, const uint32_t *w,
                                     const uint8_t *pf, uint32_t n,
                                     uint32_t hold0_us, uint8_t base_flags,
                                     strobe_profile_t *prof_out,
                                     strobe_frame_plan_t *fp_out) {
    if (n < 1u || n > STROBE_PROFILE_MAX_PULSES) return STROBE_PLAN_OVER_CHARGE;
    memset(prof_out, 0, sizeof(*prof_out));
    memset(fp_out, 0, sizeof(*fp_out));

    prof_out->count = n;
    for (uint32_t i = 0u; i < n; i++) {
        prof_out->width_us[i] = w[i];
        if (i + 1u < n) {
            if (t[i + 1u] <= t[i] + w[i]) return STROBE_PLAN_OVER_CHARGE;
            prof_out->gap_us[i] = t[i + 1u] - t[i] - w[i];
        }
        fp_out->pulse_frame_idx[i] = pf[i];
    }
    profile_finalize_derived(prof_out);

    if (strobe_validate_live_profile(prof_out, (uint32_t)STROBE_SW_MAX_US) != STROBE_BURST_OK) {
        return STROBE_PLAN_OVER_CHARGE;
    }

    const uint8_t strobe_frames = (uint8_t)(pf[n - 1u] + 1u);
    uint8_t frame_count = strobe_frames;
    uint8_t flags = base_flags;
    uint8_t bg_idx = 0xFFu;

    if (cfg->bg_frame &&
        frame_count < cfg->max_frames &&
        frame_count < STROBE_PIV_MAX_FRAMES_MAX &&
        mf_total_cam_us(hold0_us, cfg->period_us, (uint8_t)(frame_count + 1u)) <= CAM_HOLD_MAX_US) {
        bg_idx = frame_count;
        frame_count++;
        flags |= SHOT_FRAME_F_HAS_BG_FRAME;
    }
    if (mf_total_cam_us(hold0_us, cfg->period_us, frame_count) > CAM_HOLD_MAX_US) {
        return STROBE_PLAN_OVER_CHARGE;
    }

    fp_out->frame_count     = frame_count;
    fp_out->strobe_frames   = strobe_frames;
    fp_out->flags           = flags;
    fp_out->bg_frame_index  = bg_idx;
    fp_out->frame_gap_us    = (uint16_t)eff_gap_us;
    fp_out->frame_period_us = (uint16_t)cfg->period_us;
    fp_out->hold0_us        = hold0_us;
    fp_out->hold_rest_us    = cfg->period_us - eff_gap_us;
    return STROBE_PLAN_OK;
}

// 1.86 Outdoor Shutter Mode helpers:
// Ensure Phase B pulse fit even at extreme (outdoor_hold_us=110, pw=35..40 us)
// by raising eff_hold_rest_us only up to 76 + pw (<= 116 us; untouched at 120 us).
static uint32_t mf_outdoor_eff_hold_rest(const strobe_multiframe_cfg_t *c, uint32_t pw) {
    const uint32_t close_pad_b = (uint32_t)MF_CLOSE_US + (uint32_t)STROBE_LIVE_TAIL_MAX_LATE_US;
    const uint32_t min_hold    = (uint32_t)STROBE_PIV_OUTDOOR_OPEN_PAD_US + pw + close_pad_b;
    uint32_t h = (uint32_t)c->outdoor_hold_us;
    if (h < min_hold) h = min_hold;
    if (h > (uint32_t)STROBE_PIV_OUTDOOR_HOLD_MAX_US) h = (uint32_t)STROBE_PIV_OUTDOOR_HOLD_MAX_US;
    return h;
}

// Exclude [27781, 34000) even for narrow pulses. Wider pulses must also
// leave the full POST window at the latest (5 us) gated edge.
static uint32_t mf_outdoor_last_phase_a_rise(uint32_t pw) {
    const uint32_t reserved_width = pw > 15u ? pw : 15u;
    return STROBE_LIVE_WATCH_MAX_US - STROBE_LIVE_POST_US - MF_GATE_MAX_US - reserved_width;
}

// Check if `per` avoids the Phase A/B dead zone (a_lim, b_min) for all frames
// f = 1..max_strobe-1 using hold0 in [base_hold0, max_hold0].
static bool mf_outdoor_try_clean_period(uint32_t per, uint32_t base_hold0, uint32_t max_hold0,
                                        uint32_t a_lim, uint32_t b_min, uint8_t max_strobe,
                                        uint32_t *hold0_out) {
    for (uint8_t f = 1u; f < max_strobe; f++) {
        const uint32_t fall = base_hold0 + (uint32_t)f * per;
        if (fall >= b_min) {
            *hold0_out = base_hold0;
            return true;
        }
        if (fall > a_lim) {
            if (per < b_min - a_lim) return false;
            const uint32_t need_h0 = b_min - (uint32_t)f * per;
            if (need_h0 > max_hold0) return false;
            *hold0_out = (need_h0 > base_hold0) ? need_h0 : base_hold0;
            return true;
        }
    }
    *hold0_out = base_hold0;
    return true;
}

// Check that at least the first Phase B frame at (per, h0) fits within
// CAM_HOLD_MAX_US, max_span, and optional FOV cap (fov_um == 0 => no FOV cap).
static bool mf_outdoor_fits_phase_b(uint32_t per, uint32_t h0, uint32_t eff_hold_rest,
                                    uint32_t pw, uint32_t b_min, uint8_t max_strobe,
                                    bool bg_frame, uint32_t max_span,
                                    float speed_mps, float fov_um) {
    const uint32_t close_pad_b = (uint32_t)MF_CLOSE_US + (uint32_t)STROBE_LIVE_TAIL_MAX_LATE_US;
    for (uint8_t f = 1u; f < max_strobe; f++) {
        const uint32_t fall = h0 + (uint32_t)f * per;
        if (fall < b_min) continue;
        const uint8_t need_fc = (uint8_t)(f + 1u + (bg_frame ? 1u : 0u));
        if (mf_total_cam_us(h0, per, need_fc) > (uint32_t)CAM_HOLD_MAX_US) return false;
        const uint32_t t_lo = fall - eff_hold_rest + (uint32_t)STROBE_PIV_OUTDOOR_OPEN_PAD_US;
        if (t_lo > max_span) return false;
        if (fov_um > 0.0f) {
            const uint32_t max_in = fall - pw - close_pad_b;
            const uint32_t tr = (max_in <= max_span) ? max_in : max_span;
            if (speed_mps * (float)tr >= fov_um) return false;
        }
        return true;
    }
    return false;
}

// Resolve (eff_period, hold0) for Outdoor frames that cross the Phase A/B
// tail-slack dead zone (pa_clean, first_tail):
//   1. Keep requested period_us when clean within [base_hold0, max_hold0]
//      (6750/8350/11500 us stay untouched with hold0 <= 666 us at default pw).
//   2. Otherwise widen to the next clean canonical cadence {6750, 8350, 11500}
//      (5500->6750, 7550->8350, 9500->11500) so Mira220 readout slack grows
//      strictly and zero dark holes occur.
//   3. Otherwise pick the exact smallest clean period > req_per (<= 25000 us)
//      within the allowed hold0 range.
//   4. Otherwise keep (req_per, base_hold0) and stop cleanly in Phase A.
static void mf_outdoor_resolve_period_and_hold0(uint32_t req_per, uint32_t base_hold0,
                                                uint32_t max_hold0, uint32_t eff_hold_rest,
                                                uint32_t pw, uint8_t max_strobe,
                                                bool bg_frame, uint32_t max_span,
                                                float speed_mps, float fov_um,
                                                uint32_t *per_out, uint32_t *hold0_out) {
    const uint32_t close_pad_b = (uint32_t)MF_CLOSE_US + (uint32_t)STROBE_LIVE_TAIL_MAX_LATE_US;
    const uint32_t pa_clean    = mf_outdoor_last_phase_a_rise(pw);
    const uint32_t first_tail  = (uint32_t)STROBE_LIVE_WATCH_MAX_US
                               + (uint32_t)STROBE_LIVE_TAIL_MIN_SLACK_US;
    const uint32_t a_lim = pa_clean + eff_hold_rest - (uint32_t)STROBE_PIV_OUTDOOR_OPEN_PAD_US;
    const uint32_t b_min = first_tail + pw + close_pad_b;

    uint32_t h0 = base_hold0;
    if (mf_outdoor_try_clean_period(req_per, base_hold0, max_hold0, a_lim, b_min, max_strobe, &h0)) {
        if (h0 == base_hold0 ||
            mf_outdoor_fits_phase_b(req_per, h0, eff_hold_rest, pw, b_min, max_strobe,
                                    bg_frame, max_span, speed_mps, fov_um)) {
            *per_out   = req_per;
            *hold0_out = h0;
            return;
        }
        *per_out   = req_per;
        *hold0_out = base_hold0;
        return;
    }

    static const uint32_t k_clean[] = { 6750u, 8350u, 11500u };
    for (size_t i = 0u; i < sizeof(k_clean) / sizeof(k_clean[0]); i++) {
        const uint32_t cand = k_clean[i];
        if (cand <= req_per || cand > (uint32_t)STROBE_PIV_PERIOD_MAX_US) continue;
        uint32_t ch0 = base_hold0;
        if (mf_outdoor_try_clean_period(cand, base_hold0, max_hold0, a_lim, b_min, max_strobe, &ch0) &&
            mf_outdoor_fits_phase_b(cand, ch0, eff_hold_rest, pw, b_min, max_strobe,
                                    bg_frame, max_span, speed_mps, fov_um)) {
            *per_out   = cand;
            *hold0_out = ch0;
            return;
        }
    }

    const uint32_t min_per = b_min - a_lim;
    for (uint32_t f = 5u; f >= 1u; f--) {
        if (f >= (uint32_t)max_strobe) continue;
        uint32_t lo = min_per;
        // Frame f can just reach B at max_hold0; frame f-1 must still
        // fit A at base_hold0. try_clean_period chooses the least hold
        // that bridges the gap at that cadence.
        if (b_min > max_hold0) {
            const uint32_t need = (b_min - max_hold0 + f - 1u) / f;
            if (need > lo) lo = need;
        }
        uint32_t hi = (uint32_t)STROBE_PIV_PERIOD_MAX_US;
        if (f >= 2u) {
            if (a_lim <= base_hold0) continue;
            const uint32_t lim = (a_lim - base_hold0) / (f - 1u);
            if (lim < hi) hi = lim;
        }
        if (lo > hi) continue;
        const uint32_t cand = (req_per >= lo) ? req_per : lo;
        uint32_t ch0 = base_hold0;
        if (cand <= hi &&
            mf_outdoor_try_clean_period(cand, base_hold0, max_hold0, a_lim, b_min, max_strobe, &ch0) &&
            mf_outdoor_fits_phase_b(cand, ch0, eff_hold_rest, pw, b_min, max_strobe,
                                    bg_frame, max_span, speed_mps, fov_um)) {
            *per_out   = cand;
            *hold0_out = ch0;
            return;
        }
    }

    *per_out   = req_per;
    *hold0_out = base_hold0;
}

// Fill frames f = 1..max_strobe-1 with strictly 1 pulse/frame in Outdoor Mode
// and zero dark holes (stops cleanly via break on dead-zone, FOV, span, or charge).
static uint32_t mf_outdoor_fill_frames(const strobe_multiframe_cfg_t *c_use,
                                       uint32_t eff_gap, uint32_t hold0,
                                       uint32_t pw, uint8_t max_strobe,
                                       float speed_mps, float fov_um,
                                       uint32_t *t, uint32_t *w, uint8_t *pf,
                                       uint32_t n) {
    const uint32_t close_pad_b = (uint32_t)MF_CLOSE_US + (uint32_t)STROBE_LIVE_TAIL_MAX_LATE_US;
    const uint32_t max_span    = (uint32_t)STROBE_LIVE_SPAN_MAX_US
                               - pw - PIO_STARTUP_US - STROBE_PIO_IRQ_AFTER_LAST_US;
    const uint32_t pa_clean    = mf_outdoor_last_phase_a_rise(pw);
    const uint32_t first_tail  = (uint32_t)STROBE_LIVE_WATCH_MAX_US
                               + (uint32_t)STROBE_LIVE_TAIL_MIN_SLACK_US;

    for (uint8_t f = 1u; f < max_strobe && n < STROBE_PROFILE_MAX_PULSES; f++) {
        const uint8_t need_fc = (uint8_t)(f + 1u + (c_use->bg_frame ? 1u : 0u));
        if (mf_total_cam_us(hold0, c_use->period_us, need_fc) > (uint32_t)CAM_HOLD_MAX_US) break;

        const uint32_t t_open = hold0 + (uint32_t)(f - 1u) * c_use->period_us + eff_gap;
        const uint32_t t_fall = hold0 + (uint32_t)f * c_use->period_us;
        const uint32_t t_lo   = t_open + (uint32_t)STROBE_PIV_OUTDOOR_OPEN_PAD_US;
        if (t_lo > max_span) break;

        const uint32_t max_in_frame = t_fall - pw - close_pad_b;
        uint32_t tr = (max_in_frame <= max_span) ? max_in_frame : max_span;
        if (tr > pa_clean && tr < first_tail) tr = pa_clean;
        if (tr < t_lo) break;
        if (f >= 2u && fov_um > 0.0f && speed_mps * (float)tr >= fov_um) break;
        if (tr < t[n - 1u] + w[n - 1u] + (uint32_t)STROBE_MIN_GAP_US) break;
        if ((n + 1u) * pw * 9u > 6000u) break;

        t[n] = tr; w[n] = pw; pf[n] = f; n++;
    }
    return n;
}

// Place pulse `k` into frame >= `f_start` with boundary and dead-zone guards.
static bool mf_place_pulse(const strobe_multiframe_cfg_t *cfg,
                           uint32_t hold0_us, uint8_t max_strobe,
                           uint32_t *t, uint32_t *w, uint8_t *pf,
                           uint32_t k, uint32_t cand_t, uint32_t pw, uint8_t f_start) {
    uint32_t tr = cand_t;
    uint8_t f = f_start < 1u ? 1u : f_start;
    const uint32_t min_t = (k > 0u) ? (t[k - 1u] + w[k - 1u] + (uint32_t)STROBE_MIN_GAP_US) : 0u;
    while (f < max_strobe) {
        const uint32_t t_open = hold0_us + (uint32_t)(f - 1u) * cfg->period_us + cfg->gap_us;
        const uint32_t t_fall = hold0_us + (uint32_t)f * cfg->period_us;
        if (tr < t_open + 80u) tr = t_open + 100u;
        if (tr < min_t)        tr = min_t;
        uint32_t close_pad = 30u;
        if (tr + MF_GATE_MAX_US >= (uint32_t)STROBE_LIVE_WATCH_MAX_US) {
            const uint32_t mb = mf_min_phase_b_rise(t, w, k);
            if (tr < mb) tr = mb;
            close_pad = (uint32_t)MF_CLOSE_US + (uint32_t)STROBE_LIVE_TAIL_MAX_LATE_US;
        }
        if (tr + pw + close_pad > t_fall) {
            f++;
            continue;
        }
        if (tr + pw + PIO_STARTUP_US + STROBE_PIO_IRQ_AFTER_LAST_US > (uint32_t)STROBE_LIVE_SPAN_MAX_US) {
            return false;
        }
        t[k]  = tr;
        w[k]  = pw;
        pf[k] = f;
        return true;
    }
    return false;
}

static strobe_plan_err_t mf_plan_5pulse(const strobe_multiframe_cfg_t *cfg,
                                        uint32_t pw, uint32_t p1, const uint32_t raw[3],
                                        strobe_profile_t *prof_out,
                                        strobe_frame_plan_t *fp_out) {
    const uint32_t hold0 = p1 + pw + MF_CLOSE_US;
    const uint8_t max_strobe = (cfg->bg_frame && cfg->max_frames >= 3u)
                             ? (uint8_t)(cfg->max_frames - 1u) : cfg->max_frames;
    uint32_t t[STROBE_PROFILE_MAX_PULSES];
    uint32_t w[STROBE_PROFILE_MAX_PULSES];
    uint8_t  pf[STROBE_PROFILE_MAX_PULSES];
    t[0] = 0u; w[0] = pw; pf[0] = 0u;
    t[1] = p1; w[1] = pw; pf[1] = 0u;
    uint32_t n = 2u;
    for (uint32_t j = 0u; j < 3u; j++) {
        if (!mf_place_pulse(cfg, hold0, max_strobe, t, w, pf, n, raw[j], pw,
                            (j == 0u) ? 1u : pf[n - 1u])) {
            break;
        }
        n++;
    }
    return mf_finalize(cfg, cfg->gap_us, t, w, pf, n, hold0, SHOT_FRAME_F_PIV_STRADDLE, prof_out, fp_out);
}

strobe_plan_err_t strobe_plan_multiframe_fixed(const strobe_multiframe_cfg_t *cfg,
                                               strobe_profile_t *prof_out,
                                               strobe_frame_plan_t *fp_out) {
    if (!mf_cfg_valid(cfg) || !prof_out || !fp_out) return STROBE_PLAN_BAD_SPEED;
    const uint32_t pw = cfg->pulse_us;

    if (mf_is_outdoor(cfg)) {
        strobe_multiframe_cfg_t c_use = *cfg;
        const uint32_t eff_hold_rest = mf_outdoor_eff_hold_rest(cfg, pw);
        const uint8_t max_strobe_all = (cfg->bg_frame && cfg->max_frames >= 3u)
                                     ? (uint8_t)(cfg->max_frames - 1u) : cfg->max_frames;
        const uint8_t target_strobe  = (max_strobe_all > 3u) ? 3u : max_strobe_all;
        const uint32_t max_span      = (uint32_t)STROBE_LIVE_SPAN_MAX_US
                                     - pw - PIO_STARTUP_US - STROBE_PIO_IRQ_AFTER_LAST_US;

        uint32_t t[STROBE_PROFILE_MAX_PULSES];
        uint32_t w[STROBE_PROFILE_MAX_PULSES];
        uint8_t  pf[STROBE_PROFILE_MAX_PULSES];
        t[0] = 0u; w[0] = pw; pf[0] = 0u;
        uint32_t n = 1u;
        // f0 is watched; only f1..N need the Phase B lateness allowance.
        uint32_t base_hold0 = cfg->outdoor_hold_us;

        const uint32_t min_p1    = pw + (uint32_t)STROBE_MIN_GAP_US;
        const uint32_t min_h0_2p = min_p1 + pw + (uint32_t)MF_CLOSE_US;
        if ((uint32_t)cfg->outdoor_max_hold0_us >= min_h0_2p) {
            uint32_t p1 = 850u;
            if (p1 + pw + (uint32_t)MF_CLOSE_US > (uint32_t)cfg->outdoor_max_hold0_us) {
                p1 = (uint32_t)cfg->outdoor_max_hold0_us - pw - (uint32_t)MF_CLOSE_US;
            }
            t[1] = p1; w[1] = pw; pf[1] = 0u;
            n = 2u;
            base_hold0 = p1 + pw + (uint32_t)MF_CLOSE_US;
            if (base_hold0 < cfg->outdoor_hold_us) base_hold0 = cfg->outdoor_hold_us;
        }

        const uint32_t max_h0 = cfg->outdoor_max_hold0_us;
        uint32_t eff_period = c_use.period_us;
        uint32_t hold0      = base_hold0;
        mf_outdoor_resolve_period_and_hold0(c_use.period_us, base_hold0, max_h0, eff_hold_rest,
                                            pw, target_strobe, c_use.bg_frame, max_span,
                                            0.0f, 0.0f, &eff_period, &hold0);
        c_use.period_us = eff_period;
        const uint32_t eff_gap = eff_period - eff_hold_rest;
        n = mf_outdoor_fill_frames(&c_use, eff_gap, hold0, pw, target_strobe,
                                   0.0f, 0.0f, t, w, pf, n);
        return mf_finalize(&c_use, eff_gap, t, w, pf, n, hold0,
                           SHOT_FRAME_F_MOVIE_MODE, prof_out, fp_out);
    }

    const uint32_t hold0 = 850u + pw + MF_CLOSE_US;
    const uint32_t f1_min = hold0 + cfg->gap_us + 80u;
    const uint32_t shift = (1250u < f1_min) ? ((hold0 + cfg->gap_us + 100u) - 1250u) : 0u;
    const uint32_t raw[3] = { 1250u + shift, 2550u + shift, 4350u + shift };
    return mf_plan_5pulse(cfg, pw, 850u, raw, prof_out, fp_out);
}

strobe_plan_err_t strobe_plan_multiframe(float speed_mps,
                                         const strobe_multiframe_cfg_t *cfg,
                                         strobe_profile_t *prof_out,
                                         strobe_frame_plan_t *fp_out) {
    if (!mf_cfg_valid(cfg) || !prof_out || !fp_out) return STROBE_PLAN_BAD_SPEED;
    if (!isfinite(speed_mps) || speed_mps < STROBE_PIV_V_MIN_MPS ||
        speed_mps > STROBE_V_MAX_MPS) {
        return STROBE_PLAN_BAD_SPEED;
    }

    float v_extra_f1 = 0.0f, v_fast = 0.0f;
    strobe_multiframe_crossovers(cfg->period_us, &v_extra_f1, &v_fast);

    if (mf_is_outdoor(cfg)) {
        strobe_multiframe_cfg_t c_use = *cfg;
        const uint8_t max_strobe = (cfg->bg_frame && cfg->max_frames >= 3u)
                                 ? (uint8_t)(cfg->max_frames - 1u) : cfg->max_frames;
        const uint32_t pw            = (speed_mps < 4.0f) ? 15u : cfg->pulse_us;
        const uint32_t eff_hold_rest = mf_outdoor_eff_hold_rest(cfg, pw);
        const float    fov_um        = (float)cfg->fov_mm * 1000.0f;
        const uint32_t max_span      = (uint32_t)STROBE_LIVE_SPAN_MAX_US
                                     - pw - PIO_STARTUP_US - STROBE_PIO_IRQ_AFTER_LAST_US;
        const uint32_t first_tail    = (uint32_t)STROBE_LIVE_WATCH_MAX_US
                                     + (uint32_t)STROBE_LIVE_TAIL_MIN_SLACK_US;

        uint32_t t[STROBE_PROFILE_MAX_PULSES];
        uint32_t w[STROBE_PROFILE_MAX_PULSES];
        uint8_t  pf[STROBE_PROFILE_MAX_PULSES];
        t[0] = 0u; w[0] = pw; pf[0] = 0u;
        uint32_t n = 1u;
        uint32_t base_hold0 = cfg->outdoor_hold_us;

        uint32_t p1 = mf_round_div(54000u, speed_mps);
        const uint32_t min_p1 = pw + (uint32_t)STROBE_MIN_GAP_US;
        if (p1 < min_p1) p1 = min_p1;
        const uint32_t hold0_2p = p1 + pw + (uint32_t)MF_CLOSE_US;
        if (speed_mps >= v_fast && hold0_2p <= (uint32_t)cfg->outdoor_max_hold0_us) {
            t[1] = p1; w[1] = pw; pf[1] = 0u;
            n = 2u;
            if (hold0_2p > base_hold0) base_hold0 = hold0_2p;
        }

        uint32_t eff_period = c_use.period_us;
        uint32_t hold0      = base_hold0;
        const uint32_t max_h0 = cfg->outdoor_max_hold0_us;
        if (max_strobe >= 3u && speed_mps * (float)first_tail < fov_um) {
            mf_outdoor_resolve_period_and_hold0(c_use.period_us, base_hold0, max_h0, eff_hold_rest,
                                                pw, max_strobe, c_use.bg_frame, max_span,
                                                speed_mps, fov_um, &eff_period, &hold0);
        }
        c_use.period_us = eff_period;
        const uint32_t eff_gap = eff_period - eff_hold_rest;
        n = mf_outdoor_fill_frames(&c_use, eff_gap, hold0, pw, max_strobe,
                                   speed_mps, fov_um, t, w, pf, n);
        return mf_finalize(&c_use, eff_gap, t, w, pf, n, hold0,
                           SHOT_FRAME_F_MOVIE_MODE, prof_out, fp_out);
    }

    if (cfg->pair2_us == 0u && speed_mps >= v_fast) {
        const uint32_t pw = cfg->pulse_us;
        const uint32_t dt_piv = (speed_mps <= 45.0f) ? 350u
                              : ((speed_mps <= 58.0f) ? 550u : 900u);
        const uint32_t p1 = mf_round_div(60000u, speed_mps);
        const uint32_t p2 = p1 + dt_piv;
        const uint32_t p3 = p2 + mf_round_div(75000u, speed_mps);
        const uint32_t p4 = p3 + mf_round_div(105000u, speed_mps);
        const uint32_t raw[3] = { p2, p3, p4 };
        return mf_plan_5pulse(cfg, pw, p1, raw, prof_out, fp_out);
    }

    // Regime 2 (Chips / pair2 unified >= 7 m/s) & Regime 3 (Putts / slow < 7 m/s).
    uint32_t t[STROBE_PROFILE_MAX_PULSES];
    uint32_t w[STROBE_PROFILE_MAX_PULSES];
    uint8_t  pf[STROBE_PROFILE_MAX_PULSES];
    const uint8_t max_strobe = (cfg->bg_frame && cfg->max_frames >= 3u)
                             ? (uint8_t)(cfg->max_frames - 1u) : cfg->max_frames;
    // 1.81: 15 us (< 4.0 m/s) keeps MidB200 putter cores unclipped (1.485 mC @ 11 frames).
    const uint32_t pw    = (speed_mps < 4.0f) ? 15u : cfg->pulse_us;
    const uint32_t hold0 = (pw + 25u > 50u) ? (pw + 25u) : 50u;
    uint32_t dt_piv      = (speed_mps < 7.0f) ? 3000u : 700u;
    const uint32_t f1_max_tr = hold0 + cfg->period_us - pw - 30u;
    if (dt_piv > f1_max_tr) dt_piv = f1_max_tr;
    const float    fov_um = (float)cfg->fov_mm * 1000.0f;

    t[0] = 0u; w[0] = pw; pf[0] = 0u;
    uint32_t n = 1u;

    if (!mf_place_pulse(cfg, hold0, max_strobe, t, w, pf, n, dt_piv, pw, 1u)) {
        return STROBE_PLAN_OVER_CHARGE;
    }
    n++;
    if (cfg->pair2_us > 0u) {
        // 1.85 (FW-2): Opt-in dual flash pair (0.7, pair2_us) inside f1 for
        // speed_mps >= 7.0 m/s, subject to >= 45 mm non-overlap and f1 window guards.
        if (speed_mps >= 7.0f && pf[1] == 1u &&
            speed_mps * (float)cfg->pair2_us >= 45000.0f) {
            const uint32_t t_fall1 = hold0 + cfg->period_us;
            const uint32_t p2      = t[1] + (uint32_t)cfg->pair2_us;
            if (p2 >= t[1] + pw + (uint32_t)STROBE_MIN_GAP_US &&
                p2 + pw + 30u <= t_fall1 &&
                p2 + MF_GATE_MAX_US < (uint32_t)STROBE_LIVE_WATCH_MAX_US &&
                (n + 1u) * pw * 9u <= 6000u) {
                t[n] = p2; w[n] = pw; pf[n] = 1u; n++;
            }
        }
    } else if (speed_mps >= v_extra_f1) {
        const uint32_t t_fall1 = hold0 + cfg->period_us;
        const uint32_t cand2   = t[1] + mf_round_div(75000u, speed_mps);
        if (cand2 >= t[1] + pw + (uint32_t)STROBE_MIN_GAP_US && cand2 + pw <= t_fall1 - 30u) {
            t[n] = cand2; w[n] = pw; pf[n] = 1u; n++;
        }
    }

    for (uint8_t f = 2u; f < max_strobe && n < STROBE_PROFILE_MAX_PULSES; f++) {
        const uint8_t need_fc = (uint8_t)(f + 1u + (cfg->bg_frame ? 1u : 0u));
        if (mf_total_cam_us(hold0, cfg->period_us, need_fc) > CAM_HOLD_MAX_US) break;

        const uint32_t t_open = hold0 + (uint32_t)(f - 1u) * cfg->period_us + cfg->gap_us;
        const uint32_t t_fall = hold0 + (uint32_t)f * cfg->period_us;
        uint32_t tr = t_open + 100u;
        if (speed_mps * (float)tr >= fov_um) break;

        if (tr + MF_GATE_MAX_US >= (uint32_t)STROBE_LIVE_WATCH_MAX_US) {
            const uint32_t mb = mf_min_phase_b_rise(t, w, n);
            if (tr < mb) {
                if (mb + pw <= t_fall - 30u && mb >= t_open + 80u) tr = mb;
                else continue;
            }
        }
        if (speed_mps * (float)tr >= fov_um) break;
        if (tr < t[n - 1u] + w[n - 1u] + (uint32_t)STROBE_MIN_GAP_US) continue;
        // The tail's hardware interlock samples GPIO10 at the rising edge;
        // also keep the full pulse inside the hold at worst launch lateness.
        if (tr + pw + MF_CLOSE_US + STROBE_LIVE_TAIL_MAX_LATE_US > t_fall) continue;
        if (tr + pw + PIO_STARTUP_US + STROBE_PIO_IRQ_AFTER_LAST_US > (uint32_t)STROBE_LIVE_SPAN_MAX_US)
            break;
        // 9 A * 1 us = 9 uC; 6.0 mC cap = 6000 uC.
        if ((n + 1u) * pw * 9u > 6000u) break;

        t[n] = tr; w[n] = pw; pf[n] = f; n++;
    }

    return mf_finalize(cfg, cfg->gap_us, t, w, pf, n, hold0,
                       (uint8_t)(SHOT_FRAME_F_PIV_STRADDLE | SHOT_FRAME_F_MOVIE_MODE),
                       prof_out, fp_out);
}

strobe_plan_err_t strobe_plan_multiframe_putter(const strobe_multiframe_cfg_t *cfg,
                                                strobe_profile_t *prof_out,
                                                strobe_frame_plan_t *fp_out) {
    if (!mf_cfg_valid(cfg) || !prof_out || !fp_out) return STROBE_PLAN_BAD_SPEED;

    strobe_multiframe_cfg_t c_use = *cfg;
    if (c_use.max_frames > 12u) c_use.max_frames = 12u;
    const uint8_t max_strobe = (c_use.bg_frame && c_use.max_frames >= 3u)
                             ? (uint8_t)(c_use.max_frames - 1u) : c_use.max_frames;

    // 15 us default for crisp slow-putt dimples (11 x 15 us x 9 A = 1.485 mC);
    // honour explicit piv_pulse_us > 10 us clamped safely to [10, 25] us.
    uint32_t pw = (c_use.pulse_us > STROBE_PIV_PULSE_DEFAULT_US) ? c_use.pulse_us : 15u;
    if (pw < 10u) pw = 10u;
    if (pw > 25u) pw = 25u;

    const uint32_t close_pad_b = (uint32_t)MF_CLOSE_US + (uint32_t)STROBE_LIVE_TAIL_MAX_LATE_US;
    const uint32_t max_span    = (uint32_t)STROBE_LIVE_SPAN_MAX_US
                               - pw - PIO_STARTUP_US - STROBE_PIO_IRQ_AFTER_LAST_US;

    if (mf_is_outdoor(&c_use)) {
        const uint32_t eff_hold_rest = mf_outdoor_eff_hold_rest(&c_use, pw);
        const uint32_t base_hold0    = c_use.outdoor_hold_us;
        const uint32_t max_h0        = c_use.outdoor_max_hold0_us;
        uint32_t eff_period = c_use.period_us;
        uint32_t hold0      = base_hold0;
        mf_outdoor_resolve_period_and_hold0(c_use.period_us, base_hold0, max_h0, eff_hold_rest,
                                            pw, max_strobe, c_use.bg_frame, max_span,
                                            0.0f, 0.0f, &eff_period, &hold0);
        c_use.period_us = eff_period;
        const uint32_t eff_gap = eff_period - eff_hold_rest;

        uint32_t t[STROBE_PROFILE_MAX_PULSES];
        uint32_t w[STROBE_PROFILE_MAX_PULSES];
        uint8_t  pf[STROBE_PROFILE_MAX_PULSES];
        t[0] = 0u; w[0] = pw; pf[0] = 0u;
        const uint32_t n = mf_outdoor_fill_frames(&c_use, eff_gap, hold0, pw, max_strobe,
                                                  0.0f, 0.0f, t, w, pf, 1u);
        return mf_finalize(&c_use, eff_gap, t, w, pf, n, hold0,
                           SHOT_FRAME_F_MOVIE_MODE, prof_out, fp_out);
    }

    uint32_t hold0             = (pw + 25u > 50u) ? (pw + 25u) : 50u;
    const uint32_t pa_clean    = (uint32_t)STROBE_LIVE_WATCH_MAX_US
                               - (uint32_t)STROBE_LIVE_POST_US - 4u - pw;
    const uint32_t first_tail  = (uint32_t)STROBE_LIVE_WATCH_MAX_US
                               + (uint32_t)STROBE_LIVE_TAIL_MIN_SLACK_US;

    // Keep the last watched pulse's POST inside WATCH_MAX, so the first
    // tail slot is known before assigning frames. If a whole exposure falls
    // in the forbidden interval (e.g. f6 at 5600 us), extend only the first
    // hold to let that frame close after a legal tail pulse. P0 stays at 0
    // and subsequent frame periods are unchanged. Never report a dark hole
    // as an illuminated frame.
    for (uint8_t f = 1u; f < max_strobe; ++f) {
        const uint32_t fall = hold0 + (uint32_t)f * c_use.period_us;
        if (fall >= first_tail + pw + close_pad_b) break;
        if (fall - c_use.period_us + c_use.gap_us + 80u > pa_clean) {
            const uint32_t need_h0 = hold0 + (first_tail + pw + close_pad_b - fall);
            if (f == 1u ||
                need_h0 + (uint32_t)(f - 2u) * c_use.period_us + c_use.gap_us + 80u <= pa_clean) {
                hold0 = need_h0;
            }
            break;
        }
    }

    uint32_t t[STROBE_PROFILE_MAX_PULSES];
    uint32_t w[STROBE_PROFILE_MAX_PULSES];
    uint8_t  pf[STROBE_PROFILE_MAX_PULSES];
    t[0] = 0u; w[0] = pw; pf[0] = 0u;
    uint32_t n = 1u;

    for (uint8_t f = 1u; f < max_strobe && n < STROBE_PROFILE_MAX_PULSES; f++) {
        const uint8_t need_fc = (uint8_t)(f + 1u + (c_use.bg_frame ? 1u : 0u));
        if (mf_total_cam_us(hold0, c_use.period_us, need_fc) > CAM_HOLD_MAX_US) break;

        const uint32_t t_open = hold0 + (uint32_t)(f - 1u) * c_use.period_us + c_use.gap_us;
        const uint32_t t_fall = hold0 + (uint32_t)f * c_use.period_us;
        const uint32_t max_in_frame = t_fall - pw - close_pad_b;
        if (t_open + 80u > max_span) break;

        uint32_t tr = (max_in_frame <= max_span) ? max_in_frame : max_span;
        if (tr > pa_clean && tr < first_tail) tr = pa_clean;
        if (tr < t_open + 80u ||
            tr < t[n - 1u] + w[n - 1u] + (uint32_t)STROBE_MIN_GAP_US) break;
        if ((n + 1u) * pw * 9u > 6000u) break;

        t[n] = tr; w[n] = pw; pf[n] = f; n++;
    }

    return mf_finalize(&c_use, c_use.gap_us, t, w, pf, n, hold0, SHOT_FRAME_F_MOVIE_MODE, prof_out, fp_out);
}

// ---------------------------------------------------------------------------
// 1.87 (FW-4): Compact speed-binned precomputed multi-frame schedule cache
// ---------------------------------------------------------------------------

static bool mf_cfg_equal(const strobe_multiframe_cfg_t *a, const strobe_multiframe_cfg_t *b) {
    return a->gap_us               == b->gap_us &&
           a->period_us            == b->period_us &&
           a->fov_mm               == b->fov_mm &&
           a->pulse_us             == b->pulse_us &&
           a->pair2_us             == b->pair2_us &&
           a->max_frames           == b->max_frames &&
           a->bg_frame             == b->bg_frame &&
           a->exposure_mode        == b->exposure_mode &&
           a->outdoor_hold_us      == b->outdoor_hold_us &&
           a->outdoor_max_hold0_us == b->outdoor_max_hold0_us;
}

static void mf_lut_pack(strobe_mf_lut_bin_t *dst,
                        const strobe_profile_t *prof,
                        const strobe_frame_plan_t *fp) {
    memset(dst, 0, sizeof(*dst));
    if (!prof || !fp || prof->count < 1u || prof->count > STROBE_PROFILE_MAX_PULSES) return;
    const uint32_t w0 = prof->width_us[0];
    if (w0 < STROBE_MIN_WIDTH_US || w0 > UINT8_MAX) return;
    for (uint32_t i = 0u; i < prof->count; i++) {
        if (prof->width_us[i] != w0) return;
        dst->t_rise_us[i]       = prof->t_rise_us[i];
        dst->pulse_frame_idx[i] = fp->pulse_frame_idx[i];
    }
    dst->hold0_us        = fp->hold0_us;
    dst->hold_rest_us    = fp->hold_rest_us;
    dst->frame_gap_us    = fp->frame_gap_us;
    dst->frame_period_us = fp->frame_period_us;
    dst->count           = (uint8_t)prof->count;
    dst->width_us        = (uint8_t)w0;
    dst->frame_count     = fp->frame_count;
    dst->strobe_frames   = fp->strobe_frames;
    dst->flags           = fp->flags;
    dst->bg_frame_index  = fp->bg_frame_index;
    dst->valid           = 1u;
}

void strobe_mf_lut_invalidate(strobe_mf_lut_t *lut) {
    if (!lut) return;
    lut->ready = false;
}

bool strobe_mf_lut_matches(const strobe_mf_lut_t *lut, const strobe_mf_lut_key_t *key) {
    if (!lut || !key || !lut->ready) return false;
    return lut->key.path_mm_bits == key->path_mm_bits &&
           lut->key.pattern_mode == key->pattern_mode &&
           lut->key.piv_mode     == key->piv_mode &&
           mf_cfg_equal(&lut->key.mf, &key->mf);
}

void strobe_mf_lut_build(strobe_mf_lut_t *lut, const strobe_mf_lut_key_t *key,
                         strobe_profile_t *scratch_prof,
                         strobe_frame_plan_t *scratch_fp) {
    if (!lut || !key || !scratch_prof || !scratch_fp) return;
    lut->ready = false;
    lut->key   = *key;
    memset(lut->bins, 0, sizeof(lut->bins));
    memset(&lut->fixed, 0, sizeof(lut->fixed));

    for (uint32_t b = 0u; b < STROBE_MF_LUT_BINS; b++) {
        const float v = (float)(STROBE_MF_LUT_V_MIN_MPS + b * STROBE_MF_LUT_V_STEP_MPS);
        if (strobe_plan_multiframe(v, &key->mf, scratch_prof, scratch_fp) == STROBE_PLAN_OK) {
            mf_lut_pack(&lut->bins[b], scratch_prof, scratch_fp);
        }
    }
    if (strobe_plan_multiframe_fixed(&key->mf, scratch_prof, scratch_fp) == STROBE_PLAN_OK) {
        mf_lut_pack(&lut->fixed, scratch_prof, scratch_fp);
    }
    lut->rebuild_count++;
    lut->ready = true;
}

bool strobe_mf_lut_lookup(const strobe_mf_lut_t *lut, bool fixed, float speed_mps,
                          strobe_profile_t *prof_out, strobe_frame_plan_t *fp_out) {
    if (!lut || !lut->ready || !prof_out || !fp_out) return false;

    const strobe_mf_lut_bin_t *src = NULL;
    if (fixed) {
        src = &lut->fixed;
    } else {
        if (!isfinite(speed_mps)) return false;
        float v = speed_mps;
        if (v < (float)STROBE_MF_LUT_V_MIN_MPS) v = (float)STROBE_MF_LUT_V_MIN_MPS;
        if (v > (float)STROBE_MF_LUT_V_MAX_MPS) v = (float)STROBE_MF_LUT_V_MAX_MPS;
        uint32_t idx = (uint32_t)((v - (float)STROBE_MF_LUT_V_MIN_MPS) /
                                  (float)STROBE_MF_LUT_V_STEP_MPS + 0.5f);
        if (idx >= STROBE_MF_LUT_BINS) idx = STROBE_MF_LUT_BINS - 1u;
        src = &lut->bins[idx];
    }
    if (!src->valid || src->count < 1u || src->count > STROBE_PROFILE_MAX_PULSES) return false;

    memset(prof_out, 0, sizeof(*prof_out));
    memset(fp_out, 0, sizeof(*fp_out));

    const uint32_t n  = (uint32_t)src->count;
    const uint32_t pw = (uint32_t)src->width_us;
    prof_out->count = n;
    for (uint32_t i = 0u; i < n; i++) {
        prof_out->width_us[i]    = pw;
        fp_out->pulse_frame_idx[i] = src->pulse_frame_idx[i];
        if (i + 1u < n) {
            if (src->t_rise_us[i + 1u] <= src->t_rise_us[i] + pw) return false;
            prof_out->gap_us[i] = src->t_rise_us[i + 1u] - src->t_rise_us[i] - pw;
        }
    }
    profile_finalize_derived(prof_out);
    if (strobe_validate_live_profile(prof_out, (uint32_t)STROBE_SW_MAX_US) != STROBE_BURST_OK) {
        return false;
    }

    fp_out->frame_count     = src->frame_count;
    fp_out->strobe_frames   = src->strobe_frames;
    fp_out->flags           = src->flags;
    fp_out->bg_frame_index  = src->bg_frame_index;
    fp_out->frame_gap_us    = src->frame_gap_us;
    fp_out->frame_period_us = src->frame_period_us;
    fp_out->hold0_us        = src->hold0_us;
    fp_out->hold_rest_us    = src->hold_rest_us;
    return true;
}
