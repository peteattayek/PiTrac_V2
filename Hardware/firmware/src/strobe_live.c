// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// strobe_live.c -- see strobe_live.h. No hardware access.

#include "strobe_live.h"
#include "board.h"

#include <math.h>
#include <string.h>

// Below STROBE_LIVE_PRE_MIN_SAMPLES of baseline the record cannot be judged.
// A run must be at least this long to count as current; a lone sample above the
// floor is ADC noise, not a pulse (the shortest pulse, 5 us, is >= 2 samples).
#define MEAS_MIN_RUN   2u
// Runs separated by at most this many below-floor samples are one pulse.
#define MEAS_MERGE_GAP 2u
// A pulse's settled level is the median of at most this many of its samples.
// Every pulse short enough to pass the clamp check fits; a longer one is
// STUCK_ON whatever its level, and its median covers its first samples only.
#define MEAS_MEDIAN_MAX 128u
_Static_assert(STROBE_LIVE_MAX_ON_US / STROBE_LIVE_SAMPLE_US <= MEAS_MEDIAN_MAX,
               "a pulse that passes the clamp check must fit the median");

// 2-pass 6-bit radix histogram for exact O(n + 128) 12-bit median selection
// (V161-F1: replaces O(n^2) insertion sort, 100% data-independent of sample
// ordering). n <= MEAS_MEDIAN_MAX (128 <= 255) fits in uint8_t; strobe_live_measure()
// is never re-entered and static keeps 64 bytes off the caller's stack.
static uint8_t s_hist[64];

float strobe_code_to_amps(float code) {
    return code * (ADC_VREF_V / ADC_FULL_SCALE) / STROBE_SENSE_V_PER_A;
}

float strobe_amps_to_code(float amps) {
    return amps * STROBE_SENSE_V_PER_A * (ADC_FULL_SCALE / ADC_VREF_V);
}

static uint16_t code_at(const uint16_t *s, size_t i) { return (uint16_t)(s[i] & 0x0FFFu); }

// Exact O(n + 128) 2-pass 6-bit radix selection of the `rank`-th smallest
// 12-bit ADC code in s[a .. a + n - 1] (0 <= rank < n <= 128).
static uint16_t select_12bit(const uint16_t *s, size_t a, size_t n, size_t rank) {
    memset(s_hist, 0, sizeof(s_hist));
    for (size_t i = 0; i < n; i++) {
        s_hist[(s[a + i] & 0x0FFFu) >> 6u]++;
    }
    size_t acc = 0u;
    uint16_t hi = 0u;
    for (; hi < 64u; hi++) {
        const size_t next = acc + (size_t)s_hist[hi];
        if (next > rank) break;
        acc = next;
    }
    const size_t rem = rank - acc;
    memset(s_hist, 0, sizeof(s_hist));
    for (size_t i = 0; i < n; i++) {
        const uint16_t c = (uint16_t)(s[a + i] & 0x0FFFu);
        if ((c >> 6u) == hi) s_hist[c & 63u]++;
    }
    acc = 0u;
    uint16_t lo = 0u;
    for (; lo < 64u; lo++) {
        acc += (size_t)s_hist[lo];
        if (acc > rem) break;
    }
    return (uint16_t)((hi << 6u) | lo);
}

// The median of the codes s[a..b], over at most MEAS_MEDIAN_MAX of them from a.
// V161-F1: Exact O(n + 128) 2-pass 6-bit radix select (bit-for-bit identical to
// full sort for all 12-bit codes, 100% immune to descending-plateau O(n^2) worst case!).
static float median_code(const uint16_t *s, size_t a, size_t b) {
    size_t n = b - a + 1u;
    if (n > MEAS_MEDIAN_MAX) n = MEAS_MEDIAN_MAX;
    if (n & 1u) return (float)select_12bit(s, a, n, n / 2u);

    // Even n: locate both ranks r0 = n/2 - 1 and r1 = n/2 in ONE coarse pass!
    const size_t r0 = n / 2u - 1u;
    const size_t r1 = r0 + 1u;
    memset(s_hist, 0, sizeof(s_hist));
    for (size_t i = 0; i < n; i++) {
        s_hist[(s[a + i] & 0x0FFFu) >> 6u]++;
    }
    size_t acc = 0u;
    uint16_t hi0 = 0u;
    for (; hi0 < 64u; hi0++) {
        const size_t next = acc + (size_t)s_hist[hi0];
        if (next > r0) break;
        acc = next;
    }
    const size_t rem0 = r0 - acc;
    uint16_t hi1 = hi0;
    if (acc + (size_t)s_hist[hi0] <= r1) {
        for (hi1 = (uint16_t)(hi0 + 1u); hi1 < 64u; hi1++) {
            if (s_hist[hi1] != 0u) break;
        }
    }

    memset(s_hist, 0, sizeof(s_hist));
    for (size_t i = 0; i < n; i++) {
        const uint16_t c = (uint16_t)(s[a + i] & 0x0FFFu);
        if ((c >> 6u) == hi0) s_hist[c & 63u]++;
    }
    uint16_t lo0 = 0u, lo1 = 0u;
    size_t facc = 0u;
    for (; lo0 < 64u; lo0++) {
        facc += (size_t)s_hist[lo0];
        if (facc > rem0) break;
    }
    if (hi1 == hi0) {
        const size_t rem1 = rem0 + 1u;
        lo1 = lo0;
        if (facc <= rem1) {
            for (lo1 = (uint16_t)(lo0 + 1u); lo1 < 64u; lo1++) {
                facc += (size_t)s_hist[lo1];
                if (facc > rem1) break;
            }
        }
    } else {
        // r1 is necessarily the minimum element of bucket hi1 (rem1 == 0).
        uint16_t min_lo = 63u;
        for (size_t i = 0; i < n; i++) {
            const uint16_t c = (uint16_t)(s[a + i] & 0x0FFFu);
            if ((c >> 6u) == hi1 && (c & 63u) < min_lo) min_lo = (uint16_t)(c & 63u);
        }
        lo1 = min_lo;
    }
    const uint16_t v0 = (uint16_t)((hi0 << 6u) | lo0);
    const uint16_t v1 = (uint16_t)((hi1 << 6u) | lo1);
    return 0.5f * ((float)v0 + (float)v1);
}

// Close one run [rs, re] into the record.
static void emit_run(const uint16_t *s, size_t rs, size_t re, float base, strobe_live_meas_t *m) {
    uint32_t count = (uint32_t)(re - rs + 1u);

    // Every quantity a FAULT is judged on -- the width, the plateau, and the
    // highest level held for two samples in a row -- is taken over EVERY run,
    // before the storage limit below: a verdict must not depend on whether the
    // run fits the array. Until 2026-10-15 the width and the plateau came from
    // the 16 stored runs only, so a long or over-current 17th run read as NOISY
    // instead of latching STROBE_CLAMP or STROBE_OVERCURRENT (the plateau case
    // found by independent review, 2026-10-15).
    if (count * STROBE_LIVE_SAMPLE_US > m->max_width_us)
        m->max_width_us = count * STROBE_LIVE_SAMPLE_US;
    uint16_t held = 0;
    for (size_t i = rs; i < re; i++) {
        uint16_t lo = code_at(s, i) < code_at(s, i + 1u) ? code_at(s, i) : code_at(s, i + 1u);
        if (lo > held) held = lo;
    }
    float held_a = strobe_code_to_amps((float)held - base);
    if (held_a > m->max_held_a) m->max_held_a = held_a;

    size_t a = rs, b = re;
    bool short_run = count < 4u;
    if (!short_run) { a++; b--; }                   // drop the two edge samples
    // Exact integer accumulation (max sum <= 15200 * 4095 < 2^26 << 2^32 and << 2^53):
    // bit-for-bit identical to double summation without per-sample soft-double calls!
    uint32_t sum_u32 = 0u;
    for (size_t i = a; i <= b; i++) sum_u32 += (uint32_t)code_at(s, i);
    float mean   = (float)((double)sum_u32 / (double)(b - a + 1u));
    float amps   = strobe_code_to_amps(mean - base);
    if (m->n_pulses == 0u || amps > m->max_amps) m->max_amps = amps;

    uint32_t idx = m->n_pulses++;
    if (idx >= STROBE_BURST_MAX_PULSES) return;     // counted, not stored: NOISY

    uint16_t peak = 0;
    for (size_t i = rs; i <= re; i++) if (code_at(s, i) > peak) peak = code_at(s, i);
    float settled = median_code(s, a, b);

    strobe_pulse_meas_t *p = &m->pulse[idx];
    p->amps      = amps;
    p->settled_a = strobe_code_to_amps(settled - base);
    p->held_a    = held_a;
    p->peak_a    = strobe_code_to_amps((float)peak - base);
    p->start_us  = (uint32_t)rs * STROBE_LIVE_SAMPLE_US;
    p->width_us  = count * STROBE_LIVE_SAMPLE_US;
    p->samples   = count;
    p->short_run = short_run;

    // Shape: the first sample in time beyond the bounds (board.h). A short run
    // has no interior to settle on, so it is not judged; only the first
    // violation in the record is kept.
    if (short_run || m->shape != STROBE_SHAPE_CLEAN) return;
    float lvl = settled - base;
    if (lvl < 0.0f) lvl = 0.0f;
    const float margin = (float)STROBE_LIVE_SHAPE_MARGIN_CODES;
    const float hi = base + lvl * (1.0f + STROBE_LIVE_SHAPE_TOL) + margin;
    const float lo = base + lvl * (1.0f - STROBE_LIVE_SHAPE_TOL) - margin;
    for (size_t i = rs; i <= re; i++) {
        float c = (float)code_at(s, i);
        strobe_shape_t why = STROBE_SHAPE_CLEAN;
        float bound = 0.0f;
        if (c > hi)                          { why = STROBE_SHAPE_OVERSHOOT; bound = hi; }
        else if (i > rs && i < re && c < lo) { why = STROBE_SHAPE_DIP;       bound = lo; }
        if (why == STROBE_SHAPE_CLEAN) continue;
        m->shape           = why;
        m->shape_pulse     = idx;
        m->shape_at_us     = (uint32_t)i * STROBE_LIVE_SAMPLE_US;
        m->shape_a         = strobe_code_to_amps(c - base);
        m->shape_settled_a = p->settled_a;
        m->shape_limit_a   = strobe_code_to_amps(bound - base);
        return;
    }
}

void strobe_live_measure_window(const uint16_t *s, size_t n, size_t pre_n,
                                uint32_t fired_watched,
                                bool partial_window,
                                uint32_t boundary_allowed_start_us,
                                uint32_t boundary_max_width_us,
                                strobe_live_meas_t *m) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
    if (fired_watched < 1u || fired_watched > STROBE_BURST_MAX_PULSES)
        fired_watched = STROBE_BURST_MAX_PULSES;
    m->n_samples   = n;
    m->pre_samples = pre_n;
    m->fired       = fired_watched;
    m->verdict     = STROBE_VERDICT_NO_DATA;
    if (!s || pre_n < STROBE_LIVE_PRE_MIN_SAMPLES || n < pre_n + 4u) return;

    // Exact integer baseline sum (pre_n <= 15200 -> max sum < 2^26 << 2^32):
    // bit-for-bit identical to double summation, zero per-sample soft-double calls!
    uint32_t base_sum = 0u;
    for (size_t i = 0; i < pre_n; i++) base_sum += (uint32_t)code_at(s, i);
    float base = (float)((double)base_sum / (double)pre_n);
    m->baseline_code = base;

    // The floor is absolute: nothing in the record -- a spike least of all --
    // moves it (2026-10-13; strobe_live.h).
    float thr = base + (float)STROBE_LIVE_DETECT_MIN_CODES;
    m->threshold_code = (uint16_t)(thr > 4095.0f ? 4095.0f : thr);

    // V159-F1: Precompute EXACT integer ADC-code thresholds ONCE before the
    // single fused scan (zero floating-point ops or vdiv.f32 inside the
    // n-sample loop!):
    //   1. floor_min in [0..4096]: c >= floor_min  <=>  (float)c > thr
    //   2. stop_min  in [0..4096]: c >= stop_min   <=>  strobe_code_to_amps((float)c - base) > STROBE_LIVE_I_STOP_A
    // Both are mathematically and bit-for-bit identical across all 4,096
    // 12-bit ADC codes 0..4095 for every float `base`.
    uint16_t floor_min;
    if (thr < 0.0f) {
        floor_min = 0u;
    } else if (thr >= 4095.0f) {
        floor_min = 4096u;
    } else {
        floor_min = (uint16_t)((uint16_t)thr + 1u);
    }

    uint16_t stop_lo = 0u, stop_hi = 4096u;
    while (stop_lo < stop_hi) {
        uint16_t mid = (uint16_t)((stop_lo + stop_hi) >> 1u);
        if (strobe_code_to_amps((float)mid - base) > STROBE_LIVE_I_STOP_A) stop_hi = mid;
        else stop_lo = (uint16_t)(mid + 1u);
    }
    const uint16_t stop_min = stop_lo;
    // Mathematical theorem (verified exhaustively across all 4,096 codes & all
    // baselines in strobe_live_test.c): since base >= 0 and
    // strobe_code_to_amps(DETECT_MIN_CODES=12) = 0.0714 A << STROBE_LIVE_I_STOP_A (10.8 A),
    // any code c < floor_min satisfies c < stop_min unconditionally (floor_min <= stop_min).
    _Static_assert(STROBE_LIVE_DETECT_MIN_CODES <= 100u,
                   "floor_min <= stop_min proof assumes DETECT_MIN_CODES << I_STOP");

#if defined(__GNUC__)
#define SL_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define SL_UNLIKELY(x) (x)
#endif

    // V159-F1 + V160-F1: Unconditionally worst-case-bounded single-pass integer
    // scan over s[0..n-1] (zero float/vdiv per sample, zero 3-sample dark drain
    // penalty after isolated 11 A spikes, zero register-spilling slow path on
    // isolated 1-sample noise spikes!):
    //   - Using +4 offset indices (`ip4 = i + 4u`, `0` = none yet):
    //       * Two-of-three over-I_STOP occurs iff two samples >= stop_min are
    //         within distance <= 2 (`ip4 - last_stop_p4 <= 2u`), with earliest
    //         qualifying window start `(i >= 2u ? i - 2u : 0u)` (exact for all
    //         n >= 3, and we already require n >= pre_n + 4 >= 54).
    //       * Above-floor runs merge dips <= MEAS_MERGE_GAP (`ip4 - re_p4 <= 3u`);
    //         emit_run() runs ONLY when a real multi-sample run (`re_p4 > rs_p4`)
    //         closes -- NEVER on an isolated 1-sample noise spike!
    //   - Since any two above-floor samples with distance <= 3 merge into a
    //     counted run, ANY accepted STROBE_VERDICT_OK record of length n has at
    //     most ceil(n / 4) isolated spikes (each executing only the tiny inline
    //     branch, with ZERO effect on following dark samples!).
    uint16_t peak = 0;
    size_t peak_i = 0;
    bool early = false;        // a run that starts inside the baseline window
    size_t rs_p4 = 0u, re_p4 = 0u;
    size_t last_stop_p4 = 0u;
    size_t last_rs = 0, last_re = 0;
    bool have_last_run = false;

    for (size_t i = 0; i < n; i++) {
        const uint16_t c = (uint16_t)(s[i] & 0x0FFFu);
        if (SL_UNLIKELY(c > peak)) { peak = c; peak_i = i; }
        if (c >= floor_min) {
            const size_t ip4 = i + 4u;
            if (c >= stop_min) {
                if (SL_UNLIKELY(ip4 - last_stop_p4 <= 2u && !m->over_2of3)) {
                    m->over_2of3    = true;
                    m->over_2of3_us = (uint32_t)(i >= 2u ? i - 2u : 0u) * STROBE_LIVE_SAMPLE_US;
                }
                last_stop_p4 = ip4;
            }
            if (ip4 - re_p4 <= MEAS_MERGE_GAP + 1u) {
                re_p4 = ip4;
            } else {
                if (SL_UNLIKELY(re_p4 > rs_p4)) {
                    const size_t r0 = rs_p4 - 4u, r1 = re_p4 - 4u;
                    if (r0 < pre_n) early = true;
                    emit_run(s, r0, r1, base, m);
                    last_rs = r0; last_re = r1; have_last_run = true;
                }
                rs_p4 = re_p4 = ip4;
            }
        }
    }
#undef SL_UNLIKELY
    m->peak_code = peak;
    m->peak_us   = (uint32_t)peak_i * STROBE_LIVE_SAMPLE_US;

    const bool have = (re_p4 != 0u);
    const size_t rs = have ? (rs_p4 - 4u) : 0u;
    const size_t re = have ? (re_p4 - 4u) : 0u;
    if (have && re - rs + 1u >= MEAS_MIN_RUN) {
        if (rs < pre_n) early = true;
        emit_run(s, rs, re, base, m);
        last_rs = rs; last_re = re; have_last_run = true;
    }
    // A real run reaching the last sample, not a lone noise sample there.
    m->on_at_end = have && re == n - 1u && re - rs + 1u >= MEAS_MIN_RUN;
    m->detected  = m->n_pulses > 0u;

    // WP5 D3 boundary-straddling unwatched pulse check: ONLY when watching a
    // strict prefix of a >28 ms burst, tolerate a legitimate run reaching the
    // end of the window if it began at/after the scheduled unwatched pulse rise,
    // stays within the pulse's expected width (+margin) and clamp ceiling, and
    // adds at most 1 run beyond `fired_watched`. Overcurrent, clamp width,
    // baseline, and early checks still apply across all `n` samples unchanged!
    bool boundary_ok = false;
    if (partial_window && m->on_at_end && have_last_run && last_re == n - 1u) {
        const uint32_t last_start_us = (uint32_t)last_rs * STROBE_LIVE_SAMPLE_US;
        const uint32_t last_width_us = (uint32_t)(last_re - last_rs + 1u) * STROBE_LIVE_SAMPLE_US;
        uint32_t bmax = (boundary_max_width_us > 0u &&
                         boundary_max_width_us <= (uint32_t)STROBE_LIVE_MAX_ON_US)
                      ? boundary_max_width_us : (uint32_t)STROBE_LIVE_MAX_ON_US;
        if (last_rs >= pre_n &&
            last_start_us >= boundary_allowed_start_us &&
            last_width_us <= bmax) {
            boundary_ok = true;
            if (m->shape != STROBE_SHAPE_CLEAN && m->shape_pulse == m->n_pulses - 1u) {
                m->shape           = STROBE_SHAPE_CLEAN;
                m->shape_pulse     = 0u;
                m->shape_at_us     = 0u;
                m->shape_a         = 0.0f;
                m->shape_settled_a = 0.0f;
                m->shape_limit_a   = 0.0f;
            }
        }
    }

    uint32_t stored = m->n_pulses < STROBE_BURST_MAX_PULSES ? m->n_pulses
                                                             : STROBE_BURST_MAX_PULSES;
    for (uint32_t k = 0; k < stored; k++) {
        const strobe_pulse_meas_t *p = &m->pulse[k];
        if (k == 0 || p->amps < m->min_amps)   m->min_amps = p->amps;
        m->charge_mc += p->amps * (float)p->width_us / 1000.0f;
    }
    // The peak check is over the WHOLE window, not just the runs: a sample this
    // far above the stop current is not ADC noise, whatever it belongs to.
    m->max_peak_a = strobe_code_to_amps((float)peak - base);

    // The held-level check is now implied by two of three (two samples in a row
    // over I_STOP always lie in some window of three), so no record can tell the
    // two apart. It is kept on purpose: the review recommended adding two of
    // three while retaining every existing check.
    const uint32_t max_runs = boundary_ok ? (fired_watched + 1u) : fired_watched;
    if (base > (float)STROBE_LIVE_BASELINE_MAX_CODES || early || (m->on_at_end && !boundary_ok) ||
        m->max_width_us > (uint32_t)STROBE_LIVE_MAX_ON_US) {
        m->verdict = STROBE_VERDICT_STUCK_ON;
    } else if (m->max_amps > STROBE_LIVE_I_STOP_A || m->max_held_a > STROBE_LIVE_I_STOP_A ||
               m->over_2of3 || m->max_peak_a > STROBE_LIVE_I_PEAK_STOP_A) {
        m->verdict = STROBE_VERDICT_OVERCURRENT;
    } else if (m->n_pulses > max_runs) {
        m->verdict = STROBE_VERDICT_NOISY;
    } else if (m->shape != STROBE_SHAPE_CLEAN) {
        m->verdict = STROBE_VERDICT_SHAPE;
    } else {
        m->verdict = STROBE_VERDICT_OK;
    }
}

void strobe_live_measure(const uint16_t *s, size_t n, size_t pre_n, uint32_t fired,
                         strobe_live_meas_t *m) {
    strobe_live_measure_window(s, n, pre_n, fired, false, 0u, 0u, m);
}

bool strobe_live_watch_plan(const uint32_t *t_rise_us,
                            const uint32_t *width_us,
                            const uint32_t *gap_us,
                            uint32_t count,
                            uint32_t duration_us,
                            uint32_t max_watch_us,
                            strobe_watch_plan_t *out) {
    if (!t_rise_us || !width_us || !gap_us || !out ||
        count < 1u || count > STROBE_BURST_MAX_PULSES) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (max_watch_us == 0u) return false;
    if (max_watch_us > (uint32_t)STROBE_LIVE_WATCH_MAX_US) {
        max_watch_us = (uint32_t)STROBE_LIVE_WATCH_MAX_US;
    }

    // Maximum freeze_rel_us that fits inside s_wave (STROBE_LIVE_WAVE_MAX_SAMPLES
    // x STROBE_LIVE_SAMPLE_US = 32,256 us) alongside the pre-FIRE baseline.
    const uint32_t wave_freeze_max =
        (uint32_t)STROBE_LIVE_WAVE_MAX_SAMPLES * (uint32_t)STROBE_LIVE_SAMPLE_US
        - (uint32_t)STROBE_LIVE_PRE_US;

    // F2 + F3: Include EVERY pulse whose rising edge starts < max_watch_us
    // (28,000 us) in Phase A so NO pre-28 ms or boundary-straddling pulse is
    // silently pushed into the unwatched tail.
    uint32_t n_watched = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        if (t_rise_us[i] < max_watch_us) n_watched = i + 1u;
        else break;
    }
    if (n_watched == 0u) return false;

    if (width_us[n_watched - 1u] > (uint32_t)STROBE_SW_MAX_US) return false;
    const uint32_t last_end = t_rise_us[n_watched - 1u] + 4u + width_us[n_watched - 1u];

    if (n_watched == count) {
        const uint32_t gated_dur = (duration_us < UINT32_MAX) ? (duration_us + 1u) : UINT32_MAX;
        const uint32_t base_end  = (gated_dur > last_end + 8u) ? gated_dur : (last_end + 8u);
        if (base_end > wave_freeze_max - (uint32_t)STROBE_LIVE_POST_US) return false;
        out->full_burst             = true;
        out->n_watched              = count;
        out->watch_end_us           = last_end;
        out->freeze_rel_us          = base_end + (uint32_t)STROBE_LIVE_POST_US;
        out->next_unwatched_rise_us = 0u;
        return true;
    }

    // Long D3 burst (Phase B unwatched tail exists at index `n_watched`).
    // Watch the FULL max_watch_us (28,000 us) including dark intervals (F2),
    // or last_end + POST_US if a boundary-straddling pulse extends just past 28 ms.
    const uint32_t watch_end = (last_end > max_watch_us) ? last_end : max_watch_us;
    uint32_t freeze_rel = max_watch_us;
    if (last_end + (uint32_t)STROBE_LIVE_POST_US > freeze_rel) {
        freeze_rel = last_end + (uint32_t)STROBE_LIVE_POST_US;
    }
    if (freeze_rel > wave_freeze_max) return false;

    const uint32_t next_rise = t_rise_us[n_watched] + 4u;
    // F3: Require sufficient slack between watch freeze and the first unwatched
    // tail pulse so freeze + copy + verdict + Phase B launch complete BEFORE
    // pulse `n_watched` is due; refuse profiles without slack rather than
    // allowing an unwatched edge before STROBE_VERDICT_OK.
    if (next_rise < freeze_rel + (uint32_t)STROBE_LIVE_TAIL_MIN_SLACK_US) return false;

    out->full_burst             = false;
    out->n_watched              = n_watched;
    out->watch_end_us           = watch_end;
    out->freeze_rel_us          = freeze_rel;
    out->next_unwatched_rise_us = next_rise;
    return true;
}

// A measured run may bridge up to MEAS_MERGE_GAP below-floor samples.
// A timestamp inside its span is not proof: inspect actual ADC codes in
// the half-open intersection. No more than MEAS_MERGE_GAP+1 reads per hit.
static bool run_has_sample_in_window(const strobe_pulse_meas_t *p, const uint16_t *wave,
                                     const strobe_live_meas_t *m, int64_t start, int64_t end) {
    if (!wave || !p->samples || end <= start) return false;
    const int64_t step = STROBE_LIVE_SAMPLE_US;
    const int64_t first = p->start_us;
    const int64_t last = first + (p->samples - 1u) * step;
    int64_t t = first;
    if (t < start) {
        if (start > last) return false;
        t += ((start - first + step - 1) / step) * step;
    }
    for (unsigned n = 0u; n <= MEAS_MERGE_GAP && t <= last && t < end; ++n, t += step) {
        const size_t i = (size_t)(t / step);
        if (i < m->n_samples && code_at(wave, i) > m->threshold_code) return true;
    }
    return false;
}

void strobe_live_assign_pulse_peaks(const strobe_live_meas_t *m, const uint16_t *wave,
                                    const uint32_t *t_rise_us,
                                    const uint32_t *width_us,
                                    uint32_t n_watched,
                                    uint32_t total_count,
                                    int64_t fire_offset_in_wave_us,
                                    bool tail_fired,
                                    uint16_t out_ma[STROBE_BURST_MAX_PULSES]) {
    if (!out_ma) return;
    memset(out_ma, 0, sizeof(uint16_t) * STROBE_BURST_MAX_PULSES);
    if (!t_rise_us || !width_us) return;
    if (total_count > STROBE_BURST_MAX_PULSES) total_count = STROBE_BURST_MAX_PULSES;
    if (n_watched > total_count) n_watched = total_count;

    if (m) {
        const uint32_t stored = m->n_pulses < STROBE_BURST_MAX_PULSES
                              ? m->n_pulses : (uint32_t)STROBE_BURST_MAX_PULSES;
        for (uint32_t i = 0u; i < n_watched; i++) {
            const int64_t sched_start = fire_offset_in_wave_us + (int64_t)t_rise_us[i] + 4;
            const int64_t sched_end   = sched_start + (int64_t)width_us[i];
            float best_peak = 0.0f;
            for (uint32_t r = 0u; r < stored; r++) {
                if (run_has_sample_in_window(&m->pulse[r], wave, m, sched_start, sched_end)) {
                    if (m->pulse[r].peak_a > best_peak) best_peak = m->pulse[r].peak_a;
                }
            }
            out_ma[i] = strobe_amps_to_ma_clamped(best_peak);
        }
    }

    if (tail_fired) {
        for (uint32_t i = n_watched; i < total_count; i++) {
            out_ma[i] = (uint16_t)STROBE_PEAK_MA_UNWATCHED;
        }
    }
}

void strobe_live_match_schedule(const strobe_live_meas_t *m, const uint16_t *wave,
                                const uint32_t *t_rise_us,
                                const uint32_t *width_us,
                                uint32_t n_watched,
                                int64_t ref_offset_in_wave_us,
                                int64_t edge_offset_us,
                                strobe_schedule_match_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!m || !t_rise_us || !width_us) return;
    if (n_watched > STROBE_BURST_MAX_PULSES) n_watched = STROBE_BURST_MAX_PULSES;

    const uint32_t stored = m->n_pulses < STROBE_BURST_MAX_PULSES
                          ? m->n_pulses : (uint32_t)STROBE_BURST_MAX_PULSES;
    uint16_t slot_hit = 0u;
    uint16_t run_hit  = 0u;

    for (uint32_t i = 0u; i < n_watched; i++) {
        const int64_t sched_start = ref_offset_in_wave_us + (int64_t)t_rise_us[i] + edge_offset_us;
        const int64_t sched_end   = sched_start + (int64_t)width_us[i];
        for (uint32_t r = 0u; r < stored; r++) {
            if (run_has_sample_in_window(&m->pulse[r], wave, m, sched_start, sched_end)) {
                slot_hit |= (uint16_t)(1u << i);
                run_hit  |= (uint16_t)(1u << r);
            }
        }
    }
    for (uint32_t i = 0u; i < n_watched; i++) {
        if (slot_hit & (uint16_t)(1u << i)) out->matched_pulses++;
    }
    for (uint32_t r = 0u; r < stored; r++) {
        if (!(run_hit & (uint16_t)(1u << r))) out->unmatched_runs++;
    }
}

void strobe_live_match_uniform(const strobe_live_meas_t *m, const uint16_t *wave,
                               uint32_t width_us,
                               uint32_t gap_us,
                               uint32_t count,
                               int64_t en_offset_in_wave_us,
                               strobe_schedule_match_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!m || count == 0u) return;
    if (count > STROBE_BURST_MAX_PULSES) count = STROBE_BURST_MAX_PULSES;

    const uint32_t w_eff = (width_us <= (uint32_t)STROBE_HW_LIMIT_US)
                         ? width_us : (uint32_t)STROBE_HW_LIMIT_US;
    const int64_t  period_us = (int64_t)width_us + (int64_t)gap_us;
    const uint32_t stored = m->n_pulses < STROBE_BURST_MAX_PULSES
                          ? m->n_pulses : (uint32_t)STROBE_BURST_MAX_PULSES;
    uint16_t slot_hit = 0u;
    uint16_t run_hit  = 0u;

    for (uint32_t i = 0u; i < count; i++) {
        const int64_t sched_start = en_offset_in_wave_us + (int64_t)i * period_us + 3;
        const int64_t sched_end   = sched_start + (int64_t)w_eff;
        for (uint32_t r = 0u; r < stored; r++) {
            if (run_has_sample_in_window(&m->pulse[r], wave, m, sched_start, sched_end)) {
                slot_hit |= (uint16_t)(1u << i);
                run_hit  |= (uint16_t)(1u << r);
            }
        }
    }
    for (uint32_t i = 0u; i < count; i++) {
        if (slot_hit & (uint16_t)(1u << i)) out->matched_pulses++;
    }
    for (uint32_t r = 0u; r < stored; r++) {
        if (!(run_hit & (uint16_t)(1u << r))) out->unmatched_runs++;
    }
}

uint16_t strobe_amps_to_ma_clamped(float amps) {
    if (!(amps > 0.0f) || !isfinite(amps)) return 0u;
    double ma = (double)amps * 1000.0;
    if (ma >= 65534.0) return 0xFFFEu; // 0xFFFF reserved for LINK_SHOT_PEAK_UNWATCHED
    return (uint16_t)floor(ma + 0.5);
}

const char *strobe_verdict_text(strobe_verdict_t v) {
    switch (v) {
        case STROBE_VERDICT_OK:          return "within limits";
        case STROBE_VERDICT_NO_DATA:     return "NO USABLE ADC0 DATA";
        case STROBE_VERDICT_STUCK_ON:    return "CURRENT OUTSIDE THE PULSE -- before it, still on at the end, or on longer than the clamp allows";
        case STROBE_VERDICT_OVERCURRENT: return "OVERCURRENT";
        case STROBE_VERDICT_NOISY:       return "MORE CURRENT PULSES THAN WERE FIRED -- a retrigger, ringing or an oscillating gate loop";
        case STROBE_VERDICT_SHAPE:       return "PULSE NOT CLEAN -- a spike or a dip far from the pulse's settled level";
    }
    return "?";
}

const char *strobe_shape_text(strobe_shape_t s) {
    switch (s) {
        case STROBE_SHAPE_CLEAN:     return "clean";
        case STROBE_SHAPE_OVERSHOOT: return "OVERSHOOT";
        case STROBE_SHAPE_DIP:       return "DIP";
    }
    return "?";
}

// Counted back from the stop instant: `after` samples are at or after the
// enable, +2 for the newest sample's +-1 conversion and integer flooring, and
// the baseline gives up 2 more.
size_t strobe_live_baseline_samples(size_t got, uint64_t t_en_us, uint64_t t_stop_us) {
    if (t_stop_us <= t_en_us) return 0u;
    uint64_t after = (t_stop_us - t_en_us) / STROBE_LIVE_SAMPLE_US + 2u;
    if ((uint64_t)got <= after + 2u) return 0u;
    return got - (size_t)after - 2u;
}

// The record is the newest `got` samples, ending at ring write index w_stop, so
// it starts at w_stop - got. Of those, the ones at indices below w_en were
// written before the enable; 2 more are given up for the conversion in flight
// when w_en was read and the DMA's own lag.
size_t strobe_live_baseline_by_index(size_t got, size_t w_en, size_t w_stop) {
    if (got > w_stop || w_en > w_stop) return 0u;
    size_t first = w_stop - got;
    if (w_en <= first + 2u) return 0u;
    return w_en - first - 2u;
}

// The first issue event is somewhere in [0, b1] after its bracket's earlier reading,
// the second in [span_lo, span_lo + b2]: their separation lies in
// [span_lo - b1, span_lo + b2], centre span_lo + (b2 - b1) / 2, half-width
// (b1 + b2) / 2. Widened by the DMA latency spread, it must contain
// samples x cps. Doubled throughout to stay in integers.
bool strobe_live_coverage_ok(uint32_t span_lo, uint32_t b1, uint32_t b2, size_t samples,
                             uint32_t cycles_per_sample) {
    if (cycles_per_sample == 0u || samples == 0u) return false;
    if (b1 > STROBE_LIVE_SNAP_BRACKET_MAX || b2 > STROBE_LIVE_SNAP_BRACKET_MAX) return false;
    // The whole acceptance window must be narrower than one sample period, or
    // a missing sample could still land inside it.
    uint64_t twice_half = (uint64_t)b1 + b2 + 2u * (uint64_t)STROBE_LIVE_DMA_SPREAD_CYCLES;
    if (twice_half >= cycles_per_sample) return false;
    int64_t twice_centre = 2 * (int64_t)span_lo + (int64_t)b2 - (int64_t)b1;
    int64_t twice_want   = 2 * (int64_t)samples * (int64_t)cycles_per_sample;
    int64_t d = twice_centre - twice_want;
    if (d < 0) d = -d;
    return (uint64_t)d <= twice_half;
}

size_t strobe_live_baseline_checked(size_t got, uint64_t t_en_us, uint64_t t_stop_us,
                                    size_t w_en, size_t w_stop, bool covered) {
    if (!covered) return 0u;
    size_t by_time  = strobe_live_baseline_samples(got, t_en_us, t_stop_us);
    size_t by_index = strobe_live_baseline_by_index(got, w_en, w_stop);
    return by_time < by_index ? by_time : by_index;
}

// ---------------------------------------------------------------------------

void strobe_budget_reset(strobe_budget_t *b) {
    if (b) memset(b, 0, sizeof(*b));
}

static uint32_t slot_of(const strobe_budget_t *b, uint32_t k) {
    // k = 0 is the oldest booking still held.
    return (b->head + STROBE_LIVE_BUDGET_SLOTS - b->count + k) % STROBE_LIVE_BUDGET_SLOTS;
}

static bool in_window(uint32_t now_ms, uint32_t t_ms) {
    // N1: Unsigned age in [0, 10000 ms) OR exact 1-ms conservative ceil rounding
    // (age == UINT32_MAX when t_ms == now_ms + 1). Older entries (including 25
    // days = 0x80000000 ms) are unambiguously expired and never resurrect!
    const uint32_t age = (uint32_t)(now_ms - t_ms);
    return (age < (uint32_t)STROBE_LIVE_BUDGET_WINDOW_MS) || (age == UINT32_MAX);
}

float strobe_budget_used_mc(const strobe_budget_t *b, uint32_t now_ms) {
    if (!b) return 0.0f;
    float used = 0.0f;
    for (uint32_t k = 0; k < b->count; k++) {
        uint32_t i = slot_of(b, k);
        if (in_window(now_ms, b->t_ms[i])) used += b->mc[i];
    }
    return used;
}

bool strobe_budget_admits(const strobe_budget_t *b, uint32_t now_ms, float mc) {
    if (!b || !(mc >= 0.0f)) return false;
    // Full, and the oldest booking still counts: there is nowhere to record this
    // one without forgetting a charge that is still in the window.
    if (b->count >= STROBE_LIVE_BUDGET_SLOTS && in_window(now_ms, b->t_ms[slot_of(b, 0)]))
        return false;
    return (double)strobe_budget_used_mc(b, now_ms) + (double)mc
        <= (double)STROBE_LIVE_BUDGET_MC + 1e-6;
}

void strobe_budget_book(strobe_budget_t *b, uint32_t now_ms, float mc) {
    if (!b || !(mc >= 0.0f)) return;
    b->t_ms[b->head] = now_ms;
    b->mc[b->head]   = mc;
    b->head = (b->head + 1u) % STROBE_LIVE_BUDGET_SLOTS;
    if (b->count < STROBE_LIVE_BUDGET_SLOTS) b->count++;
}

void strobe_budget_extend_last(strobe_budget_t *b, uint32_t new_t_ms) {
    if (!b || b->count == 0u) return;
    uint32_t last = (b->head + STROBE_LIVE_BUDGET_SLOTS - 1u) % STROBE_LIVE_BUDGET_SLOTS;
    if ((int32_t)(new_t_ms - b->t_ms[last]) > 0) {
        b->t_ms[last] = new_t_ms;
    }
}

bool strobe_live_interval_ok(uint64_t now_us, uint64_t last_us) {
    if (last_us == 0u) return true;
    if (now_us < last_us) return false;
    return (now_us - last_us) >= (uint64_t)STROBE_LIVE_MIN_INTERVAL_MS * 1000u;
}

bool strobe_live_idle_expired(uint32_t now_ms, uint32_t touch_ms) {
    return (uint32_t)(now_ms - touch_ms) >= (uint32_t)STROBE_LIVE_IDLE_TIMEOUT_MS;
}

// ---------------------------------------------------------------------------

strobe_cal_step_t strobe_cal_next(uint16_t level, float amps, bool detected, float target_a,
                                  uint16_t *next_level) {
    return strobe_cal_next_ex(level, amps, detected, target_a, 0u, next_level);
}

strobe_cal_step_t strobe_cal_next_ex(uint16_t level, float amps, bool detected, float target_a,
                                     uint16_t hint_level, uint16_t *next_level) {
    if (next_level) *next_level = level;
    // Written so a NaN measurement aborts.
    if (!(amps <= target_a * STROBE_CAL_ABORT_RATIO)) return STROBE_CAL_OVERSHOOT;
    if (amps >= target_a) return STROBE_CAL_SOLVED;
    if (level >= STROBE_LIVE_GATE_CEILING) return STROBE_CAL_CEILING;

    uint32_t step;
    const bool warm = (hint_level > 0u && hint_level <= STROBE_LIVE_GATE_CEILING);
    if (!warm) {
        step = detected ? STROBE_CAL_FINE_STEP : STROBE_CAL_COARSE_STEP;
    } else if (!detected) {
        step = STROBE_CAL_WARM_BLIND_STEP;
        // Guard low-current hints (e.g. 2 A) against blindly jumping past H - 15.
        if (hint_level <= STROBE_CAL_WARM_MARGIN ||
            level >= (uint16_t)(hint_level - STROBE_CAL_WARM_MARGIN)) {
            step = STROBE_CAL_FINE_STEP;
        } else {
            const uint32_t rem = (uint32_t)(hint_level - STROBE_CAL_WARM_MARGIN) - (uint32_t)level;
            if (rem < step) step = (rem > STROBE_CAL_FINE_STEP) ? rem : STROBE_CAL_FINE_STEP;
        }
    } else {
        const uint32_t stop_at = (hint_level > STROBE_CAL_WARM_MARGIN)
                               ? (uint32_t)(hint_level - STROBE_CAL_WARM_MARGIN) : 0u;
        if (amps < STROBE_CAL_WARM_FINE_RATIO * target_a &&
            (uint32_t)level + STROBE_CAL_FINE_STEP < stop_at) {
            const uint32_t rem = stop_at - (uint32_t)level;
            step = (rem < STROBE_CAL_WARM_CLIMB_STEP) ? rem : STROBE_CAL_WARM_CLIMB_STEP;
        } else {
            step = STROBE_CAL_FINE_STEP;
        }
    }

    if (step > STROBE_LIVE_GATE_STEP_MAX) step = STROBE_LIVE_GATE_STEP_MAX;
    uint32_t nx = (uint32_t)level + step;
    if (warm && !detected && level < STROBE_LIVE_OPEN_LOAD_GATE_MAX &&
        nx > STROBE_LIVE_OPEN_LOAD_GATE_MAX) {
        nx = STROBE_LIVE_OPEN_LOAD_GATE_MAX;
    }
    if (nx > STROBE_LIVE_GATE_CEILING) nx = STROBE_LIVE_GATE_CEILING;
    if (next_level) *next_level = (uint16_t)nx;
    return STROBE_CAL_STEP;
}

uint16_t strobe_cal_solve(uint16_t l0, float a0, uint16_t l1, float a1, float target_a) {
    if (l1 <= l0) return l1;
    if (!(a1 > a0)) return l1;
    double f = ((double)target_a - (double)a0) / ((double)a1 - (double)a0);
    if (!(f >= 0.0)) f = 0.0;
    if (f > 1.0) f = 1.0;
    double l = (double)l0 + f * (double)(l1 - l0);
    return (uint16_t)floor(l + 0.5);
}

uint16_t strobe_session_cap(uint16_t l1, float a1, uint16_t solved) {
    uint32_t cap = solved;
    // Written so a NaN current anchors nothing.
    if (l1 >= solved && a1 >= 0.0f && a1 < STROBE_LIVE_I_STOP_A) {
        float n = (STROBE_LIVE_I_STOP_A - a1) / STROBE_SESSION_CAP_A_PER_LEVEL;
        uint32_t steps = (n < (float)STROBE_LIVE_GATE_CEILING)
                       ? (uint32_t)n : (uint32_t)STROBE_LIVE_GATE_CEILING;
        cap = (uint32_t)l1 + steps;
    }
    if (cap < solved) cap = solved;
    if (cap > (uint32_t)STROBE_LIVE_GATE_CEILING) cap = (uint32_t)STROBE_LIVE_GATE_CEILING;
    return (uint16_t)cap;
}
