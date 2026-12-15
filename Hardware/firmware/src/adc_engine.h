// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// adc_engine.h -- the RP2350 has ONE SAR at 500 ksps aggregate. Everything that
// wants analog has to share it, so allocation is explicit rather than ad hoc.
//
// Modes:
//
//   IDLE  : round-robin {5V_IN, TIA, DETECT, MIC} @ 125 ksps each. Health only.
//   ARMED : round-robin {5V_IN, TIA, DETECT, MIC} @ 125 ksps each (Option B,
//           V130-F2). Identical channel set and S/H settling order (ch7 -> ch1)
//           as IDLE so adc_5vin_read() stays ADC_5VIN_FRESH continuously while
//           SHOT_ARMED, while giving 4096 samples/ch (32.768 ms) that fit 1:1
//           into shot.c's 4096-sample snapshot buffers with decim = 1.
//           DETECT: LPF is 15.9 kHz -> ~8x oversampled.
//           MIC:    band-pass to 24 kHz -> ~5.2x oversampled.
//           Enters with a 32 KB 0x8000 poison fill so unwritten slots fail closed.
//   BURST : {CURRENT} only                        @ 500 ksps.
//           Per-pulse strobe current plateaus across the burst window.

#ifndef PITRAC_ADC_ENGINE_H
#define PITRAC_ADC_ENGINE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// NOTE: this header deliberately uses plain `unsigned` rather than the SDK's
// `uint` typedef, so it stays self-contained and can be included before any
// pico headers. `uint` IS `unsigned int`, so the .c file's definitions still
// match these declarations exactly.

typedef enum {
    ADC_MODE_OFF = 0,
    ADC_MODE_IDLE,
    ADC_MODE_ARMED,
    ADC_MODE_BURST,
} adc_mode_t;

void       adc_engine_init(void);
void       adc_engine_set_mode(adc_mode_t m);
adc_mode_t adc_engine_mode(void);

// Exclusive ADC ownership for the shot sequencer (V130-F3). While shot owns
// the ADC, disruptive bench operations (adc_capture, adc_capture_triggered,
// adc_read_avg, adc_ring_probe) refuse before touching DMA. While a bench
// capture owns the ADC, adc_engine_set_mode() refuses so ring DMA and capture
// DMA can never overlap on DREQ_ADC.
void       adc_engine_set_shot_owned(bool owned);
bool       adc_engine_shot_owned(void);
bool       adc_engine_bench_capture_active(void);

// ---------------------------------------------------------------------------
// CONTINUOUS DMA RING  (ARCHITECTURE.md A1)
//
// IDLE / ARMED / BURST all free-run into this ring via DMA, forever. Nothing in
// the steady-state path ever stops the ADC, so the round-robin channel phase is
// never rotated and no samples are ever lost.
//
// This replaces the old arrangement where adc_read_avg() quiesced the ADC on
// every call and the power FSM's supply monitor called it 10x a second. That was
// survivable while nothing else used the ADC; it would have punched holes in the
// Phase 3 pre-trigger history.
//
// Size: 16384 samples = 32 KB, and it MUST stay a power of two -- the DMA
// hardware ring wraps on a 2^n byte boundary. It is also why the round-robin
// channel count is always 1, 2 or 4: the ring size must be a whole multiple of
// the channel count, or the channel phase rotates on every wrap and every
// de-interleaved sample after that is mislabelled.
//
//   IDLE  4 ch @ 125 ksps -> 4096 samples/ch = 32.8 ms of history per channel
//   ARMED 4 ch @ 125 ksps -> 4096 samples/ch = 32.8 ms of history per channel
//   BURST 1 ch @ 500 ksps -> 16384 samples   = 32.8 ms
//
// 32.8 ms covers a ball transit down to about 1.4 m/s, which spans the whole
// production range (v_min 2.0 m/s). Slower bench balls need `capture`.
// ---------------------------------------------------------------------------

#define ADC_RING_SAMPLES  16384u          // power of two, see above

// Average the most recent `n` samples of `chan` that are ALREADY in the ring.
// Costs no conversions and disturbs nothing.
//
// Returns false if the ring is not running, or if `chan` is not part of the
// current mode's round-robin set -- e.g. ch1 while BURST, which is {0}. The
// caller decides what to do about that; adc_read_5vin_volts() holds its last
// good value.
bool adc_ring_avg(unsigned chan, unsigned n, uint16_t *out_code);

// Copy the most recent `n` samples of `chan` out of the ring, newest first.
// This is the Phase 3 pre-trigger history: after a comparator edge, pull the
// bump back out of the ring and find its own 50 % crossings.
//
// RETURNS THE NUMBER OF SAMPLES THAT ARE ACTUALLY VALID, which may be less than
// `n`. The DMA keeps writing while this copies, and a deep read races it: we
// walk backwards from the newest sample, the writer walks forwards from the same
// place, and on a full-depth read they meet. This function detects that and
// reports only the prefix it can vouch for -- so a short return means "the ring
// lapped me", not an error.
//
// ALWAYS ASK FOR THE DEPTH YOU NEED, NOT THE MAXIMUM. A full 4096-sample/ch read
// in 4-ch ARMED takes ~0.2-0.3 ms and risks losing its tail; a few hundred
// samples is never at risk. For a transit, size the request from the measured
// transit time plus margin.
size_t adc_ring_history(unsigned chan, uint16_t *dst, size_t n);

// ---------------------------------------------------------------------------
// ARMED RING SNAPSHOT (WP2.4; SHOT_PATH_PLAN.md / ARCHITECTURE.md A9; V130-F2)
//
// Copies the most recent `need_samples_per_ch` samples of ch5 (detect) and, if
// ch7_dst != NULL, ch7 (mic) out of the ARMED {1,2,5,7} 4-channel ring
// (125 ksps/ch, 4096 samples/ch = 32.768 ms) newest-first BEFORE switching the
// ring to BURST or IDLE. Fits 1:1 into 4096-sample buffers with decim = 1; if a
// caller supplies a smaller cap_per_ch < usable_groups, box-decimates by 2x
// (62.5 ksps). Leaves the ring running untouched.
//
// Integrity & ownership guarantees (V124-F1/F2/F3, V125-F3/N1/N2, V126-F3/N1/N2):
//   - Single-core Core 0 ownership: pico_multicore is not linked.
//     adc_engine_set_mode() is single-owner and non-reentrant (nested calls are
//     refused via s_mode_busy under IRQ mask; moving ADC work to Core 1 in a
//     future phase requires upgrading these short IRQ-masked sections to RP2350
//     hardware spinlocks).
//   - Single-owner wrap tracker (V126-F3, V127-N1): s_ring_prev_w /
//     s_ring_wrapped are written ONLY by ring_start() (reset to 0 / false) and
//     adc_ring_poll_wrap() (DMA index read + wrap update indivisible inside
//     save_and_disable_interrupts). adc_armed_snapshot() is strictly READ-ONLY
//     on wrap-tracker state: it never publishes indices back into shared
//     history. Structurally, it masks interrupts ONLY around its opening and
//     closing register/generation/timestamp brackets, while the entire sample
//     copy loop (and ring_start()'s ARMED 32 KB poison fill) runs outside both
//     brackets. Entry precondition: called on Core 0 with interrupts enabled
//     (brackets save and restore the caller's incoming PRIMASK; they do not
//     force interrupts on).
//   - Single-generation binding (V125-F3): opening and closing brackets verify
//     that the same ARMED {1,2,5,7} generation owns the ring; rate_hz is derived
//     from the generation's captured stride.
//   - Conservative time bracket starts BEFORE w_before and ends AFTER w_after;
//     any elapsed >= ADC_ARMED_LAP_GUARD_US (28 ms < 32.768 ms revolution at
//     500 ksps) or clock rollback sets meta->lapped = true.
//   - Bounded strictly to current-generation history (tracked via DMA WRITE_ADDR
//     wrap + 0x8000 ring poison on entering ARMED; BURST and IDLE skip the 32 KB
//     fill to keep 1.23 mode-switch latency, V125-N2).
//
// Return & metadata contract (4 mutually exclusive outcomes; V126-N1):
//   1. Ineligible call -> returns false; valid_samples == 0, hw_err == false,
//      conv_err == false, truncated == false (bad arguments, or ring not
//      running in ADC_MODE_ARMED {1,2,5,7} at entry, e.g. BURST/IDLE/OFF).
//   2. Pre-wrap zero settled groups -> returns false; valid_samples == 0,
//      truncated == true, hw_err == false, conv_err == false (eligible ARMED
//      ring before 8 raw slots = 2 groups have been written).
//   3. Integrity failure -> returns false; valid_samples == 0, hw_err == true
//      and/or conv_err == true, truncated == false (FCS.OVER/UNDER, DMA bus
//      error, generation/mode/layout change during snapshot, or bit 15 ERR /
//      unwritten poison on any copied/averaged sample of a requested channel).
//      Destination buffers must be discarded.
//   4. Successful copy -> returns true; valid_samples > 0, hw_err == false,
//      conv_err == false, rate_hz == 125000/decim. lapped == true warns that
//      DMA may have overwritten the tail or the guard bracket >= 28 ms (consumer
//      must invalidate speed). truncated == true iff valid_samples * decim <
//      original need_samples_per_ch (covers ring capacity clamp, pre-wrap
//      history limit, cap_per_ch clamp, and odd 2x rounding; V125-N1).
// ---------------------------------------------------------------------------
#define ADC_ARMED_LAP_GUARD_US   28000u
#define ADC_ARMED_MOTION_WAIT_US 32u

typedef struct {
    size_t   valid_samples;   // > 0 iff return true; 0 on all false paths
    uint32_t rate_hz;         // effective per-channel sample rate (125000 or 62500)
    uint8_t  decim;           // 1 or 2
    bool     lapped;          // true if DMA overwrote tail or time bracket >= 28 ms
    bool     hw_err;          // true on FCS.OVER/UNDER, DMA error, stalled ring, or mode/gen change
    bool     conv_err;        // true if any copied/averaged sample had bit 15 (ERR) set
    bool     truncated;       // true on shortened OK copy or pre-wrap 0-pair; false on errors/ineligible
    uint64_t t_snap_us;       // conservative bracket start (read before w_before)
    uint64_t t_newest_min_us; // conservative lower bound on newest copied ch5[0] sample time
    uint64_t t_newest_max_us; // conservative upper bound on newest copied ch5[0] sample time
} adc_armed_snap_meta_t;

bool adc_armed_snapshot(size_t need_samples_per_ch,
                        uint16_t *ch5_dst, uint16_t *ch7_dst,
                        size_t cap_per_ch,
                        adc_armed_snap_meta_t *meta);

// ---------------------------------------------------------------------------
// INCREMENTAL ARMED CH5 CURSOR & IDLE BASELINE CHECK (Option B, 1.67)
//
// Single-owner, strictly read-only incremental reader for ch5 (DETECT) out of
// the 4-channel ADC_MODE_ARMED {5V_IN, TIA, DETECT, MIC} ring (125 ksps/ch =
// 8 us/sample, 4096 groups = 32.768 ms). Enforces the same integrity contract
// as adc_armed_snapshot() (single-generation binding, FCS.OVER/UNDER, DMA bus
// error, 8-word RP2350 DMA in-flight guard, bit-15 ERR/poison check, cadence
// verification, and ring-lap / cursor-overrun fail-closed detection) while
// remaining strictly non-blocking (zero spins, zero DMA stops, zero mode
// changes) and introducing ZERO new global BSS buffers.
// ---------------------------------------------------------------------------
#define ADC_ARMED_CURSOR_GUARD_GROUPS  2048u  // >= 2048 unread groups (16.384 ms) -> fail-closed overrun
#define ADC_ARMED_CURSOR_MAX_BATCH      256u  // bounded batch size per poll (2.048 ms)

typedef struct {
    uint32_t gen;            // bound ARMED ring generation
    uint64_t next_group;     // next monotonic 4-ch group index to read (0-based in this gen)
    uint64_t sync_us;        // never publish pre-sync/in-flight quiet samples
    uint64_t last_read_us;   // conservative timestamp of previous healthy sync/read
    bool     synced;         // true once synchronized to an active ARMED generation
    bool     post_sync;      // true once first strictly post-sync sample has been published
} adc_armed_cursor_t;

typedef struct {
    size_t   count;          // chronological (oldest-first) ch5 samples copied into dst[]
    uint64_t first_group;    // monotonic 4-ch group index of dst[0]
    uint64_t t_first_min_us; // conservative lower bound on dst[0] conversion time
    uint64_t t_first_max_us; // conservative upper bound on dst[0] conversion time
    uint64_t t_before_us;    // conservative opening bracket timestamp (before w_before)
    uint64_t t_after_us;     // conservative closing bracket timestamp (after w_after)
    uint32_t rate_hz;        // effective per-channel sample rate (125000 Hz)
    bool     overrun;        // true if unread >= guard, time gap >= 28 ms, lapped, or gen changed
    bool     hw_err;         // true if FCS.OVER/UNDER, DMA error, cadence bad, or mode/gen error
    bool     conv_err;       // true if any copied ch5 sample carried bit-15 ERR/poison
    bool     mic_conv_err;   // true if any copied ch7 sample carried bit-15 ERR/poison (non-fatal to ch5)
    bool     more_pending;   // true if additional unread retired groups remain beyond max_samples
} adc_armed_ch5_batch_t;

// Read newest `n` retired ch5 samples from the primary ADC_MODE_IDLE {1,2,5,7}
// ring (verifying generation stability, zero HW/bit-15 errors, and no ring lap)
// and return their exact mean and peak-to-peak spread. Optional `scratch` may
// be NULL when callers only need mean/p2p. Used by dry `shot_arm(true)` so it
// never latches baseline mid-ball.
bool adc_idle_ch5_baseline(uint16_t *scratch, size_t n,
                           uint16_t *mean_out, uint16_t *p2p_out);

// Bind `cur` to the current active ADC_MODE_ARMED {1,2,5,7} generation at its
// newest retired group position (strictly read-only on wrap/cadence state).
bool adc_armed_cursor_sync(adc_armed_cursor_t *cur);

// Read newly arrived retired ch5 samples (and optional raw 16-bit ch7 mic
// samples when `ch7_dst != NULL`, keeping bit-15 ERR intact for non-fatal mic
// filtering) since `cur->next_group` (up to `max_samples`, chronological
// oldest-first). Strictly non-blocking and read-only on wrap/cadence state.
// Returns true on healthy read (including count == 0 when no new retired group
// has landed yet), false on overrun, hw_err, ch5 conv_err, or bad arguments
// (with batch->count == 0).
bool adc_armed_read_ch5_ch7_since(adc_armed_cursor_t *cur,
                                  uint16_t *ch5_dst, uint16_t *ch7_dst,
                                  size_t max_samples,
                                  adc_armed_ch5_batch_t *batch);

// Backwards-compatible ch5-only wrapper (`ch7_dst == NULL`).
bool adc_armed_read_ch5_since(adc_armed_cursor_t *cur,
                              uint16_t *dst, size_t max_samples,
                              adc_armed_ch5_batch_t *batch);

// Poll DMA WRITE_ADDR progress to detect the current generation's first wrap.
// Safe and cheap; called from detect_service() on every pitrac_service() pass.
void adc_ring_poll_wrap(void);

bool adc_ring_running(void);

// ---------------------------------------------------------------------------
// FREEZE AND COPY -- the strobe's per-firing readback (6c).
//
// Stops the conversions, lets the one in flight land, and copies every sample of
// `chan` taken from `since_us` up to the stop, OLDEST FIRST, into dst (at most
// `cap`). Nothing races the copy, which is the point: a 15,000-sample
// adc_ring_history() at 500 ksps would lose its tail to the writer.
//
// *stop_us (may be NULL) is the instant the conversions were stopped, read with
// interrupts disabled. The newest sample is within one conversion period of it,
// so it -- not a clock read by the caller beforehand -- is what anchors the
// samples in time (review finding 2026-10-07: a USB interrupt between a caller's
// clock read and the stop shifted a baseline/pulse split by its own length).
//
// Only samples written since the CURRENT MODE STARTED are returned -- beyond
// that the ring still holds the previous mode's interleave, which would decode
// as a plausible waveform that never happened. So the return can be short.
//
// "Written since the current mode started" is bounded twice: by the clock
// (elapsed x rate, an upper bound) AND by the DMA's own write index (a lower
// bound). On board 1, 2026-10-12, the BURST ring had written 122 samples where
// the clock said ~218; the clock alone returned 86 samples of the previous
// mode's round-robin as ADC0 (adc_ring_math.h).
//
// LEAVES THE ENGINE OFF (adc_engine_mode() == ADC_MODE_OFF): the caller restores
// what it wants with adc_engine_set_mode(). *overran (may be NULL) is set if the
// FIFO overflowed in this mode (FCS.OVER) or any copied sample carried its
// conversion-error flag (bit 15). *written (may be NULL) is the ring's write
// index at the stop: raw slots written in this mode, the newest copied sample
// being the last of them.
// ---------------------------------------------------------------------------
size_t adc_ring_freeze_copy(unsigned chan, uint64_t since_us, uint16_t *dst, size_t cap,
                            bool *overran, uint64_t *stop_us, size_t *written);

// WHY A FREEZE'S RECORD IS COMPLETE (review round 6). No conversion is missing
// from the ring when ALL of these hold, by the datasheet alone, with no timing
// argument: the ADC converts at regular intervals while CS.START_MANY is set
// (12.4.3.2) and only this firmware clears it; a conversion that finds the FIFO
// full is lost AND sets the sticky FCS.OVER (12.4.3.4); a DMA read of an empty
// FIFO sets FCS.UNDER; a failed bus transfer sets READ/WRITE_ERROR. So:
//   START_MANY and EN still set at the stop instant, READY after it, the FIFO
//   drained by the DMA, the DMA stop completed, no READ/WRITE_ERROR, no OVER, no
//   UNDER, and (the caller's part) the ring not restarted since the window began.
// Any failure sets a flag below and *overran; adc_ring_freeze_flags() says which.
#define ADC_FREEZE_NOT_RUNNING  (1u << 0)   // START_MANY or EN was clear at the stop
#define ADC_FREEZE_NOT_READY    (1u << 1)   // READY did not come back after the stop
#define ADC_FREEZE_NOT_DRAINED  (1u << 2)   // the FIFO did not empty
#define ADC_FREEZE_STOP_FAILED  (1u << 3)   // the DMA stop did not complete
#define ADC_FREEZE_DMA_ERROR    (1u << 4)   // READ_ERROR or WRITE_ERROR on the ring
#define ADC_FREEZE_FIFO_OVER    (1u << 5)   // conversions were lost
#define ADC_FREEZE_FIFO_UNDER   (1u << 6)   // a read of an empty FIFO
#define ADC_FREEZE_CONV_ERROR   (1u << 7)   // a copied sample carries the conversion-error bit
uint32_t adc_ring_freeze_flags(void);

// The ring's generation: changes whenever the ring is restarted.
uint32_t adc_ring_generation(void);

// Ring transfers ISSUED since the current mode started, from the DMA's write
// index: exact until the ring's first wrap (32.8 ms), smaller after it. Issued,
// not completed (review round 4): the newest few writes may still be in flight,
// but each issue is one finished conversion. 0 if the ring is not running.
// Cheap; safe to poll.
size_t adc_ring_written(void);

// A BRACKETED snapshot of a ring transfer being ISSUED -- the DMA write index
// advancing, which happens when the transfer enters the address FIFOs, not when
// its SRAM write completes (review round 4; datasheet 12.6.4). Runs from SRAM (no
// flash fetch can stall it). Each pass reads SysTick then the write index; when
// the index changes, one more SysTick reading closes the bracket. The issue then
// lies between tick_lo and tick_lo - bracket (SysTick counts down) -- a MEASURED
// uncertainty, a few SRAM instructions wide, and anything that widens it
// (contention, a stall) shows in `bracket` and is rejected by
// strobe_live_coverage_ok(). Round 3: the first version ran from flash and
// assumed its latency.
//
// THE CALLER DISABLES INTERRUPTS, and keeps whatever must follow the snapshot
// -- the strobe's PIO enable -- in the same section. false if the index did not
// tick within a bounded spin (~tens of us): the ring is not acquiring.
typedef struct {
    size_t   w;             // write index just after the issue (mod ADC_RING_SAMPLES)
    uint64_t total_samples; // monotonic samples written in this generation (survives CAM_WAIT wrap)
    uint32_t tick_lo;       // SysTick (24-bit, counts DOWN at clk_sys) read before the issue
    uint32_t bracket;       // cycles from tick_lo to the reading after the issue
    uint64_t t_us;          // time_us_64(), read after the bracket closed
    uint32_t gen;           // ring generation: changes whenever the ring is restarted
} adc_ring_snap_t;

bool adc_ring_snapshot(adc_ring_snap_t *s);

// F2 + F3: Hardware timer-alarm bounded BURST stop with SRAM hardware handoff
// to a dedicated 1,024-sample IDLE ring so +5V_IN (ch1) monitoring resumes in
// hardware <= 32,000 us while preserving the 32 KiB BURST ring s_ring[] intact
// for deferred foreground copy & analysis.
#define ADC_IDLE_RING_SAMPLES 1024u

typedef enum {
    ADC_RETARGET_ARMED = 0,       // rescheduled cleanly; not yet fired
    ADC_RETARGET_ALREADY_STOPPED, // original stop already completed; witness preserved!
    ADC_RETARGET_KEPT_OLD,        // F2: replacement alarm alloc failed; existing stop alarm kept active!
    ADC_RETARGET_FAILED,          // wrong gen, inactive, or no active stop alarm exists
} adc_retarget_t;

bool           adc_ring_arm_burst_stop(uint64_t stop_at_us);
// V151-F2: Arm independent <= 32 ms supply-recovery alarm BEFORE adc_run(false)
// stops the prior ARMED/IDLE ch1 stream, then bind it atomically to BURST gen.
bool           adc_ring_arm_pre_burst_stop(uint64_t stop_at_us);
// V153-F5: RP2350 DMA has an 8-entry shared transfer FIFO (datasheet §12.6.2 /
// §12.6.4), and address-wrapping disables in-flight WRITE_ADDR adjustment.
// Ordinary ring readers withhold ADC_RING_INFLIGHT_WORDS (8 raw words = 2 full
// 4-ch groups) behind WRITE_ADDR so every advertised sample has retired to SRAM
// even under a full queued burst of in-flight writes.
#define ADC_RING_INFLIGHT_WORDS 8u

bool           adc_ring_bind_burst_stop_gen(void);
adc_retarget_t adc_ring_retarget_burst_stop(uint32_t gen, uint64_t new_stop_at_us);
void           adc_ring_cancel_burst_stop(void);
// V153-F1/F6: Release frozen BURST record ownership in s_ring[] on discard/abort
// without cancelling an active <= 31,500 us ch1 supply-recovery alarm (V153-F3).
void           adc_ring_release_frozen_burst(void);
// V153-F2/F6 + V158-F3: Supply acquisition health and handoff status for Phase B
// admission and TAIL_WAIT/TAIL_RUN supervision. Distinguishes a healthy hardware
// stream that merely needs one confirming post-gap retired-ch1 observation
// (ADC_SUPPLY_NEEDS_CONFIRM) from a terminal supply fault (ADC_SUPPLY_UNHEALTHY).
typedef enum {
    ADC_SUPPLY_UNHEALTHY = 0,
    ADC_SUPPLY_NEEDS_CONFIRM,
    ADC_SUPPLY_HEALTHY,
} adc_supply_health_t;

adc_supply_health_t adc_ring_supply_health(void);
// Before a second BURST in the same shot: certify a fresh, externally powered
// IDLE window without waiting for DMA, restarting the ADC or changing its mode.
// Initialize witness->t_us to 0 at the start of each re-entry attempt.
adc_supply_health_t adc_5vin_reentry_poll(adc_ring_snap_t *witness);
bool           adc_ring_supply_healthy(void);
bool           adc_ring_dma_is_unsafe(void);
bool           adc_ring_on_idle_handoff(void);
bool           adc_ring_burst_stopped(adc_ring_snap_t *snap_out);
bool           adc_ring_burst_stop_armed_for(uint32_t gen);
// F4: Non-blocking SRAM-alarm start-snapshot request for RING_WAIT (zero spin in shot_step).
bool           adc_ring_request_en_snap(void);
bool           adc_ring_en_snap_ready(adc_ring_snap_t *snap_out);
uint64_t       adc_ring_total_samples(void);

// F4 + F5 + F6: Non-blocking ring stop, copy, and unified IDLE recovery for WP5
// live detected shots (zero busy_wait_us(), zero unbounded SDK adc_fifo_drain()
// READY loop, zero 100 us dma_stop_safely() spin).
typedef enum {
    ADC_NB_STOP_WAIT = 0,  // conversion or DMA stop still draining
    ADC_NB_STOP_DONE,      // ring cleanly halted (or hardware handoff already froze s_ring[])
    ADC_NB_STOP_FAIL,      // DMA stop timed out (s_ring_dma_unsafe set) or ring not running
} adc_nb_stop_t;

void          adc_ring_nb_stop_begin(void);
adc_nb_stop_t adc_ring_nb_stop_poll(void);
bool          adc_ring_nb_stop_pending(void);
size_t        adc_ring_nb_copy(unsigned chan, uint64_t since_us, uint16_t *dst, size_t cap,
                               bool *overran, uint64_t *stop_us, size_t *written);
// F5: Non-blocking BURST start when the previous ring is already stopped (zero dma_stop_safely).
bool          adc_engine_start_burst_nb(void);
// F5: Unified cancel/finish path independent of old published s_mode -- ensures
// any pending non-blocking stop or handoff finishes cleanly and restores an
// actually running ADC_MODE_IDLE (START_MANY == 1) or surfaces ADC_5VIN_STALLED.
void          adc_engine_ensure_idle_nb(void);
void          adc_engine_service(void);

// clk_sys cycles per ADC sample (300 at 150 MHz), or 0 if clk_sys is not an
// exact multiple of the ADC's 500 ksps -- then no coverage check can pass.
uint32_t adc_cycles_per_sample(void);

// ---------------------------------------------------------------------------
// `adc ringtest` -- the IDLE -> BURST switch a live firing makes, observed:
// poll the write index for ADC_PROBE_WINDOW_US, then back to IDLE. Fires
// nothing. false (and nothing done) unless the engine is in IDLE.
// ---------------------------------------------------------------------------
#define ADC_PROBE_POINTS     8
#define ADC_PROBE_HEAD       8
#define ADC_PROBE_WINDOW_US  1000u

typedef struct {
    bool     ok;          // both snapshots taken, same generation, index forward
    size_t   samples;     // transfers issued between the two snapshots
    uint32_t span_lo;     // cycles between the brackets' earlier readings
    uint32_t b1, b2;      // the two brackets
    uint32_t cps;         // adc_cycles_per_sample()
} adc_ring_pair_t;

typedef struct {
    uint32_t switch_us;                     // adc_engine_set_mode(BURST) took this long
    uint32_t first_us;                      // switch -> first slot written (UINT32_MAX: none)
    uint32_t ready_us;                      // switch -> STROBE_LIVE_RING_READY_SAMPLES written
    uint32_t at_us[ADC_PROBE_POINTS];       // checkpoints after the switch (as read)...
    size_t   written_at[ADC_PROBE_POINTS];  // ...and the slots written by then (0.5 per us)
    size_t   written_end;
    uint32_t window_us;
    bool     over;                          // FCS.OVER at the end of the window
    bool     conv_err;                      // a conversion-error flag in head[]
    uint16_t head[ADC_PROBE_HEAD];          // ring[0..]: the first BURST samples, all ADC0
    // Then pairs of adc_ring_snapshot()s ADC_PROBE_PAIR_US apart, as a live
    // firing takes them: the relation the coverage check relies on, without
    // firing. [0] warm; [1] with the XIP cache invalidated just before the first
    // snapshot (round 3's cold-fetch condition).
    adc_ring_pair_t pair[2];
} adc_ring_probe_t;

#define ADC_PROBE_PAIR_US    250u

bool adc_ring_probe(adc_ring_probe_t *p);

// ---------------------------------------------------------------------------
// ZERO-COPY RING ACCESS
//
// adc_ring_history() copies, and copying is too slow for the firing path: 8192
// samples of strided modular indexing costs several hundred microseconds, and
// the whole point of doing the ADC refinement during the camera handshake is
// that it has to fit inside the time before FIRE. That window was assumed to be
// the camera's 100-300 us; 7c.1 measured t_cam at ~0.2 us (2026-11-18), so the
// first delay sets it now.
//
// This is the same data with no copy at all -- an O(1) snapshot of where the
// ring currently is, plus an inline accessor. Analysis reads samples in place.
//
// THE SNAPSHOT GOES STALE. The DMA keeps writing, so a view taken now describes
// a ring that is being overwritten from the oldest end. Call
// adc_ring_view_valid() with the oldest index you actually touched, AFTER the
// analysis, and discard the result if it returns false. That is the honest
// guard; there is no way to make the read atomic.
// ---------------------------------------------------------------------------

typedef struct {
    const uint16_t *base;
    size_t          mask;          // active ring samples - 1 (16383 main, 1023 handoff IDLE)
    size_t          newest;        // raw ring index of the newest sample of `chan`
    unsigned        stride;        // round-robin channel count
    uint32_t        rate_hz;       // PER-CHANNEL sample rate in the current mode
    size_t          w_at_snap;     // raw write index when the view was taken
    uint32_t        gen;           // F8: active-ring generation bound to base/mask/layout
    size_t          valid_samples; // V151-F4: committed samples of `chan` in this generation
    uint64_t        taken_us;      // V151-F4: timestamp for full-wrap expiry detection
    uint64_t        taken_total;   // V151-F4: monotonic raw write count at snapshot
} adc_ring_view_t;

// false if the ring is stopped or `chan` is not in the current round-robin set.
bool adc_ring_view(unsigned chan, adc_ring_view_t *v);

// k = 0 is the newest sample of the channel; k increases backwards in time.
static inline uint16_t adc_ring_view_at(const adc_ring_view_t *v, size_t k) {
    return v->base[(v->newest - k * v->stride) & v->mask] & 0x0FFFu;
}

// Has the DMA lapped far enough to have overwritten sample `oldest_k`?
bool adc_ring_view_valid(const adc_ring_view_t *v, size_t oldest_k);

// Per-channel sample rate for the current mode: 125k IDLE, 125k ARMED (4-ch
// Option B {1,2,5,7}), 500k BURST. Recorded per pass so consumers never guess.
uint32_t adc_ring_channel_rate_hz(void);

// Samples of `chan` currently held. ADC_RING_SAMPLES / stride.
size_t adc_ring_depth(void);

// ---------------------------------------------------------------------------
// One-shot blocking reads. These STOP the ring, take the sample(s), and restart
// it -- so they are disruptive by construction. Fine for the CLI's `adc <ch>`;
// never call them from the armed or firing path.
// ---------------------------------------------------------------------------

// Oversampled mean of one channel. n is clamped to [1, 4096].
uint16_t adc_read_avg(unsigned chan, unsigned n);

// Same, converted to volts at the pin (does NOT undo any divider).
float    adc_read_volts(unsigned chan, unsigned n);

// +5V_IN in volts, undoing the R46/R47 divider and applying cal.adc1_scale.
// This is the discriminator that decides whether we are allowed to close the
// +5V latch: ~2.30-2.35 V at the pin on USB-C power vs ~2.60 V on the Meanwell.
//
// FRESH OR NOTHING (independent review round 5, 2026-10-12; refined V161-F2 /
// V162-F1 / V162-N1 / v1.65 WP0.1 / v1.65 Final-Gate F1):
//   - Whenever rails are not ready (`!power_rails_ready()`, covering ALL
//     PS_STANDBY 5.05 V latch-admission reads, PS_POWERING_ON 4.60 V
//     under-load checks, PS_PI_BOOTING, PS_SHUTTING_DOWN, PS_FORCE_OFF, and
//     PS_FAULT regardless of `shot_state()` / `shot_busy()`, including a
//     `PS_STANDBY + SHOT_LOGGING` overlap after emergency stop) OR
//     `shot_state() == SHOT_IDLE` (idle monitoring, CLI `v5in`): a reading is
//     FRESH only if all `V5IN_FRESH_SAMPLES` (128) averaged ch1 samples were
//     written by the ring STRICTLY DURING the call (waiting `need = 524` raw
//     words = ~1,048 us at 500 ksps, bounded at `V5IN_FRESH_TIMEOUT_US =
//     3,000 us`, >= 9 raw words behind `w` to stay past the 8-entry RP2350 DMA
//     write queue). This proves the ring is alive and excludes any pre-request
//     voltage (preventing a high->USB-only drop from closing the latch); neither
//     the 1-word rolling read nor the unprimed `ADC_5VIN_NOT_SAMPLED` early
//     return may run when `!power_rails_ready()`.
//   - While armed or settling for a shot with rails up (`power_rails_ready()`
//     and `SHOT_ARMED` or `SHOT_SETTLING`, where the latch is already closed
//     and a 1,048 us spin would blind high-speed ball detection):
//     once the continuously polled 4-ch ARMED ring is primed (`total_w >= 524`,
//     `!gap_unconfirmed`, `last_us` within 3,000 us), proves live DMA motion
//     during the call (`>= 1` raw word advance within `<= 16 us`, else
//     `ADC_5VIN_STALLED`), averages the retirement-safe trailing 128 ch1
//     samples (nominal 1.024 ms window, >= 9 words behind `w`), and enforces
//     full pre- and post-sum V155-F3 closing-bracket validation. If unprimed or
//     until 524 new words have been witnessed after a >= 3 ms observation gap,
//     falls through to the full 524-word post-request read.
//   - During an active in-flight shot with rails up (`power_rails_ready() &&
//     shot_busy()`, where the latch is already closed in PS_RUNNING /
//     PS_BENCH_RUNNING and a 1,048 us spin would overrun the 30 us Phase B
//     launch window):
//       * Whenever the active 4-ch ring is not yet eligible for a primed fast
//         read (`total_w < 524`, `gap_unconfirmed`, or stale `last_us`), never
//         spins for 1,048 us: verifies DMA running, zero FCS/DMA errors, valid
//         newest retired ch1 word, and >= 1 live DMA advance within <= 16 us,
//         returning `ADC_5VIN_NOT_SAMPLED` (or failing closed as
//         `ADC_5VIN_STALLED` / `ADC_5VIN_INVALID` on stall or error).
//       * Once primed, uses the same 1-word motion-verified rolling read above.
//   FRESH        *volts is new; adc_5vin_age_ms() resets.
//   NOT_SAMPLED  the current mode does not convert ch1 (BURST {0}), a HEALTHY
//                bench capture owns the ADC (s_ring_dma_unsafe is false), or a
//                healthy advancing 4-ch ring while `power_rails_ready() &&
//                shot_busy()` is not yet primed / confirmed for a fast rolling
//                read. *volts is the last good value, NOT a reading; age grows.
//   STALLED      the mode should convert ch1 but the ring is down or did not
//                advance, OR the ring DMA channel previously failed to stop
//                safely (s_ring_dma_unsafe -- never masked by s_bench_capture
//                and never falls back to direct conversions even if
//                ADC_MODE_OFF is later selected; V127-F1, V128-F2), OR a mode
//                transition is in progress (s_mode_busy): an unexpected failure.
//                *volts as NOT_SAMPLED.
//   INVALID      samples arrived but cannot be trusted (review round 6): a FIFO
//                overflow or underflow since the ring started -- an overflow
//                LOSES conversions and so can rotate the round-robin, putting
//                another channel in "ch1's" slots -- a DMA bus error on the ring,
//                or a sample carrying the conversion-error bit (datasheet
//                12.4.3.4: discard them). After an overflow or DMA error the ring
//                is restarted to re-establish the channel order. *volts as above.
// Decisions (the power FSM) must act on the status, never on *volts alone; the
// FSM treats everything but FRESH and NOT_SAMPLED as SUPPLY_UNREADABLE.
typedef enum {
    ADC_5VIN_FRESH = 0,
    ADC_5VIN_NOT_SAMPLED,
    ADC_5VIN_STALLED,
    ADC_5VIN_INVALID,
} adc_5vin_status_t;

adc_5vin_status_t adc_5vin_read(float *volts);
// W1-2 + F2: Trim-independent raw-code USB-only veto paired with the voltage
// thresholds (not a USB presence detector). Recorded USB-only STANDBY peak is
// ~2851 raw counts (Board 1: 4.885 V at scale 1.0630, PROGRESS.md:1188,
// COM5_2026_10_06.10.27.35.350.txt). Adding 24 counts (~39 mV) for ADC/port
// variance gives V5IN_USB_RAW_MAX = 2875 (4.634 V untrimmed; <= 5.028 V even
// at V5IN_SCALE_MAX = 1.085), and V5IN_USB_RAW_RECOVER_HYST = 16 counts (~26 mV,
// recovery floor 2891) prevents alternating boundary chatter from resetting the
// 500 ms low-supply debounce or admitting blind captures, while true external
// supplies >= 5.05 V (Board 4 raw 2906+, Board 5 raw 2932+/3018 nominal, CR-03
// raw 3133+) clear every gate cleanly.
#define V5IN_USB_RAW_MAX           2875u
#define V5IN_USB_RAW_RECOVER_HYST  16u
bool adc_5vin_latch_ok(float fresh_volts);
bool adc_5vin_sustained_ok(float fresh_volts);
bool adc_5vin_sustained_recover_ok(float fresh_volts);

// DISPLAY ONLY: adc_5vin_read()'s value, fresh when it can be, else the last
// good one. Pair it with adc_5vin_age_ms(); never base a decision on it.
float    adc_read_5vin_volts(void);

// Milliseconds since the last FRESH reading (UINT32_MAX: none yet). Grows while
// ch1 is not sampled or the ring is stalled; nothing else refreshes it.
uint32_t adc_5vin_age_ms(void);

// Trim for the +5V_IN read path. The default is NOT 1.0 -- it is 1.063, because
// R46/R47 present 50 kOhm to an ADC that wants <=10 kOhm and the raw reading comes
// back ~5.9% low (measured: true 5.200 V reads as 4.893 V). Without that default
// the firmware mistakes a good bench supply for USB power and refuses to latch.
// `adc5vcal` trims per-unit on top. See adc_engine.c for the full note.
//
// W1-2 + F2: Tightened trim envelope [0.95, 1.085]. Covers Rev V1 (1.063 nominal;
// measured trims include Board 5 1.0688, Board 1 1.0694, Board 4 1.0781) and
// future CR-03 (1.000 nominal), while ensuring raw codes through V5IN_USB_RAW_MAX
// (2875 * 6.6 / 4095 * 1.085 = 5.028 V) can NEVER clear V5_MIN_FOR_LATCH (5.05 V).
#define V5IN_SCALE_MIN   0.95f
#define V5IN_SCALE_MAX   1.085f

static inline bool adc_5vin_scale_valid(float s) {
    return s >= V5IN_SCALE_MIN && s <= V5IN_SCALE_MAX;
}

bool     adc_set_5vin_scale(float s);
float    adc_get_5vin_scale(void);
float    adc_default_5vin_scale(void);

// ---------------------------------------------------------------------------
// Block capture -- the bench instrument.
//
// Free-runs `chan_mask` into a RAM buffer via DMA, then hands it back for the
// CLI to dump as CSV. With tools/scope.py on the other end this turns the board
// into a logging DSO, which is what makes phases 3-5 tractable.
//
// If chan_mask has more than one bit set, samples are round-robin interleaved
// in ascending channel order starting at the lowest channel in the mask.
// ---------------------------------------------------------------------------

#define ADC_CAPTURE_MAX_SAMPLES 16384   // 32 KB of SRAM
// log2 of the buffer size IN BYTES -- what DMA ring mode wants. 16384 samples
// x 2 bytes = 32768 = 2^15. Keep these two in step.
#define ADC_CAPTURE_RING_BITS   15
// Stopping headroom reserved by CLI `capture trig` so DMA conversions retired
// during capture_wait_poll() -> pitrac_service() and dma_stop_safely() cannot
// wrap over [trig - pre, trig + post) (2.048 ms @ 500 ksps, 8.192 ms @ 125 ksps,
// 32.77 ms @ 31.25 ksps). Plain `capture` and direct adc_capture_triggered()
// callers may still use up to ADC_CAPTURE_MAX_SAMPLES.
#define ADC_CAPTURE_TRIG_HEADROOM    1024u
#define ADC_CAPTURE_TRIG_MAX_SAMPLES (ADC_CAPTURE_MAX_SAMPLES - ADC_CAPTURE_TRIG_HEADROOM)

// The sample rates the ADC can be programmed to at its 48 MHz clock: back to
// back (500 ksps) down to the slowest the 16-bit DIV.INT can count,
// 48 MHz / (1 + 65535 + 255/256) = 732.4 Hz. The captures refuse anything
// outside, BEFORE touching the ADC (independent review 2026-10-15: a request
// below the range used to wrap the divider silently; adc_ring_math.h). No `u`
// suffix, so cli.c can stringify them into `help`.
#define ADC_RATE_MIN_HZ   733
#define ADC_RATE_MAX_HZ   500000

// Longest supply-blind diagnostic capture window permitted while the switched
// +5V rail is latched (r2 F1, v1.65 r3): strictly below half of
// V5_LOW_DEBOUNCE_MS (500 ms), preserving normal bench `capture` windows
// (<= 200 ms) while refusing multi-second blocking or triggered waits that
// would suspend sustained +5V_IN supervision.
#define ADC_LATCHED_CAPTURE_MAX_MS  200u

// True whenever the switched +5V rail latch is closed (or in a powered/powering
// state: PS_POWERING_ON, PS_PI_BOOTING, PS_RUNNING, PS_BENCH_RUNNING,
// PS_SHUTTING_DOWN, or PS_FAULT with PIN_LATCH_CONTROL still asserted).
bool     adc_rail_latched(void);

// The rate a capture asked for `rate_hz` really runs at -- the programmed
// divider's, which adc_capture_rate() then reports -- or 0 if the ADC cannot
// make it. For the CLI to validate and print before it starts anything.
uint32_t adc_capture_rate_for(uint32_t rate_hz);

// Conservative acquisition time (ms, rounded up, overflow-safe) for `n_samples`
// clamped to ADC_CAPTURE_MAX_SAMPLES at `rate_hz`, or UINT32_MAX if invalid.
uint32_t adc_capture_duration_ms(size_t n_samples, uint32_t rate_hz);

// Returns the number of samples captured, or 0 on error (bad mask, a rate
// outside ADC_RATE_MIN_HZ..ADC_RATE_MAX_HZ, or refused while the switched +5V
// rail is latched because acq_ms > ADC_LATCHED_CAPTURE_MAX_MS, PS_POWERING_ON,
// or no fresh +5V_IN >= V5_MIN_SUSTAINED). Bounded wait: an overdue BUSY DMA
// returns 0, not partial data. Restores IDLE unless DMA/ADC is quarantined.
size_t adc_capture(unsigned chan_mask, size_t n_samples, uint32_t rate_hz);

// ---------------------------------------------------------------------------
// TRIGGERED CAPTURE -- a real oscilloscope trigger, with PRE-trigger history.
//
// WHY THE CIRCULAR DMA, rather than "start capturing when the signal is loud":
// by the time a threshold has been crossed the onset has ALREADY HAPPENED. The
// interesting part of an impact -- the baseline immediately before it, and the
// leading edge itself -- is in the past. A start-on-command capture cannot ever
// contain it. So the DMA runs continuously into a wrapping buffer, and the
// trigger decides where to STOP, not where to start.
//
// The buffer is therefore circular and the valid data does not begin at index
// 0. Use adc_capture_start() and walk it modulo ADC_CAPTURE_MAX_SAMPLES; the
// plain adc_capture() path leaves start = 0 so the same walk works for both.
//
// `poll` is called every couple of ms while waiting. Return true from it to
// abort. It exists so this file needs no dependency on the service layer --
// the CLI passes something that services the FSM and watches for a keypress.
typedef bool (*adc_wait_poll_fn)(void);

typedef enum {
    ADC_TRIG_OK = 0,
    ADC_TRIG_TIMEOUT,      // nothing crossed the threshold in time
    ADC_TRIG_ABORTED,      // poll() asked to stop
    ADC_TRIG_ERROR,        // bad arguments, or no DMA channel
} adc_trig_result_t;

// Single channel only -- interleaving would make the threshold ambiguous.
//   threshold  : |sample - baseline| in CODES that arms the stop
//   pre_frac   : fraction of n_samples kept BEFORE the trigger (0.0 .. 0.9)
//   baseline   : measured internally before arming, and returned via *out_base
// While latched, refuses before capture (*out_base untouched) if
// timeout_ms + capture_ms > ADC_LATCHED_CAPTURE_MAX_MS,
// during PS_POWERING_ON, or if entry fresh +5V_IN is not >= V5_MIN_SUSTAINED.
adc_trig_result_t adc_capture_triggered(unsigned chan, size_t n_samples,
                                        uint32_t rate_hz, uint16_t threshold,
                                        float pre_frac, uint32_t timeout_ms,
                                        adc_wait_poll_fn poll,
                                        uint16_t *out_base, size_t *out_trig);

// Access the buffer filled by the last adc_capture(). adc_capture_rate() is the
// rate the divider was programmed to, not the one requested (they differ where
// the divider rounds or clamps -- adc_ring_math.h).
const uint16_t *adc_capture_buffer(void);
size_t          adc_capture_count(void);
unsigned        adc_capture_mask(void);
uint32_t        adc_capture_rate(void);

// Index in adc_capture_buffer() where the valid data BEGINS. Always 0 after a
// plain adc_capture(); non-zero after a triggered one, because the DMA wrapped.
// Walk (start + i) % ADC_CAPTURE_MAX_SAMPLES.
size_t          adc_capture_start(void);

// Offset of the trigger point within the captured data, or SIZE_MAX if the
// last capture was not triggered.
size_t          adc_capture_trig_offset(void);

// True if the ADC FIFO overran during the last capture. An overrun rotates the
// round-robin channel phase, which silently mislabels every subsequent sample --
// so this is a hard error, not a warning.
bool adc_capture_overran(void);

// Convert a raw code to volts at the pin.
static inline float adc_code_to_volts(uint16_t code) {
    return (float)code * (3.3f / 4095.0f);
}

#endif // PITRAC_ADC_ENGINE_H
