// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// strobe_live.h -- the ARITHMETIC of live strobe current (6c/6d): reading the
// ADC0 current-sense record of one firing, the rolling charge budget, the
// firing interval, and the step logic of `strobe cal`.
//
// No SDK headers and no hardware access, like strobe_plan.h: compiled into the
// native host tests (tests/strobe_live_test.c) as well as the firmware. The
// admission POLICY for live mode is in strobe_plan.h, next to the dry policy.
//
// THE SIGNAL. TP4 / CurrentSense_ADC is Q10's source: R65||R66 = 0.135 R to
// ground, 135 mV/A, into ADC0 (GPIO40) through R32 4K7 with no capacitor on the
// net (netlist checked 2026-10-07), so with ~10 pF of pin capacitance the path
// settles in ~50 ns. At BURST's 500 ksps every sample is a point sample of the
// current 2 us apart: a 20 us pulse is ~10 samples.

#ifndef PITRAC_STROBE_LIVE_H
#define PITRAC_STROBE_LIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board.h"

// ADC0 code <-> amps through the 0.135 R sense: code x 3.3 / 4095 / 0.135.
float strobe_code_to_amps(float code);
float strobe_amps_to_code(float amps);

// ---------------------------------------------------------------------------
// One firing's ADC0 record.
//
// Input: `n` samples, OLDEST FIRST, STROBE_LIVE_SAMPLE_US apart. The first
// `pre_n` are guaranteed to be before the first rising edge and set the
// baseline. `fired` is the number of pulses the engine was told to produce.
//
// A pulse is a run of samples above an ABSOLUTE floor: threshold = baseline +
// STROBE_LIVE_DETECT_MIN_CODES (~72 mA). Until 2026-10-15 the threshold was
// max(that, half the record's peak), and a turn-on spike hid the pulse under it
// (board 1, 2026-10-13: 0.72 A read as "no current" under a 3.3 A spike); every
// check below -- stuck-on included -- used those runs. Runs separated by 1-2
// samples are one pulse: the minimum gap the engine can produce is
// STROBE_MIN_GAP_US, 75 samples, so a short dip is not a gap -- the shape
// check judges it instead. A run needs at least two samples; a lone sample
// above the floor is not current, but it is not hidden either (peak_code).
//
// Per pulse, from the run with its first and last sample dropped (they
// straddle the edges; runs of fewer than four samples keep every sample and
// are flagged short):
//   amps (plateau)  the mean;
//   settled_a       the MEDIAN -- what the pulse settled at, whatever a spike or
//                   a dip did to the mean. For a ramp or a two-level pulse it is
//                   the middle, not the final value; the shape bounds allow that
//                   much change, and the overcurrent checks still apply;
//   held_a          the highest level held for two samples in a row, edges
//                   included -- two SAMPLES 2 us apart, not a guarantee about
//                   every 2 us of current: an excursion can fall between them;
//   peak_a          the highest sample, edges included.
// The plateau, the held level and the width are taken over every run before
// the storage limit, so no fault depends on whether a run was stored.
//
// Over the WHOLE window, independent of runs: the highest sample (I_PEAK_STOP),
// and whether two of any three consecutive samples are over I_STOP (over_2of3;
// 2026-10-15, the owner's decision on independent review's recommendation).
//
// SHAPE, pulses of four or more samples only: a sample above
// settled x (1 + STROBE_LIVE_SHAPE_TOL) + STROBE_LIVE_SHAPE_MARGIN_CODES, or a
// sample other than the two edges below settled x (1 - TOL) - MARGIN, makes the
// firing NOT CLEAN (verdict SHAPE). The first such sample in time is reported.
//
// MORE RUNS THAN `fired` is never OK (review finding 2026-10-07): one commanded
// pulse that conducts twice -- a U5 retrigger, ringing, an oscillating gate loop
// splitting the plateau -- must not count as a clean firing that raises the
// staircase. Fewer is fine: at low current a pulse can sit under the floor.
//
// Verdicts, most severe first: STUCK_ON, OVERCURRENT, NOISY, SHAPE, OK.
// ---------------------------------------------------------------------------
typedef enum {
    STROBE_VERDICT_OK = 0,        // within limits, or nothing above the detection floor
    STROBE_VERDICT_NO_DATA,       // too few samples, or < STROBE_LIVE_PRE_MIN_SAMPLES of baseline
    STROBE_VERDICT_STUCK_ON,      // current before the pulse, still on at the end, or on too long
    STROBE_VERDICT_OVERCURRENT,   // a plateau or a two-sample level over I_STOP, two of any three
                                  // consecutive samples over it, or a sample over I_PEAK_STOP
    STROBE_VERDICT_NOISY,         // more current pulses than were fired
    STROBE_VERDICT_SHAPE,         // a pulse overshoots or dips beyond the shape bounds
} strobe_verdict_t;

typedef enum {
    STROBE_SHAPE_CLEAN = 0,
    STROBE_SHAPE_OVERSHOOT,       // a sample far above its pulse's settled level
    STROBE_SHAPE_DIP,             // a sample (not an edge) far below it
} strobe_shape_t;

typedef struct {
    float    amps;        // plateau: the mean, edges dropped
    float    settled_a;   // the median of the same samples
    float    held_a;      // highest level held for two samples in a row
    float    peak_a;      // highest sample in the run, baseline removed
    uint32_t start_us;    // first sample of the run, from the start of the window
    uint32_t width_us;    // samples in the run x STROBE_LIVE_SAMPLE_US
    uint32_t samples;
    bool     short_run;   // < 4 samples: edges included in the plateau, no shape check
} strobe_pulse_meas_t;

typedef struct {
    strobe_verdict_t    verdict;
    size_t              n_samples;
    size_t              pre_samples;
    uint32_t            fired;           // pulses commanded
    float               baseline_code;   // mean of the pre window
    uint16_t            threshold_code;  // absolute: baseline + DETECT_MIN, the floor
    uint16_t            peak_code;       // absolute, whole window
    uint32_t            peak_us;         // where peak_code first occurs, from the start of the window
    bool                detected;        // a run above the floor
    bool                on_at_end;       // a run reaches the last sample
    uint32_t            n_pulses;        // runs found (can exceed the array: NOISY)
    strobe_pulse_meas_t pulse[STROBE_BURST_MAX_PULSES];
    float               max_amps;        // highest plateau over EVERY run, stored or not
    float               min_amps;        // lowest plateau over the stored runs
    float               max_held_a;      // over EVERY run, stored or not
    float               max_peak_a;      // whole window
    bool                over_2of3;       // two of some three consecutive samples over I_STOP, whole window
    uint32_t            over_2of3_us;    // the first such three, from the start of the window
    uint32_t            max_width_us;    // over EVERY run, stored or not
    float               charge_mc;       // measured: sum of plateau x width, stored runs
    // The first shape violation in time, if any (verdict SHAPE unless a more
    // severe verdict outranks it).
    strobe_shape_t      shape;
    uint32_t            shape_pulse;     // its pulse, 0-based
    uint32_t            shape_at_us;     // the sample, from the start of the window
    float               shape_a;         // the sample's current, baseline removed
    float               shape_settled_a; // the pulse's settled level
    float               shape_limit_a;   // the bound it crossed
} strobe_live_meas_t;

// `fired` outside 1..STROBE_BURST_MAX_PULSES is treated as the maximum.
void        strobe_live_measure(const uint16_t *s, size_t n, size_t pre_n, uint32_t fired,
                                strobe_live_meas_t *m);

// WP5 D3 watched-window measurement: identical to strobe_live_measure() when
// `partial_window == false`. When `partial_window == true` (unwatched tail
// pulses >= 28 ms follow `fired_watched`), a run reaching sample `n - 1` is
// tolerated as a boundary-straddling unwatched pulse ONLY if:
//   - it begins at or after `pre_n` AND at or after `boundary_allowed_start_us`
//     (sample offset from s[0]),
//   - its width is <= min(boundary_max_width_us, STROBE_LIVE_MAX_ON_US), and
//   - total runs <= fired_watched + 1.
// Overcurrent (max_amps, max_held_a, over_2of3, max_peak_a), clamp width
// (> STROBE_LIVE_MAX_ON_US), baseline, and early-start checks STILL apply over
// ALL `n` samples with zero relaxation.
void        strobe_live_measure_window(const uint16_t *s, size_t n, size_t pre_n,
                                       uint32_t fired_watched,
                                       bool partial_window,
                                       uint32_t boundary_allowed_start_us,
                                       uint32_t boundary_max_width_us,
                                       strobe_live_meas_t *m);

// D3 two-phase watched-window planner for variable-width profiles (pure C, no HW).
// Partitions a validated live profile into:
//   - Phase A (watched): EVERY pulse starting < STROBE_LIVE_WATCH_MAX_US (28 ms),
//     loaded into PIO0 before FIRE.
//   - Phase B (unwatched tail, optional): pulses starting >= 28 ms, NEVER loaded
//     into PIO0 until Phase A freezes and passes STROBE_VERDICT_OK (F3).
// For long bursts (n_watched < count), `freeze_rel_us` is at least
// STROBE_LIVE_WATCH_MAX_US (28,000 us) -- covering dark intervals up to 28 ms
// (F2) -- and at least `last_watched_end + STROBE_LIVE_POST_US` (so a pulse
// starting < 28 ms that straddles 28 ms finishes completely inside Phase A!).
// Rejects (returns false) any profile whose first unwatched tail pulse lacks
// STROBE_LIVE_TAIL_MIN_SLACK_US (6,000 us) after `freeze_rel_us` (F3).
typedef struct {
    bool     full_burst;             // true iff all `count` pulses fit in Phase A
    uint32_t n_watched;              // number of Phase A watched pulses (1..count)
    uint32_t watch_end_us;           // F1: mandatory watched coverage end relative to FIRE (zero unsampled credit!)
    uint32_t freeze_rel_us;          // target hardware ADC stop relative to FIRE (us)
    uint32_t next_unwatched_rise_us; // relative to FIRE: rise of pulse n_watched (0 if full)
} strobe_watch_plan_t;

bool        strobe_live_watch_plan(const uint32_t *t_rise_us,
                                   const uint32_t *width_us,
                                   const uint32_t *gap_us,
                                   uint32_t count,
                                   uint32_t duration_us,
                                   uint32_t max_watch_us,
                                   strobe_watch_plan_t *out);

// F7 + F1: Assign per-pulse measured peak current (mA) by matching each detected
// run in `m` against each scheduled pulse's unpadded half-open on-window
// [fire_offset + t_rise[i] + 4, fire_offset + t_rise[i] + 4 + width[i]) on the
// discrete 2 us ADC sample grid (never by sequential detection order or padded
// dark-gap overlap). `wave` must be the same immutable ADC record used to
// obtain `m`; bridged below-floor samples are never load evidence. Unwatched
// tail slots receive STROBE_PEAK_MA_UNWATCHED iff `tail_fired`, else 0.
void        strobe_live_assign_pulse_peaks(const strobe_live_meas_t *m, const uint16_t *wave,
                                           const uint32_t *t_rise_us,
                                           const uint32_t *width_us,
                                           uint32_t n_watched,
                                           uint32_t total_count,
                                           int64_t fire_offset_in_wave_us,
                                           bool tail_fired,
                                           uint16_t out_ma[STROBE_BURST_MAX_PULSES]);

// W1-3 + F1: Schedule-matched load proof & dark-gap anomaly detector (pure C, no HW).
// Requires at least one measured above-floor ADC sample (2 us sample grid) to
// fall strictly inside the unpadded half-open commanded on-window
// [ref_offset + t_rise[i] + edge_offset, ref_offset + t_rise[i] + edge_offset + width[i]).
// A real pulse >= STROBE_MIN_WIDTH_US (5 us) with up to +-3 us alignment jitter
// still overlaps its commanded window by >= 2 us (>= 1 ADC sample), whereas a
// dark-interval transient with zero samples in any commanded on-window yields
// matched_pulses == 0 and unmatched_runs >= 1.
//   - matched_pulses: count of scheduled slots with >= 1 measured on-window run
//   - unmatched_runs: count of detected runs in m->pulse[] with zero samples in
//                     any scheduled on-window
// Open-load proof strictly requires matched_pulses > 0; unmatched_runs > 0 is
// an abnormal waveform (current in a known dark interval) and never authorizes
// Phase B or staircase advancement (while STUCK_ON / OVERCURRENT still take precedence).
typedef struct {
    uint32_t matched_pulses;
    uint32_t unmatched_runs;
} strobe_schedule_match_t;

void        strobe_live_match_schedule(const strobe_live_meas_t *m, const uint16_t *wave,
                                       const uint32_t *t_rise_us,
                                       const uint32_t *width_us,
                                       uint32_t n_watched,
                                       int64_t ref_offset_in_wave_us,
                                       int64_t edge_offset_us,
                                       strobe_schedule_match_t *out);

void        strobe_live_match_uniform(const strobe_live_meas_t *m, const uint16_t *wave,
                                      uint32_t width_us,
                                      uint32_t gap_us,
                                      uint32_t count,
                                      int64_t en_offset_in_wave_us,
                                      strobe_schedule_match_t *out);

// Convert measured current in amps to milliamps, clamped to [0, 0xFFFE] so
// 0xFFFF remains exclusively reserved for LINK_SHOT_PEAK_UNWATCHED.
#define STROBE_PEAK_MA_UNWATCHED  0xFFFFu
uint16_t    strobe_amps_to_ma_clamped(float amps);

const char *strobe_verdict_text(strobe_verdict_t v);
const char *strobe_shape_text(strobe_shape_t s);

// How many of a freeze's `got` samples (oldest first, the newest within one
// 2 us conversion of t_stop_us) are BASELINE: taken before the engine was enabled
// at t_en_us, with margin. The first edge is 3 us after the enable; the split
// leaves >= 5 us between the last baseline sample and it, for any delay between
// the enable and the freeze. 0 if t_stop_us is not after t_en_us.
size_t strobe_live_baseline_samples(size_t got, uint64_t t_en_us, uint64_t t_stop_us);

// The same split counted by the DMA instead of the clock. w_en is the ring's
// write index (samples written in this mode) read just before the engine was
// enabled -- a lower bound on the enable's index -- and w_stop the index when
// the conversions stopped; the record is the newest `got` samples ending there.
// Returns how many of them were written before w_en, less 2 for the conversion
// in flight and the DMA's lag. 0 if the three numbers are inconsistent (the copy
// reaching back before the mode began, or w_en after w_stop).
size_t strobe_live_baseline_by_index(size_t got, size_t w_en, size_t w_stop);

// A TIMING CROSS-CHECK, NOT THE PROOF (review round 6). That no ADC0 sample is
// missing is proven from hardware flags by adc_ring_freeze_copy() (adc_engine.h,
// "WHY A FREEZE'S RECORD IS COMPLETE"): the datasheet guarantees that a lost
// conversion sets FCS.OVER. This check only adds a second, independent line:
// it can REJECT a record, never accept one the flags rejected; its bound below
// is derived, not proven, and a counterexample to it (a 220-cycle latency
// difference) exists -- which is why it is not what safety rests on.
//
// Was the firing OBSERVED, with not one sample missing? Two snapshots -- at the
// enable and after the post window (adc_ring_snapshot()) -- each bracket the
// instant a ring transfer was ISSUED (the DMA write index advancing; not a
// completed write) between two SysTick readings, b1 and b2 cycles apart.
// span_lo is the cycles between the two brackets' EARLIER readings, and the DMA
// issued `samples` transfers between the two events. Each issue follows its
// conversion by a latency whose spread between the snapshots is bounded by
// STROBE_LIVE_DMA_SPREAD_CYCLES -- a DERIVED bound, still an open review item
// (round 5). True iff:
//   - both brackets are <= STROBE_LIVE_SNAP_BRACKET_MAX (a stall or contention
//     inside a snapshot is rejected, never absorbed);
//   - the acceptance window, b1 + b2 + 2 x STROBE_LIVE_DMA_SPREAD_CYCLES wide,
//     is narrower than one sample period;
//   - the events' measured separation, widened by the DMA spread, contains
//     samples x cycles_per_sample.
// cycles_per_sample 0 (no exact clock ratio) or no samples: false. (Independent
// review 2026-10-12: a stopped ADC; a 6 us pause across a 5 us pulse or a
// 206 us stuck-on; an unmeasured snapshot latency that could cancel one
// missing sample; and the event being an issue, not a completed write.)
bool strobe_live_coverage_ok(uint32_t span_lo, uint32_t b1, uint32_t b2, size_t samples,
                             uint32_t cycles_per_sample);

// What a live firing uses: 0 unless `covered` (strobe_live_coverage_ok(), the
// same ring generation at both snapshots, and both snapshots taken), else the
// SMALLER of the two splits. A baseline must be before the enable by the clock AND by the
// DMA's own count, so neither a late ring start (2026-10-12) nor an interrupt
// between a clock read and the stop (2026-10-07) can put a pulse sample, or
// another mode's sample, into it. Below STROBE_LIVE_PRE_MIN_SAMPLES,
// strobe_live_measure() returns NO_DATA.
size_t strobe_live_baseline_checked(size_t got, uint64_t t_en_us, uint64_t t_stop_us,
                                    size_t w_en, size_t w_stop, bool covered);

// ---------------------------------------------------------------------------
// Rolling charge budget: at most STROBE_LIVE_BUDGET_MC in any
// STROBE_LIVE_BUDGET_WINDOW_MS. Times are 32-bit milliseconds and every
// comparison is a wrap-safe difference. A full table refuses rather than
// forgetting a booking.
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t t_ms[STROBE_LIVE_BUDGET_SLOTS];
    float    mc[STROBE_LIVE_BUDGET_SLOTS];
    uint32_t head;     // next slot to write
    uint32_t count;    // slots in use (oldest = head - count)
} strobe_budget_t;

void  strobe_budget_reset(strobe_budget_t *b);
float strobe_budget_used_mc(const strobe_budget_t *b, uint32_t now_ms);
bool  strobe_budget_admits(const strobe_budget_t *b, uint32_t now_ms, float mc);
void  strobe_budget_book(strobe_budget_t *b, uint32_t now_ms, float mc);
// F5: Conservatively advance the most recent booking's timestamp forward to
// actual FIRE / burst-end time (never backwards, never refunds). Caller passes
// a timestamp <= current now_ms() so unsigned window diffs never wrap.
void  strobe_budget_extend_last(strobe_budget_t *b, uint32_t new_t_ms);

// At least STROBE_LIVE_MIN_INTERVAL_MS since the last live firing. last_us == 0
// means none yet. A clock that went backwards refuses.
bool strobe_live_interval_ok(uint64_t now_us, uint64_t last_us);

// STROBE_LIVE_IDLE_TIMEOUT_MS with no strobe command. Wrap-safe.
bool strobe_live_idle_expired(uint32_t now_ms, uint32_t touch_ms);

// ---------------------------------------------------------------------------
// `strobe cal [A]` -- one 20 us pulse per step, from gate 0 upward.
//
// strobe_cal_next() decides what to do with the measurement at `level`:
//   amps > target x STROBE_CAL_ABORT_RATIO -> OVERSHOOT (abort, gate to 0)
//   amps >= target                       -> SOLVED (bracketed by the previous point)
//   level at the ceiling                 -> CEILING (fail)
//   else STEP to level + COARSE (nothing detected yet) or + FINE, capped at the
//   ceiling. Both steps are under STROBE_LIVE_GATE_STEP_MAX, so the cal never
//   asks for something the staircase rule would refuse.
//
// strobe_cal_solve() interpolates linearly between the last point below the
// target (l0, a0) and the first at or above it (l1, a1), rounds to nearest and
// clamps into [l0, l1] -- so the solved level was itself fired, or lies between
// two levels that were. a1 <= a0 returns l1.
// ---------------------------------------------------------------------------
typedef enum {
    STROBE_CAL_STEP = 0,
    STROBE_CAL_SOLVED,
    STROBE_CAL_OVERSHOOT,
    STROBE_CAL_CEILING,
} strobe_cal_step_t;

// 1.85 (FW-3): Safe warm-ramp calibration parameters (all steps strictly <=
// STROBE_LIVE_GATE_STEP_MAX = 31; blind phase still lands on 307 open-load check).
#define STROBE_CAL_WARM_BLIND_STEP     30u
#define STROBE_CAL_WARM_CLIMB_STEP     25u
#define STROBE_CAL_WARM_MARGIN         15u
#define STROBE_CAL_WARM_FINE_RATIO   0.65f
#define STROBE_CAL_HINT_TOL_A        0.15f

strobe_cal_step_t strobe_cal_next(uint16_t level, float amps, bool detected, float target_a,
                                  uint16_t *next_level);
strobe_cal_step_t strobe_cal_next_ex(uint16_t level, float amps, bool detected, float target_a,
                                     uint16_t hint_level, uint16_t *next_level);
uint16_t strobe_cal_solve(uint16_t l0, float a0, uint16_t l1, float a1, float target_a);

// The session cap a SOLVED cal sets (board.h, SESSION CAP): from the cal's first
// point at or above the target (l1, a1),
//     l1 + floor((STROBE_LIVE_I_STOP_A - a1) / STROBE_SESSION_CAP_A_PER_LEVEL),
// clamped into [solved, STROBE_LIVE_GATE_CEILING]. A point that cannot anchor it
// (a1 negative, NaN or at the stop; l1 below solved) gives `solved`: no headroom
// rather than a guess.
uint16_t strobe_session_cap(uint16_t l1, float a1, uint16_t solved);

#endif // PITRAC_STROBE_LIVE_H
