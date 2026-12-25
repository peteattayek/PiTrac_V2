// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Host tests for strobe_profile.c and strobe_lut.c (SHOT_PATH_PLAN.md WP1):
// variable-width profile validator, absolute-time slot rounding, skipped slots,
// all 184 present 12-deg rigid-pod LUT bins + D4 fallback, defensive flag
// handling, 5 selectable pattern modes, two-stage Stage 0 / Stage 1 PIO
// encoding, and first-delay arithmetic.

#include "strobe_profile.h"
#include "strobe_plan.h"
#include "strobe_live.h"
#include "strobe_lut.h"
#include "cam_plan.h"
#include "lut_test_shim.h"
#include "board.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *test_name;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #condition); \
        return false; \
    } \
} while (0)

static bool nearf(float a, float b) { return fabsf(a - b) < 1e-4f; }

// Uniform burst is the exact special case of strobe_profile_t.
static bool uniform_matches_burst(void) {
    const float speeds[] = { 2.0f, 10.0f, 20.0f, 50.0f, 90.0f, 100.0f };
    for (size_t i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
        strobe_schedule_t sc;
        CHECK(strobe_compute_schedule(speeds[i], &sc) == STROBE_PLAN_OK);
        strobe_burst_t b = { sc.width_us, sc.gap_us, sc.count };
        strobe_profile_t p;
        CHECK(strobe_profile_from_burst(&b, &p));
        CHECK(p.count == b.count);
        CHECK(nearf(strobe_profile_charge_mc(&p), strobe_burst_charge_mc(b.width_us, b.count)));
        CHECK(strobe_profile_duration_us(&p) == strobe_burst_duration_us(&b));
        CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);

        uint32_t w_b[2u * STROBE_PROFILE_MAX_PULSES + 1u];
        uint32_t w_p[2u * STROBE_PROFILE_MAX_PULSES + 1u];
        size_t nb = strobe_encode(&b, w_b, sizeof(w_b) / sizeof(w_b[0]));
        size_t np = strobe_encode_profile(&p, w_p, sizeof(w_p) / sizeof(w_p[0]));
        CHECK(nb > 0u && nb == np);
        CHECK(memcmp(w_b, w_p, nb * sizeof(uint32_t)) == 0);
    }
    return true;
}

// Every validator limit: count, width (incl. 0), gap, charge (incl. clamp), dry vs live span.
static bool validator_limits(void) {
    strobe_profile_t p;
    memset(&p, 0, sizeof p);

    CHECK(strobe_validate_profile(NULL, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_COUNT);
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_COUNT);
    p.count = STROBE_PROFILE_MAX_PULSES + 1u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_COUNT);

    // Width 0 (PIO sentinel) and width 4 refused; width 5 and 100 accepted.
    memset(&p, 0, sizeof p);
    p.count = 2u; p.width_us[0] = 10u; p.width_us[1] = 0u; p.gap_us[0] = 200u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_WIDTH);
    uint32_t words[8];
    CHECK(strobe_encode_profile(&p, words, 8u) == 0u); // encoder never writes width 0

    p.width_us[1] = 4u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_WIDTH);
    p.width_us[1] = 101u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_WIDTH);
    p.width_us[0] = 5u; p.width_us[1] = 100u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);

    // Gap boundary 149 vs 150 us.
    p.gap_us[0] = 149u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_GAP);
    p.gap_us[0] = 150u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);

    // Charge boundary: 6 x 100 us = 5.4 mC OK; 7 x 100 us = 6.3 mC refused.
    memset(&p, 0, sizeof p);
    p.count = 7u;
    for (uint32_t i = 0; i < 7u; i++) { p.width_us[i] = 100u; p.gap_us[i] = (i < 6u) ? 500u : 0u; }
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_CHARGE);
    p.count = 6u; p.gap_us[5] = 0u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);

    // Clamp-limited charge on a 1000 us clamp-test pulse uses STROBE_HW_LIMIT_US (137 us).
    memset(&p, 0, sizeof p);
    p.count = 1u; p.width_us[0] = 1000u;
    CHECK(nearf(strobe_profile_charge_mc(&p), (float)(137.0 * 9.0 / 1000.0)));

    // D3 (WP5): 40 ms passes BOTH dry 150 ms and live D3 150 ms; > 150 ms fails BOTH!
    memset(&p, 0, sizeof p);
    p.count = 2u; p.width_us[0] = 10u; p.width_us[1] = 10u; p.gap_us[0] = 40000u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);
    CHECK(strobe_validate_live_profile(&p, STROBE_SW_MAX_US) == STROBE_BURST_OK);

    // Over 150 ms fails both dry and live profile validation.
    p.gap_us[0] = 150000u;
    CHECK(strobe_validate_profile(&p, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_SPAN);
    CHECK(strobe_validate_live_profile(&p, STROBE_SW_MAX_US) == STROBE_BURST_SPAN);
    return true;
}

// Absolute-time rounding keeps cumulative timing error <= 0.5 us across 10 pulses.
static bool slots_absolute_rounding_no_drift(void) {
    const uint32_t slots[10] = { 9, 9, 20, 20, 30, 30, 40, 40, 50, 50 };
    strobe_profile_t p;
    uint32_t off = 999u;
    const float v = 37.0f; // 47331 / 37 = 1279.2162 us (non-integer period)
    CHECK(strobe_profile_from_slots(v, 47331u, slots, 10u, &p, &off) == STROBE_BURST_OK);
    CHECK(off == 0u && p.count == 10u);
    for (uint32_t k = 0; k < 10u; k++) {
        double exact = (double)k * 47331.0 / (double)v;
        CHECK(fabs((double)p.t_rise_us[k] - exact) <= 0.5001);
        if (k + 1u < 10u) {
            CHECK(p.t_rise_us[k] + p.width_us[k] + p.gap_us[k] == p.t_rise_us[k + 1u]);
        }
    }
    return true;
}

// Skipped slots (width == 0) preserve their exact absolute slot timestamps.
static bool slots_skipped_keep_positions(void) {
    const uint32_t slots[6] = { 0, 0, 30, 0, 50, 80 };
    strobe_profile_t p;
    uint32_t off = 0u;
    const float v = 10.0f; // exact 4733.1 us/slot
    CHECK(strobe_profile_from_slots(v, 47331u, slots, 6u, &p, &off) == STROBE_BURST_OK);
    CHECK(p.count == 3u);
    CHECK(off == (uint32_t)llround(2.0 * 47331.0 / 10.0)); // 9466 us
    CHECK(p.t_rise_us[0] == 0u);
    // Slot 4 is 2 slots after slot 2 -> 9466 us apart, NOT 4733 us!
    uint32_t t4 = (uint32_t)llround(4.0 * 47331.0 / 10.0);
    uint32_t t5 = (uint32_t)llround(5.0 * 47331.0 / 10.0);
    CHECK(p.t_rise_us[1] == t4 - off);
    CHECK(p.t_rise_us[2] == t5 - off);
    CHECK(p.width_us[0] == 30u && p.width_us[1] == 50u && p.width_us[2] == 80u);
    CHECK(p.gap_us[0] == (t4 - off) - 30u);

    // Slow speed with slot 0 skipped: absolute slot 7 exceeds 150 ms from t=0
    // (165.658 ms), but relative burst duration (142.024 ms) fits <= 150 ms.
    const uint32_t slow[8] = { 0, 20, 20, 20, 20, 20, 20, 20 };
    CHECK(strobe_profile_from_slots(2.0f, 47331u, slow, 8u, &p, &off) == STROBE_BURST_OK);
    CHECK(p.count == 7u && off == (uint32_t)llround(47331.0 / 2.0));
    return true;
}

// Sweep ALL 101 bins x 2 hands of the compiled 12-deg rigid-pod LUT
// (184 present bins = 92 RH + 92 LH, contiguous 4..95 m/s, all 184 strict OK)
// plus defensive synthetic EMPTY / WIDTH / NO_SLOT0 refusal checks against the
// unchanged production strobe_build_pattern() via lut_test_shim.c.
static bool lut_defensive_flags_with_override(void) {
    strobe_pattern_cfg_t cfg;
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);

    // 1. Synthetic EMPTY bin -> fallback even when require_slot0 is false.
    //    V131-N1: applied lut_bin MUST be STROBE_LUT_NO_BIN while lut_attempted_bin == 23.
    const strobe_lut_bin_t syn_empty = {
        { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }, STROBE_LUT_F_EMPTY
    };
    lut_test_override_set(STROBE_HAND_RH, 23u, &syn_empty);
    cfg.require_slot0 = false;
    strobe_pattern_result_t r23;
    CHECK(strobe_build_pattern(&cfg, 23.0f, &r23) == STROBE_PLAN_OK);
    CHECK(r23.used_fallback && (r23.lut_flags & STROBE_LUT_F_EMPTY));
    CHECK(r23.lut_bin == STROBE_LUT_NO_BIN && r23.lut_attempted_bin == 23u);

    // 2. Synthetic pre-rounding WIDTH-violation bin (e.g. raw 4.9 us rounded to 5 us,
    //    which passes runtime slot validation unless STROBE_LUT_F_HARD_MASK rejects it).
    const strobe_lut_bin_t syn_width = {
        { 5u, 10u, 20u, 30u, 40u, 0u, 0u, 0u, 0u, 0u }, STROBE_LUT_F_WIDTH
    };
    lut_test_override_set(STROBE_HAND_RH, 45u, &syn_width);
    strobe_pattern_result_t r45;
    CHECK(strobe_build_pattern(&cfg, 45.5f, &r45) == STROBE_PLAN_OK);
    CHECK(r45.used_fallback && (r45.lut_flags & STROBE_LUT_F_WIDTH));
    CHECK(r45.lut_bin == STROBE_LUT_NO_BIN && r45.lut_attempted_bin == 45u);

    // 3. Synthetic NO_SLOT0 bin (s0 = 2, 4 pulses): works with require_slot0=false
    //    (nonzero offset 114000 / 9.5 = 12000 us, lut_bin == 9), falls back when
    //    require_slot0=true (lut_bin == NO_BIN, attempted == 9).
    const strobe_lut_bin_t syn_noslot0 = {
        { 0u, 0u, 31u, 38u, 51u, 100u, 0u, 0u, 0u, 0u }, STROBE_LUT_F_NO_SLOT0
    };
    lut_test_override_set(STROBE_HAND_RH, 9u, &syn_noslot0);
    strobe_pattern_result_t r9;
    cfg.require_slot0 = false;
    CHECK(strobe_build_pattern(&cfg, 9.5f, &r9) == STROBE_PLAN_OK);
    CHECK(!r9.used_fallback && r9.first_slot_offset_us == 12000u && r9.profile.count == 4u);
    CHECK(r9.lut_bin == 9u && r9.lut_attempted_bin == 9u);
    cfg.require_slot0 = true;
    CHECK(strobe_build_pattern(&cfg, 9.5f, &r9) == STROBE_PLAN_OK);
    CHECK(r9.used_fallback && r9.first_slot_offset_us == 0u);
    CHECK(r9.lut_bin == STROBE_LUT_NO_BIN && r9.lut_attempted_bin == 9u);
    return true;
}

static bool lut_all_134_present_bins(void) {
    CHECK(!lut_test_override_active());
    CHECK(strlen(strobe_lut_source_sha256()) == 64u);
    unsigned present_total = 0u, valid_strict_total = 0u, fallback_total = 0u;

    for (unsigned h = 0; h < STROBE_HAND__COUNT; h++) {
        for (uint32_t b = 2u; b <= STROBE_LUT_BIN_MAX; b++) {
            const strobe_lut_bin_t *e = strobe_lut_get((strobe_hand_t)h, b);
            CHECK(e != NULL);
            if (!(e->flags & STROBE_LUT_F_MISSING)) present_total++;

            strobe_pattern_cfg_t cfg;
            strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
            cfg.hand = (strobe_hand_t)h;
            cfg.require_slot0 = true;

            strobe_pattern_result_t res;
            float v = (b == STROBE_LUT_BIN_MAX) ? STROBE_V_MAX_MPS : ((float)b + 0.5f);
            CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
            CHECK(res.lut_attempted_bin == b && res.lut_flags == e->flags);
            if (res.used_fallback) CHECK(res.lut_bin == STROBE_LUT_NO_BIN);
            else                   CHECK(res.lut_bin == b);
            CHECK(strobe_validate_profile(&res.profile, STROBE_SW_MAX_US,
                                          STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);

            uint32_t words[2u * STROBE_PROFILE_MAX_PULSES + 1u];
            size_t nw = strobe_encode_profile(&res.profile, words,
                                              sizeof(words) / sizeof(words[0]));
            CHECK(nw == 2u * (size_t)res.profile.count + 1u);
            // Verify no width word is ever 0 (sentinel).
            for (uint32_t i = 0; i < res.profile.count; i++) CHECK(words[2u * i] != 0u);
            CHECK(words[nw - 1u] == 0u);

            if (e->flags == STROBE_LUT_F_OK) {
                CHECK(!res.used_fallback);
                CHECK(res.first_slot_offset_us == 0u);
                CHECK(res.profile.count == 5u);
                valid_strict_total++;
            } else if (b < 4u) {
                // 1.72-C: Low-speed putts (1.0 <= v < 4.0 m/s, missing bins 1..3)
                // route cleanly to the 6-pulse upstream putter pattern.
                CHECK(res.used_fallback);
                CHECK(res.profile.count == 6u);
                CHECK(res.profile.width_us[0] == STROBE_PUTTER_WIDTH_US);
                fallback_total++;
            } else {
                CHECK(res.used_fallback);
                CHECK(res.profile.count == 8u); // D4 upstream driver fallback
                fallback_total++;
            }
        }
    }
    // 12-deg rigid-pod LUT has 92 RH + 92 LH = 184 present bins (4..95 m/s),
    // all 184 strict OK; bins 2..3 (putter) and 96..100 (driver) are MISSING -> 14 fallbacks.
    CHECK(present_total == 184u);
    CHECK(valid_strict_total == 184u);
    CHECK(fallback_total == 14u);

    // Check real MISSING bin 3 routes to 6-pulse putter and bin 96 falls back to 8-pulse driver,
    // both with STROBE_LUT_F_MISSING, applied lut_bin == STROBE_LUT_NO_BIN, and lut_attempted_bin == bin.
    strobe_pattern_cfg_t cfg;
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
    cfg.require_slot0 = false;
    strobe_pattern_result_t r_miss;
    CHECK(strobe_build_pattern(&cfg, 3.5f, &r_miss) == STROBE_PLAN_OK);
    CHECK(r_miss.used_fallback && (r_miss.lut_flags & STROBE_LUT_F_MISSING));
    CHECK(r_miss.lut_bin == STROBE_LUT_NO_BIN && r_miss.lut_attempted_bin == 3u);
    CHECK(r_miss.profile.count == 6u && r_miss.profile.t_rise_us[5] == 145000u);
    CHECK(strobe_build_pattern(&cfg, 96.5f, &r_miss) == STROBE_PLAN_OK);
    CHECK(r_miss.used_fallback && (r_miss.lut_flags & STROBE_LUT_F_MISSING));
    CHECK(r_miss.lut_bin == STROBE_LUT_NO_BIN && r_miss.lut_attempted_bin == 96u);
    CHECK(r_miss.profile.count == 8u && r_miss.profile.t_rise_us[7] == 21800u);

    // Check bin 4 (5 pulses, 67.1 ms nominal + 5.496 ms Phase B tail slack at 28 ms watch = 72.596 ms)
    // passes both dry and D3 live 150 ms validation (WP5).
    cfg.require_slot0 = true;
    strobe_pattern_result_t r4;
    CHECK(strobe_build_pattern(&cfg, 4.0f, &r4) == STROBE_PLAN_OK);
    CHECK(!r4.used_fallback && r4.profile.count == 5u);
    CHECK(r4.profile.span_us == 72596u);
    CHECK(strobe_validate_live_profile(&r4.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);

    // Exercise unchanged strobe_build_pattern() defensive EMPTY / WIDTH / NO_SLOT0 paths.
    const bool def_ok = lut_defensive_flags_with_override();
    lut_test_override_clear();
    return def_ok;
}

// All 5 selectable pattern modes (WP1 + Burndown Item #7).
static bool pattern_modes_all_five(void) {
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;

    // 1. SHORT: overlapping 20 mm spacing at 50 m/s -> 400 us period (10 us w, 390 us gap).
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_SHORT);
    cfg.short_width_us = 10u;
    cfg.spacing_um = 20000u;
    cfg.count = 10u;
    CHECK(strobe_build_pattern(&cfg, 50.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 10u && res.profile.width_us[0] == 10u && res.profile.gap_us[0] == 390u);
    CHECK(!res.shed);

    // SHORT with 100 us pulses x 10 -> sheds to 6 pulses (5.4 mC <= 6.0 mC).
    cfg.short_width_us = 100u;
    cfg.spacing_um = 42670u;
    CHECK(strobe_build_pattern(&cfg, 10.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.shed && res.profile.count == 6u);

    // V124-N2: Explicit small SHORT counts (1 and 2) MUST succeed cleanly (0.081 mC, not over 6 mC!).
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_SHORT);
    cfg.short_width_us = 9u;
    cfg.spacing_um = 42670u;
    cfg.count = 1u;
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 1u && res.profile.width_us[0] == 9u && !res.shed);
    cfg.count = 2u;
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 2u && res.profile.width_us[0] == 9u && !res.shed);

    // 2. MIXED: 2 sharp 9 us + 6 bright 50 us pulses at 40 m/s.
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
    cfg.n_short = 2u; cfg.short_width_us = 9u;
    cfg.n_long  = 6u; cfg.long_width_us  = 50u;
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 8u);
    CHECK(res.profile.width_us[0] == 9u && res.profile.width_us[1] == 9u);
    CHECK(res.profile.width_us[2] == 50u && res.profile.width_us[7] == 50u);
    CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);

    // 3. UPSTREAM driver (8 pulses, 21.8 ms, fits live 28 ms) and putter (6 pulses, 145 ms, D3 live 150 ms).
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_UPSTREAM);
    cfg.upstream_kind = STROBE_UPSTREAM_DRIVER;
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 8u);
    CHECK(res.profile.t_rise_us[7] == 21800u && res.profile.span_us == 21800u + STROBE_D8_PULSE0_US);
    CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);

    cfg.upstream_kind = STROBE_UPSTREAM_PUTTER;
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 6u);
    CHECK(res.profile.t_rise_us[5] == 145000u && res.profile.span_us == 145000u + STROBE_D8_PULSE0_US);
    CHECK(strobe_validate_profile(&res.profile, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);
    CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);

    // 4. CUSTOM: valid arbitrary pattern accepted; invalid width-0 rejected.
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_CUSTOM);
    cfg.custom.count = 3u;
    cfg.custom.width_us[0] = 8u;  cfg.custom.gap_us[0] = 200u;
    cfg.custom.width_us[1] = 12u; cfg.custom.gap_us[1] = 500u;
    cfg.custom.width_us[2] = 60u; cfg.custom.gap_us[2] = 0u;
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.t_rise_us[1] == 208u && res.profile.t_rise_us[2] == 720u);

    cfg.custom.width_us[1] = 0u;
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) != STROBE_PLAN_OK);
    CHECK(res.burst_err == STROBE_BURST_WIDTH);
    return true;
}

// Two-stage fast-start encoding: Stage 0 + Stage 1 with same-width, fixed-D8
// width reconciliation (V124-F4), exact-boundary, late, refusal, and 1-pulse.
static bool stage0_and_stage1_encoding(void) {
    uint32_t w0 = 0u;
    CHECK(strobe_encode_stage0(2u, &w0) == 0u);   // below STROBE_MIN_WIDTH_US
    CHECK(strobe_encode_stage0(4u, &w0) == 0u);   // below STROBE_MIN_WIDTH_US
    CHECK(strobe_encode_stage0(101u, &w0) == 0u); // above STROBE_SW_MAX_US
    CHECK(strobe_encode_stage0(9u, &w0) == 1u && w0 == 7u);

    strobe_profile_t p;
    memset(&p, 0, sizeof p);
    p.count = 3u;
    p.width_us[0] = 9u;  p.gap_us[0] = 500u;
    p.width_us[1] = 15u; p.gap_us[1] = 800u;
    p.width_us[2] = 40u; p.gap_us[2] = 0u;

    uint32_t s1[2u * STROBE_PROFILE_MAX_PULSES + 2u];
    strobe_stage1_info_t info;

    // On-time wait of 200 us -> remaining gap0 word = 500 - 200 - 8 = 292.
    CHECK(strobe_encode_stage1(&p, 9u, 200u, s1, 16u, &info) == 6u);
    CHECK(!info.late && info.slip_us == 0u && info.actual_gap0_us == 500u && info.actual_rise1_us == 509u);
    CHECK(s1[0] == 292u && s1[1] == 13u && s1[2] == 792u && s1[3] == 38u &&
          s1[4] == 0u && s1[5] == 0u);

    // Exact boundary wait = gap0 - 8 = 492 -> gap0 word = 0, not late.
    CHECK(strobe_encode_stage1(&p, 9u, 492u, s1, 16u, &info) == 6u);
    CHECK(!info.late && info.slip_us == 0u && s1[0] == 0u && info.actual_gap0_us == 500u);

    // Late wait = 520 us -> gap0 word clamped to 0, late=true, actual=528, slip=28.
    CHECK(strobe_encode_stage1(&p, 9u, 520u, s1, 16u, &info) == 6u);
    CHECK(info.late && s1[0] == 0u && info.actual_gap0_us == 528u && info.slip_us == 28u);

    // V124-F4 exact counterexample: RH 60.0 m/s 12-deg LUT has planned width[0]=15, t_rise[1]=900 (54 mm / 60 m/s).
    // With fixed D8 Stage 0 = 10 us, Stage 1 MUST emit gap0 = 890 us so pulse 1 rises at 900 us!
    strobe_pattern_cfg_t lcfg;
    strobe_pattern_cfg_default(&lcfg, STROBE_PAT_LUT);
    lcfg.hand = STROBE_HAND_RH;
    lcfg.require_slot0 = true;
    strobe_pattern_result_t lres;
    CHECK(strobe_build_pattern(&lcfg, 60.0f, &lres) == STROBE_PLAN_OK);
    CHECK(!lres.used_fallback && lres.profile.width_us[0] == 15u && lres.profile.t_rise_us[1] == 900u);
    CHECK(strobe_encode_stage1(&lres.profile, STROBE_D8_PULSE0_US, 0u, s1,
                               sizeof(s1) / sizeof(s1[0]), &info) == 2u * lres.profile.count);
    CHECK(!info.late && info.actual_pulse0_us == 10u && info.actual_gap0_us == 890u &&
          info.actual_rise1_us == 900u && s1[0] == 882u);

    // V124-F4 sweep: ALL 184 strict 12-deg LUT hits (RH + LH) reconcile cleanly with fixed 10 us Stage 0!
    unsigned strict_ok = 0u;
    for (unsigned h = 0u; h < STROBE_HAND__COUNT; h++) {
        for (uint32_t b = 2u; b <= STROBE_LUT_BIN_MAX; b++) {
            lcfg.hand = (strobe_hand_t)h;
            float v = (b == STROBE_LUT_BIN_MAX) ? STROBE_V_MAX_MPS : ((float)b + 0.5f);
            CHECK(strobe_build_pattern(&lcfg, v, &lres) == STROBE_PLAN_OK);
            if (lres.used_fallback) continue;
            strict_ok++;
            size_t nw = strobe_encode_stage1(&lres.profile, STROBE_D8_PULSE0_US, 0u, s1,
                                             sizeof(s1) / sizeof(s1[0]), &info);
            CHECK(nw == 2u * lres.profile.count && !info.late);
            if (lres.profile.count >= 2u) {
                CHECK(info.actual_rise1_us == lres.profile.t_rise_us[1]);
                CHECK(info.actual_gap0_us >= STROBE_MIN_GAP_US);
            }
            CHECK(info.realized_charge_mc <= BURST_CHARGE_MAX_MC + 1e-4f);
        }
    }
    CHECK(strict_ok == 184u);

    // V124-F4 refusal: realized train exceeding 6.0 mC charge cap MUST be refused!
    strobe_profile_t heavy;
    memset(&heavy, 0, sizeof heavy);
    heavy.count = 7u;
    heavy.width_us[0] = 10u; heavy.gap_us[0] = 500u; // planned: 10 + 6*100 = 610 us = 5.49 mC <= 6.0
    for (uint32_t i = 1u; i < 7u; i++) {
        heavy.width_us[i] = 100u;
        heavy.gap_us[i] = (i + 1u < 7u) ? 500u : 0u;
    }
    CHECK(strobe_validate_profile(&heavy, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);
    // If Stage 0 actually emitted 80 us -> 80 + 600 = 680 us = 6.12 mC > 6.0 mC -> REFUSED!
    strobe_profile_t recon;
    CHECK(strobe_profile_reconcile_stage0(&heavy, 80u, STROBE_SW_MAX_US,
                                          STROBE_PROFILE_MAX_SPAN_US, &recon) == STROBE_BURST_CHARGE);
    CHECK(strobe_encode_stage1(&heavy, 80u, 0u, s1, 16u, &info) == 0u);
    CHECK(info.err == STROBE_BURST_CHARGE);

    // V124-F4 refusal: Stage 0 wider than planned shrinks gap0 below 150 us -> REFUSED!
    strobe_profile_t tight;
    memset(&tight, 0, sizeof tight);
    tight.count = 2u;
    tight.width_us[0] = 10u; tight.gap_us[0] = 160u; // sched rise1 = 170 us
    tight.width_us[1] = 10u; tight.gap_us[1] = 0u;
    CHECK(strobe_profile_reconcile_stage0(&tight, 30u, STROBE_SW_MAX_US,
                                          STROBE_PROFILE_MAX_SPAN_US, &recon) == STROBE_BURST_GAP);
    CHECK(strobe_encode_stage1(&tight, 30u, 0u, s1, 16u, &info) == 0u); // gap0=140 < 150
    CHECK(info.err == STROBE_BURST_GAP);

    // Single-pulse profile -> Stage 1 emits [0, 0] (trailing gap 0 + sentinel 0)
    // within 150,000 us and refuses with STROBE_BURST_SPAN on overrun (V126-F4).
    p.count = 1u; p.gap_us[0] = 0u;
    CHECK(strobe_encode_stage1(&p, 9u, 50u, s1, 16u, &info) == 2u);
    CHECK(s1[0] == 0u && s1[1] == 0u && !info.late && info.realized_duration_us == 3u + 9u + 50u + 8u);
    s1[0] = 0xDEADBEEFu; s1[1] = 0xCAFEBABEu;
    CHECK(strobe_encode_stage1(&p, 9u, UINT32_MAX, s1, 16u, &info) == 0u);
    CHECK(info.err == STROBE_BURST_SPAN && info.realized_duration_us == UINT32_MAX);
    CHECK(s1[0] == 0xDEADBEEFu && s1[1] == 0xCAFEBABEu);

    // Full-profile encoder also rejects width == 2 us (would encode sentinel 0).
    p.width_us[0] = 2u;
    CHECK(strobe_encode_profile(&p, s1, 16u) == 0u);
    return true;
}

// V125-F1 + WP1 self-audit edge cases: late Stage 1 MUST re-validate the actual
// slipped train against STROBE_PROFILE_MAX_SPAN_US (150 ms dry) before emitting
// any pulse, and strobe_encode_stage1_abort() produces safe LOW termination.
static bool v125_f1_late_span_and_edge_cases(void) {
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_UPSTREAM);
    cfg.upstream_kind = STROBE_UPSTREAM_PUTTER;
    cfg.short_width_us = STROBE_D8_PULSE0_US; // 10 us -> original dur = 145,021 us
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) == STROBE_PLAN_OK);
    CHECK(strobe_profile_duration_us(&res.profile) == 145021u);

    uint32_t s1[2u * STROBE_PROFILE_MAX_PULSES + 2u];
    strobe_stage1_info_t info;

    // 1. Exact dry span limit: wait=9961 -> slip=4979 -> dur=150,000 us -> PASS!
    CHECK(strobe_encode_stage1(&res.profile, STROBE_D8_PULSE0_US, 9961u, s1,
                               sizeof(s1) / sizeof(s1[0]), &info) == 12u);
    CHECK(info.err == STROBE_BURST_OK && info.late && info.slip_us == 4979u);
    CHECK(info.actual_gap0_us == 9969u && info.realized_duration_us == 150000u);

    // 2. One tick over (wait=9962 -> dur=150,001 us) -> REFUSED with STROBE_BURST_SPAN!
    s1[0] = 0xDEADBEEFu;
    CHECK(strobe_encode_stage1(&res.profile, STROBE_D8_PULSE0_US, 9962u, s1,
                               sizeof(s1) / sizeof(s1[0]), &info) == 0u);
    CHECK(info.err == STROBE_BURST_SPAN && info.late && info.slip_us == 4980u);
    CHECK(info.realized_duration_us == 150001u && info.word_count == 0u);
    CHECK(s1[0] == 0xDEADBEEFu); // output untouched on refusal

    // 3. Exact V125-F1 counterexample (wait=10,000 -> dur=150,039 us) -> REFUSED!
    CHECK(strobe_encode_stage1(&res.profile, STROBE_D8_PULSE0_US, 10000u, s1,
                               sizeof(s1) / sizeof(s1[0]), &info) == 0u);
    CHECK(info.err == STROBE_BURST_SPAN && info.late && info.slip_us == 5018u);
    CHECK(info.realized_duration_us == 150039u);

    // 4. UINT32_MAX wait -> checked add catches wrap -> REFUSED with STROBE_BURST_SPAN!
    CHECK(strobe_encode_stage1(&res.profile, STROBE_D8_PULSE0_US, UINT32_MAX, s1,
                               sizeof(s1) / sizeof(s1[0]), &info) == 0u);
    CHECK(info.err == STROBE_BURST_SPAN);

    // 5. Safe LOW abort helper writes [0, 0] and checks capacity.
    CHECK(strobe_encode_stage1_abort(NULL, 2u) == 0u);
    CHECK(strobe_encode_stage1_abort(s1, 1u) == 0u);
    CHECK(strobe_encode_stage1_abort(s1, 2u) == 2u && s1[0] == 0u && s1[1] == 0u);

    // 6. Self-audit edge cases: inconsistent t_rise_us, MIXED u32 wrap, huge first_delay.
    strobe_profile_t bad = res.profile;
    bad.t_rise_us[0] = 10u;
    strobe_profile_t outp;
    CHECK(strobe_profile_reconcile_stage0(&bad, 9u, STROBE_SW_MAX_US,
                                          STROBE_PROFILE_MAX_SPAN_US, &outp) == STROBE_BURST_GAP);
    bad = res.profile;
    bad.t_rise_us[2] = bad.t_rise_us[2] + 5u;
    CHECK(strobe_profile_reconcile_stage0(&bad, 9u, STROBE_SW_MAX_US,
                                          STROBE_PROFILE_MAX_SPAN_US, &outp) == STROBE_BURST_GAP);

    strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
    cfg.n_short = UINT32_MAX;
    cfg.n_long  = 2u; // wrap would have yielded 1 without pre-addition check!
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) != STROBE_PLAN_OK);
    CHECK(res.burst_err == STROBE_BURST_COUNT);

    strobe_first_delay_t fd = strobe_compute_first_delay(2.0f, 1.0e20f, 0.0f, 0u, 0u, 0u, 0u);
    CHECK(fd.valid && !fd.late && fd.first_delay_us == UINT32_MAX);
    fd = strobe_compute_first_delay(2.0f, -1.0e20f, 0.0f, 0u, 0u, 0u, 0u);
    CHECK(fd.valid && fd.late && fd.first_delay_us == 0u && fd.late_us == UINT32_MAX);
    return true;
}

// V126-F4: Single-pulse Stage 1 obeys the exact same 150,000 us dry span cap
// as multi-pulse: wait 149,980 -> OK (150,000 us); wait 149,981 or UINT32_MAX
// -> STROBE_BURST_SPAN, returns 0, output untouched.
static bool v126_f4_one_pulse_span_limit(void) {
    strobe_profile_t p;
    memset(&p, 0, sizeof p);
    p.count = 1u;
    p.width_us[0] = STROBE_D8_PULSE0_US; // 10 us -> base duration = 3 + 10 + 8 = 21 us

    uint32_t s1[4];
    strobe_stage1_info_t info;

    // 1. Exact dry cap: wait = 149,979 -> 21 + 149,979 = 150,000 us -> OK, 2 words [0,0].
    s1[0] = 0x11111111u; s1[1] = 0x22222222u;
    CHECK(strobe_encode_stage1(&p, STROBE_D8_PULSE0_US, 149979u, s1, 4u, &info) == 2u);
    CHECK(info.err == STROBE_BURST_OK && info.word_count == 2u);
    CHECK(info.realized_duration_us == STROBE_PROFILE_MAX_SPAN_US);
    CHECK(s1[0] == 0u && s1[1] == 0u);

    // 2. Exact V126-F4 counterexample: wait = 149,980 -> 150,001 us -> REFUSED, buffer untouched!
    s1[0] = 0xDEADBEEFu; s1[1] = 0xCAFEBABEu;
    CHECK(strobe_encode_stage1(&p, STROBE_D8_PULSE0_US, 149980u, s1, 4u, &info) == 0u);
    CHECK(info.err == STROBE_BURST_SPAN && info.word_count == 0u);
    CHECK(info.realized_duration_us == STROBE_PROFILE_MAX_SPAN_US + 1u);
    CHECK(s1[0] == 0xDEADBEEFu && s1[1] == 0xCAFEBABEu);

    // 3. Arithmetic overflow: wait = UINT32_MAX -> REFUSED, buffer untouched!
    s1[0] = 0xA5A5A5A5u; s1[1] = 0x5A5A5A5Au;
    CHECK(strobe_encode_stage1(&p, STROBE_D8_PULSE0_US, UINT32_MAX, s1, 4u, &info) == 0u);
    CHECK(info.err == STROBE_BURST_SPAN && info.word_count == 0u);
    CHECK(info.realized_duration_us == UINT32_MAX);
    CHECK(s1[0] == 0xA5A5A5A5u && s1[1] == 0x5A5A5A5Au);

    // 4. Caller uses strobe_encode_stage1_abort() to obtain the safe LOW words [0, 0].
    CHECK(strobe_encode_stage1_abort(s1, 4u) == 2u && s1[0] == 0u && s1[1] == 0u);
    return true;
}

// First-delay geometry arithmetic for any analysis time, including late clamping.
static bool first_delay_geometry(void) {
    // x_exit=36.3, x_ref=26.3 -> 10 mm at 50 m/s = 200 us; + readiness 25 + delay 0 + off 0 = 225 us.
    strobe_first_delay_t fd = strobe_compute_first_delay(50.0f, 36.3f, 26.3f, 25u, 0u, 0u, 80u);
    CHECK(fd.valid && !fd.late && fd.late_us == 0u && fd.first_delay_us == 145u);

    // With skipped-slot offset 1000 us and analysis 100 us -> 1125 us.
    fd = strobe_compute_first_delay(50.0f, 36.3f, 26.3f, 25u, 0u, 1000u, 100u);
    CHECK(fd.valid && !fd.late && fd.first_delay_us == 1125u);

    // Analysis took 300 us (75 us past 225 us target) -> clamped to 0, late_us = 75.
    fd = strobe_compute_first_delay(50.0f, 36.3f, 26.3f, 25u, 0u, 0u, 300u);
    CHECK(fd.valid && fd.late && fd.first_delay_us == 0u && fd.late_us == 75u);

    // Invalid speed or NaN geometry rejected.
    fd = strobe_compute_first_delay(0.5f, 36.3f, 26.3f, 25u, 0u, 0u, 0u);
    CHECK(!fd.valid);
    fd = strobe_compute_first_delay(50.0f, NAN, 26.3f, 25u, 0u, 0u, 0u);
    CHECK(!fd.valid);
    return true;
}

// V130-N2: Non-LUT planners emit STROBE_LUT_NO_BIN (0xFF, never 0), and
// invalid/empty CUSTOM returns STROBE_PLAN_INVALID_CUSTOM + STROBE_LUT_F_CUSTOM_INVALID.
static bool v130_n2_non_lut_sentinel_and_custom_err(void) {
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;

    strobe_pattern_cfg_default(&cfg, STROBE_PAT_SHORT);
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.lut_bin == STROBE_LUT_NO_BIN);

    strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.lut_bin == STROBE_LUT_NO_BIN);

    strobe_pattern_cfg_default(&cfg, STROBE_PAT_UPSTREAM);
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.lut_bin == STROBE_LUT_NO_BIN);

    // Empty CUSTOM -> distinct error STROBE_PLAN_INVALID_CUSTOM + STROBE_LUT_F_CUSTOM_INVALID.
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_CUSTOM);
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_INVALID_CUSTOM);
    CHECK(res.lut_bin == STROBE_LUT_NO_BIN);
    CHECK(res.lut_flags == STROBE_LUT_F_CUSTOM_INVALID);
    CHECK(res.lut_flags != STROBE_LUT_F_MISSING);

    // Valid CUSTOM -> STROBE_PLAN_OK + STROBE_LUT_NO_BIN.
    cfg.custom.count = 1u;
    cfg.custom.width_us[0] = 10u;
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.lut_bin == STROBE_LUT_NO_BIN && res.lut_flags == STROBE_LUT_F_OK);
    return true;
}

// v1.69 Item 4: Verify canonical aperiodic non-overlapping gap table, >= 10 us
// initial/LUT pulse floor, default 5-pulse mixed schedule (10/10/35/35/35 us,
// 1.125 mC, 268 mm), skipped-slot cumulative offsets, and full 2..100 m/s sweep
// across mixed, short, lut, upstream, and custom modes.
static bool v169_item4_aperiodic_positions_and_10us_defaults(void) {
    _Static_assert(STROBE_FREEZE_SPACING_UM == 54000u, "freeze spacing must be 54000 um");
    _Static_assert(STROBE_D8_PULSE0_US == 10u, "D8 initial pulse must be 10 us");
    _Static_assert(STROBE_LUT_SPACING_UM == 54000u, "LUT base spacing must be 54000 um");
    _Static_assert(STROBE_LUT_MIN_WIDTH_US == 10u, "LUT min width must be 10 us");

    const uint32_t exp_gaps[STROBE_NONUNIFORM_GAPS_COUNT] = {
        54000u, 60000u, 96000u, 58000u, 82000u, 64000u, 90000u, 56000u, 76000u
    };
    const uint32_t exp_pos[STROBE_LUT_SLOTS] = {
        0u, 54000u, 114000u, 210000u, 268000u, 350000u, 414000u, 504000u, 560000u, 636000u
    };
    for (size_t i = 0u; i < STROBE_NONUNIFORM_GAPS_COUNT; i++) {
        CHECK(strobe_nonuniform_gap_um(i) == exp_gaps[i]);
    }
    for (size_t k = 0u; k < STROBE_LUT_SLOTS; k++) {
        CHECK(strobe_nonuniform_slot_pos_um(k) == exp_pos[k]);
        CHECK(strobe_lut_slot_pos_um(k) == exp_pos[k]);
    }

    // Default MIXED: 2 x 10 us + 3 x 35 us = 5 pulses, 1.125 mC, 268 mm span.
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
    CHECK(cfg.n_short == 2u && cfg.short_width_us == 10u);
    CHECK(cfg.n_long == 3u && cfg.long_width_us == 35u);
    CHECK(cfg.spacing_um == 54000u);

    // Exact rise times at 100 m/s: [0, 540, 1140, 2100, 2680] us; all gaps >= 505 us >> 150 us.
    CHECK(strobe_build_pattern(&cfg, 100.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 5u && !res.shed);
    CHECK(nearf(res.profile.charge_mc, 1.125f));
    const uint32_t r100[5] = { 0u, 540u, 1140u, 2100u, 2680u };
    const uint32_t wmix[5] = { 10u, 10u, 35u, 35u, 35u };
    for (uint32_t i = 0u; i < 5u; i++) {
        CHECK(res.profile.t_rise_us[i] == r100[i]);
        CHECK(res.profile.width_us[i] == wmix[i]);
        if (i + 1u < 5u) CHECK(res.profile.gap_us[i] >= 505u);
    }

    // Exact rise times at 30 m/s: [0, 1800, 3800, 7000, 8933] us.
    CHECK(strobe_build_pattern(&cfg, 30.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.t_rise_us[0] == 0u && res.profile.t_rise_us[1] == 1800u &&
          res.profile.t_rise_us[2] == 3800u && res.profile.t_rise_us[3] == 7000u &&
          res.profile.t_rise_us[4] == 8933u);

    // At 10.0 m/s: total span 268 mm / 10.0 = 26,800 us -> all 5 pulses fit inside 28 ms watched window!
    CHECK(strobe_build_pattern(&cfg, 10.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 5u && res.profile.t_rise_us[4] == 26800u &&
          res.profile.span_us < STROBE_LIVE_WATCH_MAX_US);
    // At 9.0 m/s: nominal pulse 4 at 29,778 us >= 28 ms is automatically shifted to 33,996 us for 6 ms tail slack.
    CHECK(strobe_build_pattern(&cfg, 9.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 5u && res.profile.t_rise_us[4] == 33996u);

    // Skipped leading slots in strobe_profile_from_nonuniform_slots preserve cumulative 114 mm offset.
    {
        const uint32_t slots[6] = { 0u, 0u, 31u, 38u, 51u, 100u };
        strobe_profile_t p;
        uint32_t off = 0u;
        CHECK(strobe_profile_from_nonuniform_slots(10.0f, slots, 6u, &p, &off) == STROBE_BURST_OK);
        CHECK(p.count == 4u && off == 11400u); // 114000 / 10 = 11400 us
        CHECK(p.t_rise_us[0] == 0u);
        CHECK(p.t_rise_us[1] == 9600u);        // (210000 - 114000) / 10
        CHECK(p.t_rise_us[2] == 15400u);       // (268000 - 114000) / 10
        CHECK(p.t_rise_us[3] == 23600u);       // (350000 - 114000) / 10
    }

    // Every active pulse in every valid LUT bin has width_us >= 10 us.
    for (unsigned h = 0u; h < STROBE_HAND__COUNT; h++) {
        for (uint32_t b = 2u; b <= STROBE_LUT_BIN_MAX; b++) {
            const strobe_lut_bin_t *e = strobe_lut_get((strobe_hand_t)h, b);
            CHECK(e != NULL);
            if ((e->flags & STROBE_LUT_F_HARD_MASK) != 0u) continue;
            for (size_t s = 0u; s < STROBE_LUT_SLOTS; s++) {
                if (e->width_us[s] != 0u) {
                    CHECK(e->width_us[s] >= STROBE_LUT_MIN_WIDTH_US);
                }
            }
        }
    }

    // Full sweep 2.0 .. 100.0 m/s (step 0.25 m/s) across MIXED, SHORT (10 us & auto),
    // LUT (RH/LH, slot0 false/true), UPSTREAM (driver/putter), and valid CUSTOM.
    uint32_t words[2u * STROBE_PROFILE_MAX_PULSES + 1u];
    for (int vi = 8; vi <= 400; vi++) {
        const float v = (float)vi * 0.25f;

        // MIXED default
        strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
        CHECK(res.profile.count == 5u && !res.shed);
        CHECK(res.profile.width_us[0] == 10u && res.profile.width_us[1] == 10u);
        CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
        CHECK(strobe_encode_profile(&res.profile, words, sizeof(words) / sizeof(words[0])) ==
              2u * (size_t)res.profile.count + 1u);

        // SHORT default (10 us) and auto blur-budget (0 us)
        for (int auto_w = 0; auto_w < 2; auto_w++) {
            strobe_pattern_cfg_default(&cfg, STROBE_PAT_SHORT);
            cfg.short_width_us = auto_w ? 0u : STROBE_D8_PULSE0_US;
            CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
            CHECK(res.profile.count >= BURST_PULSES_MIN);
            CHECK(res.profile.width_us[0] >= 10u);
            CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
            CHECK(strobe_encode_profile(&res.profile, words, sizeof(words) / sizeof(words[0])) ==
                  2u * (size_t)res.profile.count + 1u);
        }

        // LUT both hands, require_slot0 false & true
        for (unsigned h = 0u; h < STROBE_HAND__COUNT; h++) {
            for (int req0 = 0; req0 < 2; req0++) {
                strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
                cfg.hand = (strobe_hand_t)h;
                cfg.require_slot0 = (req0 != 0);
                CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
                CHECK(res.profile.width_us[0] >= 10u);
                CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
                CHECK(strobe_encode_profile(&res.profile, words, sizeof(words) / sizeof(words[0])) ==
                      2u * (size_t)res.profile.count + 1u);
            }
        }
    }
    return true;
}

// 12-deg rigid-pod LUT invariants (CONTROLLER_FW169_LUT_250US.json):
//   - exact source SHA-256, 54,000 um base spacing, 10 us min active width, 250 us readiness
//   - contiguous bins 4..95 m/s (92 RH + 92 LH = 184 strict OK), bins 0..3 & 96..100 MISSING
//   - exact RH == LH mirror symmetry across all 101 bins
//   - every present bin has exactly 5 active pulses in slots 0..4, widths in [10, 100] us,
//     slots 5..9 == 0, charge <= 2.88 mC << 6.0 mC, gaps >= 552 us >> 150 us at bin+1,
//     duration <= 67,111 us << 150,000 us at bin floor, and representative spot-checks.
static bool v171_rigid_pod_12deg_lut_invariants(void) {
    CHECK(!lut_test_override_active());
    _Static_assert(STROBE_LUT_SPACING_UM == 54000u, "12-deg LUT spacing must be 54000 um");
    _Static_assert(STROBE_LUT_MIN_WIDTH_US == 10u, "12-deg LUT min width must be 10 us");
    _Static_assert(STROBE_LUT_READINESS_US == 250u, "12-deg LUT readiness must be 250 us");
    _Static_assert(STROBE_LUT_DELAY_US == 0u, "12-deg LUT delay must be 0 us");
    CHECK(strcmp(strobe_lut_source_sha256(),
                 "4af46c8b576b6fdc90b3ed18178713067c0d04e52249beb89bddc76c7de248c1") == 0);

    float max_charge_mc = 0.0f;
    uint32_t max_dur_us = 0u;
    uint32_t min_gap_us = UINT32_MAX;

    for (uint32_t b = 0u; b <= STROBE_LUT_BIN_MAX; b++) {
        const strobe_lut_bin_t *rh = strobe_lut_get(STROBE_HAND_RH, b);
        const strobe_lut_bin_t *lh = strobe_lut_get(STROBE_HAND_LH, b);
        CHECK(rh != NULL && lh != NULL);
        CHECK(rh->flags == lh->flags);
        CHECK(memcmp(rh->width_us, lh->width_us, sizeof(rh->width_us)) == 0);

        if (b < 4u || b > 95u) {
            CHECK(rh->flags == STROBE_LUT_F_MISSING);
            for (size_t s = 0u; s < STROBE_LUT_SLOTS; s++) CHECK(rh->width_us[s] == 0u);
            continue;
        }
        CHECK(rh->flags == STROBE_LUT_F_OK);
        for (size_t s = 0u; s < 5u; s++) {
            CHECK(rh->width_us[s] >= 10u && rh->width_us[s] <= 100u);
        }
        for (size_t s = 5u; s < STROBE_LUT_SLOTS; s++) {
            CHECK(rh->width_us[s] == 0u);
        }

        // Verify live profile at BOTH bin floor (longest span) and bin ceiling (tightest gap).
        strobe_pattern_cfg_t cfg;
        strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
        cfg.require_slot0 = true;
        strobe_pattern_result_t r_lo, r_hi;
        CHECK(strobe_build_pattern(&cfg, (float)b, &r_lo) == STROBE_PLAN_OK);
        CHECK(!r_lo.used_fallback && r_lo.lut_bin == b && r_lo.profile.count == 5u);
        CHECK(strobe_validate_live_profile(&r_lo.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
        if (r_lo.profile.charge_mc > max_charge_mc) max_charge_mc = r_lo.profile.charge_mc;
        const uint32_t dur = strobe_profile_duration_us(&r_lo.profile);
        if (dur > max_dur_us) max_dur_us = dur;

        // Evaluate ceiling speed v_fast = b + 1 through raw slot builder (exact bin widths).
        uint32_t slots[STROBE_LUT_SLOTS];
        for (size_t s = 0u; s < STROBE_LUT_SLOTS; s++) slots[s] = rh->width_us[s];
        uint32_t off_hi = 0u;
        CHECK(strobe_profile_from_nonuniform_slots((float)(b + 1u), slots, STROBE_LUT_SLOTS,
                                                   &r_hi.profile, &off_hi) == STROBE_BURST_OK);
        CHECK(off_hi == 0u && r_hi.profile.count == 5u);
        for (uint32_t i = 0u; i + 1u < r_hi.profile.count; i++) {
            if (r_hi.profile.gap_us[i] < min_gap_us) min_gap_us = r_hi.profile.gap_us[i];
        }
    }

    CHECK(nearf(max_charge_mc, 2.880f));
    CHECK(max_charge_mc <= BURST_CHARGE_MAX_MC);
    CHECK(max_dur_us == 72607u); // bin 4 @ 4 m/s: 67,111 us nominal + 5,496 us tail slack at 28 ms watch (6 ms min slack)
    CHECK(max_dur_us <= STROBE_LIVE_SPAN_MAX_US);
    CHECK(min_gap_us == 553u); // bin 95 @ 96 m/s: llround(54000 / 96) - 10 = 563 - 10 = 553 us
    CHECK(min_gap_us >= STROBE_MIN_GAP_US);

    // Representative bin spot-checks matching REPORT.md §4.3.
    const struct { uint32_t bin; uint8_t w[5]; } spot[] = {
        {  4u, { 15u, 15u, 57u, 78u, 100u } },
        { 10u, { 16u, 10u, 34u, 47u,  63u } },
        { 25u, { 10u, 10u, 25u, 44u,  52u } },
        { 45u, { 10u, 10u, 16u, 22u,  29u } },
        { 50u, { 10u, 10u, 12u, 18u,  23u } },
        { 75u, { 12u, 12u, 10u, 15u,  19u } },
        { 85u, { 11u, 11u, 10u, 13u,  17u } },
        { 95u, { 10u, 10u, 10u, 14u,  18u } },
    };
    for (size_t i = 0u; i < sizeof(spot) / sizeof(spot[0]); i++) {
        const strobe_lut_bin_t *e = strobe_lut_get(STROBE_HAND_RH, spot[i].bin);
        CHECK(e != NULL && e->flags == STROBE_LUT_F_OK);
        for (size_t s = 0u; s < 5u; s++) CHECK(e->width_us[s] == spot[i].w[s]);
    }
    return true;
}

// 1.72-C: Low-speed putter LUT routing (1.0 <= v < 4.0 m/s) blast-radius &
// boundary sweep across RH/LH without altering compiled strobe_lut.c.
static bool v172_c_low_speed_putter_lut_routing(void) {
    CHECK(!lut_test_override_active());
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;

    // Below 1.0 m/s still rejected cleanly as BAD_SPEED.
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
    CHECK(strobe_build_pattern(&cfg, 0.99f, &res) == STROBE_PLAN_BAD_SPEED);
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) == STROBE_PLAN_BAD_SPEED);
    CHECK(strobe_build_pattern(&cfg, 100.1f, &res) == STROBE_PLAN_BAD_SPEED);

    // SHORT & MIXED keep STROBE_V_MIN_MPS (2.0 m/s) unchanged!
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_SHORT);
    CHECK(strobe_build_pattern(&cfg, 1.5f, &res) == STROBE_PLAN_BAD_SPEED);
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
    CHECK(strobe_build_pattern(&cfg, 1.5f, &res) == STROBE_PLAN_BAD_SPEED);

    // Sweep representative low speeds including exact q16 (3.55 m/s) and
    // boundary endpoints 1.0, 1.99, 2.0, 3.99 m/s across both hands.
    const float putter_v[] = { 1.0f, 1.5f, 1.99f, 2.0f, 2.75f, 3.0f, 3.55f, 3.99f };
    const uint32_t expect_rise[6] = { 0u, 5000u, 35000u, 65000u, 95000u, 145000u };
    for (unsigned h = 0u; h < STROBE_HAND__COUNT; h++) {
        for (size_t i = 0u; i < sizeof(putter_v) / sizeof(putter_v[0]); i++) {
            strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
            cfg.hand = (strobe_hand_t)h;
            CHECK(strobe_build_pattern(&cfg, putter_v[i], &res) == STROBE_PLAN_OK);
            CHECK(res.used_fallback && res.lut_bin == STROBE_LUT_NO_BIN);
            CHECK(res.lut_attempted_bin == (uint32_t)floor((double)putter_v[i]));
            CHECK((res.lut_flags & STROBE_LUT_F_MISSING) != 0u);
            CHECK(res.first_slot_offset_us == 0u);
            CHECK(res.profile.count == 6u);
            for (uint32_t p = 0u; p < 6u; p++) {
                CHECK(res.profile.t_rise_us[p] == expect_rise[p]);
                CHECK(res.profile.width_us[p] == STROBE_PUTTER_WIDTH_US);
            }
            CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
            CHECK(strobe_profile_duration_us(&res.profile) <= STROBE_LIVE_SPAN_MAX_US);
            CHECK(res.profile.charge_mc <= BURST_CHARGE_MAX_MC);
            CHECK(nearf(res.profile.charge_mc, 1.890f));
        }
    }

    // Exact upper boundary 4.00 m/s -> compiled LUT bin 4 (5 pulses, NOT putter).
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
    CHECK(strobe_build_pattern(&cfg, 4.0f, &res) == STROBE_PLAN_OK);
    CHECK(!res.used_fallback && res.lut_bin == 4u && res.profile.count == 5u);

    // High-speed missing bins (96..100 m/s) still route to 8-pulse driver.
    CHECK(strobe_build_pattern(&cfg, 96.5f, &res) == STROBE_PLAN_OK);
    CHECK(res.used_fallback && res.lut_bin == STROBE_LUT_NO_BIN && res.profile.count == 8u);
    return true;
}

// 1.73: Runtime aperiodic gap table override, force_uniform at 54 mm, and
// configurable putter_vmin/putter_vmax/putter_w/driver_w in STROBE_PAT_LUT.
static bool v173_aperiodic_gaps_force_uniform_and_putter_range(void) {
    strobe_nonuniform_gaps_reset();
    CHECK(strobe_nonuniform_gap_count() == 9u && strobe_nonuniform_gap_um(0u) == 54000u);

    // Reject invalid counts (<4 or >9) and out-of-range gaps (<30 mm or >200 mm) atomically.
    const uint32_t bad_short[3] = { 40000u, 50000u, 60000u };
    const uint32_t bad_lo[4]    = { 29999u, 50000u, 60000u, 70000u };
    const uint32_t bad_hi[4]    = { 40000u, 50000u, 60000u, 200001u };
    CHECK(!strobe_nonuniform_gaps_set(NULL, 4u));
    CHECK(!strobe_nonuniform_gaps_set(bad_short, 3u));
    CHECK(!strobe_nonuniform_gaps_set(bad_lo, 4u));
    CHECK(!strobe_nonuniform_gaps_set(bad_hi, 4u));
    CHECK(!strobe_nonuniform_gaps_set(bad_lo, 10u));
    CHECK(strobe_nonuniform_gap_count() == 9u && strobe_nonuniform_gap_um(0u) == 54000u);

    // Accept 4 custom gaps (30, 70, 90, 200 mm) and verify MIXED uses them!
    const uint32_t custom4[4] = { 30000u, 70000u, 90000u, 200000u };
    CHECK(strobe_nonuniform_gaps_set(custom4, 4u));
    CHECK(strobe_nonuniform_gap_count() == 4u);
    CHECK(strobe_nonuniform_slot_pos_um(0u) == 0u);
    CHECK(strobe_nonuniform_slot_pos_um(1u) == 30000u);
    CHECK(strobe_nonuniform_slot_pos_um(2u) == 100000u);
    CHECK(strobe_nonuniform_slot_pos_um(3u) == 190000u);
    CHECK(strobe_nonuniform_slot_pos_um(4u) == 390000u);
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 5u && res.profile.t_rise_us[1] == 750u && res.profile.t_rise_us[4] == 9750u);

    // Reset restores canonical 9-gap table identically.
    strobe_nonuniform_gaps_reset();
    CHECK(strobe_nonuniform_gap_count() == 9u && strobe_nonuniform_gap_um(0u) == 54000u &&
          strobe_nonuniform_slot_pos_um(4u) == 268000u);

    // force_uniform = true at 54000 um produces strictly uniform 54 mm spacing (NOT aperiodic)!
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
    cfg.spacing_um    = STROBE_FREEZE_SPACING_UM;
    cfg.force_uniform = true;
    CHECK(strobe_build_pattern(&cfg, 40.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.profile.count == 5u);
    for (uint32_t i = 0u; i < 5u; i++) {
        CHECK(res.profile.t_rise_us[i] == i * 1350u); // 54000 / 40 = 1350 us uniform!
    }

    // Configurable putter_vmin / putter_vmax / putter_w / driver_w in STROBE_PAT_LUT!
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
    cfg.putter_vmin_mps = 0.5f;
    cfg.putter_vmax_mps = 6.0f;
    cfg.long_width_us   = 50u;
    cfg.short_width_us  = 18u;
    CHECK(strobe_build_pattern(&cfg, 0.5f, &res) == STROBE_PLAN_OK);
    CHECK(res.used_fallback && res.profile.count == 6u && res.profile.width_us[0] == 50u);
    CHECK(strobe_build_pattern(&cfg, 5.2f, &res) == STROBE_PLAN_OK);
    CHECK(res.used_fallback && res.profile.count == 6u && res.profile.width_us[0] == 50u);
    CHECK(strobe_build_pattern(&cfg, 6.0f, &res) == STROBE_PLAN_OK);
    CHECK(!res.used_fallback && res.lut_bin == 6u && res.profile.count == 5u);
    CHECK(strobe_build_pattern(&cfg, 97.0f, &res) == STROBE_PLAN_OK);
    CHECK(res.used_fallback && res.profile.count == 8u && res.profile.width_us[0] == 18u);

    // Invalid paired putter window (vmin >= vmax) fails closed!
    cfg.putter_vmin_mps = 4.0f;
    cfg.putter_vmax_mps = 4.0f;
    CHECK(strobe_build_pattern(&cfg, 3.0f, &res) == STROBE_PLAN_BAD_SPEED);
    cfg.putter_vmin_mps = 5.0f;
    cfg.putter_vmax_mps = 4.0f;
    CHECK(strobe_build_pattern(&cfg, 3.0f, &res) == STROBE_PLAN_BAD_SPEED);
    return true;
}

static bool check_multiframe_invariants_ex(const strobe_profile_t *p,
                                           const strobe_frame_plan_t *fp,
                                           uint32_t open_pad_us,
                                           bool require_no_dark_holes) {
    CHECK(p != NULL && fp != NULL);
    // (a) Valid live strobe profile (widths, gaps, 6 mC charge, <= 150 ms span)
    CHECK(strobe_validate_live_profile(p, STROBE_SW_MAX_US) == STROBE_BURST_OK);
    // (b) Passes real strobe_live_watch_plan() (zero [28, 34) ms dead-zone hits!)
    strobe_watch_plan_t wp;
    CHECK(strobe_live_watch_plan(p->t_rise_us, p->width_us, p->gap_us, p->count,
                                 strobe_profile_duration_us(p),
                                 STROBE_LIVE_WATCH_MAX_US, &wp));
    // (c) Use the FIRE time base for camera holds, accounting for the latest
    // gated edge (5 us) and the allowed Phase B delay. Frame 0 opening is
    // checked at camera launch, not inferable from the profile alone.
    CHECK(fp->frame_count >= 2u && fp->frame_count <= STROBE_PIV_MAX_FRAMES_MAX);
    CHECK(fp->strobe_frames >= 2u && fp->strobe_frames <= fp->frame_count);
    CHECK(fp->hold_rest_us + fp->frame_gap_us == fp->frame_period_us);
    uint8_t prev_f = 0u;
    for (uint32_t k = 0u; k < p->count; k++) {
        const uint8_t f = fp->pulse_frame_idx[k];
        CHECK(f < fp->strobe_frames);
        if (k == 0u) CHECK(f == 0u);
        else {
            CHECK(f >= prev_f);
            if (require_no_dark_holes) CHECK(f <= (uint8_t)(prev_f + 1u));
        }
        prev_f = f;
        const uint32_t tr   = p->t_rise_us[k];
        const uint32_t tend = tr + p->width_us[k] + 5u +
            (k >= wp.n_watched ? STROBE_LIVE_TAIL_MAX_LATE_US : 0u);
        CHECK(tr + 5u < 28000u || tr >= 34000u);
        if (f == 0u) {
            CHECK(tend + 15u <= fp->hold0_us);
        } else {
            const uint32_t t_open = fp->hold0_us + (uint32_t)(f - 1u) * fp->frame_period_us + fp->frame_gap_us;
            const uint32_t t_fall = fp->hold0_us + (uint32_t)f * fp->frame_period_us;
            CHECK(tr >= t_open + open_pad_us);
            CHECK(tend + 15u <= t_fall);
        }
    }
    if (require_no_dark_holes) CHECK((uint8_t)(prev_f + 1u) == fp->strobe_frames);
    if ((fp->flags & SHOT_FRAME_F_HAS_BG_FRAME) != 0u) {
        CHECK(fp->bg_frame_index == fp->strobe_frames &&
              fp->frame_count == (uint8_t)(fp->strobe_frames + 1u));
    } else {
        CHECK(fp->bg_frame_index == 0xFFu && fp->frame_count == fp->strobe_frames);
    }
    // (d) Total camera span <= CAM_HOLD_MAX_US (250 ms)
    const uint64_t cam_span = (uint64_t)fp->hold0_us
                            + (uint64_t)(fp->frame_count - 1u) * (uint64_t)fp->frame_period_us;
    CHECK(cam_span <= CAM_HOLD_MAX_US);
    return true;
}

static bool check_multiframe_invariants(const strobe_profile_t *p,
                                        const strobe_frame_plan_t *fp) {
    return check_multiframe_invariants_ex(p, fp, 80u, false);
}

// 1.80: Full 1.0..80.0 m/s (0.5 m/s step) + fixed-time mic/fallback + non-default
// cadence/gap/width sweep of strobe_plan_multiframe().
static bool v180_multiframe_sweep_1_to_80_mps(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_multiframe_cfg_default(&cfg);
    strobe_profile_t prof;
    strobe_frame_plan_t fp;

    // Sweep every 0.5 m/s from 1.0 to 80.0 m/s (159 speeds) at default knobs.
    for (int vi = 2; vi <= 160; vi++) {
        const float v = (float)vi * 0.5f;
        CHECK(strobe_plan_multiframe(v, &cfg, &prof, &fp) == STROBE_PLAN_OK);
        if (!check_multiframe_invariants(&prof, &fp)) return false;

        CHECK((fp.flags & SHOT_FRAME_F_PIV_STRADDLE) != 0u);
        CHECK((fp.flags & SHOT_FRAME_F_HAS_BG_FRAME) != 0u);
        if (v >= 18.0f) {
            CHECK(prof.count == 5u);
            CHECK((fp.flags & SHOT_FRAME_F_MOVIE_MODE) == 0u);
            CHECK(fp.pulse_frame_idx[0] == 0u && fp.pulse_frame_idx[1] == 0u &&
                  fp.pulse_frame_idx[2] == 1u);
            CHECK(fp.hold0_us == prof.t_rise_us[1] + prof.width_us[1] + 21u);
        } else if (v >= 7.0f) {
            CHECK((fp.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u);
            CHECK(fp.hold0_us == 50u && prof.width_us[0] == 10u);
            CHECK(fp.pulse_frame_idx[0] == 0u && fp.pulse_frame_idx[1] == 1u &&
                  prof.t_rise_us[1] == 700u);
        } else {
            CHECK((fp.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u);
            CHECK(fp.hold0_us == 50u);
            CHECK(prof.width_us[0] == (v < 4.0f ? 15u : 10u));
            CHECK(fp.pulse_frame_idx[0] == 0u && fp.pulse_frame_idx[1] == 1u &&
                  prof.t_rise_us[1] == 3000u);
        }
    }

    // Fixed-time mic/saturated fallback (2 strobe + 1 BG = 3 frames, all Phase A watched).
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    if (!check_multiframe_invariants(&prof, &fp)) return false;
    CHECK(prof.count == 5u && fp.strobe_frames == 2u && fp.frame_count == 3u &&
          fp.bg_frame_index == 2u && fp.flags == (SHOT_FRAME_F_PIV_STRADDLE | SHOT_FRAME_F_HAS_BG_FRAME));
    CHECK(prof.t_rise_us[0] == 0u && prof.t_rise_us[1] == 850u &&
          prof.t_rise_us[2] == 1250u && prof.t_rise_us[3] == 2550u && prof.t_rise_us[4] == 4350u);
    CHECK(fp.pulse_frame_idx[0] == 0u && fp.pulse_frame_idx[1] == 0u &&
          fp.pulse_frame_idx[2] == 1u && fp.pulse_frame_idx[3] == 1u && fp.pulse_frame_idx[4] == 1u);

    // Non-default cadence/gap/width stress (including 11200/14000/15000/25000 us dead-zone edges!).
    // period=13874, gap=101 yields 27999 us from P0, but >28 ms from FIRE.
    const uint32_t periods[] = { 11200u, 11500u, 13874u, 14000u, 15000u, 20000u, 25000u };
    const uint32_t gaps[]    = { 60u, 100u, 101u, 500u };
    const uint32_t widths[]  = { 5u, 10u, 40u };
    const float    speeds[]  = { 0.5f, 1.0f, 3.0f, 6.5f, 7.0f, 11.5f, 12.0f, 17.5f, 18.0f, 45.0f, 58.0f, 80.0f, 100.0f };
    for (size_t pi = 0u; pi < sizeof(periods) / sizeof(periods[0]); pi++) {
        for (size_t gi = 0u; gi < sizeof(gaps) / sizeof(gaps[0]); gi++) {
            for (size_t wi = 0u; wi < sizeof(widths) / sizeof(widths[0]); wi++) {
                strobe_multiframe_cfg_t c = cfg;
                c.period_us = periods[pi];
                c.gap_us    = gaps[gi];
                c.pulse_us  = widths[wi];
                c.max_frames = 16u;
                CHECK(strobe_plan_multiframe_fixed(&c, &prof, &fp) == STROBE_PLAN_OK);
                if (!check_multiframe_invariants(&prof, &fp)) return false;
                for (size_t si = 0u; si < sizeof(speeds) / sizeof(speeds[0]); si++) {
                    CHECK(strobe_plan_multiframe(speeds[si], &c, &prof, &fp) == STROBE_PLAN_OK);
                    if (!check_multiframe_invariants(&prof, &fp)) return false;
                }
            }
        }
    }

    // BG disabled & max_frames=2 edge cases
    {
        strobe_multiframe_cfg_t c = cfg;
        c.bg_frame = false;
        CHECK(strobe_plan_multiframe(40.0f, &c, &prof, &fp) == STROBE_PLAN_OK);
        CHECK((fp.flags & SHOT_FRAME_F_HAS_BG_FRAME) == 0u && fp.bg_frame_index == 0xFFu &&
              fp.frame_count == 2u && fp.strobe_frames == 2u);
        c.bg_frame = true; c.max_frames = 2u;
        CHECK(strobe_plan_multiframe(3.0f, &c, &prof, &fp) == STROBE_PLAN_OK);
        CHECK(fp.frame_count == 2u && fp.strobe_frames == 2u && fp.bg_frame_index == 0xFFu);
    }

    // Legacy 1-frame helper reproduces exact 1-frame metadata
    strobe_frame_plan_single(5000u, 1u, &fp);
    CHECK(fp.frame_count == 1u && fp.strobe_frames == 1u && fp.flags == 0u &&
          fp.bg_frame_index == 0xFFu && fp.frame_gap_us == 0u && fp.frame_period_us == 0u &&
          fp.hold0_us == 5000u && fp.hold_rest_us == 0u && fp.pulse_frame_idx[0] == 0u);
    return true;
}

// 1.82 / 1.87: ROI-ready piv_period_us floor (2500..25000 us), dynamic crossover
//              scaling (capped at 4500 us ref -> v_fast <= 46 m/s), 11500 us parity,
//              cam_plan_make_multi() compatibility, and ADC0 dead-zone skip.
static bool v182_roi_piv_period_and_crossovers(void) {
    // 1. Exact 11500 us parity, period_us == 0 guard, and scaled ROI crossovers.
    float vf1 = 0.0f, vfast = 0.0f;
    strobe_multiframe_crossovers(11500u, &vf1, &vfast);
    CHECK(vf1 == 12.0f && vfast == 18.0f);
    strobe_multiframe_crossovers(0u, &vf1, &vfast);
    CHECK(vf1 == 12.0f && vfast == 18.0f);
    strobe_multiframe_crossovers(8350u, &vf1, &vfast);
    CHECK(nearf(vf1, 12.0f * (11500.0f / 8350.0f)) && nearf(vfast, 18.0f * (11500.0f / 8350.0f)));
    strobe_multiframe_crossovers(7550u, &vf1, &vfast);
    CHECK(nearf(vf1, 12.0f * (11500.0f / 7550.0f)) && nearf(vfast, 18.0f * (11500.0f / 7550.0f)));
    strobe_multiframe_crossovers(4500u, &vf1, &vfast);
    CHECK(nearf(vf1, 12.0f * (11500.0f / 4500.0f)) && nearf(vfast, 46.0f));
    strobe_multiframe_crossovers(3300u, &vf1, &vfast);
    CHECK(nearf(vf1, 12.0f * (11500.0f / 4500.0f)) && nearf(vfast, 46.0f));
    strobe_multiframe_crossovers(2500u, &vf1, &vfast);
    CHECK(nearf(vf1, 12.0f * (11500.0f / 4500.0f)) && nearf(vfast, 46.0f));
    // NULL-out safety
    strobe_multiframe_crossovers(7550u, &vf1, NULL);
    strobe_multiframe_crossovers(7550u, NULL, &vfast);

    // 2. Period floor rejection (2499, 25001) & acceptance (2500, 3300, 4500, 7550, 8350).
    strobe_multiframe_cfg_t cfg;
    strobe_multiframe_cfg_default(&cfg);
    strobe_profile_t prof;
    strobe_frame_plan_t fp;
    cfg.period_us = 2499u;
    CHECK(strobe_plan_multiframe(20.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    cfg.period_us = 25001u;
    CHECK(strobe_plan_multiframe(20.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);

    // 3. 20 m/s at 7550 us stays in multi-frame movie PIV (v_fast = 27.42 m/s),
    //    whereas 20 m/s at 11500 us is 2-frame 5-pulse fast mode, and 28 m/s at 7550 us
    //    crosses into 5-pulse fast mode!
    strobe_multiframe_cfg_default(&cfg);
    cfg.period_us = 7550u;
    CHECK(strobe_plan_multiframe(20.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    if (!check_multiframe_invariants(&prof, &fp)) return false;
    CHECK((fp.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u);
    CHECK(fp.strobe_frames >= 3u && fp.hold0_us == 50u && prof.t_rise_us[1] == 700u);
    // 20 m/s >= v_extra_f1 (18.28 m/s) gets the extra F1 pulse (2 pulses in F1):
    CHECK(fp.pulse_frame_idx[1] == 1u && fp.pulse_frame_idx[2] == 1u);

    // 17.0 m/s at 7550 us (< v_extra_f1 = 18.28) has only 1 pulse in F1:
    CHECK(strobe_plan_multiframe(17.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    if (!check_multiframe_invariants(&prof, &fp)) return false;
    CHECK((fp.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u &&
          fp.pulse_frame_idx[1] == 1u && fp.pulse_frame_idx[2] == 2u);

    // 28.0 m/s at 7550 us (>= v_fast = 27.42) enters 5-pulse fast PIV:
    CHECK(strobe_plan_multiframe(28.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    if (!check_multiframe_invariants(&prof, &fp)) return false;
    CHECK((fp.flags & SHOT_FRAME_F_MOVIE_MODE) == 0u && prof.count == 5u);

    // 4. ADC0 28-34 ms dead-zone skip on 7550 us putts and 5600 us putts (full-frame skip):
    cfg.period_us = 7550u;
    CHECK(strobe_plan_multiframe(2.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    if (!check_multiframe_invariants(&prof, &fp)) return false;
    CHECK(prof.width_us[0] == 15u && prof.t_rise_us[1] == 3000u);
    {
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(prof.t_rise_us, prof.width_us, prof.gap_us, prof.count,
                                     strobe_profile_duration_us(&prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.next_unwatched_rise_us >= 34000u);
    }
    // 5600 us putt: F6 [28150..33650] lies completely inside [28, 34) ms and is skipped cleanly!
    cfg.period_us = 5600u;
    CHECK(strobe_plan_multiframe(1.5f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    if (!check_multiframe_invariants(&prof, &fp)) return false;
    {
        bool saw_f5 = false, saw_f6 = false, saw_f7 = false;
        for (uint32_t k = 0u; k < prof.count; k++) {
            if (fp.pulse_frame_idx[k] == 5u) saw_f5 = true;
            if (fp.pulse_frame_idx[k] == 6u) saw_f6 = true;
            if (fp.pulse_frame_idx[k] == 7u) saw_f7 = true;
        }
        CHECK(saw_f5 && !saw_f6 && saw_f7);
    }

    // 5. Full ROI sweep [2500..25000] x gaps x widths x speeds [0.5..100] m/s:
    //    both live strobe invariants AND cam_plan_make_multi() at 150 MHz hold!
    const uint32_t periods[] = { 2500u, 3300u, 4500u, 5600u, 6750u, 7550u, 8350u, 11200u, 11500u, 13874u, 20000u, 25000u };
    const uint32_t gaps[]    = { 60u, 100u, 500u };
    const uint32_t widths[]  = { 5u, 10u, 40u };
    const float    speeds[]  = { 0.5f, 1.5f, 3.9f, 4.0f, 6.9f, 7.0f, 8.3f, 12.0f, 16.5f,
                                 18.0f, 18.3f, 20.0f, 24.8f, 27.4f, 27.5f, 30.7f, 45.0f, 46.0f, 80.0f, 100.0f };
    for (size_t pi = 0u; pi < sizeof(periods) / sizeof(periods[0]); pi++) {
        for (size_t gi = 0u; gi < sizeof(gaps) / sizeof(gaps[0]); gi++) {
            for (size_t wi = 0u; wi < sizeof(widths) / sizeof(widths[0]); wi++) {
                strobe_multiframe_cfg_t c;
                strobe_multiframe_cfg_default(&c);
                c.period_us  = periods[pi];
                c.gap_us     = gaps[gi];
                c.pulse_us   = widths[wi];
                c.max_frames = 16u;
                CHECK(strobe_plan_multiframe_fixed(&c, &prof, &fp) == STROBE_PLAN_OK);
                if (!check_multiframe_invariants(&prof, &fp)) return false;
                for (size_t si = 0u; si < sizeof(speeds) / sizeof(speeds[0]); si++) {
                    CHECK(strobe_plan_multiframe(speeds[si], &c, &prof, &fp) == STROBE_PLAN_OK);
                    if (!check_multiframe_invariants(&prof, &fp)) return false;
                    cam_req_t req = {
                        .first_delay_us = 80u,
                        .timeout_us     = 4000u,
                        .hold_us        = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us,
                    };
                    cam_multi_t cm = {
                        .frame_count  = fp.frame_count,
                        .hold0_us     = fp.hold0_us,
                        .gap_us       = fp.frame_gap_us,
                        .hold_rest_us = fp.hold_rest_us,
                    };
                    cam_plan_t cp;
                    CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
                    CHECK(cp.frame_count == fp.frame_count && cp.h >= 1u && cp.g >= 1u && cp.h_rest >= 1u);
                }
            }
        }
    }
    return true;
}

// 1.85 (FW-1): 12-frame slow-movie PIV putt planner across [5000, 14000] us
// (especially 8350 us & 11500 us), BG on/off, pulse width clamp [10, 25] us,
// and full Phase A/B tail-slack dead-zone & CAM_HOLD_MAX_US compliance.
static bool v185_fw1_multiframe_putter_and_deadzone(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_profile_t prof;
    strobe_frame_plan_t fp;

    // 1. Default 8350 us + BG=1 -> 11 strobe frames (15 us) + 1 BG = 12 frames, 1.485 mC.
    strobe_multiframe_cfg_default(&cfg);
    cfg.period_us = 8350u;
    CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 11u && prof.width_us[0] == 15u && prof.t_rise_us[0] == 0u);
    CHECK(fabsf(prof.charge_mc - 1.485f) < 1e-4f);
    CHECK(fp.frame_count == 12u && fp.strobe_frames == 11u && fp.bg_frame_index == 11u);
    CHECK((fp.flags & (SHOT_FRAME_F_MOVIE_MODE | SHOT_FRAME_F_HAS_BG_FRAME)) ==
          (SHOT_FRAME_F_MOVIE_MODE | SHOT_FRAME_F_HAS_BG_FRAME));
    for (uint32_t i = 0u; i < prof.count; i++) {
        CHECK(fp.pulse_frame_idx[i] == i && prof.width_us[i] == 15u);
    }
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // 2. 11500 us + BG=1 -> exact 11 strobe frames + 1 BG = 12 frames, all invariants clean.
    cfg.period_us = 11500u;
    CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 11u && fp.frame_count == 12u && fp.strobe_frames == 11u &&
          fp.bg_frame_index == 11u);
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // 3. BG=0 -> 12 strobe frames (no BG); max_frames=16 still caps to 12.
    cfg.bg_frame = false;
    cfg.max_frames = 16u;
    cfg.period_us = 8350u;
    CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 12u && fp.frame_count == 12u && fp.strobe_frames == 12u &&
          fp.bg_frame_index == 0xFFu);
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // 4. Explicit pulse width > 10 us honoured & clamped to [10, 25] us.
    cfg.bg_frame = true;
    cfg.max_frames = 12u;
    cfg.pulse_us = 20u;
    CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.width_us[0] == 20u);
    cfg.pulse_us = 40u;
    CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.width_us[0] == 25u);
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // Include every integer cadence and the extremes of the frame opening/closing
    // margins. A dark hole in the movie (e.g. f6 at 5600 us) is NOT a strobe frame.
    for (uint32_t per = 5000u; per <= 14000u; per++) {
        for (unsigned variant = 0u; variant < 6u; variant++) {
            strobe_multiframe_cfg_default(&cfg);
            cfg.period_us = per;
            cfg.bg_frame  = (variant & 1u) != 0u;
            if (variant >= 2u) {
                cfg.gap_us = variant < 4u ? STROBE_PIV_GAP_MIN_US : STROBE_PIV_GAP_MAX_US;
                cfg.pulse_us = variant < 4u ? 11u : 25u;
            }
            CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
            if (!check_multiframe_invariants(&prof, &fp)) return false;
            CHECK(fp.frame_count == 12u && fp.frame_period_us == per);
            CHECK(prof.count == (cfg.bg_frame ? 11u : 12u) && prof.count == fp.strobe_frames);
            for (uint32_t k = 0u; k < prof.count; ++k) CHECK(fp.pulse_frame_idx[k] == k);
            const uint32_t total_cam = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us;
            CHECK(total_cam <= CAM_HOLD_MAX_US);
            cam_req_t req = { 80u, 4000u, total_cam };
            cam_multi_t cm = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
            cam_plan_t cp;
            CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
        }
    }
    return true;
}

// 1.85 (FW-2): Opt-in dual flash pairs (0.7, piv_pair2_us) in multi-frame PIV:
//   - piv_pair2_us = 0: exact byte-for-byte regression across all speeds
//   - piv_pair2_us = 3000 at 35 mph (15.6 m/s): p0=0 (f0), p1=700 (f1), p2=3700 (f1), f2...
//   - piv_pair2_us = 3000 at 150 mph (67 m/s): 3 balls [0, 700, 3700] in [0, 1, 1] + BG
//   - piv_pair2_us = 3000 at < 32 mph (14.0 m/s): < 45 mm non-overlap suppresses p2
//   - Frame-window guard suppresses p2 when period is too short for 700 + pair2 + pw + 30
static bool v185_fw2_piv_pair2_dual_flash(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_profile_t prof, ref_prof;
    strobe_frame_plan_t fp, ref_fp;

    // 1. Invalid pair2_us (1..999 or > 6000) rejected cleanly.
    strobe_multiframe_cfg_default(&cfg);
    cfg.pair2_us = 999u;
    CHECK(strobe_plan_multiframe(20.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    cfg.pair2_us = 6001u;
    CHECK(strobe_plan_multiframe(20.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);

    // 2. 35 mph (15.6 m/s) at 8350 us with pair2_us = 3000:
    //    15.6 * 3000 = 46.8 mm >= 45 mm -> p0=0 (f0), p1=700 (f1), p2=3700 (f1), p3 in f2!
    strobe_multiframe_cfg_default(&cfg);
    cfg.period_us = 8350u;
    cfg.pair2_us  = 3000u;
    CHECK(strobe_plan_multiframe(15.6f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count >= 4u);
    CHECK(prof.t_rise_us[0] == 0u    && fp.pulse_frame_idx[0] == 0u);
    CHECK(prof.t_rise_us[1] == 700u  && fp.pulse_frame_idx[1] == 1u);
    CHECK(prof.t_rise_us[2] == 3700u && fp.pulse_frame_idx[2] == 1u);
    CHECK(fp.pulse_frame_idx[3] == 2u);
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // 3. 150 mph (67.0 m/s) driver at 8350 us with pair2_us = 3000:
    //    3 crisp balls [0, 700, 3700] in frames [0, 1, 1] + 1 BG frame (frame 2).
    CHECK(strobe_plan_multiframe(67.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 3u);
    CHECK(prof.t_rise_us[0] == 0u    && fp.pulse_frame_idx[0] == 0u);
    CHECK(prof.t_rise_us[1] == 700u  && fp.pulse_frame_idx[1] == 1u);
    CHECK(prof.t_rise_us[2] == 3700u && fp.pulse_frame_idx[2] == 1u);
    CHECK(fp.strobe_frames == 2u && fp.frame_count == 3u && fp.bg_frame_index == 2u);
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // 4. < 32 mph (14.0 m/s = 31.3 mph): 14.0 * 3000 = 42.0 mm < 45 mm -> p2 suppressed!
    CHECK(strobe_plan_multiframe(14.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count >= 3u);
    CHECK(prof.t_rise_us[0] == 0u   && fp.pulse_frame_idx[0] == 0u);
    CHECK(prof.t_rise_us[1] == 700u && fp.pulse_frame_idx[1] == 1u);
    CHECK(fp.pulse_frame_idx[2] == 2u); // NO second pulse in f1
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // Exact boundary: 14.99 m/s suppressed, 15.0 m/s enabled.
    CHECK(strobe_plan_multiframe(14.99f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(fp.pulse_frame_idx[2] == 2u);
    CHECK(strobe_plan_multiframe(15.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.t_rise_us[2] == 3700u && fp.pulse_frame_idx[2] == 1u);

    // 5. Frame-window guard: period = 4500 us, pair2_us = 5000 us -> p2=5700 > t_fall1=4550 -> suppressed!
    cfg.period_us = 4500u;
    cfg.pair2_us  = 5000u;
    CHECK(strobe_plan_multiframe(25.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.t_rise_us[1] == 700u && fp.pulse_frame_idx[1] == 1u);
    CHECK(prof.count >= 3u && fp.pulse_frame_idx[2] == 2u);
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // 6. piv_pair2_us = 0 exact regression: 15.6 m/s at 8350 us has NO extra f1 pulse,
    //    and 67.0 m/s uses the classic 5-pulse fast PIV straddle (pf = [0,0,1,1,1]).
    strobe_multiframe_cfg_default(&cfg);
    cfg.period_us = 8350u;
    CHECK(cfg.pair2_us == 0u);
    CHECK(strobe_plan_multiframe(15.6f, &cfg, &ref_prof, &ref_fp) == STROBE_PLAN_OK);
    CHECK(ref_fp.pulse_frame_idx[0] == 0u && ref_fp.pulse_frame_idx[1] == 1u &&
          ref_fp.pulse_frame_idx[2] == 2u);
    CHECK(strobe_plan_multiframe(67.0f, &cfg, &ref_prof, &ref_fp) == STROBE_PLAN_OK);
    CHECK(ref_prof.count == 5u && ref_fp.pulse_frame_idx[0] == 0u &&
          ref_fp.pulse_frame_idx[1] == 0u && ref_fp.pulse_frame_idx[2] == 1u);
    return true;
}

// 1.86: Indoor Mode exact regression + Outdoor Shutter Mode sweep across
// strobe_plan_multiframe(), strobe_plan_multiframe_fixed(), and
// strobe_plan_multiframe_putter() (with clean Phase A/B period widening and zero dark holes).
static bool v186_indoor_regression_and_outdoor_multiframe(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_profile_t prof;
    strobe_frame_plan_t fp;

    // 1. Indoor defaults and selected 1.85 timing anchors for fast/chip/putt/fixed/putt_12f.
    strobe_multiframe_cfg_default(&cfg);
    CHECK(cfg.exposure_mode == (uint8_t)STROBE_PIV_EXP_INDOOR);
    CHECK(cfg.outdoor_hold_us == STROBE_PIV_OUTDOOR_HOLD_DEFAULT_US);
    CHECK(cfg.outdoor_max_hold0_us == STROBE_PIV_OUTDOOR_MAX_HOLD0_DEF_US);
    cfg.period_us = 8350u;

    // Fast 40 m/s indoor -> 5-pulse PIV straddle [0,0,1,1,1], gap=100, hold_rest=8250.
    CHECK(strobe_plan_multiframe(40.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 5u && prof.t_rise_us[0] == 0u && prof.t_rise_us[1] == 1500u);
    CHECK(fp.frame_count == 3u && fp.strobe_frames == 2u && fp.bg_frame_index == 2u);
    CHECK(fp.frame_gap_us == 100u && fp.hold_rest_us == 8250u && fp.hold0_us == 1531u);
    CHECK((fp.flags & SHOT_FRAME_F_PIV_STRADDLE) != 0u);
    if (!check_multiframe_invariants(&prof, &fp)) return false;

    // Chip 10 m/s & putt 2 m/s indoor -> unchanged straddle + movie flags.
    CHECK(strobe_plan_multiframe(10.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(fp.frame_gap_us == 100u && fp.hold_rest_us == 8250u && fp.hold0_us == 50u);
    CHECK(prof.t_rise_us[1] == 700u && fp.pulse_frame_idx[1] == 1u);
    CHECK(strobe_plan_multiframe(2.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(fp.frame_gap_us == 100u && fp.hold_rest_us == 8250u && prof.width_us[0] == 15u);

    // Fixed & putt_12f indoor -> unchanged.
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 5u && fp.frame_gap_us == 100u && fp.hold_rest_us == 8250u &&
          fp.hold0_us == 881u && fp.frame_count == 3u);
    CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 11u && fp.frame_count == 12u && fp.frame_gap_us == 100u &&
          fp.hold_rest_us == 8250u && fp.hold0_us == 50u);

    // 2. Outdoor config validation rejections.
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode = 2u;
    CHECK(strobe_plan_multiframe(30.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    cfg.outdoor_hold_us = 109u;
    CHECK(strobe_plan_multiframe(30.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    cfg.outdoor_hold_us = 501u;
    CHECK(strobe_plan_multiframe(30.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    cfg.outdoor_hold_us = 200u;
    cfg.outdoor_max_hold0_us = 199u;
    CHECK(strobe_plan_multiframe(30.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    cfg.outdoor_max_hold0_us = 2501u;
    CHECK(strobe_plan_multiframe(30.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);

    // 3. Outdoor strobe_plan_multiframe sweep: {2, 5, 10, 20, 30, 40, 50, 65} m/s at 8350 & 11500 us.
    const uint32_t out_periods[] = { 8350u, 11500u };
    const float    out_speeds[]  = { 2.0f, 5.0f, 10.0f, 20.0f, 30.0f, 40.0f, 50.0f, 65.0f };
    for (size_t pi = 0u; pi < sizeof(out_periods) / sizeof(out_periods[0]); pi++) {
        for (size_t si = 0u; si < sizeof(out_speeds) / sizeof(out_speeds[0]); si++) {
            const float v = out_speeds[si];
            strobe_multiframe_cfg_default(&cfg);
            cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
            cfg.period_us     = out_periods[pi];
            cfg.pair2_us      = 3000u; // Indoor-only knob must never stuff a 2nd pulse into 120 us f1!

            CHECK(strobe_plan_multiframe(v, &cfg, &prof, &fp) == STROBE_PLAN_OK);
            if (!check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true)) {
                return false;
            }
            CHECK(fp.frame_period_us == out_periods[pi]);
            CHECK(fp.hold_rest_us == cfg.outdoor_hold_us);
            CHECK(fp.frame_gap_us == (uint16_t)(fp.frame_period_us - cfg.outdoor_hold_us));
            CHECK(fp.hold0_us <= cfg.outdoor_max_hold0_us);
            CHECK((fp.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u);
            CHECK((fp.flags & SHOT_FRAME_F_PIV_STRADDLE) == 0u);
            CHECK((fp.flags & SHOT_FRAME_F_HAS_BG_FRAME) != 0u);

            // Count pulses per frame: f1..f(strobe_frames-1) must have EXACTLY 1 pulse each!
            uint32_t per_frame[STROBE_PIV_MAX_FRAMES_MAX];
            memset(per_frame, 0, sizeof per_frame);
            for (uint32_t k = 0u; k < prof.count; k++) per_frame[fp.pulse_frame_idx[k]]++;
            for (uint8_t f = 1u; f < fp.strobe_frames; f++) CHECK(per_frame[f] == 1u);

            if (v >= 40.0f) {
                CHECK(per_frame[0] == 2u);
                CHECK(fp.strobe_frames == 2u && fp.frame_count == 3u && fp.bg_frame_index == 2u);
                CHECK(prof.count == 3u);
            } else {
                CHECK(per_frame[0] == 1u);
                if (v >= 10.0f || out_periods[pi] == 11500u) {
                    CHECK(fp.hold0_us == cfg.outdoor_hold_us);
                } else {
                    CHECK(fp.hold0_us <= 666u);
                }
            }

            // cam_plan_make_multi() must accept Outdoor gap/hold_rest cleanly!
            const uint32_t total_cam = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us;
            cam_req_t req = { 80u, 4000u, total_cam };
            cam_multi_t cm = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
            cam_plan_t cp;
            CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
            CHECK(cp.frame_count == fp.frame_count && cp.h >= 1u && cp.g >= 1u && cp.h_rest >= 1u);
        }
    }

    // 4. Outdoor strobe_plan_multiframe_fixed: 2p f0 (881 us) + 1p f1 (120) + 1p f2 (120) + BG (120).
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    cfg.period_us     = 8350u;
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    if (!check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true)) return false;
    CHECK(prof.count == 4u && prof.t_rise_us[0] == 0u && prof.t_rise_us[1] == 850u);
    CHECK(fp.hold0_us == 881u && fp.hold_rest_us == 120u && fp.frame_gap_us == 8230u);
    CHECK(fp.strobe_frames == 3u && fp.frame_count == 4u && fp.bg_frame_index == 3u);
    CHECK(fp.pulse_frame_idx[0] == 0u && fp.pulse_frame_idx[1] == 0u &&
          fp.pulse_frame_idx[2] == 1u && fp.pulse_frame_idx[3] == 2u);
    {
        const uint32_t total_cam = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us;
        cam_req_t req = { 80u, 4000u, total_cam };
        cam_multi_t cm = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
        cam_plan_t cp;
        CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
    }

    // Tight outdoor_max_hold0_us clamps p1 cleanly (500 us) or drops to 1p f0 (120 us).
    cfg.outdoor_max_hold0_us = 500u;
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 4u && fp.hold0_us == 500u && prof.t_rise_us[1] == 469u);
    if (!check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true)) return false;

    cfg.outdoor_max_hold0_us = 120u;
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 3u && fp.hold0_us == 120u && fp.pulse_frame_idx[0] == 0u &&
          fp.pulse_frame_idx[1] == 1u && fp.pulse_frame_idx[2] == 2u);
    if (!check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true)) return false;

    // Extreme pw = 40 us with outdoor_hold_us = 110 us cleanly raises hold_rest to 116 us for Phase B.
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode        = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    cfg.period_us            = 8350u;
    cfg.pulse_us             = 40u;
    cfg.outdoor_hold_us      = 110u;
    cfg.outdoor_max_hold0_us = 1500u;
    CHECK(strobe_plan_multiframe(5.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(fp.hold_rest_us == 116u && fp.frame_gap_us == (uint16_t)(fp.frame_period_us - 116u));
    if (!check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true)) return false;

    // 5. Outdoor strobe_plan_multiframe_putter (putt_12f) period sweep:
    //    {5500, 6750, 7550, 8350, 9500, 11500} -> canonical clean periods, all 11+1 = 12 frames,
    //    zero dark holes, hold0 <= 666 us, Phase A/B legal, cam_plan_make_multi() == OK!
    const struct { uint32_t req_per; uint32_t exp_per; uint32_t max_h0; } putt_sweep[] = {
        {  5500u,  6750u, 316u },
        {  6750u,  6750u, 316u },
        {  7550u,  8350u, 666u },
        {  8350u,  8350u, 666u },
        {  9500u, 11500u, 120u },
        { 11500u, 11500u, 120u },
    };
    for (size_t i = 0u; i < sizeof(putt_sweep) / sizeof(putt_sweep[0]); i++) {
        strobe_multiframe_cfg_default(&cfg);
        cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
        cfg.period_us     = putt_sweep[i].req_per;
        CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
        if (!check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true)) return false;
        CHECK(fp.frame_period_us == putt_sweep[i].exp_per);
        CHECK(fp.hold0_us == putt_sweep[i].max_h0);
        CHECK(fp.hold_rest_us == cfg.outdoor_hold_us);
        CHECK(fp.frame_gap_us == (uint16_t)(fp.frame_period_us - cfg.outdoor_hold_us));
        CHECK(prof.count == 11u && fp.strobe_frames == 11u &&
              fp.frame_count == 12u && fp.bg_frame_index == 11u);
        for (uint32_t k = 0u; k < prof.count; k++) CHECK(fp.pulse_frame_idx[k] == k);
        const uint32_t total_cam = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us;
        cam_req_t req = { 80u, 4000u, total_cam };
        cam_multi_t cm = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
        cam_plan_t cp;
        CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
    }

    // Also verify out-of-band periods (2500, 3300, 4500, 15000, 25000) stay zero-dark-hole & valid.
    const uint32_t extra_pers[] = { 2500u, 3300u, 4500u, 15000u, 25000u };
    for (size_t i = 0u; i < sizeof(extra_pers) / sizeof(extra_pers[0]); i++) {
        strobe_multiframe_cfg_default(&cfg);
        cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
        cfg.period_us     = extra_pers[i];
        CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
        if (!check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true)) return false;
        CHECK(fp.hold0_us <= cfg.outdoor_max_hold0_us);
        CHECK(fp.frame_period_us >= extra_pers[i] && fp.frame_period_us <= STROBE_PIV_PERIOD_MAX_US);
        const uint32_t total_cam = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us;
        cam_req_t req = { 80u, 4000u, total_cam };
        cam_multi_t cm = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
        cam_plan_t cp;
        CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
    }
    return true;
}

static bool v186_outdoor_hold0_cap(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode = STROBE_PIV_EXP_OUTDOOR;
    cfg.outdoor_hold_us = 110u;
    cfg.outdoor_max_hold0_us = 110u;
    cfg.pulse_us = 40u;
    // The Phase B lateness allowance needs 116 us on f1..N only. It
    // cannot extend the single watched pulse's f0 past the user's cap.
    for (unsigned fixed = 0u; fixed < 2u; ++fixed) {
        strobe_profile_t p;
        strobe_frame_plan_t fp;
        const strobe_plan_err_t pe = fixed ? strobe_plan_multiframe_fixed(&cfg, &p, &fp)
                                            : strobe_plan_multiframe(5.0f, &cfg, &p, &fp);
        CHECK(pe == STROBE_PLAN_OK);
        CHECK(fp.hold0_us == 110u && fp.hold_rest_us == 116u);
        CHECK(fp.pulse_frame_idx[1] == 1u);
        CHECK(check_multiframe_invariants_ex(&p, &fp, 25u, true));
    }
    return true;
}

static bool v186_outdoor_phase_boundary(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode = STROBE_PIV_EXP_OUTDOOR;
    cfg.period_us = 6932u; // f4 closes at 27848, f5 safely after 34000
    for (uint32_t width = 5u; width <= 40u; width += 5u) {
        strobe_profile_t p;
        strobe_frame_plan_t fp;
        cfg.pulse_us = width;
        CHECK(strobe_plan_multiframe(5.0f, &cfg, &p, &fp) == STROBE_PLAN_OK);
        CHECK(fp.frame_period_us == 6932u && p.count > 5u);
        CHECK(p.t_rise_us[4] < 27781u && p.t_rise_us[5] >= 34000u);
        CHECK(p.t_rise_us[4] + 5u + width + STROBE_LIVE_POST_US <= STROBE_LIVE_WATCH_MAX_US);
        CHECK(check_multiframe_invariants_ex(&p, &fp, 25u, true));
    }
    return true;
}

static bool v186_outdoor_minimal_period(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode = STROBE_PIV_EXP_OUTDOOR;
    cfg.period_us = 15000u;
    strobe_profile_t p;
    strobe_frame_plan_t fp;
    // Beyond the canonical cadences, f2 needs to close at 34000+15+51.
    // With h0 <= 1500 the first clean period is 16283. Waiting until
    // 16973 (h0=120) would lose f9 to the 150 ms strobe span limit.
    CHECK(strobe_plan_multiframe_putter(&cfg, &p, &fp) == STROBE_PLAN_OK);
    CHECK(fp.frame_period_us == 16283u && fp.hold0_us == 1500u);
    CHECK(p.count == 10u && p.t_rise_us[2] == 34000u && fp.bg_frame_index == 10u);
    CHECK(check_multiframe_invariants_ex(&p, &fp, 25u, true));
    return true;
}

// 1.87 (Task 2): High-FPS Driver Outdoor ROI (STROBE_PIV_PERIOD_MIN_US = 2500 us)
// + capped crossovers + Indoor & Outdoor [5..80] m/s sweep + 3300 us / 150 mph check.
static bool v187_piv_period_2500_crossover_cap_and_outdoor_driver(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_profile_t prof;
    strobe_frame_plan_t fp;

    // 1. Rejection below 2500 us across all three planners.
    strobe_multiframe_cfg_default(&cfg);
    cfg.period_us = 2499u;
    CHECK(strobe_plan_multiframe(40.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);
    cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    CHECK(strobe_plan_multiframe(67.0f, &cfg, &prof, &fp) == STROBE_PLAN_BAD_SPEED);

    // 2. Crossover cap: never exceeds 46 m/s (<= 80 m/s max speed) down to 2500 us.
    const uint32_t cap_pers[] = { 2500u, 2800u, 3300u, 4000u, 4500u };
    for (size_t i = 0u; i < sizeof(cap_pers) / sizeof(cap_pers[0]); i++) {
        float vf1 = 0.0f, vfast = 0.0f;
        strobe_multiframe_crossovers(cap_pers[i], &vf1, &vfast);
        CHECK(nearf(vfast, 46.0f) && vfast < STROBE_MF_LUT_V_MAX_MPS);
        CHECK(nearf(vf1, 12.0f * (11500.0f / 4500.0f)));
    }

    // 3. Target Driver Outdoor ROI case: p = 3300 us, outdoor 120 us hold, 150 mph = 67 m/s.
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    cfg.period_us     = 3300u;
    cfg.outdoor_hold_us = 120u;
    CHECK(strobe_plan_multiframe(67.0f, &cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(check_multiframe_invariants_ex(&prof, &fp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true));
    CHECK(fp.frame_period_us == 3300u && fp.hold_rest_us == 120u && fp.frame_gap_us == 3180u);
    CHECK(prof.count == 3u && fp.strobe_frames == 2u && fp.frame_count == 3u && fp.bg_frame_index == 2u);
    CHECK(fp.pulse_frame_idx[0] == 0u && fp.pulse_frame_idx[1] == 0u && fp.pulse_frame_idx[2] == 1u);
    CHECK(fp.hold0_us <= cfg.outdoor_max_hold0_us);
    {
        const uint32_t total_cam = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us;
        cam_req_t req = { 80u, 4000u, total_cam };
        cam_multi_t cm = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
        cam_plan_t cp;
        CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
    }

    // 4. Full sweep across p = {2500, 3100, 3300, 4500, 8350} in BOTH Indoor and Outdoor
    //    across [2, 80] m/s plus fixed and putter planners.
    const uint32_t sweep_p[] = { 2500u, 3100u, 3300u, 4500u, 8350u };
    const float    sweep_v[] = { 2.0f, 5.0f, 10.0f, 18.0f, 25.0f, 35.0f, 45.0f, 46.0f, 55.0f, 67.0f, 80.0f };
    for (unsigned mode = 0u; mode <= 1u; mode++) {
        for (size_t pi = 0u; pi < sizeof(sweep_p) / sizeof(sweep_p[0]); pi++) {
            strobe_multiframe_cfg_default(&cfg);
            cfg.exposure_mode = (uint8_t)mode;
            cfg.period_us     = sweep_p[pi];
            const uint32_t pad = mode ? STROBE_PIV_OUTDOOR_OPEN_PAD_US : 80u;
            const bool no_holes = (mode != 0u);

            CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
            CHECK(check_multiframe_invariants_ex(&prof, &fp, pad, no_holes));
            CHECK(strobe_plan_multiframe_putter(&cfg, &prof, &fp) == STROBE_PLAN_OK);
            CHECK(check_multiframe_invariants_ex(&prof, &fp, pad, true));
            if (mode == 0u && sweep_p[pi] == 3100u) {
                CHECK(fp.hold0_us == 50u && prof.count == 10u);
            }

            for (size_t si = 0u; si < sizeof(sweep_v) / sizeof(sweep_v[0]); si++) {
                CHECK(strobe_plan_multiframe(sweep_v[si], &cfg, &prof, &fp) == STROBE_PLAN_OK);
                CHECK(check_multiframe_invariants_ex(&prof, &fp, pad, no_holes));
                if (mode == 1u && sweep_p[pi] <= 3300u && sweep_v[si] >= 5.0f) {
                    CHECK(prof.count >= 3u); // never drops to 2-ball trajectory!
                }
                if (mode == 0u && sweep_p[pi] == 2500u && sweep_v[si] < 7.0f) {
                    CHECK(fp.pulse_frame_idx[1] == 1u); // slow-putt dt_piv stays inside f1!
                }
                const uint32_t total_cam = fp.hold0_us + (uint32_t)(fp.frame_count - 1u) * fp.frame_period_us;
                cam_req_t req = { 80u, 4000u, total_cam };
                cam_multi_t cm = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
                cam_plan_t cp;
                CHECK(cam_plan_make_multi(&req, &cm, 150000000u, &cp) == CAM_PLAN_OK);
            }
        }
    }
    return true;
}

// 1.87 (Task 1): Compact speed-binned schedule LUT (< 4 KiB) exact parity, O(1) lookup,
//                live validation, and invalidation on every configuration key field.
static bool v187_mf_lut_build_lookup_and_invalidation(void) {
    static strobe_mf_lut_t lut;
    strobe_profile_t sprof, lprof, rprof;
    strobe_frame_plan_t sfp, lfp, rfp;

    memset(&lut, 0, sizeof lut);
    CHECK(!lut.ready);
    CHECK(!strobe_mf_lut_lookup(&lut, false, 40.0f, &lprof, &lfp));

    strobe_mf_lut_key_t key;
    memset(&key, 0, sizeof key);
    strobe_multiframe_cfg_default(&key.mf);
    key.mf.period_us = 3300u;
    key.mf.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    const float p35 = 35.12f;
    memcpy(&key.path_mm_bits, &p35, sizeof key.path_mm_bits);
    key.pattern_mode = (uint8_t)STROBE_PAT_SHORT;
    key.piv_mode     = 1u;

    CHECK(!strobe_mf_lut_matches(&lut, &key));
    strobe_mf_lut_build(&lut, &key, &sprof, &sfp);
    CHECK(lut.ready && lut.rebuild_count == 1u);
    CHECK(strobe_mf_lut_matches(&lut, &key));

    // Exact parity at every bin [10, 12, ..., 80] m/s plus fixed fallback.
    for (uint32_t b = 0u; b < STROBE_MF_LUT_BINS; b++) {
        const float v = (float)(STROBE_MF_LUT_V_MIN_MPS + b * STROBE_MF_LUT_V_STEP_MPS);
        CHECK(strobe_mf_lut_lookup(&lut, false, v, &lprof, &lfp));
        CHECK(strobe_plan_multiframe(v, &key.mf, &rprof, &rfp) == STROBE_PLAN_OK);
        CHECK(lprof.count == rprof.count && lprof.span_us == rprof.span_us);
        for (uint32_t k = 0u; k < rprof.count; k++) {
            CHECK(lprof.t_rise_us[k] == rprof.t_rise_us[k] &&
                  lprof.width_us[k]  == rprof.width_us[k]  &&
                  lfp.pulse_frame_idx[k] == rfp.pulse_frame_idx[k]);
        }
        CHECK(lfp.frame_count == rfp.frame_count && lfp.hold0_us == rfp.hold0_us &&
              lfp.hold_rest_us == rfp.hold_rest_us && lfp.frame_period_us == rfp.frame_period_us);
        CHECK(check_multiframe_invariants_ex(&lprof, &lfp, STROBE_PIV_OUTDOOR_OPEN_PAD_US, true));
    }
    // Fixed fallback & clamped edge lookup (below 10 / above 80 m/s).
    CHECK(strobe_mf_lut_lookup(&lut, true, 0.0f, &lprof, &lfp));
    CHECK(strobe_plan_multiframe_fixed(&key.mf, &rprof, &rfp) == STROBE_PLAN_OK);
    CHECK(lprof.count == rprof.count && lfp.frame_count == rfp.frame_count);
    CHECK(strobe_mf_lut_lookup(&lut, false, 5.0f, &lprof, &lfp));
    CHECK(strobe_mf_lut_lookup(&lut, false, 95.0f, &lprof, &lfp));
    CHECK(!strobe_mf_lut_lookup(&lut, false, (float)NAN, &lprof, &lfp));

    // Every config knob mutation MUST mismatch key!
    strobe_mf_lut_key_t k2 = key;
    k2.mf.period_us = 8350u;                 CHECK(!strobe_mf_lut_matches(&lut, &k2));
    k2 = key; k2.mf.exposure_mode = 0u;      CHECK(!strobe_mf_lut_matches(&lut, &k2));
    k2 = key; k2.mf.outdoor_hold_us = 150u;  CHECK(!strobe_mf_lut_matches(&lut, &k2));
    k2 = key; k2.mf.outdoor_max_hold0_us = 1200u; CHECK(!strobe_mf_lut_matches(&lut, &k2));
    k2 = key; k2.mf.pair2_us = 3000u;        CHECK(!strobe_mf_lut_matches(&lut, &k2));
    k2 = key; k2.pattern_mode = (uint8_t)STROBE_PAT_MIXED; CHECK(!strobe_mf_lut_matches(&lut, &k2));
    k2 = key; k2.piv_mode = 0u;              CHECK(!strobe_mf_lut_matches(&lut, &k2));
    k2 = key; const float p40 = 40.0f; memcpy(&k2.path_mm_bits, &p40, sizeof p40);
    CHECK(!strobe_mf_lut_matches(&lut, &k2));

    strobe_mf_lut_invalidate(&lut);
    CHECK(!lut.ready && !strobe_mf_lut_matches(&lut, &key));
    CHECK(!strobe_mf_lut_lookup(&lut, false, 40.0f, &lprof, &lfp));
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(uniform_matches_burst),
        TEST(validator_limits),
        TEST(slots_absolute_rounding_no_drift),
        TEST(slots_skipped_keep_positions),
        TEST(lut_all_134_present_bins),
        TEST(pattern_modes_all_five),
        TEST(stage0_and_stage1_encoding),
        TEST(v125_f1_late_span_and_edge_cases),
        TEST(v126_f4_one_pulse_span_limit),
        TEST(first_delay_geometry),
        TEST(v130_n2_non_lut_sentinel_and_custom_err),
        TEST(v169_item4_aperiodic_positions_and_10us_defaults),
        TEST(v171_rigid_pod_12deg_lut_invariants),
        TEST(v172_c_low_speed_putter_lut_routing),
        TEST(v173_aperiodic_gaps_force_uniform_and_putter_range),
        TEST(v180_multiframe_sweep_1_to_80_mps),
        TEST(v182_roi_piv_period_and_crossovers),
        TEST(v185_fw1_multiframe_putter_and_deadzone),
        TEST(v185_fw2_piv_pair2_dual_flash),
        TEST(v186_indoor_regression_and_outdoor_multiframe),
        TEST(v186_outdoor_hold0_cap),
        TEST(v186_outdoor_phase_boundary),
        TEST(v186_outdoor_minimal_period),
        TEST(v187_piv_period_2500_crossover_cap_and_outdoor_driver),
        TEST(v187_mf_lut_build_lookup_and_invalidation),
#undef TEST
    };
    if (argc == 2) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            if (strcmp(argv[1], cases[i].name) != 0) continue;
            test_name = cases[i].name;
            if (!cases[i].run()) return 1;
            printf("PASS %s\n", test_name);
            return 0;
        }
    }
    fprintf(stderr, "Expected one registered test name\n");
    return 2;
}
