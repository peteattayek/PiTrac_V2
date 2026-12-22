// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// detect_shot.h -- WP2 fast trailing-edge reference and snapshot-based ADC5
// refinement for the detected-shot path (SHOT_PATH_PLAN.md WP2).
//
// Pure C11: NO SDK headers and NO hardware access. Compiled identically into
// ARM firmware and native MSVC /W4 /WX host tests.
//
// WHY SEPARATE FROM detect_service()
//   detect_service() keeps the 2000 us bench coalescer for Phase 3/4 logging
//   (`detect log`, `detect stats`). The detected-shot path cannot wait 2 ms
//   after the ball exits the sheet: at 100 m/s a ball moves 200 mm in 2 ms.
//   This module provides:
//     1. detect_shot_fsm_t -- fast trailing-edge trigger using closed fall-time
//        observation intervals [t_fall_min_us, t_fall_max_us] (V125-F2),
//        cycle-accurate 1 MHz-sampled HIGH envelope bounds [W_min(n), W_max(n)]
//        derived from src/detect.pio (V126-F1, V127-F3), multi-word chronological
//        feasibility propagation (V126-F2), and PIO-domain continuous idle
//        confirmation via detect.pio's `wait 1 pin 0` PC (V127-F2, V128-F1).
//        For each consecutive FIFO word n with W_min(n) = n and W_max(n) = n + 2
//        (exact equivalence to n + 1.5 us on integer microseconds):
//          - L_min = max(0, a2 - W_max(n2) - f1) >= quiet_us : proven separated
//          - L_max = b2 - W_min(n2) - e1         <  quiet_us : proven chatter
//            (propagating feasible e2 = max(a2, e1 + W_min(n2)))
//          - impossible chronology (b2 < e1 + W_min(n2)), inverted/regressing
//            observer bounds, or uncertainty crossing quiet_us -> DSHOT_AMBIGUOUS
//            (fail closed; never emit a shot).
//        Qualification requires cumulative 1 MHz-sampled HIGH envelope
//        (sum W_min) >= cfg.min_transit_us. That equals minimum physical HIGH
//        duration for contiguous (notch-free) pulses, and is an explicit
//        sampled-envelope criterion when sub-1 us LOW notches fall between
//        1 MHz PIO samples (see hardware resolution bounds below).
//     2. detect_shot_refine() -- ADC5 FWHM (or a clipped-flank estimate) on an
//        IMMUTABLE snapshot copied out of the ARMED ring before switching to
//        BURST (ARCHITECTURE.md A9 & D2(A)), so speed refinement overlaps the
//        200 us ADC0 baseline fill. A clipped estimate is never a certified interval;
//        the default shot policy uses the fixed fallback regardless of the fit.

#ifndef PITRAC_DETECT_SHOT_H
#define PITRAC_DETECT_SHOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "detect.h"

#define DETECT_SHOT_MIN_TRANSIT_US_DEFAULT  100u    // rejects sub-100 us glitches
#define DETECT_SHOT_QUIET_US_DEFAULT         50u    // de-chatter window (retune from WP0.3)
#define DETECT_SHOT_QUIET_US_MAX           2000u    // never slower than bench coalescer
// Limit the moving-ring shot copy to 30.72 ms, leaving 256 groups (about
// 2 ms before alignment/retirement) for DMA to advance. The actual lap check
// still vetoes any overtake; this reserve is not a measured copy WCET.
#define DETECT_SHOT_COPY_MAX_GROUPS        3840u
#define DETECT_SHOT_SNAP_MAX_SAMPLES       4096u    // per channel (ch5 + ch7 = 16 KB)

// Cycle-accurate bounds and hardware resolution contract of detect_transit
// (src/detect.pio @ 150 MHz / clkdiv 75 = 2 MHz SM clock, 1 MHz 2-cycle count
// loop, 2-flop input synchroniser; V126-F1, V127-F2, V127-F3):
//   - Guaranteed physical edge resolution:
//       * LOW >= 1.01 us (151 sysclks, or 150 sysclks ideal) is guaranteed to
//         be sampled LOW by `jmp pin` and terminate the active HIGH count.
//         Sub-1.0 us LOW notches falling between consecutive 1 MHz samples stay
//         inside a single sampled HIGH envelope (and are << quiet_us = 50 us).
//       * LOW >= 3.02 us (453 sysclks; 5-cycle epilogue + wait 0 + 2-flop skew)
//         is guaranteed to terminate word 1 and re-arm `wait 0 pin 0` so any
//         subsequent HIGH (>= 1.01 us) is captured as a separate FIFO word.
//   - 1 MHz-sampled HIGH envelope span S for raw FIFO word n:
//       n us <= S < n + 1.5 us < n + 2 us
//     (over integer microsecond timestamps and thresholds, k - 1.5 >= Q iff
//     k - 2 >= Q identically, with zero rounding loss). Equals exact physical
//     HIGH duration H for contiguous pulses without sub-1 us LOW notches; is
//     NOT an unconditional lower bound on physical HIGH duty time when sub-1 us
//     LOW notches fall between 1 MHz samples (V127-F3).
//   - Delay from physical falling edge to RX FIFO push (`push noblock`):
//       1.5 us + 2 sysclk <= t_push - t_fall < 2.5 us + 3 sysclk < 3 us.
//     With floor()-truncated uint64_t timestamps from time_us_64():
//       t_fall > t_empty_us - 3 us   and   t_fall < t_read_us.
//   - PIO-domain continuous quiet confirmation (V127-F2, V128-F1):
//       `detect_transit` (src/detect.pio) has 8 instructions and exactly one
//       program counter where the SM has completed every prior pulse (`push
//       noblock` at offset 7 and `wait 0 pin 0` at offset 0) and is idle waiting
//       for a new rising edge: offset 1 (`wait 1 pin 0`, opcode 0x20a0).
//       Any pulse that leaves offset 1 can only return to offset 1 by executing
//       `push noblock` (writing the RX FIFO or setting RXSTALL). Therefore,
//       observing `sm_pc == prog_offset + 1` with RX FIFO empty and RXSTALL
//       clear checked AFTER reading `sm_pc` at `t_arm` and again at `now_us`
//       with no drained word or overflow in between proves the SM stayed parked
//       at `wait 1 pin 0` on EVERY 2 MHz SM clock tick across `[t_arm, now_us]`.
//       CPU-visible sub-1 us LOW notches while the SM is still counting HIGH
//       leave `sm_pc` in `{3, 5}` (active), so they never trigger quiet arming
//       or premature emission. Adding DETECT_PIO_QUIET_MARGIN_US (2 us) covers
//       time_us_64() floor() truncation (<= 1 us) and `wait 1 pin 0` sampling
//       skew (<= 0.52 us) so proven PIO-domain silence strictly exceeds quiet_us.
#define DETECT_PIO_WIDTH_MIN_EXTRA_US        0u
#define DETECT_PIO_WIDTH_MAX_EXTRA_US        2u
#define DETECT_PIO_PUSH_DELAY_MAX_US         3u
#define DETECT_PIO_IDLE_PC_OFFSET            1u
#define DETECT_PIO_QUIET_MARGIN_US           2u

static inline bool detect_shot_pio_is_active(uint32_t sm_pc, uint32_t prog_offset) {
    return sm_pc != (prog_offset + DETECT_PIO_IDLE_PC_OFFSET);
}

typedef enum {
    DSHOT_IDLE = 0,
    DSHOT_QUIET_WAIT,
    DSHOT_AMBIGUOUS,
} detect_shot_state_t;

typedef enum {
    DSHOT_FEED_NONE = 0,       // word accepted (new candidate or proven-chatter merge)
    DSHOT_FEED_EMITTED,        // prior candidate proven separated and emitted via *closed_out
    DSHOT_FEED_AMBIGUOUS,      // timing ambiguous or non-monotonic: failed closed, 0 shots
} detect_shot_feed_t;

typedef struct {
    uint32_t min_transit_us;   // minimum cumulative 1 MHz-sampled HIGH envelope to accept
    uint32_t quiet_us;         // required LOW quiet window after last falling edge
} detect_shot_cfg_t;

typedef enum {
    DETECT_SAT_HIST_UNKNOWN          = 0,    // history lost, aged out without witness, or PIO-only
    DETECT_SAT_HIST_KNOWN_CLEAN      = 1,    // unbroken pass observed with < 2 samples >= DETECT_SAT_CODE
    DETECT_SAT_HIST_OBSERVED_CLIPPED = 2,    // >= 2 samples >= DETECT_SAT_CODE observed in pass
    DETECT_SAT_HIST_NOT_APPLICABLE   = 0xFFu,// non-optical shot (MIC_ONLY / MIC_BACKUP / PROBE / TEST)
} detect_sat_history_t;

#define DETECT_SAT_COUNT_UNKNOWN     0xFFFFu // truthful count sentinel when history is UNKNOWN/NA

typedef struct detect_shot_event {
    uint32_t seq;
    uint64_t t_first_fall_min_us; // lower bound on first fragment's physical falling edge
    uint64_t t_first_fall_max_us; // upper bound on first fragment's physical falling edge
    uint64_t t_last_fall_min_us;  // lower bound on final fragment's physical falling edge
    uint64_t t_last_fall_max_us;  // upper bound on final fragment's physical falling edge
    uint64_t t_last_fall_est_us;  // nominal ADC interpolation, not a physical bound (PIO: interval midpoint)
    uint64_t fall_uncertainty_us; // t_last_fall_max_us - t_last_fall_min_us
    uint64_t t_ref_us;            // timestamp when quiet confirmation closed (event fired)
    uint64_t age_us;              // t_ref_us - t_last_fall_max_us (min age; max = age_us + uncertainty)
    uint32_t cmp_transit_us;      // Protocol 5 width: sampled HIGH (legacy PIO) or summed ADC Schmitt width
    uint32_t raw_ticks;           // cumulative raw PIO ticks (zero on ADC path)
    uint32_t max_low_upper_us;    // largest proven upper bound L_max on merged LOW gaps (< quiet_us)
    uint16_t fragments;               // number of fragments merged in this pass
    uint16_t adc_sat_samples;         // 1.74 (Rev 06): event-observed ch5 samples >= DETECT_SAT_CODE (0xFFFF unknown)
    uint8_t  sat_history;             // 1.74 (Rev 06): detect_sat_history_t
    uint8_t  pre_edge_baseline_valid; // 1.82: non-zero when pre_edge_baseline was latched by ADC FSM
    uint16_t pre_edge_baseline;       // 1.82: pre-rise quiet ch5 baseline latched before pulse (codes)
    uint32_t sat_ring_gen;            // 1.74 (Rev 06): ARMED ring generation bound to this event (0 if none)
} detect_shot_event_t;

typedef struct detect_shot_fsm {
    detect_shot_cfg_t   cfg;
    detect_shot_state_t state;
    uint32_t            seq;
    uint32_t            glitches_rejected;
    uint32_t            ambiguous_dropped;
    uint64_t            t_first_fall_min_us;
    uint64_t            t_first_fall_max_us;
    uint64_t            t_last_fall_min_us; // propagated feasible lower bound e_m
    uint64_t            t_last_fall_max_us; // feasible upper bound f_m
    uint64_t            obs_last_min_us;    // raw observer t_fall_min_us (monotonicity)
    uint64_t            obs_last_max_us;    // raw observer t_fall_max_us (monotonicity)
    uint64_t            t_last_active_us;   // last poll time PIO SM was active (pc != offset+1)
    uint64_t            t_quiet_arm_us;     // start of uninterrupted PIO-idle span (V128-F1)
    uint32_t            cmp_transit_us;
    uint32_t            raw_ticks;
    uint32_t            max_low_upper_us;
    uint16_t            fragments;
    bool                quiet_armed;        // true once PIO observed idle at wait 1 pin 0
} detect_shot_fsm_t;

void detect_shot_cfg_default(detect_shot_cfg_t *cfg);
void detect_shot_init(detect_shot_fsm_t *fsm, const detect_shot_cfg_t *cfg);
void detect_shot_reset(detect_shot_fsm_t *fsm);

// Return conservative 1 MHz-sampled HIGH envelope bounds [w_min_us, w_max_us]
// for one raw word drained from detect_transit.pio (V126-F1, V127-F3). Equals
// physical HIGH duration bounds for contiguous pulses without sub-1 us notches.
void detect_shot_pio_width_bounds(uint32_t pio_ticks,
                                  uint32_t *w_min_us,
                                  uint32_t *w_max_us);

// Convert FIFO observation timestamps into a conservative closed interval
// [t_fall_min_us, t_fall_max_us] covering the physical falling edge (V126-F1).
// `t_empty_us` must be sampled BEFORE observing RX FIFO empty; `t_read_us`
// AFTER popping the word. Accounts for detect.pio's fall-to-push delay (< 3 us)
// and floor() truncation of time_us_64(). Preserves inversion if
// t_empty_us > t_read_us so detect_shot_feed_word() fails closed.
void detect_shot_fall_bounds_from_fifo(uint64_t t_empty_us,
                                       uint64_t t_read_us,
                                       uint64_t *t_fall_min_us,
                                       uint64_t *t_fall_max_us);

// Feed one word drained from PIO2 SM0 (detect_transit.pio) whose physical
// falling edge is known to lie in the closed interval
// [t_fall_min_us, t_fall_max_us] (e.g. from detect_shot_fall_bounds_from_fifo()).
//
// V125-F2 + V126-F1 + V126-F2 interval classification against the active
// propagated feasible fall interval [e1, f1]:
//   - Inverted (a2 > b2) or regressing observer endpoints (a2 < obs_last_min
//     or b2 < obs_last_max) -> DSHOT_AMBIGUOUS, returns DSHOT_FEED_AMBIGUOUS.
//   - Chronologically impossible (b2 < e1 + W_min(n2)) -> DSHOT_AMBIGUOUS,
//     returns DSHOT_FEED_AMBIGUOUS.
//   - L_min = max(0, a2 - W_max(n2) - f1) >= cfg.quiet_us -> proven separated:
//     finalizes prior candidate (emitting via *closed_out if proven cumulative
//     HIGH >= cfg.min_transit_us, else glitches_rejected++), or clears
//     DSHOT_AMBIGUOUS, then starts a fresh candidate for this word.
//   - Active DSHOT_QUIET_WAIT and L_max = b2 - W_min(n2) - e1 < cfg.quiet_us
//     -> proven chatter: merges into active pass and propagates feasible
//     e2 = max(a2, e1 + W_min(n2)), returning DSHOT_FEED_NONE.
//   - Otherwise (L_min < quiet_us <= L_max, or already DSHOT_AMBIGUOUS) ->
//     enters/stays DSHOT_AMBIGUOUS, zeroes candidate accumulators, increments
//     ambiguous_dropped, and returns DSHOT_FEED_AMBIGUOUS (never emits a shot).
detect_shot_feed_t detect_shot_feed_word(detect_shot_fsm_t *fsm,
                                         uint64_t t_fall_min_us,
                                         uint64_t t_fall_max_us,
                                         uint32_t pio_ticks,
                                         detect_shot_event_t *closed_out);

// Notify the FSM that PIO RXSTALL (hardware RX FIFO overflow) was observed at
// `now_us`: one or more words were discarded, so any in-progress pass is
// ambiguous and fails closed into DSHOT_AMBIGUOUS until quiet_us elapses.
void detect_shot_note_overflow(detect_shot_fsm_t *fsm, uint64_t now_us);

// Advance the quiet timer at `now_us` using PIO-domain activity evidence
// (V127-F2, V128-F1). Caller contract:
//   1. Drain all available PIO RX FIFO words via detect_shot_feed_word() and
//      report any RXSTALL via detect_shot_note_overflow().
//   2. Observe `(sm_pc, rx_empty, rxstall, now_us)` with `rx_empty` and
//      `rxstall` checked AFTER reading `sm_pc` (on RP2354B Core 0, inside a
//      short IRQ-masked bracket so no ISR separates `now_us` from `sm_pc`).
//      If `!rx_empty` or `rxstall`, return to step 1 instead of calling poll.
//   3. Pass `pio_active = detect_shot_pio_is_active(sm_pc, prog_offset)`
//      (true whenever `sm_pc != prog_offset + 1`, i.e., SM is NOT parked at
//      `wait 1 pin 0`). If the SM is disabled or restarted, call
//      detect_shot_reset() or detect_shot_note_overflow().
//
// The pass NEVER closes while `pio_active` is true. The first `pio_active ==
// false` observation at or after `max(t_last_fall_max_us, t_last_active_us)`
// arms `t_quiet_arm_us = now_us` and returns false; a subsequent `pio_active ==
// false` observation with `now_us >= t_quiet_arm_us + cfg.quiet_us +
// DETECT_PIO_QUIET_MARGIN_US` (and no intervening word, overflow, or active SM
// poll) proves uninterrupted PIO-domain silence > quiet_us and emits `*out`
// (returning true once) for a qualifying DSHOT_QUIET_WAIT pass, or clears
// DSHOT_AMBIGUOUS / short glitches back to DSHOT_IDLE (returning false).
bool detect_shot_poll(detect_shot_fsm_t *fsm, uint64_t now_us, bool pio_active,
                      detect_shot_event_t *out);

// V131-F4: Bracket-bounded variant separating the lower bound on the SM PC
// observation (`t_pc_min_us`, sampled BEFORE pio_sm_get_pc) from the upper
// bound on bracket completion (`t_obs_max_us`, sampled AFTER rx_empty/rxstall).
// Arming the quiet span and recording active SM observations use `t_obs_max_us`
// (conservative upper bound); confirming elapsed quiet duration requires
// `t_pc_min_us - t_quiet_arm_us >= quiet_us + DETECT_PIO_QUIET_MARGIN_US`
// (conservative lower bound on separation between actual idle-PC observations).
bool detect_shot_poll_bounded(detect_shot_fsm_t *fsm,
                              uint64_t t_pc_min_us,
                              uint64_t t_obs_max_us,
                              bool pio_active,
                              detect_shot_event_t *out);

// ---------------------------------------------------------------------------
// Option B (1.67): Pure-C11 Software Schmitt-Trigger FSM on ADC5 (ch5)
//
// Retires U15 (LM393) / PIO2 SM0 from the detected-shot trigger path and
// triggers directly from chronological 125 ksps ch5 samples read out of the
// running ADC_MODE_ARMED {5V_IN, TIA, DETECT, MIC} ring.
//
// Thresholds are relative to the settled pre-ball baseline `base_code`:
//   - thr_high = base_code + thr_high_delta  (default +180 codes ~ +145 mV)
//   - thr_low  = base_code + thr_low_delta   (default  +90 codes ~  +73 mV)
//   - Invariants: thr_low_delta >= 32, thr_high_delta >= thr_low_delta + 32,
//                 base_code + thr_high_delta < DETECT_SAT_CODE.
//
// Policies:
//   - Pre-arm quiet sync: starts in DSHOT_ADC_SYNC_QUIET and requires
//     observing ch5 <= base_code + thr_low_delta before allowing IN_PULSE.
//   - Blocked beam (> DETECT_ADC_BLOCKED_MAX_US = 28 ms): discards the
//     blocked pass and enters DSHOT_ADC_BLOCKED_WAIT, staying armed until
//     quiet_us of ch5 <= thr_low clears back to DSHOT_ADC_IDLE.
//   - Excessive HPF_HOLD baseline drift while IDLE (1.70: gated to
//     cfg.check_drift == true, i.e., HPF_HOLD only; disabled in HPF_TRACK):
//     if the 256-sample block mean deviates from base_code by >= 3/4 *
//     thr_low_delta for >= 25 consecutive blocks (~51.2 ms @ 125 ksps),
//     returns DSHOT_ADC_DRIFT_FAULT so shot.c cleanly disarms to SHOT_IDLE.
//     When cfg.check_drift == false (HPF_TRACK), idle_blk_n and
//     idle_drift_blks remain 0 and DSHOT_ADC_DRIFT_FAULT is never returned.
//   - Pre-rise rolling quiet baseline (1.82): in DSHOT_ADC_IDLE (regardless of
//     check_drift), 256-sample blocks are accumulated strictly while v <= thr_low
//     (resetting the partial block if v > thr_low) and double-buffered into
//     pre_edge_baseline. Compare up to two blocks back to tolerate alternating
//     ripple without following a sustained rising skirt.
// ---------------------------------------------------------------------------

#define DETECT_ADC_THR_HIGH_DEFAULT     180u   // +145 mV above baseline
#define DETECT_ADC_THR_LOW_DEFAULT       90u   // +73 mV above baseline
#define DETECT_ADC_THR_LOW_MIN           32u   // minimum low threshold delta
#define DETECT_ADC_HYST_MIN              32u   // minimum thr_high - thr_low hysteresis
#define DETECT_ADC_THR_HIGH_MAX        3900u   // bounded below DETECT_SAT_CODE (4080)
#define DETECT_ADC_BLOCKED_MAX_US     80000u   // default ceiling on sampled Schmitt span, not on FWHM or ball speed
#define DETECT_ADC_BLOCKED_MAX_US_MIN  2000u   // minimum configurable blocked_max_us (2 ms)
#define DETECT_ADC_BLOCKED_MAX_US_MAX 100000u  // maximum configurable blocked_max_us (100 ms)
#define DETECT_ADC_DRIFT_BLOCK_SAMPLES  256u   // 2.048 ms @ 125 ksps per idle drift block
#define DETECT_ADC_DRIFT_BLOCKS          25u   // 51.2 ms sustained idle baseline drift -> fault
#define DETECT_ADC_DRIFT_BLOCKS_MIN       5u   // minimum configurable drift_blocks
#define DETECT_ADC_DRIFT_BLOCKS_MAX     250u   // maximum configurable drift_blocks

// The blocked test uses sample-group boundaries; active time interpolates the
// two crossings. Leave one whole 125 ksps ch5 period for a qualifying fall.
static inline bool detect_adc_transit_window_ok(uint32_t min_us, uint32_t blocked_us) {
    return blocked_us >= 8u && min_us <= blocked_us - 8u;
}

typedef enum {
    DSHOT_ADC_SYNC_QUIET = 0, // pre-arm / post-overrun quiet sync: wait for ch5 <= thr_low
    DSHOT_ADC_IDLE,           // armed & quiet: watching for ch5 >= thr_high (and drift when check_drift)
    DSHOT_ADC_IN_PULSE,       // active pulse: crossed >= thr_high, waiting for <= thr_low
    DSHOT_ADC_QUIET_WAIT,     // fell <= thr_low: confirming quiet_us without re-crossing
    DSHOT_ADC_BLOCKED_WAIT,   // pulse exceeded blocked_max_us ceiling: discarded, waiting for quiet clear
} detect_adc_state_t;

typedef enum {
    DSHOT_ADC_NONE = 0,       // batch processed cleanly, no event emitted
    DSHOT_ADC_EMITTED,        // qualifying pass closed and populated in *ev_out
    DSHOT_ADC_DRIFT_FAULT,    // sustained HPF_HOLD baseline drift in IDLE (check_drift) -> disarm to SHOT_IDLE
} detect_adc_step_t;

typedef struct {
    uint32_t min_transit_us;  // minimum active pulse duration to accept (default 100 us)
    uint32_t quiet_us;        // required uninterrupted <= thr_low window (default 50 us)
    uint32_t blocked_max_us;  // blocked-beam discard ceiling (us; 0 -> default 80000 us; 2000..100000)
    uint16_t thr_high_delta;  // rising threshold delta above base_code (codes)
    uint16_t thr_low_delta;   // falling threshold delta above base_code (codes)
    uint16_t drift_blocks;    // consecutive drifted 256-sample blocks -> fault (0 -> default 25; 5..250)
    bool     check_drift;     // enable DSHOT_ADC_DRIFT_FAULT in IDLE (HPF_HOLD only; default true)
} detect_adc_cfg_t;

typedef struct {
    detect_adc_cfg_t   cfg;
    detect_adc_state_t state;
    uint16_t           base_code;
    uint16_t           thr_high;
    uint16_t           thr_low;
    uint16_t           pulse_peak;
    uint16_t           fragments;
    uint16_t           v_prev;
    uint16_t           idle_blk_n;
    uint16_t           last_fall_group_lo; // group entering QUIET_WAIT; retained through emission
    uint32_t           idle_blk_sum;
    uint32_t           seq;
    uint32_t           glitches_rejected;
    uint32_t           blocked_discarded;
    uint32_t           overruns;
    uint32_t           drift_faults;
    uint32_t           active_high_ns;  // summed on the sample grid; round only after merging
    uint32_t           max_low_upper_us;
    uint64_t           expected_group;
    uint64_t           pulse_start_group;
    uint64_t           emitted_start_group; // first high group of most recent DSHOT_ADC_EMITTED
    uint64_t           quiet_start_group;
    uint64_t           seg_start_group;
    uint32_t           rise_lead_ns;      // interpolated rise to first high sample
    uint32_t           quiet_blk_sum;     // 1.82: rolling quiet-block sum (v <= thr_low in IDLE)
    uint64_t           fall_est_us;
    uint64_t           t_prev_min_us;
    uint64_t           t_prev_max_us;
    uint64_t           t_first_fall_min_us;
    uint64_t           t_first_fall_max_us;
    uint64_t           t_last_fall_min_us;
    uint64_t           t_last_fall_max_us;
    uint32_t           pulse_sat_samples; // 1.74 (Rev 06): ch5 samples >= DETECT_SAT_CODE in active candidate
    uint32_t           ring_gen;          // 1.74 (Rev 06): bound ARMED ring generation
    uint16_t           quiet_blk_n;       // 1.82: samples in current partial quiet block
    uint16_t           quiet_prev_mean;   // 1.82: most recently completed 256-sample quiet block mean
    uint16_t           quiet_older_mean;  // 1.82: previous comparison point for alternating ripple
    uint16_t           pre_edge_baseline; // 1.82: double-buffered pre-rise quiet ch5 baseline (codes)
    uint16_t           pulse_pre_edge_baseline; // 1.82: latched on IDLE -> IN_PULSE for ev_out
    uint8_t            idle_drift_blks;   // 0..DETECT_ADC_DRIFT_BLOCKS_MAX (<= 250)
    bool               quiet_have_prev;   // 1.82: at least one 256-sample quiet block completed
    bool               pulse_history_clean;
    bool               initialized;
    bool               have_prev;
    bool               quiet_run_active;
} detect_adc_fsm_t;

_Static_assert(DETECT_ADC_DRIFT_BLOCKS_MAX <= UINT8_MAX, "idle_drift_blks fits in uint8_t");
_Static_assert(sizeof(detect_adc_fsm_t) == 200u, "detect_adc_fsm_t grew past 200 B");

bool detect_adc_thresholds_valid(uint16_t base_code,
                                 uint16_t thr_high_delta,
                                 uint16_t thr_low_delta);
void detect_adc_cfg_default(detect_adc_cfg_t *cfg);
bool detect_adc_init(detect_adc_fsm_t *fsm, const detect_adc_cfg_t *cfg, uint16_t base_code);
void detect_adc_set_ring_gen(detect_adc_fsm_t *fsm, uint32_t ring_gen);
void detect_adc_note_overrun(detect_adc_fsm_t *fsm);

// Feed a chronological (oldest-first) batch of ch5 samples from
// adc_armed_read_ch5_since(). Returns DSHOT_ADC_EMITTED on the exact sample
// where quiet_us confirms a qualifying pulse (stopping early and storing the
// number of samples consumed in *consumed_out when non-NULL),
// DSHOT_ADC_DRIFT_FAULT if cfg.check_drift is true (HPF_HOLD) and sustained
// idle baseline drift is detected, or DSHOT_ADC_NONE otherwise.
detect_adc_step_t detect_adc_feed_batch(detect_adc_fsm_t *fsm,
                                        const uint16_t *samples,
                                        size_t count,
                                        uint64_t first_group,
                                        uint64_t t_first_min_us,
                                        uint64_t t_first_max_us,
                                        uint32_t rate_hz,
                                        detect_shot_event_t *ev_out,
                                        size_t *consumed_out);

// ---------------------------------------------------------------------------
// Snapshot-based ADC5 refinement (decoupled from live DMA ring; A9 / D2(A))
// ---------------------------------------------------------------------------

typedef struct {
    const uint16_t *ch5;             // newest-first 12-bit detect samples
    const uint16_t *ch7;             // optional newest-first 12-bit mic samples (may be NULL)
    size_t          len;             // valid samples in ch5[]
    size_t          mic_len;         // valid samples in ch7[]
    uint32_t        rate_hz;         // effective per-channel sample rate (125k or 62.5k in 4-ch Option B)
    uint8_t         decim;           // 1 (125 ksps) or 2 (62.5 ksps)
    bool            lapped;          // true if DMA overtook tail or guard bracket >= 28 ms
    bool            hw_err;          // true if FCS.OVER/UNDER, DMA bus error, stalled ring, or restart
    bool            conv_err;        // true if any copied/averaged sample had bit 15 set
    uint64_t        t_snap_us;       // conservative bracket timestamp when snapshot began
    uint64_t        t_newest_min_us; // conservative lower bound on ch5[0] sample time (0 => use t_snap_us)
    uint64_t        t_newest_max_us; // conservative upper bound on ch5[0] sample time (0 => use t_snap_us)
} detect_shot_snap_t;

// 1.83: Self-diagnosing refine_interval() reject bitmask (reported in
// LINK_SHOT_FRAMES[35..36]; stays 0 when refinement succeeds).
#define DETECT_REJ_ELIG_ZERO     (1u << 0)  // eligible_count == 0
#define DETECT_REJ_ELIG_MULTI    (1u << 1)  // eligible_count > 1
#define DETECT_REJ_NOT_UNIMODAL  (1u << 2)  // !unimodal
#define DETECT_REJ_WIDTHS_FAIL   (1u << 3)  // unimodal && !widths_ok (or clipped fit fail)
#define DETECT_REJ_Q_LIM         (1u << 4)  // quartile span > q_lim
#define DETECT_REJ_TAIL_LIM      (1u << 5)  // tail span > tail_lim
#define DETECT_REJ_W_SPREAD      (1u << 6)  // w_spread > w_lim
#define DETECT_REJ_F_FLAT        (1u << 7)  // f_flat > flat_lim
#define DETECT_REJ_R_FLAT        (1u << 8)  // r_flat > flat_lim
#define DETECT_REJ_SAT_UNCLIP    (1u << 9)  // (q & DQ_SATURATED) && !win_clipped
#define DETECT_REJ_RISE_BOUND    (1u << 10) // post-adc_peak rise-bound / positive-width check
#define DETECT_REJ_SPAN_BOUND    (1u << 11) // post-adc_peak non-finite / <=0 transit span

typedef struct {
    uint16_t quality;            // detect_quality_t bitmask (DQ_*)
    uint16_t refine_reject_mask; // 1.83: DETECT_REJ_* bits on DQ_NO_CROSSING exit, else 0
    uint32_t adc_transit_ns;     // measured FWHM or diagnostic 4:1 estimate when clipped; 0 if unavailable
    uint32_t adc_transit_lo_ns;  // inner crossing bound (ns); bounds zero for saturation or missing outer bracket
    uint32_t adc_transit_hi_ns;  // outer crossing bound (ns); not a bound on a hidden peak
    uint16_t adc_peak;           // peak above baseline (codes)
    uint16_t adc_baseline;       // pre-bump baseline (codes)
    uint16_t adc_sat_samples;    // samples >= DETECT_SAT_CODE
    uint16_t adc_clip_frac_q8;   // saturated span / FWHM in Q8 (256 = 1.00x FWHM; 0 if unclipped/failed)
    int16_t  adc_asym_q8;        // (midpoint - peak) / span, Q8
    float    speed_mps;          // nominal speed when speed_valid, else 0; uncertified estimate if saturated
    float    speed_lo_mps;       // lower planning bound; both speed bounds zero if unavailable/clipped
    float    speed_hi_mps;       // upper planning bound from the observed unclipped crossings
    bool     speed_valid;        // finite nominal speed available; does NOT certify a clipped interval
    uint8_t  sat_history;        // 1.74 (Rev 06): detect_sat_history_t (UNKNOWN / KNOWN_CLEAN / OBSERVED_CLIPPED)
    uint16_t reject_peak_dev;    // 1.83: max scanned (pk_v - baseline) on DQ_NO_CROSSING exit, else 0
} detect_shot_refined_t;

// Diagnostic-only mic onset scoring on existing newest-first ch7[] snapshot.
// Never vetoes optical triggers and never changes Protocol 5 wire layout.
#define DETECT_MIC_PREFIX_MAX_SAMPLES   64u  // max oldest quiet-prefix samples (0.512 ms @ 125 ksps)
#define DETECT_MIC_PREFIX_MIN_SAMPLES   16u  // min prefix samples when mic_len >= 16
#define DETECT_MIC_QUIET_P2P_MAX        64u  // max prefix p2p to trust prefix baseline & noise floor
#define DETECT_MIC_ONSET_THRESH_MIN     32u  // default minimum |ch7 - baseline| onset threshold (codes)
#define DETECT_MIC_ONSET_THRESH_MIN_LO   8u  // configurable diagnostic onset floor min (codes)
#define DETECT_MIC_ONSET_THRESH_MIN_HI 500u  // configurable diagnostic onset floor max (codes)

typedef struct {
    bool     valid;            // true for coherent snapshots with >= 1 scored, non-error sample
    bool     onset_valid;      // true for first excursion preceded by an observed below-threshold sample
    bool     conv_err;         // true when snap->conv_err or any raw ch7 sample had bit 15 set
    bool     clipped;          // 1.74: true when any valid ch7 sample hit ADC rail (0 or 4095)
    uint16_t baseline;         // robust DC baseline (codes, 0..4095)
    uint16_t peak_dev;         // max |ch7[k] - baseline| across valid samples (codes, 0..4095)
    uint16_t rms_x16;          // RMS deviation * 16 (Q4 fixed-point via exact integer isqrt, 0..65520)
    uint16_t onset_thresh;     // threshold used for onset crossing (codes)
    uint16_t samples;          // valid (non-bit-15) ch7 samples scored
    int32_t  onset_lead_us;    // onset time BEFORE ref edge (positive = mic leads fall;
                               // negative = onset after fall up to ch7[0]); 0 when !onset_valid
} detect_shot_mic_t;

// Deterministic O(N), O(1)-stack diagnostic mic scorer on newest-first ch7[].
// Skips raw samples with bit 15 (0x8000) set and flags out->conv_err cleanly.
// Lapped / oversized (> DETECT_SHOT_SNAP_MAX_SAMPLES) snapshots are invalid.
// `ref_age_us` = time(ch7[0]) - time(optical fall); it can be negative
// (pass 0 to measure onset lead directly relative to snapshot newest sample).
bool detect_shot_refine_mic_ex(const detect_shot_snap_t *snap,
                               int64_t ref_age_us,
                               uint16_t min_thresh,
                               detect_shot_mic_t *out);
bool detect_shot_refine_mic(const detect_shot_snap_t *snap,
                            int64_t ref_age_us,
                            detect_shot_mic_t *out);

// ---------------------------------------------------------------------------
// 1.72-B / 1.72-D: O(1)-state, O(1)-stack streaming ch7 mic onset tracker.
//
// Shared by:
//   - SHOT_ARMED club-aware acoustic backup trigger (`shot mic backup`), and
//   - SHOT_IDLE tap-to-wake counter (mat tap / ball drop -> Pi `shot probe`).
//
// Tracks quiet DC mean and quiet RMS over 256-sample (2.048 ms @ 125 ksps)
// quiet blocks using exact integer variance (zero floats, zero heap, ~80 B
// state). Requires a sharp high-SNR transient:
//   dev >= max(snr_mult * quiet_rms, min_dev)   with rise_us <= rise_max_us
// from pre-onset threshold `thr_pre <= thr_peak / 2 < thr_peak` to `thr_peak`,
// rejecting slow club whoosh, speech, footsteps, and garage door rumble.
// ---------------------------------------------------------------------------
#define DETECT_MIC_STREAM_MIN_DEV_DEFAULT  120u  // 1.73: default peak deviation floor (codes)
#define DETECT_MIC_STREAM_MIN_DEV_MIN       12u  // 1.73: minimum configurable min_dev (codes)
#define DETECT_MIC_STREAM_MIN_DEV_MAX     2000u  // maximum configurable min_dev (codes)
#define DETECT_MIC_STREAM_SNR_DEFAULT        8u  // default SNR multiplier over quiet RMS
#define DETECT_MIC_STREAM_SNR_MIN            3u  // 1.73: minimum configurable SNR multiplier
#define DETECT_MIC_STREAM_SNR_MAX           32u  // maximum configurable SNR multiplier
#define DETECT_MIC_STREAM_RISE_MAX_DEFAULT 1500u // 1.73: default max pre->peak rise time (us)
#define DETECT_MIC_STREAM_RISE_MAX_MIN     100u  // minimum configurable rise_max_us
#define DETECT_MIC_STREAM_RISE_MAX_MAX   20000u  // 1.73: maximum configurable rise_max_us
#define DETECT_MIC_STREAM_BLOCK_SAMPLES    256u  // 2.048 ms @ 125 ksps quiet stats block
#define DETECT_MIC_STREAM_WARMUP_BLOCKS      8u  // ~16.4 ms initial quiet warmup
#define DETECT_MIC_STREAM_QUIET_RESET_N     64u  // 512 us quiet resets RISING -> IDLE
#define DETECT_MIC_STREAM_COOLDOWN_N       256u  // 2.048 ms quiet exits COOLDOWN -> IDLE
#define DETECT_MIC_QUIET_BIAS_MIN          128u  // 1.74: reject railed-low mic amp during warmup
#define DETECT_MIC_QUIET_BIAS_MAX         3967u  // 1.74: reject railed-high mic amp during warmup

typedef enum {
    DMIC_IDLE = 0,         // quiet: watching for >= thr_pre or direct >= thr_peak
    DMIC_RISING,           // crossed >= thr_pre; must hit >= thr_peak within rise_max_us
    DMIC_COOLDOWN_QUIET,   // post-trigger or rejected slow ramp; wait for sustained quiet
    DMIC_SYNC_QUIET,       // continuity lost: witness quiet before accepting another rise
} detect_mic_state_t;

typedef struct {
    uint16_t min_dev;      // absolute peak deviation floor (codes, 12..2000)
    uint16_t rise_max_us;  // max pre->peak rise time (us, 100..20000)
    uint8_t  snr_mult;     // quiet RMS multiplier (3..32)
} detect_mic_cfg_t;

typedef struct {
    uint64_t t_onset_us;    // onset timestamp (start of rising edge)
    uint64_t onset_group;   // same crossing on the common ch5/ch7 DMA group clock
    uint16_t baseline;      // quiet DC mean at onset (codes)
    uint16_t peak_dev;      // triggering peak deviation |v - baseline| (codes)
    uint16_t quiet_rms_x16; // quiet RMS * 16 (Q4 fixed point)
    uint16_t thr_peak;      // active peak threshold at onset (codes)
    uint16_t rise_us;       // measured rise time from thr_pre to thr_peak (us)
    bool     clipped;       // 1.74: true if any sample during triggering batch hit 0 or 4095
} detect_mic_onset_t;

typedef struct {
    detect_mic_cfg_t cfg;
    uint8_t          state;          // detect_mic_state_t
    uint8_t          warmup_blocks;  // 0..DETECT_MIC_STREAM_WARMUP_BLOCKS
    bool             initialized;
    bool             ready;          // true once warmup_blocks >= WARMUP_BLOCKS
    bool             have_expected;
    bool             conv_err;       // sticky bit-15 seen in stream
    uint16_t         dc_mean_q4;     // running quiet DC mean * 16 (Q4)
    uint16_t         quiet_rms_q4;   // running quiet RMS * 16 (Q4)
    uint16_t         thr_peak;       // current max(snr_mult * quiet_rms, min_dev)
    uint16_t         thr_pre;        // current pre-onset threshold (<= thr_peak / 2)
    uint16_t         blk_n;          // valid samples in current 256-sample block
    uint16_t         blk_min;        // min code in current block
    uint16_t         blk_max;        // max code in current block
    uint16_t         quiet_run;      // consecutive < thr_pre samples in RISING/COOLDOWN
    uint16_t         last_peak_dev;  // peak dev of most recent accepted onset
    uint16_t         max_dev;        // max |v - base| over valid samples after ready==true (retained across overrun)
    uint32_t         blk_sum;        // sum(v) in current block
    uint64_t         blk_sum_sq;     // sum(v^2) in current block
    uint64_t         expected_group; // chronological group continuity check
    uint64_t         rise_start_group;
    uint64_t         rise_start_us;
    uint32_t         onsets;         // total qualifying sharp transients observed
    uint32_t         slow_rejected;  // total slow ramps rejected (> rise_max_us)
} detect_mic_tracker_t;

bool detect_mic_cfg_valid(const detect_mic_cfg_t *cfg);
void detect_mic_cfg_default(detect_mic_cfg_t *cfg);
bool detect_mic_tracker_init(detect_mic_tracker_t *tr, const detect_mic_cfg_t *cfg);
void detect_mic_tracker_note_overrun(detect_mic_tracker_t *tr);

// Feed chronological (oldest-first) raw 16-bit ch7 samples (skips bit-15 ERR).
// Returns true iff a qualifying sharp transient occurred in this batch, filling
// *onset_out (when non-NULL) with the first qualifying onset in the batch.
bool detect_mic_tracker_feed_batch(detect_mic_tracker_t *tr,
                                   const uint16_t *raw_samples,
                                   size_t count,
                                   uint64_t first_group,
                                   uint64_t t_first_us,
                                   uint32_t rate_hz,
                                   detect_mic_onset_t *onset_out);

// ---------------------------------------------------------------------------
// 1.83: Passive ~224 ms streaming O(1) causal STA/LTA + peak latch on ch7.
// Passive summary (also used by the 1.85 MIC_ONLY live wrapper below).
// ---------------------------------------------------------------------------
#define DETECT_MIC_STALTA_SLOTS        8u     // 8 x 32.768 ms = 262.144 ms epoch ring
#define DETECT_MIC_STALTA_EPOCH_SHIFT  12u    // 4096 groups = 32.768 ms @ 125 ksps
#define DETECT_MIC_STALTA_LOOKBACK_G   28000u // 224.0 ms @ 125 ksps
#define DETECT_MIC_STALTA_HIT_Q8       768u   // 3.0x in Q8.8
#define DETECT_MIC_STALTA_CLIP_LO      16u    // near-rail op-amp saturation lower bound
#define DETECT_MIC_STALTA_CLIP_HI      4079u  // near-rail op-amp saturation upper bound (4095 - 16)

#define DETECT_MIC_STALTA_F_WARMED     0x01u
#define DETECT_MIC_STALTA_F_HIT        0x02u
#define DETECT_MIC_STALTA_F_CLIPPED    0x04u
#define DETECT_MIC_STALTA_F_OVERRUN    0x08u

typedef struct {
    uint16_t peak_dev;
    uint16_t max_stalta_q8;
    uint16_t peak_group_lo;
    uint16_t stalta_group_lo;
} detect_mic_stalta_slot_t;

typedef struct {
    uint16_t stalta_q8;        // strongest in-window epoch latch (0 if !warmed)
    uint16_t peak_dev;         // strongest in-window |ch7 - dc| epoch latch
    int32_t  lead_us;          // (fall_group - best_group) * 8 on the ARMED group clock
    uint8_t  flags;            // DETECT_MIC_STALTA_F_*
} detect_mic_stalta_summary_t;

typedef struct {
    uint32_t dc_q12;
    uint32_t sta_q10;
    uint32_t lta_q16;
    uint16_t warm_freeze; // 0..4095 valid samples, then 4096 + consecutive freeze count
    uint16_t clip_group_lo;
    uint16_t overrun_group_lo;
    uint8_t  epoch_lo;
    uint8_t  state_flags;
    detect_mic_stalta_slot_t slots[DETECT_MIC_STALTA_SLOTS];
} detect_mic_stalta_t;

_Static_assert(sizeof(detect_mic_stalta_t) == 84u, "detect_mic_stalta_t size changed");

void detect_mic_stalta_init(detect_mic_stalta_t *st);
void detect_mic_stalta_note_overrun(detect_mic_stalta_t *st);
void detect_mic_stalta_feed_batch(detect_mic_stalta_t *st,
                                  const uint16_t *raw_samples,
                                  size_t count,
                                  uint64_t first_group);
// Summarize immediately after feeding fall_group, before quiet confirmation.
// One latch per metric per epoch: an expired winner in the oldest partial
// epoch can hide a smaller runner-up, but is never itself reported.
void detect_mic_stalta_summarize(const detect_mic_stalta_t *st,
                                 uint64_t fall_group,
                                 detect_mic_stalta_summary_t *out);

// ---------------------------------------------------------------------------
// 1.85 (FW-1): Live causal STA/LTA trigger wrapper over detect_mic_stalta_t
// for beam-off MIC_ONLY putt mode. Requires >= 6 quiet epochs (~197 ms @ 125 ksps)
// with in-range DC bias before firing on (stalta_q8 >= thr_q8 && peak_1ms >= min_dev).
// ---------------------------------------------------------------------------
#define DETECT_MIC_STALTA_THR_Q8_DEFAULT     DETECT_MIC_STALTA_HIT_Q8 // 768 (3.0x)
#define DETECT_MIC_STALTA_THR_Q8_MIN         384u  // 1.5x in Q8.8
#define DETECT_MIC_STALTA_THR_Q8_MAX        8192u  // 32.0x in Q8.8
#define DETECT_MIC_STALTA_MIN_DEV_DEFAULT     20u  // codes (quiet RMS ~3-6, soft putt pk 76-83)
#define DETECT_MIC_STALTA_MIN_DEV_MIN          8u
#define DETECT_MIC_STALTA_MIN_DEV_MAX       2000u
#define DETECT_MIC_STALTA_LIVE_WARMUP_EPOCHS   6u  // 6 x 32.768 ms = 196.6 ms quiet warmup
#define DETECT_MIC_STALTA_LIVE_WARMUP_N     (DETECT_MIC_STALTA_LIVE_WARMUP_EPOCHS << DETECT_MIC_STALTA_EPOCH_SHIFT)
#define DETECT_MIC_STALTA_LIVE_QUIET_TAIL_N 1024u  // 8.192 ms quiet tail after any warmup transient

typedef struct {
    uint16_t thr_q8;          // onset STA/LTA ratio in Q8.8 (384..8192, def 768 = 3.0x)
    uint16_t min_dev;         // absolute peak deviation floor (codes, 8..2000, def 20)
} detect_mic_stalta_live_cfg_t;

typedef struct {
    detect_mic_stalta_live_cfg_t cfg;
    uint32_t warm_samples;    // valid quiet samples accumulated toward LIVE_WARMUP_N
    uint16_t quiet_tail;      // consecutive quiet samples (< thr_q8 && < min_dev)
    uint16_t quiet_rms_x16;   // RMS of last 256 consecutive quiet DC deviations, Q4
    uint32_t quiet_sum_sq;
    uint16_t quiet_n;
    uint16_t cur_peak;        // current 64-sample (~0.512 ms) bucket max dev
    uint16_t prev_peak;       // previous 64-sample bucket max dev
    uint32_t last_bucket;     // group >> 6 of cur_peak
    uint16_t last_peak_dev;   // peak dev of most recent trigger
    uint16_t max_dev;         // max |s - dc| seen after ready==true
    uint32_t onsets;          // total triggers emitted
    bool     initialized;
    bool     ready;           // true once warmup & quiet tail & DC bias satisfied
    bool     have_bucket;
    bool     sync_quiet;      // after arm resync or overrun: require quiet before firing
    bool     conv_err;        // sticky bit-15 seen in stream
} detect_mic_stalta_live_t;

bool detect_mic_stalta_live_cfg_valid(const detect_mic_stalta_live_cfg_t *cfg);
void detect_mic_stalta_live_cfg_default(detect_mic_stalta_live_cfg_t *cfg);
bool detect_mic_stalta_live_init(detect_mic_stalta_live_t *lv,
                                 detect_mic_stalta_t *st,
                                 const detect_mic_stalta_live_cfg_t *cfg);
void detect_mic_stalta_live_arm_sync(detect_mic_stalta_live_t *lv,
                                     detect_mic_stalta_t *st);
void detect_mic_stalta_live_note_overrun(detect_mic_stalta_live_t *lv,
                                         detect_mic_stalta_t *st);
// Pass NULL for onset_out while SETTLING: measure quiet through the LAST
// sample of each batch, even while waiting for live pacing. Never emit.
bool detect_mic_stalta_live_feed_batch(detect_mic_stalta_live_t *lv,
                                       detect_mic_stalta_t *st,
                                       const uint16_t *raw_samples,
                                       size_t count,
                                       uint64_t first_group,
                                       uint64_t t_first_us,
                                       uint32_t rate_hz,
                                       detect_mic_onset_t *onset_out);

// Compute how many raw ARMED-rate (125 ksps in 4-ch Option B) samples per
// channel are needed to hold the bump plus its pre-bump baseline for a pass of
// `cmp_transit_us` observed `age_us` after the falling edge.
size_t detect_shot_needed_samples(uint32_t cmp_transit_us, uint16_t fragments,
                                  uint64_t age_us, uint32_t raw_rate_hz);

// Refine the measured FWHM (or uncertified 4:1 clipped estimate) at a point age_us.
// Always preserves DQ_CHATTER when fragments > 1, even on DQ_NO_ADC (V130-N2).
uint16_t detect_shot_refine(const detect_shot_snap_t *snap,
                            uint32_t cmp_transit_us,
                            uint16_t fragments,
                            uint64_t age_us,
                            float path_mm,
                            detect_shot_refined_t *out);

// Refine the same measurement bound to the event's feasible fall interval
// [ev->t_last_fall_min_us, ev->t_last_fall_max_us] at snapshot time
// snap->t_snap_us (V130-F6). Accounts for both ev->fall_uncertainty_us and
// elapsed offset (snap->t_snap_us - ev->t_ref_us). Rejects inconsistent clocks,
// wide/ambiguous fall intervals (delayed drain), and falling crossings outside
// the feasible interval so a decoy bump cannot certify a valid speed.
uint16_t detect_shot_refine_event(const detect_shot_snap_t *snap,
                                  const detect_shot_event_t *ev,
                                  float path_mm,
                                  detect_shot_refined_t *out);

// V133-F6 + V139-N1 + V140-N1: Exact count of snap->ch5[] ADC sample reads
// across all passes (baseline, poison/sat, excursion segmentation, edge
// crossings, and flank flatness) of the most recent detect_shot_refine() or
// detect_shot_refine_event() call on EVERY exit path (0 on null/hw_err/invalid-
// timestamp exits, exact count including the poisoned read on bit-15 poison
// exits, <= 6 * snap->len worst case on completed scans; O(1) stack).
uint32_t detect_shot_last_scan_ops(void);

#endif // PITRAC_DETECT_SHOT_H
