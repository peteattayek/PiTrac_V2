// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// strobe_profile.h -- variable-width strobe profiles, 5 selectable pattern
// modes, compiled LUT lookup with D4 fallback, and two-stage PIO encoding
// (SHOT_PATH_PLAN.md WP1).
//
// Pure C11 arithmetic and policy: NO SDK headers and NO hardware access.
// Compiled identically into ARM firmware and native MSVC /W4 /WX host tests.
//
// SAFETY BOUNDARY (WP5 / D3):
//   - STROBE_LIVE_WATCH_MAX_US in board.h stays 28000 us (28 ms, 2 us readback).
//   - STROBE_LIVE_SPAN_MAX_US in board.h is 150000 us (150 ms) per owner
//     decision D3: strobe_validate_live_profile() enforces 150 ms total span,
//     widths 5..100 us, gaps >= 150 us, and 6.0 mC charge across ALL pulses
//     (watched and unwatched tail).
//   - STROBE_PROFILE_MAX_SPAN_US (150 ms) matches STROBE_LIVE_SPAN_MAX_US.

#ifndef PITRAC_STROBE_PROFILE_H
#define PITRAC_STROBE_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "strobe_plan.h"
#include "strobe_lut.h"

#define STROBE_PROFILE_MAX_PULSES    16u      // matches STROBE_BURST_MAX_PULSES
#define STROBE_PROFILE_MAX_SPAN_US   150000u  // D3 dry/planned span (150 ms)
#define STROBE_D8_PULSE0_US          10u      // D8 default sharp initial width (>= 10 us)
#define STROBE_NONUNIFORM_GAPS_COUNT 9u       // aperiodic non-overlapping gap table length (10 slots)
#define STROBE_NONUNIFORM_GAPS_MIN   4u       // min runtime-overridable aperiodic gap count
#define STROBE_NONUNIFORM_GAP_MIN_UM 30000u   // 30 mm min runtime aperiodic gap
#define STROBE_NONUNIFORM_GAP_MAX_UM 200000u  // 200 mm max runtime aperiodic gap
#define STROBE_EXIT_CENTER_MM        36.3f    // workbench trailing edge past sheet center
#define STROBE_LUT_NO_BIN            0xFFu    // sentinel when no LUT bin applies (non-LUT / fallback)
#define STROBE_LUT_F_CUSTOM_INVALID  0x80u    // custom profile empty/invalid (distinct from STROBE_LUT_F_MISSING)
#define STROBE_LUT_PUTTER_V_MIN_MPS  1.0f     // 1.72-C: low-speed putter LUT routing floor (m/s)
#define STROBE_LUT_PUTTER_V_MAX_MPS  4.0f     // 1.72-C: low-speed putter LUT routing ceiling (exclusive; bins 1..3)
#define STROBE_PUTTER_WIDTH_US       35u      // 1.72-C: blur-free bright putter pulse width (<= 0.14 mm @ 4 m/s, 1.89 mC)

// A variable-width pulse train: `count` active pulses, each with its own width
// and low gap to the next pulse. gap_us[count - 1] is 0 (no gap after last).
typedef struct {
    uint32_t count;
    uint32_t width_us[STROBE_PROFILE_MAX_PULSES];
    uint32_t gap_us[STROBE_PROFILE_MAX_PULSES];
    uint32_t t_rise_us[STROBE_PROFILE_MAX_PULSES]; // relative to pulse 0 rise
    uint32_t span_us;                              // t_rise[last] + width[last]
    float    charge_mc;                            // at 9 A, clamp-limited width
} strobe_profile_t;

// ---------------------------------------------------------------------------
// Validation, duration, and PIO word encoding
// ---------------------------------------------------------------------------

float    strobe_profile_charge_mc(const strobe_profile_t *p);
uint32_t strobe_profile_duration_us(const strobe_profile_t *p);
void     strobe_profile_finalize(strobe_profile_t *p);

// Validate every pulse width [STROBE_MIN_WIDTH_US, max_width_us] (never 0),
// every gap >= STROBE_MIN_GAP_US, total clamp-limited charge <= 6.0 mC, and
// total PIO duration <= max_span_us.
strobe_burst_err_t strobe_validate_profile(const strobe_profile_t *p,
                                           uint32_t max_width_us,
                                           uint32_t max_span_us);

// Enforces STROBE_LIVE_SPAN_MAX_US (150 ms under D3; first 28 ms watched).
strobe_burst_err_t strobe_validate_live_profile(const strobe_profile_t *p,
                                                uint32_t max_width_us);

// Uniform burst as a special case of strobe_profile_t.
bool strobe_profile_from_burst(const strobe_burst_t *b, strobe_profile_t *out);

// Aperiodic non-overlapping physical gap table (micrometers) verified in
// V2PulseMatcher (72/72 subsets exact, 0 shift ties):
//   gaps:      54, 60, 96, 58, 82, 64, 90, 56, 76 mm
//   positions:  0, 54, 114, 210, 268, 350, 414, 504, 560, 636 mm
uint32_t strobe_nonuniform_gap_um(size_t gap_idx);
uint32_t strobe_nonuniform_slot_pos_um(size_t slot_idx);
size_t   strobe_nonuniform_gap_count(void);
bool     strobe_nonuniform_gaps_set(const uint32_t *gaps_um, size_t count);
void     strobe_nonuniform_gaps_reset(void);

// Build a profile from fixed-spacing slot widths (0 = skipped slot; skipped
// slots keep their absolute time positions). Rising edges are rounded to the
// nearest microsecond in absolute time so rounding error never accumulates.
// If first_slot_offset_us != NULL, writes the absolute offset (us) of the
// first active slot relative to slot 0.
strobe_burst_err_t strobe_profile_from_slots(float speed_mps,
                                             uint32_t spacing_um,
                                             const uint32_t *slot_widths_us,
                                             size_t n_slots,
                                             strobe_profile_t *out,
                                             uint32_t *first_slot_offset_us);

// Build a profile from the canonical aperiodic non-overlapping slot positions
// (`strobe_nonuniform_slot_pos_um(k)`). Skipped slots (width 0) preserve their
// exact cumulative physical position.
strobe_burst_err_t strobe_profile_from_nonuniform_slots(float speed_mps,
                                                        const uint32_t *slot_widths_us,
                                                        size_t n_slots,
                                                        strobe_profile_t *out,
                                                        uint32_t *first_slot_offset_us);

// Full single-stage encoding for strobe_burst.pio:
//   (w0-2, g0-8, w1-2, g1-8, ..., w_{N-1}-2, 0, 0).
// Never encodes a width word of 0 (end sentinel). Returns 2*count + 1, or 0
// on invalid input or insufficient capacity.
size_t strobe_encode_profile(const strobe_profile_t *p,
                             uint32_t *words,
                             size_t capacity);

// V151-F3 + V152-F1: Phase B tail encoding for zero-gap strobe_tail.pio
// (4 us width overhead so min 5 us encodes as X=1; 8 us inter-pulse gap overhead).
#define STROBE_PIO_TAIL_WIDTH_OVERHEAD_US 4u
#define STROBE_PIO_TAIL_MIN_WIDTH_US      5u
#define STROBE_PIO_TAIL_GAP_OVERHEAD_US   8u
#define STROBE_PIO_TAIL_PRE_OVERHEAD_US   6u   // pre_wait (pull+mov+jmp y--[D+1]) + start (pull+mov+jmp) -> rise at D+6 us
size_t strobe_encode_profile_tail(const strobe_profile_t *p,
                                  uint32_t *words,
                                  size_t capacity);

// ---------------------------------------------------------------------------
// Two-stage fast-start encoding (SHOT_PATH_PLAN.md 2a & WP1.4)
//
// Stage 0 pushes ONLY pulse 0's width word at arm time (e.g. D8's fixed 10 us
// pulse, before speed is known). After pulse 0 falls, strobe_burst.pio parks
// safely LOW on `pull block` (line 66). Once speed is refined, Stage 1
// reconciles the planned profile with `actual_pulse0_width_us` so pulse 1..N-1
// land on their exact scheduled absolute rising edges (V124-F4), validates
// the realized train (widths, gaps, charge, span), and pushes gap_0 minus the
// time already spent waiting low, followed by pulses 1..N-1 and sentinel 0.
// ---------------------------------------------------------------------------

typedef struct {
    size_t              word_count;          // words written (2 * p->count), or 0 on error
    strobe_burst_err_t  err;                 // STROBE_BURST_OK or refusal reason
    bool                late;                // true if wait_after_fall_us exceeded gap_0 - 8
    uint32_t            slip_us;             // how many us pulse 1 slipped past schedule
    uint32_t            actual_pulse0_us;    // pulse 0 width actually emitted in Stage 0
    uint32_t            actual_gap0_us;      // physical LOW time between pulse 0 and pulse 1
    uint32_t            actual_rise1_us;     // physical rise-to-rise (pulse 0 -> pulse 1)
    uint32_t            realized_duration_us;// realized PIO duration incl. any late slip (us)
    float               realized_charge_mc;  // charge of the realized train (mC)
} strobe_stage1_info_t;

// Reconcile a planned profile with the width actually emitted in Stage 0,
// preserving t_rise_us[1..N-1] via gap_us[0] = t_rise_us[1] - actual_pulse0_width_us,
// and re-validate the realized train under [STROBE_MIN_WIDTH_US..max_width_us]
// and max_span_us.
strobe_burst_err_t strobe_profile_reconcile_stage0(const strobe_profile_t *planned,
                                                   uint32_t actual_pulse0_width_us,
                                                   uint32_t max_width_us,
                                                   uint32_t max_span_us,
                                                   strobe_profile_t *realized_out);

// Encode Stage 0 (1 word: pulse0_width_us - 2). Refuses widths outside
// [STROBE_MIN_WIDTH_US, STROBE_SW_MAX_US]. Returns 1, or 0 if invalid.
size_t strobe_encode_stage0(uint32_t pulse0_width_us, uint32_t *word_out);

// Encode safe LOW termination for strobe_burst.pio when Stage 0 already emitted
// pulse 0 and Stage 1 refuses (e.g. V125-F1 late span overrun) or is aborted.
// Writes [0, 0] (trailing gap 0 + sentinel 0) so GPIO25 stays strictly LOW and
// raises IRQ0 8 us later with ZERO additional pulses. Returns 2, or 0 on error.
size_t strobe_encode_stage1_abort(uint32_t *words, size_t capacity);

// Encode Stage 1 after pulse 0 (`actual_pulse0_width_us`) has fallen and the SM
// has waited low for `wait_after_fall_us` cycles on `pull block`. Reconciles
// against actual_pulse0_width_us AND validates the ACTUAL realized train
// including any late wait slip against STROBE_PROFILE_MAX_SPAN_US (150 ms dry;
// V125-F1) before emitting any pulse. Returns 2 * p->count words, or 0 on
// refusal (in which case caller terminates safely via strobe_encode_stage1_abort).
size_t strobe_encode_stage1(const strobe_profile_t *p,
                            uint32_t actual_pulse0_width_us,
                            uint32_t wait_after_fall_us,
                            uint32_t *words,
                            size_t capacity,
                            strobe_stage1_info_t *info);

// ---------------------------------------------------------------------------
// First-delay geometry arithmetic (SHOT_PATH_PLAN.md WP1.4)
//
//   target = (x_exit_mm - x_ref_mm) * 1000 / v + readiness_us + delay_us
//            + first_slot_offset_us
//   first_delay = max(0, round(target) - analysis_elapsed_us)
// ---------------------------------------------------------------------------

typedef struct {
    bool     valid;            // false if speed or geometry is non-finite / out of range
    uint32_t first_delay_us;   // non-negative delay to pass to camera handshake
    bool     late;             // true if analysis_elapsed_us exceeded target
    uint32_t late_us;          // how far past target analysis ran (0 if !late)
} strobe_first_delay_t;

strobe_first_delay_t strobe_compute_first_delay(float speed_mps,
                                                float x_exit_mm,
                                                float x_ref_mm,
                                                uint32_t readiness_us,
                                                uint32_t delay_us,
                                                uint32_t first_slot_offset_us,
                                                uint32_t analysis_elapsed_us);

// ---------------------------------------------------------------------------
// 5 Selectable Pattern Modes (WP1 + Burndown Item #7)
// ---------------------------------------------------------------------------

typedef enum {
    STROBE_PAT_LUT = 0,        // compiled CONTROLLER.json LUT + D4 fallback
    STROBE_PAT_SHORT,          // all short, sharp pulses (configurable spacing)
    STROBE_PAT_MIXED,          // n_short sharp spin pulses + n_long bright pulses
    STROBE_PAT_UPSTREAM,       // D4 upstream PiTrac driver or putter vector
    STROBE_PAT_CUSTOM,         // explicit validated strobe_profile_t
    STROBE_PAT__COUNT
} strobe_pattern_mode_t;

typedef enum {
    STROBE_UPSTREAM_DRIVER = 0, // [0.7, 1.8, 3.0, 2.2, 3.0, 7.1, 4.0, 0] ms (8 pulses, 21.8 ms)
    STROBE_UPSTREAM_PUTTER = 1, // [5.0, 30.0, 30.0, 30.0, 50.0, 0] ms (6 pulses, 145 ms)
} strobe_upstream_kind_t;

typedef struct {
    strobe_pattern_mode_t  mode;
    strobe_hand_t          hand;             // LUT mode
    bool                   require_slot0;    // LUT mode: false in dry single-stage WP3 rehearsal (uses raw
                                             // CONTROLLER.json slot widths & skipped slot 0 directly);
                                             // true for WP5 two-stage live fast-start (D5/D8 fixed 10 us pulse 0)
    bool                   force_uniform;    // 1.73: true forces uniform spacing_um even at 54000 um
    uint32_t               spacing_um;       // SHORT / MIXED (0 => aperiodic; STROBE_FREEZE_SPACING_UM => aperiodic unless force_uniform)
    uint32_t               count;            // SHORT total pulse count (default 10)
    uint32_t               short_width_us;   // SHORT (0 = floor(1000/v)) / MIXED (default 10) / UPSTREAM / LUT driver fb
    uint32_t               long_width_us;    // MIXED trailing pulse width (default 35) / LUT putter width
    uint32_t               n_short;          // MIXED number of leading sharp pulses (default 2)
    uint32_t               n_long;           // MIXED number of trailing bright pulses (default 3)
    float                  putter_vmin_mps;  // 1.73: LUT putter routing floor (0 => default 1.0 m/s)
    float                  putter_vmax_mps;  // 1.73: LUT putter routing ceiling exclusive (0 => default 4.0 m/s)
    strobe_upstream_kind_t upstream_kind;    // UPSTREAM driver vs putter
    strobe_profile_t       custom;           // CUSTOM explicit profile
} strobe_pattern_cfg_t;

typedef struct {
    strobe_plan_err_t   err;
    strobe_burst_err_t  burst_err;
    strobe_profile_t    profile;
    uint32_t            first_slot_offset_us; // nonzero if leading LUT slots skipped
    uint32_t            lut_bin;              // APPLIED LUT bin (0..100), or STROBE_LUT_NO_BIN (0xFF) on non-LUT or fallback
    uint32_t            lut_attempted_bin;    // floor(speed_mps) in LUT mode (even on fallback), else STROBE_LUT_NO_BIN
    uint8_t             lut_flags;            // STROBE_LUT_F_* (or STROBE_LUT_F_CUSTOM_INVALID on bad CUSTOM)
    bool                used_fallback;        // true when LUT fell back to D4 driver
    bool                shed;                 // true when SHORT/MIXED shed pulses for 6 mC
} strobe_pattern_result_t;

void strobe_pattern_cfg_default(strobe_pattern_cfg_t *cfg, strobe_pattern_mode_t mode);
const char *strobe_pattern_mode_name(strobe_pattern_mode_t m);

// Build the D4 upstream PiTrac driver or putter pattern directly.
strobe_burst_err_t strobe_build_upstream(strobe_upstream_kind_t kind,
                                         uint32_t pulse_width_us,
                                         strobe_profile_t *out);

// Plan a validated profile for `speed_mps` under `cfg`.
strobe_plan_err_t strobe_build_pattern(const strobe_pattern_cfg_t *cfg,
                                       float speed_mps,
                                       strobe_pattern_result_t *out);

// ---------------------------------------------------------------------------
// 1.80: Unified Multi-Frame 87 fps PIV + +1 Background Frame Planner
// ---------------------------------------------------------------------------
#define SHOT_FRAME_F_HAS_BG_FRAME   0x01u
#define SHOT_FRAME_F_PIV_STRADDLE   0x02u
#define SHOT_FRAME_F_MOVIE_MODE     0x04u

#define STROBE_PIV_GAP_DEFAULT_US     100u
#define STROBE_PIV_GAP_MIN_US          60u
#define STROBE_PIV_GAP_MAX_US         500u
#define STROBE_PIV_PERIOD_DEFAULT_US 11500u
#define STROBE_PIV_PERIOD_MIN_US      2500u
#define STROBE_PIV_PERIOD_MAX_US     25000u
#define STROBE_PIV_CROSSOVER_REF_MIN_US 4500u
#define STROBE_PIV_FOV_DEFAULT_MM     340u
#define STROBE_PIV_FOV_MIN_MM         150u
#define STROBE_PIV_FOV_MAX_MM         600u
#define STROBE_PIV_MAX_FRAMES_DEFAULT  12u
#define STROBE_PIV_MAX_FRAMES_MIN       2u
#define STROBE_PIV_MAX_FRAMES_MAX      16u
#define STROBE_PIV_PULSE_DEFAULT_US    10u
#define STROBE_PIV_PULSE_MIN_US         5u
#define STROBE_PIV_PULSE_MAX_US        40u
#define STROBE_PIV_PAIR2_MIN_US      1000u
#define STROBE_PIV_PAIR2_MAX_US      6000u
#define STROBE_PIV_V_MIN_MPS          0.5f

// 1.86: Outdoor Shutter Mode (swaps f1..fN+BG to long LOW gap + short HIGH hold)
typedef enum {
    STROBE_PIV_EXP_INDOOR  = 0,
    STROBE_PIV_EXP_OUTDOOR = 1,
} strobe_piv_exp_mode_t;

#define STROBE_PIV_OUTDOOR_HOLD_DEFAULT_US     120u
#define STROBE_PIV_OUTDOOR_HOLD_MIN_US         110u
#define STROBE_PIV_OUTDOOR_HOLD_MAX_US         500u
#define STROBE_PIV_OUTDOOR_MAX_HOLD0_DEF_US   1500u
#define STROBE_PIV_OUTDOOR_MAX_HOLD0_MAX_US   2500u
#define STROBE_PIV_OUTDOOR_OPEN_PAD_US          25u

typedef struct {
    uint32_t gap_us;               // 60..500 us (default 100; Indoor LOW gap)
    uint32_t period_us;            // 2500..25000 us (default 11500)
    uint32_t fov_mm;               // 150..600 mm (default 340)
    uint32_t pulse_us;             // 5..40 us (default 10)
    uint16_t pair2_us;             // 0=off or 1000..6000 us second f1 pulse offset after p1 (FW-2, Indoor)
    uint8_t  max_frames;           // 2..16 total frames incl. optional +1 BG (default 12)
    bool     bg_frame;             // append +1 zero-strobe background frame (default true)
    uint8_t  exposure_mode;        // STROBE_PIV_EXP_INDOOR (0) or STROBE_PIV_EXP_OUTDOOR (1)
    uint16_t outdoor_hold_us;      // 110..500 us (default 120; Outdoor f1..fN+BG HIGH hold)
    uint16_t outdoor_max_hold0_us; // 110..2500 us (default 1500, >= outdoor_hold_us)
} strobe_multiframe_cfg_t;

typedef struct {
    uint8_t  frame_count;                              // 1..16 (0 if no shot)
    uint8_t  strobe_frames;                            // 0..frame_count
    uint8_t  flags;                                    // SHOT_FRAME_F_*
    uint8_t  bg_frame_index;                           // 0..15 or 0xFF if none
    uint16_t frame_gap_us;                             // 0 for 1-frame
    uint16_t frame_period_us;                          // 0 for 1-frame
    uint32_t hold0_us;                                 // Frame 0 hold after FIRE (us)
    uint32_t hold_rest_us;                             // Frame 1..N-1 hold (us; 0 for 1-frame)
    uint8_t  pulse_frame_idx[STROBE_PROFILE_MAX_PULSES]; // 0..15 per pulse
} strobe_frame_plan_t;

void strobe_multiframe_cfg_default(strobe_multiframe_cfg_t *cfg);
void strobe_frame_plan_single(uint32_t hold_us, uint8_t strobe_frames,
                              strobe_frame_plan_t *out);

// Period-scaled multi-frame regime crossovers (1.82 / 1.87):
//   p_eff = max(period_us, STROBE_PIV_CROSSOVER_REF_MIN_US)  (0 -> default 11500 us)
//   scale = 11500 / p_eff
//   v_extra_f1 = 12.0 * scale  (extra F1 pulse crossover, <= 30.67 m/s)
//   v_fast     = 18.0 * scale  (fast PIV / Outdoor 2p-f0 crossover, <= 46.0 m/s)
void strobe_multiframe_crossovers(uint32_t period_us,
                                  float *v_extra_f1_out,
                                  float *v_fast_out);

// Speed-aware multi-frame planner (Fast/Medium >= v_fast, Chips 7..v_fast,
// Putts/slow < 7 m/s, plus optional +1 BG frame; v_fast = 18 m/s at 11500 us).
strobe_plan_err_t strobe_plan_multiframe(float speed_mps,
                                         const strobe_multiframe_cfg_t *cfg,
                                         strobe_profile_t *prof_out,
                                         strobe_frame_plan_t *fp_out);

// Fixed-time Indoor 2-frame straddle or Outdoor 3-strobe-frame movie
// (+ optional BG, subject to max_frames) for non-putter MIC_ONLY/MIC_BACKUP
// and driver fallbacks when piv_mode == 1.
strobe_plan_err_t strobe_plan_multiframe_fixed(const strobe_multiframe_cfg_t *cfg,
                                               strobe_profile_t *prof_out,
                                               strobe_frame_plan_t *fp_out);

// 1.85 (FW-1): 12-frame slow-movie PIV putt planner (up to min(max_frames, 12)
// frames, 1 pulse/frame at the returned period, 15 us default width clamped [10, 25] us,
// immediate p0=0, Phase A/B tail-slack dead-zone safe across [2500, 25000] us).
strobe_plan_err_t strobe_plan_multiframe_putter(const strobe_multiframe_cfg_t *cfg,
                                                strobe_profile_t *prof_out,
                                                strobe_frame_plan_t *fp_out);

// ---------------------------------------------------------------------------
// 1.87 (FW-4): Compact speed-binned precomputed multi-frame schedule cache
// (2 m/s bins across [10, 80] m/s + fixed fallback, < 4 KiB in .bss).
// ---------------------------------------------------------------------------
#define STROBE_MF_LUT_V_MIN_MPS   10u
#define STROBE_MF_LUT_V_MAX_MPS   80u
#define STROBE_MF_LUT_V_STEP_MPS   2u
#define STROBE_MF_LUT_BINS        (((STROBE_MF_LUT_V_MAX_MPS - STROBE_MF_LUT_V_MIN_MPS) / STROBE_MF_LUT_V_STEP_MPS) + 1u)

typedef struct {
    strobe_multiframe_cfg_t mf;
    uint32_t                path_mm_bits;
    uint8_t                 pattern_mode;
    uint8_t                 piv_mode;
    uint8_t                 _pad[2];
} strobe_mf_lut_key_t;

typedef struct {
    uint32_t t_rise_us[STROBE_PROFILE_MAX_PULSES];
    uint32_t hold0_us;
    uint32_t hold_rest_us;
    uint16_t frame_gap_us;
    uint16_t frame_period_us;
    uint8_t  pulse_frame_idx[STROBE_PROFILE_MAX_PULSES];
    uint8_t  count;
    uint8_t  width_us;
    uint8_t  frame_count;
    uint8_t  strobe_frames;
    uint8_t  flags;
    uint8_t  bg_frame_index;
    uint8_t  valid;
    uint8_t  _pad;
} strobe_mf_lut_bin_t;

typedef struct {
    strobe_mf_lut_key_t key;
    strobe_mf_lut_bin_t bins[STROBE_MF_LUT_BINS];
    strobe_mf_lut_bin_t fixed;
    uint32_t            rebuild_count;
    bool                ready;
} strobe_mf_lut_t;

_Static_assert(sizeof(strobe_mf_lut_t) <= 4096u, "strobe_mf_lut_t must stay <= 4 KiB");

void strobe_mf_lut_invalidate(strobe_mf_lut_t *lut);
bool strobe_mf_lut_matches(const strobe_mf_lut_t *lut, const strobe_mf_lut_key_t *key);
void strobe_mf_lut_build(strobe_mf_lut_t *lut, const strobe_mf_lut_key_t *key,
                         strobe_profile_t *scratch_prof,
                         strobe_frame_plan_t *scratch_fp);
bool strobe_mf_lut_lookup(const strobe_mf_lut_t *lut, bool fixed, float speed_mps,
                          strobe_profile_t *prof_out, strobe_frame_plan_t *fp_out);

#endif // PITRAC_STROBE_PROFILE_H
