// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
#include "adc_engine.h"
#include "adc_ring_math.h"
#include "board.h"
#include "dma_safe.h"
#include "power_fsm.h"
#include "shot.h"
#include "safe_state.h"

#include "hardware/adc.h"
#include "hardware/clocks.h"    // clock_get_hz(clk_sys), for adc_cycles_per_sample()
#include "hardware/dma.h"
#include "hardware/structs/systick.h"
#include "hardware/sync.h"      // save_and_disable_interrupts(), for the freeze instant
#include "hardware/xip_cache.h" // adc_ring_probe(): the cold-cache pair
#include "pico/stdlib.h"
#include "pico/time.h"          // alarm_pool_add_alarm_at(), for F2/F3 hardware burst stop

#include <string.h>

// The RP2350 ADC clock is 48 MHz and a conversion takes 96 cycles -> 500 ksps,
// reached with DIV = 0 (back to back), not DIV = 95 (see set_rate).
#define ADC_CLK_HZ        48000000.0f
#define ADC_MAX_RATE_HZ   ADC_RATE_MAX_HZ   // 500000 (adc_engine.h)

static volatile adc_mode_t s_mode = ADC_MODE_OFF;
static volatile bool       s_mode_busy = false;

// Default +5V_IN scale correction. NOT 1.0 -- measured 2026-07-30 on the first
// board: a true 5.200 V input reads back as 4.893 V uncalibrated, a 5.9% low bias.
// 5.200 / 4.893 = 1.063.
//
// Cause is almost certainly the divider's source impedance. R46/R47 = 100K/100K
// presents 50 kOhm to the ADC, and the RP2350 wants <= 10 kOhm: the sample-and-hold
// cap cannot fully charge through 50 kOhm inside the sampling window, and a few uA
// of input leakage across 50 kOhm is hundreds of mV on its own. That is a property
// of the board design, not of one unit, so this default should be roughly right
// for any board built from these files.
//
// This default MATTERS: without it the firmware reports a good 5.2 V bench supply
// as 4.89 V, which is below V5_MIN_FOR_LATCH (5.05 V), and refuses to close the
// latch at all. `adc5vcal` still trims per-unit on top of this.
#define V5IN_SCALE_DEFAULT  1.063f

static float      s_5vin_scale = V5IN_SCALE_DEFAULT;
static int        s_dma_chan = -1;

// Aligned to its own size because the TRIGGERED capture runs the DMA in ring
// mode over it, and the hardware wraps the write address by masking -- which
// only lands back at s_buf[0] if the buffer starts on a 2^RING_BITS boundary.
// Misalign it and the DMA writes over whatever precedes it in BSS.
static uint16_t   s_buf[ADC_CAPTURE_MAX_SAMPLES]
                  __attribute__((aligned(1u << ADC_CAPTURE_RING_BITS)));
static size_t     s_buf_start;      // where valid data begins (ring wrap)
static size_t     s_trig_off;       // trigger offset, or SIZE_MAX if untriggered
static size_t     s_buf_count;
static uint       s_buf_mask;
static uint32_t   s_buf_rate;
static bool       s_overran;

// ---------------------------------------------------------------------------
// Continuous DMA ring (ARCHITECTURE.md A1)
//
// ONE channel, in RP2350's ENDLESS transfer mode (TRANS_COUNT MODE = 0xf), with
// the hardware write-address ring wrap. The channel never completes, so there is
// no reload to arrange and no periodic gap -- it simply runs from the moment a
// mode is selected until something deliberately stops it.
//
// An A<->B chain was the first attempt and is WRONG here: a channel's transfer
// count does not reload itself, so after each channel had run its one lap both
// counts sit at zero and the pair stalls. Endless mode is RP2350-only; the
// RP2040 equivalent needs a control channel rewriting the count.
//
// The buffer must be aligned to its own size for the ring wrap to work.
// ---------------------------------------------------------------------------
static uint16_t   s_ring[ADC_RING_SAMPLES]
                      __attribute__((aligned(ADC_RING_SAMPLES * 2)));
// F3: Dedicated 2 KiB static BSS IDLE ring so SRAM adc_burst_stop_cb() can
// freeze the 32 KiB BURST ring s_ring[] intact AND immediately resume 4-ch
// {5V_IN, TIA, DETECT, MIC} supply sampling in hardware <= 32,000 us!
static uint16_t          s_idle_ring[ADC_IDLE_RING_SAMPLES] __attribute__((aligned(2048)));
static volatile bool     s_idle_handoff_active = false;
// F8 + V151-F4: Coherent active-ring descriptor with monotonic committed-prefix
// and elapsed-time tracking used by ALL ADC readers (view/avg/history/depth/
// written/5vin) so s_idle_ring[] handoff never returns stale previous-gen data
// or misses a complete ring wrap.
typedef struct {
    const uint16_t *base;
    size_t          samples;
    size_t          mask;
    uint            mask_ch;
    uint            nch;
    uint32_t        gen;
    size_t          w_now;
    size_t          valid_raw;
    uint64_t        total_w;
    uint64_t        start_us;
    uint64_t        now_us;
    uint64_t        last_us;
    bool            gap_unconfirmed;
} adc_active_ring_t;
static const uint16_t *volatile s_active_base            = NULL;
static volatile size_t          s_active_samples         = 0u;
static volatile size_t          s_active_mask            = 0u;
static volatile uint32_t        s_active_gen             = 0u;
static volatile size_t          s_active_prev_w          = 0u;
static volatile uint64_t        s_active_total_w         = 0u;
static volatile uint64_t        s_active_start_us        = 0u;
static volatile uint64_t        s_active_last_us         = 0u;
static volatile uint64_t        s_active_ch1_retired     = 0u;
static volatile uint64_t        s_active_ch1_last_us     = 0u;
static volatile uint64_t        s_active_prev_obs_us     = 0u;
static volatile bool            s_active_gap_unconfirmed = false;
// Unwitnessed ARMED intervals invalidate the whole rolling 5V_IN sample window.
static volatile size_t          s_armed_reprime_words;
static volatile bool     s_nb_stop_active         = false;
static volatile uint32_t s_nb_stop_gen            = 0u;
static volatile bool     s_nb_stop_ready          = false;
static bool              s_nb_want_idle           = false;
static volatile uint64_t s_ch1_loss_deadline_us   = 0u;
static volatile bool     s_supply_stalled_latched = false;
#define ADC_PRE_STOP_RECOVERY_US 31500u
// One reading's ch1 samples, ALL of them written during the call that takes
// them, and how long that may take before the ring is called stalled. 128 at
// 125 ksps per channel is ~1 ms of ring.
#define V5IN_FRESH_SAMPLES       128u
#define V5IN_FRESH_TIMEOUT_US    3000u
static int               s_ring_dma = -1;
static volatile bool     s_ring_on;
static volatile uint     s_ring_mask;     // round-robin set currently in the ring
static volatile uint     s_ring_nch;
static uint64_t          s_ring_t0_us;    // when the current mode's conversions began
static volatile uint32_t s_ring_gen;      // bumped on ring_stop() and ring_start()
static volatile size_t   s_ring_prev_w;   // last observed write index in this generation
static volatile bool     s_ring_wrapped;  // true once DMA WRITE_ADDR wrapped in this gen
// V132-F3 + V133-F3 + V134-F2 + V134-F3 + V135-F2: Exact continuous-time
// 500 ksps bucketed phase-envelope over a bounded 35 ms sliding history window.
//
// In continuous time T (us), an ideal 500 ksps converter (2 us/conversion) has
// cumulative conversion count C(T) with phase p(T) = 2 * C(T) - T (in integer
// us = half-conversions). Because RP2354B clk_adc (48 MHz) and timer0 (1 MHz)
// share the same 12 MHz XOSC, an ideal clock keeps p(T) inside a 2 us band with
// zero accumulated floor-rounding error across odd or even poll intervals.
//
// Each IRQ-masked bracket reading (t_a, w1, fifo_lvl, w2, t_b) satisfies
// t_a <= T_a <= T_w1 <= T_fifo <= T_w2 <= T_b < t_b + 1, with hardware FIFO
// identity (no overflow):
//   C(T_b) >= c_lo = max(W1 + fifo_lvl, W2)
//   C(T_a) <= c_hi = min(W2 + fifo_lvl, W1 + 8)
// giving sound phase bounds p_lo = 2*c_lo - t_b - 1 and p_hi = 2*c_hi - t_a.
//
// V135-F2: NO observation is ever dropped. Observations within ADC_CAD_HIST_STEP_US
// (1000 us) of the newest bucket's t_first_a merge their exact phase extrema
// (p_lo_max, p_hi_min, p_lo_min, p_hi_max) and t_last_b into that bucket; later
// observations open a new bucket (failing closed if all ADC_CAD_HIST_LEN buckets
// are still un-evictable). A bucket B[0] is evicted ONLY when its successor B[1]
// has ALSO finished strictly before the 35 ms window (t_now - B[1].t_last_b >
// ADC_ARMED_HISTORY_FLUSH_US), so the boundary anchor straddling t_now - 35 ms
// is ALWAYS preserved until a newer observation proves the preceding span ended
// strictly before the window.
#define ADC_ARMED_CADENCE_MAX_DEFICIT_SAMPLES 16u
#define ADC_ARMED_CADENCE_MAX_PHASE_US        (ADC_ARMED_CADENCE_MAX_DEFICIT_SAMPLES * 2u)
#define ADC_ARMED_HISTORY_FLUSH_US            35000u
#define ADC_CAD_HIST_LEN                      48u
#define ADC_CAD_HIST_STEP_US                  1000u
typedef struct {
    uint64_t t_first_a;
    uint64_t t_last_b;
    int64_t  p_lo_max;
    int64_t  p_hi_min;
    int64_t  p_lo_min;
    int64_t  p_hi_max;
} adc_cad_entry_t;
static adc_cad_entry_t   s_ring_cad_hist[ADC_CAD_HIST_LEN];
static volatile size_t   s_ring_cad_head;
static volatile size_t   s_ring_cad_count;
static uint32_t          s_ring_cad_cache_gen;
static size_t            s_ring_cad_cache_head;
static size_t            s_ring_cad_cache_count;
static int64_t           s_ring_cad_p_lo_max;
static int64_t           s_ring_cad_p_hi_min;
static volatile uint64_t s_ring_total_samples;
static volatile uint64_t s_ring_last_poll_us;
static volatile bool     s_ring_cadence_bad;

// Last good +5V_IN reading and when we took it.
static uint16_t   s_5vin_last_code;  // untrimmed code paired with s_5vin_last
static float      s_5vin_last = 0.0f;
static uint32_t   s_5vin_last_ms;
static bool       s_5vin_valid;

// ---------------------------------------------------------------------------

static uint mask_lowest_channel(uint mask) {
    for (uint c = 0; c < 8; c++) if (mask & (1u << c)) return c;
    return 0;
}

static uint mask_popcount(uint mask) {
    uint n = 0;
    for (uint c = 0; c < 8; c++) if (mask & (1u << c)) n++;
    return n;
}

// The rate a programmed divider really runs at, to the nearest hertz.
static uint32_t rate_of_div(uint32_t div) {
    return (uint32_t)(adc_rate_for_div(ADC_CLK_HZ, div) + 0.5f);
}

// Set the sample rate (adc_ring_math.h, adc_div_for_rate). DIV is 16.8 fixed
// point: a nonzero DIV starts a conversion every 1 + INT + FRAC/256 clk_adc
// cycles. The maximum is DIV = 0, conversions back to back; a nonzero DIV below
// 96 makes the ADC ignore every other trigger and HALVES the rate (2026-10-12).
// false, with NOTHING written, for a rate the divider cannot make: callers
// refuse rather than run at another rate under the requested one's label
// (independent review 2026-10-15).
static bool set_rate(uint32_t rate_hz, uint32_t *actual_hz) {
    uint32_t div = 0u;
    if (!adc_div_for_rate(ADC_CLK_HZ, ADC_MAX_RATE_HZ, rate_hz, &div)) return false;
    adc_hw->div = div;
    if (actual_hz) *actual_hz = rate_of_div(div);
    return true;
}

uint32_t adc_capture_rate_for(uint32_t rate_hz) {
    uint32_t div = 0u;
    if (!adc_div_for_rate(ADC_CLK_HZ, ADC_MAX_RATE_HZ, rate_hz, &div)) return 0u;
    return rate_of_div(div);
}

// F4: Bounded FIFO drain replacing Pico SDK's adc_fifo_drain(), which loops
// `while (!(adc_hw->cs & ADC_CS_READY_BITS))` without a timeout (hardware/adc.h:283).
// The RP2350 ADC FIFO is 8 entries deep; 16 bounded reads always empties it.
static void adc_fifo_drain_bounded(void) {
    for (uint32_t i = 0u; i < 16u && !adc_fifo_is_empty(); i++) {
        (void)adc_fifo_get();
    }
}

// Stop cleanly and drain. Doing this on EVERY mode change is not paranoia:
// de-interleaving a round-robin capture depends on knowing which channel
// produced the first sample. Leaving a stale sample in the FIFO rotates the
// phase and mislabels everything downstream.
static void adc_quiesce(void) {
    adc_run(false);
    adc_fifo_drain_bounded();
    adc_set_round_robin(0);
    // Clear any latched FIFO error.
    adc_fifo_setup(false, false, 0, false, false);
}

// V156-F2: Bounded synchronous quiescence proof for synchronous mode switches
// (adc_engine_set_mode). Stops START_MANY, waits boundedly (<= 25 us via
// time_us_64() AND bounded loop iterations; NEVER an unbounded SDK READY spin)
// for ADC_CS_READY_BITS == 1, drains residual FIFO words boundedly, re-checks
// READY == 1 and FIFO empty, then clears RROBIN/FIFO before any caller touches
// AINSEL/RROBIN. Returns false on NOT_READY or NOT_DRAINED so the caller
// quarantines instead of publishing a phase-rotated 4-ch generation.
static bool adc_quiesce_sync(void) {
    adc_run(false);
    const uint64_t t0 = time_us_64();
    for (uint32_t k = 0u; k < 4000u && (adc_hw->cs & ADC_CS_READY_BITS) == 0u; k++) {
        if ((time_us_64() - t0) >= 25u) break;
        tight_loop_contents();
    }
    const bool ready1 = ((adc_hw->cs & ADC_CS_READY_BITS) != 0u);
    adc_fifo_drain_bounded();
    const bool ready2 = ((adc_hw->cs & ADC_CS_READY_BITS) != 0u);
    const bool empty  = (((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) == 0u);
    adc_set_round_robin(0);
    adc_fifo_setup(false, false, 0, false, false);
    return ready1 && ready2 && empty;
}

// V158-F2: Time- and iteration-bounded single ADC conversion replacing Pico
// SDK's unbounded `adc_read()` (`while (!(adc_hw->cs & ADC_CS_READY_BITS))`).
// Requires READY == 1 before starting, starts one conversion (START_ONCE)
// without clearing W1C ERR_STICKY, and waits boundedly (<= 25 us AND <= 4,000
// iterations) for READY == 1. Returns false without touching *out on timeout.
static bool adc_read_single_bounded(uint16_t *out) {
    const uint64_t t0 = time_us_64();
    for (uint32_t k = 0u; k < 4000u && (adc_hw->cs & ADC_CS_READY_BITS) == 0u; k++) {
        if ((time_us_64() - t0) >= 25u) break;
        tight_loop_contents();
    }
    if ((adc_hw->cs & ADC_CS_READY_BITS) == 0u) return false;

    adc_hw->cs = (adc_hw->cs & ~(ADC_CS_START_MANY_BITS | ADC_CS_ERR_STICKY_BITS))
               | ADC_CS_START_ONCE_BITS;

    const uint64_t t1 = time_us_64();
    for (uint32_t k = 0u; k < 4000u && (adc_hw->cs & ADC_CS_READY_BITS) == 0u; k++) {
        if ((time_us_64() - t1) >= 25u) break;
        tight_loop_contents();
    }
    if ((adc_hw->cs & ADC_CS_READY_BITS) == 0u) return false;
    if (out) *out = (uint16_t)(adc_hw->result & 0x0FFFu);
    return true;
}

// ---------------------------------------------------------------------------
// Ring control
// ---------------------------------------------------------------------------

// A ring channel whose stop did not complete is never restarted: the datasheet
// calls that unsafe. The ring then stays down, which the 5V_IN freshness check
// (adc_5vin_read) reports as STALLED and the power FSM treats as unreadable.
static bool s_ring_dma_unsafe;

// The bench-capture DMA channel's last stop did not complete: never restart it.
static bool s_capture_dma_unsafe;

// A bench capture (adc_capture / adc_capture_triggered) owns the ADC: the ring is
// deliberately down, so 5V_IN is NOT_SAMPLED rather than STALLED. A triggered
// capture can last 30 s with the power FSM serviced through its poll callback.
static bool s_bench_capture;

// The shot sequencer owns the ADC (V130-F3): disruptive bench operations are
// refused until shot returns to SHOT_IDLE so ring DMA and capture DMA never overlap.
static volatile bool s_shot_adc_owned;

void adc_engine_set_shot_owned(bool owned) {
    s_shot_adc_owned = owned;
}

bool adc_engine_shot_owned(void) {
    return s_shot_adc_owned;
}

bool adc_engine_bench_capture_active(void) {
    return s_bench_capture;
}

static void ring_stop(void) {
    const uint32_t irq = save_and_disable_interrupts();
    const bool was_on = s_ring_on;
    s_ring_gen = s_ring_gen + 1u;
    s_active_gen = s_active_gen + 1u;
    __dmb();
    s_ring_on = false;
    s_idle_handoff_active = false;
    s_active_base     = NULL;
    s_active_samples  = 0u;
    s_active_mask     = 0u;
    s_active_prev_w   = 0u;
    s_active_total_w  = 0u;
    s_active_start_us    = 0u;
    s_active_last_us     = 0u;
    s_active_ch1_retired     = 0u;
    s_active_ch1_last_us     = 0u;
    s_active_prev_obs_us     = 0u;
    s_active_gap_unconfirmed = false;
    restore_interrupts(irq);
    if (s_ring_dma >= 0 && was_on) {
        dma_stop_t st = dma_stop_safely((uint)s_ring_dma);
        if (!st.completed) s_ring_dma_unsafe = true;
    }
}

// Start the ring channel. `mask` is the round-robin set already programmed into
// the ADC; we only record it so the de-interleave knows the channel order.
// `poison` fills s_ring[] with 0x8000u (bit 15 ERR) before DMA enable; enabled
// ONLY for ADC_MODE_ARMED (V124-F2/F3 + V125-N2) so BURST and IDLE keep 1.23's
// zero-fill mode-switch latency. Interrupts stay ENABLED across the 32 KB fill
// while s_ring_on == false.
static inline void adc_retire_stop_alarm_locked(void);

static void ring_start(uint mask, bool poison) {
    if (s_ring_dma < 0 || s_ring_dma_unsafe || s_capture_dma_unsafe) return;

    // The ring size must divide evenly by the channel count or the phase
    // rotates on wrap. Enforced by only ever using 1, 2 or 4 channels.
    const uint nch = mask_popcount(mask);
    if (nch == 0u || (ADC_RING_SAMPLES % nch) != 0u) return;

    const uint32_t irq0 = save_and_disable_interrupts();
    s_ring_gen  = s_ring_gen + 1u;
    __dmb();
    s_ring_on   = false;
    s_ring_mask = mask;
    s_ring_nch  = nch;
    restore_interrupts(irq0);

    // log2(bytes) for the DMA write-address wrap.
    uint bytes = ADC_RING_SAMPLES * sizeof(uint16_t);
    uint ring_bits = 0;
    while ((1u << ring_bits) < bytes) ring_bits++;

    if (poison) {
        for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x8000u;
    }

    // A READ/WRITE_ERROR from the previous run must not be read as this one's.
    dma_clear_errors((uint)s_ring_dma);
    dma_channel_config c = dma_channel_get_default_config(s_ring_dma);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_ring(&c, true, ring_bits);       // wrap the WRITE address
    channel_config_set_dreq(&c, DREQ_ADC);

    dma_channel_set_config(s_ring_dma, &c, false);
    dma_channel_set_read_addr(s_ring_dma, &adc_hw->fifo, false);
    dma_channel_set_write_addr(s_ring_dma, s_ring, false);

    // Atomically reset wrap & cadence trackers, start ENDLESS DMA, and mark ring active.
    const uint32_t irq1 = save_and_disable_interrupts();
    // V153-F4: Retire any obsolete recovery alarm before starting a 4-ch ring
    // (IDLE/ARMED) so a leftover pre-stop alarm can never hijack the new mode!
    if (nch > 1u) {
        adc_retire_stop_alarm_locked();
        s_ch1_loss_deadline_us = 0u;
    }
    const uint64_t t_active = time_us_64();
    s_idle_handoff_active = false;
    s_active_base         = s_ring;
    s_active_samples      = ADC_RING_SAMPLES;
    s_active_mask         = ADC_RING_SAMPLES - 1u;
    s_active_gen          = s_active_gen + 1u;
    s_active_prev_w       = 0u;
    s_active_total_w      = 0u;
    s_active_start_us        = t_active;
    s_active_last_us         = t_active;
    s_active_ch1_retired     = 0u;
    s_active_ch1_last_us     = 0u;
    s_active_prev_obs_us     = t_active;
    s_armed_reprime_words    = 0u;  // this generation primes from total_w == 0
    s_active_gap_unconfirmed = false;
    s_ring_prev_w        = 0u;
    s_ring_wrapped       = false;
    s_ring_total_samples = 0u;
    s_ring_last_poll_us  = 0u;
    s_ring_cad_head        = 0u;
    s_ring_cad_count       = 0u;
    s_ring_cad_cache_count = 0u;
    s_ring_cadence_bad     = false;
    dma_channel_set_trans_count(s_ring_dma, dma_encode_endless_transfer_count(), true);
    __dmb();
    s_ring_on = true;
    restore_interrupts(irq1);
}

bool adc_ring_running(void) {
    return s_ring_on;
}

// The FIFO's sticky flags, OVER and UNDER, are write-1-to-clear; every other FCS
// field is RW or read-only. Writing the register back with those two bits set
// clears them and rewrites the configuration unchanged.
static inline void fifo_clear_sticky(void) {
    adc_hw->fcs = adc_hw->fcs | ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS;
}

static inline void dma_hw_abort_trigger(uint ch) {
    dma_hw->abort = 1u << ch;
}

static inline bool dma_hw_abort_done(uint ch) {
    return (dma_hw->abort & (1u << ch)) == 0u &&
           (dma_hw->ch[ch].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) == 0u;
}

static inline void dma_hw_clear_errors_inline(uint ch) {
    const uint32_t wc = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
    dma_hw->ch[ch].al1_ctrl = (dma_hw->ch[ch].al1_ctrl & ~DMA_CH0_CTRL_TRIG_EN_BITS) | wc;
}

// Index of the next slot the DMA will write. Everything before it is valid.
static size_t ring_write_index(void) {
    uintptr_t w = (uintptr_t)dma_hw->ch[s_ring_dma].write_addr;
    return ((w - (uintptr_t)s_ring) / sizeof(uint16_t)) & (ADC_RING_SAMPLES - 1);
}

static size_t ring_write_index_idle(void) {
    uintptr_t w = (uintptr_t)dma_hw->ch[s_ring_dma].write_addr;
    return ((w - (uintptr_t)s_idle_ring) / sizeof(uint16_t)) & (ADC_IDLE_RING_SAMPLES - 1u);
}

// F8: Coherent write-index and descriptor snapshot for the currently active
// ring (s_ring or s_idle_ring). Refuses during mode transitions or NB stop.
static size_t active_ring_write_index(const adc_active_ring_t *r) {
    return (r->base == s_idle_ring) ? ring_write_index_idle() : ring_write_index();
}

static int ring_slot_in_mask(uint mask, uint chan);

static void active_ring_track_locked(size_t w_now, uint64_t now_us, size_t mask, uint mask_ch, uint nch) {
    // V151-F4 + V152-F4 + V153-F5 + V156-F1 + V157-N1: Track conservative
    // lower-bound committed raw samples AND generation-scoped retired ch1
    // progress strictly from actual observed positive DMA write-index advances
    // (NEVER renew timestamps on delta_w == 0!). If an observation gap
    // >= V5IN_FRESH_TIMEOUT_US (3,000 us) elapsed since the prior observation,
    // flag s_active_gap_unconfirmed until a SECOND recent positive retired-ch1
    // observation proves the writer is still advancing now!
    const uint64_t prev_obs = (s_active_prev_obs_us != 0u) ? s_active_prev_obs_us : s_active_start_us;
    const bool long_gap = (prev_obs != 0u) && (now_us >= prev_obs) &&
                          ((now_us - prev_obs) >= (uint64_t)V5IN_FRESH_TIMEOUT_US);
    s_active_prev_obs_us = now_us;

    const size_t delta_w = (w_now - s_active_prev_w) & mask;
    if (s_mode == ADC_MODE_ARMED) {
        if (long_gap) {
            // Do not credit ambiguous motion across the gap. A later ch1 edge
            // confirms motion, not the age of all 128 samples in the average.
            s_armed_reprime_words = (V5IN_FRESH_SAMPLES + 1u) * nch + ADC_RING_INFLIGHT_WORDS;
        } else if (s_armed_reprime_words != 0u) {
            s_armed_reprime_words = delta_w >= s_armed_reprime_words ? 0u : s_armed_reprime_words - delta_w;
        }
    }
    bool ch1_advanced = false;
    if (delta_w > 0u) {
        s_active_total_w += (uint64_t)delta_w;
        s_active_prev_w   = w_now;
        s_active_last_us  = now_us;
        const int ch1_slot = ring_slot_in_mask(mask_ch, ADC_CH_5VIN);
        if (ch1_slot >= 0 && nch > 0u) {
            const uint64_t need_first = (uint64_t)ADC_RING_INFLIGHT_WORDS +
                                        (uint64_t)ch1_slot + 1u;
            if (s_active_total_w >= need_first) {
                const uint64_t ch1_ret = (s_active_total_w - need_first) /
                                         (uint64_t)nch + 1u;
                if (ch1_ret > s_active_ch1_retired) {
                    s_active_ch1_retired = ch1_ret;
                    s_active_ch1_last_us = now_us;
                    ch1_advanced = true;
                }
            }
        }
    }
    if (long_gap) {
        s_active_gap_unconfirmed = true;
    } else if (ch1_advanced) {
        s_active_gap_unconfirmed = false;
    }
}

static bool active_ring_snapshot(adc_active_ring_t *out) {
    if (!out) return false;
    const uint32_t irq = save_and_disable_interrupts();
    if (!s_ring_on || s_ring_dma < 0 || s_nb_stop_active || s_mode_busy ||
        s_ring_dma_unsafe || s_capture_dma_unsafe ||
        s_active_base == NULL || s_active_samples == 0u || s_ring_nch == 0u ||
        (adc_hw->cs & ADC_CS_START_MANY_BITS) == 0u) {
        restore_interrupts(irq);
        return false;
    }
    out->base    = s_active_base;
    out->samples = s_active_samples;
    out->mask    = s_active_mask;
    out->mask_ch = s_ring_mask;
    out->nch     = s_ring_nch;
    out->gen     = s_active_gen;
    out->w_now   = active_ring_write_index(out);
    out->now_us  = time_us_64();

    active_ring_track_locked(out->w_now, out->now_us, out->mask, out->mask_ch, out->nch);

    out->total_w         = s_active_total_w;
    out->start_us        = s_active_start_us;
    out->last_us         = (((out->mask_ch >> ADC_CH_5VIN) & 1u) != 0u)
                         ? s_active_ch1_last_us : s_active_last_us;
    out->gap_unconfirmed = s_active_gap_unconfirmed;
    const uint64_t committed_w = (s_active_total_w > (uint64_t)ADC_RING_INFLIGHT_WORDS)
                               ? (s_active_total_w - (uint64_t)ADC_RING_INFLIGHT_WORDS) : 0u;
    const size_t   max_valid   = (out->samples > (size_t)ADC_RING_INFLIGHT_WORDS)
                               ? (out->samples - (size_t)ADC_RING_INFLIGHT_WORDS) : 0u;
    out->valid_raw = (committed_w >= (uint64_t)max_valid)
                   ? max_valid : (size_t)committed_w;
    restore_interrupts(irq);
    return true;
}

// ring_start() points the DMA at s_ring[0], so the write index is the number of
// transfers ISSUED in this mode -- until the first wrap, after which it is
// smaller. Issued, not completed (review round 4): WRITE_ADDR advances when a
// transfer enters the DMA's address FIFOs, and with this ring's address wrapping
// the RP2350 does not adjust it for transfers still in flight, so it can lead
// the completed SRAM writes by those few cycles' worth. Each issue consumes one
// DREQ credit, i.e. one finished conversion, so it never counts a conversion
// that has not happened. Readers that need the WRITES complete use a DMA stop
// first (adc_ring_freeze_copy) or skip the newest group (adc_5vin_read).
size_t adc_ring_written(void) {
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return 0u;
    return r.w_now;
}

// A transfer is issued every 2 us; each pass of the spin is a few cycles, so
// this many passes is tens of microseconds -- ample for one tick, short enough
// to bound an interrupts-off section when the ring is dead.
#define ADC_SNAP_SPIN_MAX  4000u

// In SRAM, and the loop touches only peripheral registers and locals: no flash
// fetch, no call, nothing that can stall between the readings except what the
// bracket itself measures. The EVENT bracketed is a transfer ISSUE (WRITE_ADDR
// advancing), not a completed write (review round 4). The ordering argument:
//   - t_prev is read BEFORE an index read that still saw no change, so the issue
//     came after t_prev -- on EVERY pass, the first included (independent review
//     2026-10-15: the first pass used to lean on the synchronising read, which
//     came before t_prev, so a second issue between the two -- DREQ credits can
//     be serviced back to back -- was accepted with its instant outside the
//     bracket);
//   - t_after is read AFTER the index read that saw the change, so the issue
//     came before t_after.
// Volatile accesses to strongly-ordered peripheral space are issued in program
// order on the M33.
bool __not_in_flash_func(adc_ring_snapshot)(adc_ring_snap_t *s) {
    if (!s || !s_ring_on || s_ring_dma < 0) return false;
    volatile uint32_t *const wa  = (volatile uint32_t *)&dma_hw->ch[s_ring_dma].write_addr;
    volatile uint32_t *const cvr = (volatile uint32_t *)&systick_hw->cvr;
    const uint32_t base = (uint32_t)(uintptr_t)s_ring;

    // Synchronise first: let one change go by, then bracket the NEXT. The change
    // measured is then always caught in a steady pass of this loop, at least one
    // sample period after entry, never in the first pass -- where the bracket
    // would also span the function's entry and any instruction fetch the
    // flash-resident caller left outstanding. Board 1, 2026-10-12 (`adc ringtest`):
    // first-pass brackets of 60-226 cycles against 15 in steady state.
    uint32_t a0 = *wa;
    uint32_t k = 0;
    for (; k < ADC_SNAP_SPIN_MAX; k++) {
        const uint32_t a = *wa;
        if (a != a0) { a0 = a; break; }
    }
    if (k == ADC_SNAP_SPIN_MAX) return false;

    // Establish the first lower bound: a timestamp, then an index read that still
    // sees a0. If the index moved in between, adopt it and take both again.
    uint32_t t_prev = 0u;
    for (k = 0; ; k++) {
        if (k == ADC_SNAP_SPIN_MAX) return false;
        t_prev = *cvr;
        const uint32_t a = *wa;
        if (a == a0) break;
        a0 = a;
    }

    for (k = 0; k < ADC_SNAP_SPIN_MAX; k++) {
        const uint32_t t = *cvr;
        const uint32_t a = *wa;
        if (a != a0) {
            const uint32_t t_after = *cvr;
            const size_t w_now = ((a - base) / sizeof(uint16_t)) & (ADC_RING_SAMPLES - 1u);
            // Update monotonic total sample counter atomically while IRQ-masked
            // so CAM_WAIT wraps (e.g. 10-20 ms + 28 ms watch) preserve exact sample delta.
            const size_t prev = s_ring_prev_w;
            const size_t delta = (w_now - prev) & (ADC_RING_SAMPLES - 1u);
            if (w_now < prev) s_ring_wrapped = true;
            s_ring_prev_w = w_now;
            s_ring_total_samples += (uint64_t)delta;

            s->tick_lo       = t_prev & 0x00FFFFFFu;
            s->bracket       = (t_prev - t_after) & 0x00FFFFFFu;
            s->w             = w_now;
            s->total_samples = s_ring_total_samples;
            s->gen           = s_ring_gen;
            s->t_us          = time_us_64();      // after the bracket: not part of it
            return true;
        }
        t_prev = t;
    }
    return false;
}

// F2 + F3 + V153-F1/F3/F4/F6: Hardware timer-alarm bounded BURST stop &
// supply recovery. Runs in alarm_pool_irq_handler from SRAM so even a 37-124 ms
// Core-0 foreground stall cannot overwrite s_ring[] AND cannot blind +5V_IN ch1
// monitoring beyond 32,000 us!
// Explicit frozen-record ownership (s_frozen_burst_held / s_frozen_burst_gen)
// is completely decoupled from s_idle_ring[] supply recovery, and every pre-stop
// alarm is bound to a unique monotonic token (s_pre_stop_token) + alarm ID so
// obsolete alarms retired on mode change can never hijack a newer mode.
static alarm_id_t        s_burst_stop_alarm     = -1;
static volatile bool     s_burst_pre_stop_armed = false;
static volatile bool     s_burst_stop_accepting = false;
static volatile uint32_t s_pre_stop_token       = 0u;
static volatile uint32_t s_burst_pre_stop_tok   = 0u;
static volatile bool     s_frozen_burst_held    = false;
static volatile uint32_t s_frozen_burst_gen     = 0u;
static volatile bool     s_burst_hw_stopped     = false;
static volatile bool     s_burst_hw_dma_failed  = false;
static volatile uint32_t s_burst_hw_arm_gen     = 0u;
static volatile uint32_t s_burst_hw_stop_gen    = 0u;
static volatile uint32_t s_burst_hw_stop_cs     = 0u;
static volatile uint64_t s_burst_hw_stop_us     = 0u;
static volatile uint64_t s_burst_hw_stop_t0_us  = 0u;
static volatile uint32_t s_burst_hw_stop_fcs    = 0u;
static volatile uint32_t s_burst_hw_stop_flags  = 0u;
static volatile size_t   s_burst_hw_stop_w      = 0u;
static volatile uint64_t s_burst_hw_stop_total  = 0u;
static volatile bool     s_burst_hw_stop_wrap   = false;
static volatile bool     s_burst_hw_snap_ok     = false;
static adc_ring_snap_t   s_burst_hw_snap;
static alarm_id_t        s_burst_en_alarm       = -1;
static volatile bool     s_burst_en_snap_done   = false;
static volatile uint32_t s_burst_en_snap_gen    = 0u;
static adc_ring_snap_t   s_burst_en_snap;

// V153-F4: Atomically cancel and retire any pending BURST / pre-stop alarm.
// Caller MUST hold save_and_disable_interrupts().
static inline void adc_retire_stop_alarm_locked(void) {
    const alarm_id_t aid = s_burst_stop_alarm;
    s_burst_stop_alarm     = -1;
    s_burst_pre_stop_armed = false;
    s_burst_stop_accepting = false;
    s_pre_stop_token       = s_pre_stop_token + 1u;
    if (aid >= 0) (void)cancel_alarm(aid);
}

static int64_t __not_in_flash_func(adc_burst_stop_cb)(alarm_id_t id, void *user_data) {
    // F4: user_data != NULL => non-blocking start-of-burst anchor snapshot in SRAM ISR.
    if (user_data != NULL) {
        if (!s_ring_on || s_mode != ADC_MODE_BURST || s_ring_gen != s_burst_en_snap_gen) {
            return 0;
        }
        adc_ring_snap_t snap;
        if (adc_ring_snapshot(&snap)) {
            s_burst_en_snap = snap;
            __dmb();
            s_burst_en_snap_done = true;
        }
        return 0;
    }

    // V153-F4: Reject any obsolete/retired alarm whose ID no longer matches the
    // active s_burst_stop_alarm (unless firing synchronously inside add_alarm_at).
    if (!s_burst_stop_accepting && id != s_burst_stop_alarm) {
        return 0;
    }

    // V151-F2 + V153-F3/F4: Pre-BURST / cancel supply-recovery alarm armed
    // BEFORE adc_run(false) stopped the prior ch1 stream (or converted in place
    // from an active BURST stop alarm on cancel). Generation-bound via
    // s_burst_pre_stop_tok == s_pre_stop_token so an obsolete alarm retired on a
    // newer mode change is a guaranteed no-op!
    if (s_burst_pre_stop_armed) {
        if (s_burst_pre_stop_tok != s_pre_stop_token) {
            return 0;
        }
        s_burst_pre_stop_armed = false;
        s_burst_stop_accepting = false;
        s_burst_stop_alarm     = -1;
        s_pre_stop_token       = s_pre_stop_token + 1u;
        adc_run(false);

        uint32_t hw_flags = 0u;
        for (uint32_t k = 0u; k < 64u && (adc_hw->cs & ADC_CS_READY_BITS) == 0u; k++) {
            __nop();
        }
        if ((adc_hw->cs & ADC_CS_READY_BITS) == 0u) hw_flags |= ADC_FREEZE_NOT_READY;
        for (uint32_t k = 0u; k < 64u && ((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u; k++) {
            __nop();
        }
        if (((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u) hw_flags |= ADC_FREEZE_NOT_DRAINED;

        bool dma_ok = false;
        bool dma_err = false;
        if (s_ring_dma >= 0) {
            const uint ch = (uint)s_ring_dma;
            dma_channel_hw_t *hw = &dma_hw->ch[ch];
            const uint32_t wc = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
            uint32_t ctrl = hw->al1_ctrl;
            ctrl &= ~(wc | DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS);
            ctrl |= (ch << DMA_CH0_CTRL_TRIG_CHAIN_TO_LSB) & DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS;
            hw->al1_ctrl = ctrl;
            dma_hw_abort_trigger(ch);
            for (uint32_t k = 0u; k < 256u; k++) {
                if (dma_hw_abort_done(ch)) {
                    dma_ok = true;
                    break;
                }
            }
            dma_err = ((hw->ctrl_trig & wc) != 0u);
        }
        if (!dma_ok) hw_flags |= ADC_FREEZE_STOP_FAILED;
        if (dma_err) hw_flags |= ADC_FREEZE_DMA_ERROR;
        const uint32_t fcs = adc_hw->fcs;
        if (((fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u) hw_flags |= ADC_FREEZE_NOT_DRAINED;

        s_nb_stop_active      = false;
        s_nb_stop_gen         = s_nb_stop_gen + 1u;
        s_nb_stop_ready       = false;
        s_burst_hw_snap_ok    = false;
        s_burst_hw_stop_cs    = adc_hw->cs;
        s_burst_hw_stop_us    = time_us_64();
        s_burst_hw_stop_fcs   = fcs;
        s_burst_hw_stop_flags = hw_flags;
        s_burst_hw_stop_gen   = s_ring_gen;
        s_burst_hw_dma_failed = (!dma_ok || dma_err);

        // V151-F1: Rearm s_idle_ring[] ONLY when READY==1, FIFO empty, and DMA clean!
        const bool handoff_safe = dma_ok && !dma_err && s_ring_dma >= 0 &&
                                  (hw_flags & (ADC_FREEZE_NOT_READY | ADC_FREEZE_NOT_DRAINED)) == 0u;
        if (handoff_safe) {
            const uint idle_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                                   (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
            adc_select_input(ADC_CH_5VIN);
            adc_set_round_robin(idle_mask);
            adc_fifo_setup(true, true, 1, true, false);
            fifo_clear_sticky();

            const uint ch = (uint)s_ring_dma;
            dma_hw_clear_errors_inline(ch);
            dma_channel_config c = dma_channel_get_default_config(ch);
            channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
            channel_config_set_read_increment(&c, false);
            channel_config_set_write_increment(&c, true);
            channel_config_set_ring(&c, true, 11u); // 2048 B = 1024 uint16_t
            channel_config_set_dreq(&c, DREQ_ADC);
            dma_channel_set_config(ch, &c, false);
            dma_channel_set_read_addr(ch, &adc_hw->fifo, false);
            dma_channel_set_write_addr(ch, s_idle_ring, false);
            dma_channel_set_trans_count(ch, dma_encode_endless_transfer_count(), true);

            const uint64_t t_hand = time_us_64();
            s_ring_mask           = idle_mask;
            s_ring_nch            = 4u;
            s_active_base         = s_idle_ring;
            s_active_samples      = ADC_IDLE_RING_SAMPLES;
            s_active_mask         = ADC_IDLE_RING_SAMPLES - 1u;
            s_active_prev_w       = 0u;
            s_active_total_w      = 0u;
            s_active_start_us        = t_hand;
            s_active_last_us         = t_hand;
            s_active_ch1_retired     = 0u;
            s_active_ch1_last_us     = 0u;
            s_active_prev_obs_us     = t_hand;
            s_active_gap_unconfirmed = false;
            s_active_gen             = s_active_gen + 1u;
            s_idle_handoff_active  = true;
            s_mode                 = ADC_MODE_IDLE;
            s_ring_on              = true;
            s_ch1_loss_deadline_us = 0u;
            adc_run(true);
        } else {
            s_ring_dma_unsafe        = true;
            s_active_base            = NULL;
            s_active_samples         = 0u;
            s_active_mask            = 0u;
            s_active_prev_w          = 0u;
            s_active_total_w         = 0u;
            s_active_start_us        = 0u;
            s_active_last_us         = 0u;
            s_active_ch1_retired     = 0u;
            s_active_ch1_last_us     = 0u;
            s_active_prev_obs_us     = 0u;
            s_active_gap_unconfirmed = false;
            s_active_gen             = s_active_gen + 1u;
            s_idle_handoff_active  = false;
            s_ring_on              = false;
            s_mode                 = ADC_MODE_OFF;
            s_ch1_loss_deadline_us = 0u;
        }
        __dmb();
        s_burst_hw_stopped = true;
        return 0;
    }

    if (!s_ring_on || s_mode != ADC_MODE_BURST || s_burst_hw_stopped ||
        s_ring_gen != s_burst_hw_arm_gen) {
        return 0;
    }
    adc_ring_snap_t snap;
    const bool     ok  = adc_ring_snapshot(&snap);
    const uint32_t cs  = adc_hw->cs;
    const uint64_t now = time_us_64();
    adc_run(false);

    // F3: Record ALL freeze proof outcomes explicitly (NO silent fallthrough on
    // READY or FIFO exhaustion!).
    uint32_t hw_flags = 0u;
    if ((cs & ADC_CS_START_MANY_BITS) == 0u || (cs & ADC_CS_EN_BITS) == 0u) {
        hw_flags |= ADC_FREEZE_NOT_RUNNING;
    }

    // Bounded wait for last in-flight conversion & FIFO flush (NO unbounded loop!).
    for (uint32_t k = 0u; k < 64u && (adc_hw->cs & ADC_CS_READY_BITS) == 0u; k++) {
        __nop();
    }
    if ((adc_hw->cs & ADC_CS_READY_BITS) == 0u) {
        hw_flags |= ADC_FREEZE_NOT_READY;
    }
    for (uint32_t k = 0u; k < 64u && ((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u; k++) {
        __nop();
    }
    if (((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u) {
        hw_flags |= ADC_FREEZE_NOT_DRAINED;
    }

    // Inline SRAM-resident RP2350-E5 DMA stop (no flash call, strictly bounded!).
    bool dma_ok = true;
    bool dma_err = false;
    if (s_ring_dma >= 0) {
        const uint ch = (uint)s_ring_dma;
        dma_channel_hw_t *hw = &dma_hw->ch[ch];
        const uint32_t wc = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
        uint32_t ctrl = hw->al1_ctrl;
        ctrl &= ~(wc | DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS);
        ctrl |= (ch << DMA_CH0_CTRL_TRIG_CHAIN_TO_LSB) & DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS;
        hw->al1_ctrl = ctrl;
        dma_hw_abort_trigger(ch);
        dma_ok = false;
        for (uint32_t k = 0u; k < 256u; k++) {
            if (dma_hw_abort_done(ch)) {
                dma_ok = true;
                break;
            }
        }
        const uint32_t after = hw->ctrl_trig;
        dma_err = ((after & wc) != 0u);
    } else {
        dma_ok = false;
    }
    if (!dma_ok) hw_flags |= ADC_FREEZE_STOP_FAILED;
    if (dma_err) hw_flags |= ADC_FREEZE_DMA_ERROR;

    const uint32_t fcs = adc_hw->fcs;
    if (fcs & ADC_FCS_OVER_BITS)  hw_flags |= ADC_FREEZE_FIFO_OVER;
    if (fcs & ADC_FCS_UNDER_BITS) hw_flags |= ADC_FREEZE_FIFO_UNDER;
    if (((fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u) {
        hw_flags |= ADC_FREEZE_NOT_DRAINED;
    }

    const size_t   w   = (s_ring_dma >= 0)
                       ? (((dma_hw->ch[s_ring_dma].write_addr - (uintptr_t)s_ring) / sizeof(uint16_t))
                          & (ADC_RING_SAMPLES - 1u))
                       : 0u;
    const size_t prev_w  = s_ring_prev_w;
    const size_t delta_w = (w - prev_w) & (ADC_RING_SAMPLES - 1u);
    if (w < prev_w) s_ring_wrapped = true;
    s_ring_prev_w = w;
    s_ring_total_samples += (uint64_t)delta_w;

    s_burst_hw_snap_ok    = ok;
    if (ok) s_burst_hw_snap = snap;
    s_burst_hw_stop_cs    = cs;
    s_burst_hw_stop_us    = now;
    s_burst_hw_stop_t0_us = s_ring_t0_us;
    s_burst_hw_stop_fcs   = fcs;
    s_burst_hw_stop_flags = hw_flags;
    s_burst_hw_stop_w     = w;
    s_burst_hw_stop_total = s_ring_total_samples;
    s_burst_hw_stop_wrap  = s_ring_wrapped;
    s_burst_hw_stop_gen    = s_ring_gen;
    s_frozen_burst_gen     = s_ring_gen;
    s_frozen_burst_held    = true;
    s_burst_hw_dma_failed  = (!dma_ok || dma_err);
    s_burst_stop_alarm     = -1;
    s_burst_stop_accepting = false;
    s_pre_stop_token       = s_pre_stop_token + 1u;
    s_nb_stop_active       = false;
    s_nb_stop_gen          = s_nb_stop_gen + 1u;
    s_nb_stop_ready        = false;

    // V151-F1 + V150-F3 + F8: Hand off ADC + DMA to dedicated 2 KiB s_idle_ring[]
    // in 4-ch {5V_IN, TIA, DETECT, MIC} ONLY when READY==1, FIFO is completely
    // drained, and DMA stopped without error! If NOT_READY or NOT_DRAINED
    // occurred, an ADC0 conversion may still be in flight and would shift the
    // 4-ch round-robin phase so mic reads as ch1 -> MUST quarantine (STALLED)!
    const bool handoff_safe = dma_ok && !dma_err && s_ring_dma >= 0 &&
                              (hw_flags & (ADC_FREEZE_NOT_READY | ADC_FREEZE_NOT_DRAINED)) == 0u;
    if (handoff_safe) {
        const uint idle_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                               (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
        adc_select_input(ADC_CH_5VIN);
        adc_set_round_robin(idle_mask);
        adc_fifo_setup(true, true, 1, true, false);
        fifo_clear_sticky();

        const uint ch = (uint)s_ring_dma;
        dma_hw_clear_errors_inline(ch);
        dma_channel_config c = dma_channel_get_default_config(ch);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
        channel_config_set_read_increment(&c, false);
        channel_config_set_write_increment(&c, true);
        channel_config_set_ring(&c, true, 11u); // 2048 B = 1024 uint16_t
        channel_config_set_dreq(&c, DREQ_ADC);
        dma_channel_set_config(ch, &c, false);
        dma_channel_set_read_addr(ch, &adc_hw->fifo, false);
        dma_channel_set_write_addr(ch, s_idle_ring, false);
        dma_channel_set_trans_count(ch, dma_encode_endless_transfer_count(), true);

        const uint64_t t_hand = time_us_64();
        s_ring_mask           = idle_mask;
        s_ring_nch            = 4u;
        s_active_base         = s_idle_ring;
        s_active_samples      = ADC_IDLE_RING_SAMPLES;
        s_active_mask         = ADC_IDLE_RING_SAMPLES - 1u;
        s_active_prev_w       = 0u;
        s_active_total_w      = 0u;
        s_active_start_us        = t_hand;
        s_active_last_us         = t_hand;
        s_active_ch1_retired     = 0u;
        s_active_ch1_last_us     = 0u;
        s_active_prev_obs_us     = t_hand;
        s_active_gap_unconfirmed = false;
        s_active_gen             = s_active_gen + 1u;
        s_idle_handoff_active  = true;
        s_mode                 = ADC_MODE_IDLE;
        s_ring_on              = true;
        s_ch1_loss_deadline_us = 0u;
        adc_run(true);
    } else {
        s_ring_dma_unsafe        = true;
        s_active_base            = NULL;
        s_active_samples         = 0u;
        s_active_mask            = 0u;
        s_active_prev_w          = 0u;
        s_active_total_w         = 0u;
        s_active_start_us        = 0u;
        s_active_last_us         = 0u;
        s_active_ch1_retired     = 0u;
        s_active_ch1_last_us     = 0u;
        s_active_prev_obs_us     = 0u;
        s_active_gap_unconfirmed = false;
        s_active_gen             = s_active_gen + 1u;
        s_idle_handoff_active  = false;
        s_ring_on              = false;
        s_mode                 = ADC_MODE_OFF;
        s_ch1_loss_deadline_us = 0u;
    }

    __dmb();
    s_burst_hw_stopped = true;
    return 0;
}

void adc_ring_cancel_burst_stop(void) {
    const uint32_t irq = save_and_disable_interrupts();
    const alarm_id_t en_aid = s_burst_en_alarm;
    adc_retire_stop_alarm_locked();
    s_burst_en_alarm       = -1;
    s_burst_en_snap_done   = false;
    s_burst_en_snap_gen    = 0u;
    s_frozen_burst_held    = false;
    s_frozen_burst_gen     = 0u;
    s_burst_hw_stopped     = false;
    s_burst_hw_dma_failed  = false;
    s_burst_hw_stop_flags  = 0u;
    s_burst_hw_snap_ok     = false;
    s_burst_hw_arm_gen     = 0u;
    s_burst_hw_stop_gen    = 0u;
    if (en_aid >= 0) (void)cancel_alarm(en_aid);
    restore_interrupts(irq);
}

// V153-F1/F3/F6 + V155-F4: Atomically release any frozen BURST ownership in
// s_ring[] AND redirect any live BURST stop alarm into a pre-stop recovery
// alarm (`s_burst_pre_stop_armed = true`) inside ONE IRQ-masked critical
// section! Even if the due alarm fires immediately upon unmasking, it takes
// the recovery branch (resumes s_idle_ring[] with s_frozen_burst_held=false)
// and can NEVER re-assert frozen ownership for a discarded shot!
void adc_ring_release_frozen_burst(void) {
    const uint32_t irq = save_and_disable_interrupts();
    const alarm_id_t en_aid = s_burst_en_alarm;
    s_burst_en_alarm     = -1;
    s_burst_en_snap_done = false;
    s_burst_en_snap_gen  = 0u;
    s_frozen_burst_held  = false;
    s_frozen_burst_gen   = 0u;
    s_nb_stop_ready      = false;
    if (s_burst_stop_alarm >= 0 && !s_burst_hw_stopped) {
        s_burst_pre_stop_armed = true;
        s_burst_pre_stop_tok   = s_pre_stop_token;
        s_burst_hw_arm_gen     = 0u;
    }
    if (s_burst_hw_stopped) {
        s_burst_hw_stopped    = false;
        s_burst_hw_snap_ok    = false;
        s_burst_hw_dma_failed = false;
    }
    if (en_aid >= 0) (void)cancel_alarm(en_aid);
    restore_interrupts(irq);
}

static bool active_ring_newest_of(const adc_active_ring_t *r, uint chan, size_t *out);

adc_supply_health_t adc_ring_supply_health(void) {
    // V154-F1 + V155-F1 + V156-F1 + V157-N1 + V158-F3: Non-blocking hardware +
    // recent retired-ch1 progress + validity proof safe inside the final
    // IRQ-masked Phase B enable bracket:
    //   1. Active coherent 4-ch supply ring (IDLE/ARMED, START_MANY=1, not unsafe)
    //   2. DMA channel enabled & busy with zero READ/WRITE/AHB errors and zero
    //      ADC FCS overflow/underflow
    //   3. No unrecovered ADC_5VIN_STALLED OR ADC_5VIN_INVALID observation
    //   4. Recent retired ch1 DMA progress in this generation (total_w > 8-word
    //      RP2350 DMA write queue AND last newly retired ch1 timestamp strictly
    //      within V5IN_FRESH_TIMEOUT_US = 3,000 us) AND newest retired ch1
    //      sample has no 0x8000 conversion-error bit set!
    //   5. If an observation gap >= 3,000 us just occurred (r.gap_unconfirmed),
    //      returns ADC_SUPPLY_NEEDS_CONFIRM rather than ADC_SUPPLY_HEALTHY so
    //      TAIL_WAIT can stay parked for one more tick (~10 us) to confirm a
    //      healthy moving writer while NEVER enabling SM0 on a stalled writer!
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return ADC_SUPPLY_UNHEALTHY;

    const uint32_t irq = save_and_disable_interrupts();
    adc_supply_health_t st = ADC_SUPPLY_HEALTHY;
    const bool ok = !s_ring_dma_unsafe && !s_capture_dma_unsafe && !s_mode_busy &&
                    !s_supply_stalled_latched && s_ring_dma >= 0 &&
                    s_ring_on && ((adc_hw->cs & ADC_CS_START_MANY_BITS) != 0u) &&
                    s_mode != ADC_MODE_BURST && s_mode != ADC_MODE_OFF &&
                    (((r.mask_ch >> ADC_CH_5VIN) & 1u) != 0u) &&
                    (r.gen == s_active_gen);
    if (!ok) {
        st = ADC_SUPPLY_UNHEALTHY;
    } else {
        const uint32_t fcs  = adc_hw->fcs;
        const uint32_t ctrl = dma_hw->ch[s_ring_dma].ctrl_trig;
        const uint32_t dma_err_bits = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS |
                                      DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS |
                                      DMA_CH0_CTRL_TRIG_AHB_ERROR_BITS;
        const uint64_t now_chk = time_us_64();
        size_t ch1_idx = 0u;
        if ((fcs & (ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS)) != 0u ||
            (ctrl & dma_err_bits) != 0u ||
            (ctrl & DMA_CH0_CTRL_TRIG_EN_BITS) == 0u ||
            (ctrl & DMA_CH0_CTRL_TRIG_BUSY_BITS) == 0u ||
            r.total_w <= (uint64_t)ADC_RING_INFLIGHT_WORDS ||
            r.last_us == 0u ||
            now_chk < r.last_us ||
            (now_chk - r.last_us) >= (uint64_t)V5IN_FRESH_TIMEOUT_US ||
            !active_ring_newest_of(&r, ADC_CH_5VIN, &ch1_idx) ||
            (r.base[ch1_idx] & 0x8000u) != 0u) {
            st = ADC_SUPPLY_UNHEALTHY;
        } else if (r.gap_unconfirmed) {
            st = ADC_SUPPLY_NEEDS_CONFIRM;
        }
    }
    restore_interrupts(irq);
    return st;
}

bool adc_ring_supply_healthy(void) {
    return adc_ring_supply_health() == ADC_SUPPLY_HEALTHY;
}

bool adc_ring_dma_is_unsafe(void) {
    return s_ring_dma_unsafe || s_capture_dma_unsafe;
}

bool adc_ring_on_idle_handoff(void) {
    return s_idle_handoff_active;
}

bool adc_ring_request_en_snap(void) {
    const uint32_t irq = save_and_disable_interrupts();
    if (!s_ring_on || s_mode != ADC_MODE_BURST) {
        restore_interrupts(irq);
        return false;
    }
    if (s_burst_en_alarm >= 0) {
        (void)cancel_alarm(s_burst_en_alarm);
        s_burst_en_alarm = -1;
    }
    s_burst_en_snap_done = false;
    s_burst_en_snap_gen  = s_ring_gen;
    const alarm_id_t aid = alarm_pool_add_alarm_at(
        alarm_pool_get_default(), from_us_since_boot(time_us_64() + 1u),
        adc_burst_stop_cb, (void *)1, true);
    if (aid >= 0) s_burst_en_alarm = aid;
    restore_interrupts(irq);
    return aid >= 0;
}

bool adc_ring_en_snap_ready(adc_ring_snap_t *snap_out) {
    const uint32_t irq = save_and_disable_interrupts();
    const bool ready = s_burst_en_snap_done && (s_burst_en_snap_gen == s_ring_gen);
    if (ready && snap_out) *snap_out = s_burst_en_snap;
    restore_interrupts(irq);
    return ready;
}

bool adc_ring_arm_burst_stop(uint64_t stop_at_us) {
    adc_ring_cancel_burst_stop();
    if (!s_ring_on || s_mode != ADC_MODE_BURST) return false;
    const uint32_t irq = save_and_disable_interrupts();
    uint64_t eff = stop_at_us;
    if (s_ch1_loss_deadline_us != 0u && s_ch1_loss_deadline_us < eff) {
        eff = s_ch1_loss_deadline_us;
    } else if (s_ch1_loss_deadline_us == 0u) {
        s_ch1_loss_deadline_us = eff;
    }
    s_burst_pre_stop_armed = false;
    s_burst_stop_accepting = true;
    s_burst_hw_stopped     = false;
    s_burst_hw_dma_failed  = false;
    s_burst_hw_stop_flags  = 0u;
    s_burst_hw_snap_ok     = false;
    s_burst_hw_arm_gen     = s_ring_gen;
    const alarm_id_t aid = alarm_pool_add_alarm_at(
        alarm_pool_get_default(), from_us_since_boot(eff),
        adc_burst_stop_cb, NULL, true);
    s_burst_stop_accepting = false;
    if (aid >= 0 && !s_burst_hw_stopped) s_burst_stop_alarm = aid;
    restore_interrupts(irq);
    return aid >= 0;
}

// V151-F2 + V153-F3/F4: Arm generation-bound <= 31,500 us supply-recovery alarm
// BEFORE adc_run(false) stops the prior ch1 stream! Preserves any tighter
// existing s_ch1_loss_deadline_us and allocates BEFORE cancelling any old alarm.
bool adc_ring_arm_pre_burst_stop(uint64_t stop_at_us) {
    const uint32_t irq = save_and_disable_interrupts();
    uint64_t eff = stop_at_us;
    if (s_ch1_loss_deadline_us != 0u && s_ch1_loss_deadline_us < eff) {
        eff = s_ch1_loss_deadline_us;
    } else if (s_ch1_loss_deadline_us == 0u) {
        s_ch1_loss_deadline_us = eff;
    }

    const alarm_id_t old_aid        = s_burst_stop_alarm;
    const bool       old_pre        = s_burst_pre_stop_armed;
    const uint32_t   old_pre_tok    = s_burst_pre_stop_tok;
    const uint32_t   old_global_tok = s_pre_stop_token;

    // If an active pre-stop recovery alarm is ALREADY armed for <= eff, keep it!
    if (old_aid >= 0 && old_pre && !s_burst_hw_stopped &&
        s_ch1_loss_deadline_us != 0u && s_ch1_loss_deadline_us <= stop_at_us) {
        restore_interrupts(irq);
        return true;
    }

    const uint32_t new_tok = s_pre_stop_token + 1u;
    s_pre_stop_token       = new_tok;
    s_burst_pre_stop_tok   = new_tok;
    s_burst_pre_stop_armed = true;
    s_burst_stop_accepting = true;
    s_burst_hw_stopped     = false;
    s_burst_hw_dma_failed  = false;
    s_burst_hw_stop_flags  = 0u;
    s_burst_hw_snap_ok     = false;
    s_burst_hw_arm_gen     = 0u;
    const alarm_id_t aid = alarm_pool_add_alarm_at(
        alarm_pool_get_default(), from_us_since_boot(eff),
        adc_burst_stop_cb, NULL, true);
    s_burst_stop_accepting = false;
    if (aid < 0) {
        // Allocation failed: restore any existing active alarm intact!
        s_pre_stop_token       = old_global_tok;
        s_burst_pre_stop_tok   = old_pre_tok;
        s_burst_pre_stop_armed = old_pre;
        s_burst_stop_alarm     = old_aid;
        if (old_aid < 0) s_ch1_loss_deadline_us = 0u;
        restore_interrupts(irq);
        return (old_aid >= 0);
    }
    if (old_aid >= 0 && old_aid != aid) {
        (void)cancel_alarm(old_aid);
    }
    if (!s_burst_hw_stopped) {
        s_burst_stop_alarm = aid;
    } else if (aid >= 0) {
        (void)cancel_alarm(aid);
        s_burst_stop_alarm = -1;
    }
    const bool ok = !s_burst_hw_stopped;
    restore_interrupts(irq);
    return ok;
}

// V153-F3: Preserve an already-armed BURST/pre-stop alarm IN PLACE (zero cancel,
// zero allocation, exact original <= 31,500 us deadline from first ch1 loss!)
// when cancelling/aborting a BURST or pending-stop transition!
static bool adc_ring_convert_stop_to_recovery(void) {
    const uint32_t irq = save_and_disable_interrupts();
    if (s_burst_stop_alarm >= 0 && !s_burst_hw_stopped) {
        s_burst_pre_stop_armed = true;
        s_burst_pre_stop_tok   = s_pre_stop_token;
        restore_interrupts(irq);
        return true;
    }
    restore_interrupts(irq);
    return adc_ring_arm_pre_burst_stop(time_us_64() + (uint64_t)ADC_PRE_STOP_RECOVERY_US);
}

// V151-F2 + V152-F3: Atomically promote the already-armed pre-BURST recovery
// alarm to protect the newly entered ADC_MODE_BURST generation (or confirm it
// was already bound atomically inside adc_engine_start_burst_nb()).
bool adc_ring_bind_burst_stop_gen(void) {
    const uint32_t irq = save_and_disable_interrupts();
    if (s_burst_hw_stopped || s_burst_stop_alarm < 0 ||
        !s_ring_on || s_mode != ADC_MODE_BURST) {
        restore_interrupts(irq);
        return false;
    }
    if (s_burst_pre_stop_armed) {
        s_burst_hw_arm_gen     = s_ring_gen;
        s_burst_pre_stop_armed = false;
        restore_interrupts(irq);
        return true;
    }
    const bool already_bound = (s_burst_hw_arm_gen == s_ring_gen);
    restore_interrupts(irq);
    return already_bound;
}

// F2 + V153-F3/F4: Atomic generation-checked burst-stop retargeting. Allocates
// the replacement alarm BEFORE cancelling the existing active alarm, never
// extends past s_ch1_loss_deadline_us, and handles concurrent firing of old_aid
// cleanly without losing the frozen BURST record!
adc_retarget_t adc_ring_retarget_burst_stop(uint32_t gen, uint64_t new_stop_at_us) {
    const uint32_t irq = save_and_disable_interrupts();
    // V155-N1: Exact held-versus-current conditional matching adc_ring_burst_stopped().
    const bool stop_match0 = s_frozen_burst_held
                           ? (s_frozen_burst_gen == gen && s_burst_hw_stop_gen == s_frozen_burst_gen)
                           : (s_burst_hw_stop_gen == gen);
    if (s_burst_hw_stopped && stop_match0) {
        restore_interrupts(irq);
        return ADC_RETARGET_ALREADY_STOPPED;
    }
    if (!s_ring_on || s_mode != ADC_MODE_BURST || s_ring_gen != gen) {
        restore_interrupts(irq);
        return ADC_RETARGET_FAILED;
    }
    uint64_t eff = new_stop_at_us;
    if (s_ch1_loss_deadline_us != 0u && eff > s_ch1_loss_deadline_us) {
        eff = s_ch1_loss_deadline_us;
    }
    const alarm_id_t old_aid = s_burst_stop_alarm;
    s_burst_hw_arm_gen     = gen;
    s_burst_stop_accepting = true;
    const alarm_id_t new_aid = alarm_pool_add_alarm_at(
        alarm_pool_get_default(), from_us_since_boot(eff),
        adc_burst_stop_cb, NULL, true);
    if (new_aid < 0) {
        s_burst_stop_accepting = false;
        const bool stop_match_err = s_frozen_burst_held
                                  ? (s_frozen_burst_gen == gen && s_burst_hw_stop_gen == s_frozen_burst_gen)
                                  : (s_burst_hw_stop_gen == gen);
        if (s_burst_hw_stopped && stop_match_err) {
            restore_interrupts(irq);
            return ADC_RETARGET_ALREADY_STOPPED;
        }
        // Existing alarm old_aid was NEVER cancelled: preserve it intact!
        const adc_retarget_t res = (old_aid >= 0) ? ADC_RETARGET_KEPT_OLD : ADC_RETARGET_FAILED;
        restore_interrupts(irq);
        return res;
    }
    // Cancel old_aid BEFORE replacing s_burst_stop_alarm so if old_aid fires
    // synchronously during cancel_alarm(), id == s_burst_stop_alarm still holds!
    if (old_aid >= 0 && old_aid != new_aid) {
        (void)cancel_alarm(old_aid);
    }
    s_burst_stop_accepting = false;
    const bool stop_match_now = s_frozen_burst_held
                              ? (s_frozen_burst_gen == gen && s_burst_hw_stop_gen == s_frozen_burst_gen)
                              : (s_burst_hw_stop_gen == gen);
    const bool now_stopped = s_burst_hw_stopped && stop_match_now;
    if (now_stopped) {
        if (new_aid >= 0) (void)cancel_alarm(new_aid);
        s_burst_stop_alarm = -1;
    } else {
        s_burst_stop_alarm = new_aid;
    }
    restore_interrupts(irq);
    return now_stopped ? ADC_RETARGET_ALREADY_STOPPED : ADC_RETARGET_ARMED;
}

bool adc_ring_burst_stopped(adc_ring_snap_t *snap_out) {
    const uint32_t irq = save_and_disable_interrupts();
    // V154-N1: Actively enforce s_frozen_burst_gen match when a frozen BURST
    // capture is held in s_ring[].
    const bool gen_ok  = s_frozen_burst_held
                       ? (s_burst_hw_stop_gen == s_frozen_burst_gen)
                       : (s_burst_hw_stop_gen == s_ring_gen);
    const bool stopped = s_burst_hw_stopped && gen_ok;
    const bool ok      = stopped && s_burst_hw_snap_ok;
    if (ok && snap_out) *snap_out = s_burst_hw_snap;
    restore_interrupts(irq);
    return stopped;
}

bool adc_ring_burst_stop_armed_for(uint32_t gen) {
    const uint32_t irq = save_and_disable_interrupts();
    const bool armed = (s_burst_stop_alarm >= 0) &&
                       (s_burst_hw_arm_gen == gen) &&
                       !s_burst_hw_stopped &&
                       s_ring_on && (s_mode == ADC_MODE_BURST) &&
                       (s_ring_gen == gen);
    restore_interrupts(irq);
    return armed;
}

uint64_t adc_ring_total_samples(void) {
    const uint32_t irq = save_and_disable_interrupts();
    const bool gen_ok = s_frozen_burst_held
                      ? (s_burst_hw_stop_gen == s_frozen_burst_gen)
                      : (s_burst_hw_stop_gen == s_ring_gen);
    if (s_burst_hw_stopped && gen_ok) {
        const uint64_t t = s_burst_hw_stop_total;
        restore_interrupts(irq);
        return t;
    }
    if (s_ring_on && s_ring_dma >= 0 && !s_idle_handoff_active) {
        const size_t w = ring_write_index();
        const size_t prev = s_ring_prev_w;
        const size_t delta = (w - prev) & (ADC_RING_SAMPLES - 1u);
        if (w < prev) s_ring_wrapped = true;
        s_ring_prev_w = w;
        s_ring_total_samples += (uint64_t)delta;
    }
    const uint64_t total = s_ring_total_samples;
    restore_interrupts(irq);
    return total;
}

uint32_t adc_cycles_per_sample(void) {
    uint32_t sys = clock_get_hz(clk_sys);
    return (sys % ADC_MAX_RATE_HZ) == 0u ? sys / ADC_MAX_RATE_HZ : 0u;
}

// Position of `chan` within an explicit ascending round-robin mask, or -1.
static int ring_slot_in_mask(uint mask, uint chan) {
    if (!((mask >> chan) & 1u)) return -1;
    int slot = 0;
    for (uint c = 0; c < chan; c++) if ((mask >> c) & 1u) slot++;
    return slot;
}

// F8 + V152-F4 + V153-F5: Newest RETIRED index belonging to `chan` inside an
// explicit active-ring snapshot. Starts at (w_now - (ADC_RING_INFLIGHT_WORDS + 1))
// so all 8 newest issued-but-potentially-in-flight slots (RP2350 DMA 8-entry
// transfer queue, datasheet §12.6.2/§12.6.4) are NEVER returned!
static bool active_ring_newest_of(const adc_active_ring_t *r, uint chan, size_t *out) {
    int slot = ring_slot_in_mask(r->mask_ch, chan);
    if (slot < 0 || r->samples <= (size_t)ADC_RING_INFLIGHT_WORDS) return false;
    size_t i = (r->w_now + r->samples - ((size_t)ADC_RING_INFLIGHT_WORDS + 1u)) & r->mask;
    for (uint k = 0; k < r->nch; k++) {
        if ((i % r->nch) == (size_t)slot) { *out = i; return true; }
        i = (i + r->samples - 1u) & r->mask;
    }
    return false;
}

// Newest ring index belonging to `chan` in main s_ring (called by
// adc_ring_freeze_copy() AFTER adc_run(false) has halted START_MANY).
static bool ring_newest_of(uint chan, size_t *out) {
    int slot = ring_slot_in_mask(s_ring_mask, chan);
    if (slot < 0 || s_ring_nch == 0u) return false;
    size_t i = (ring_write_index() + ADC_RING_SAMPLES - 1u) & (ADC_RING_SAMPLES - 1u);
    for (uint k = 0; k < s_ring_nch; k++) {
        if ((i % s_ring_nch) == (size_t)slot) { *out = i; return true; }
        i = (i + ADC_RING_SAMPLES - 1u) & (ADC_RING_SAMPLES - 1u);
    }
    return false;
}

// V151-F4 + V152-F4: Number of LANDED samples of `chan` in the active generation
// (strictly from observed DMA progress, excluding the newest issued slot w_now-1).
static size_t active_ring_valid_ch(const adc_active_ring_t *r, uint chan) {
    size_t newest;
    if (!active_ring_newest_of(r, chan, &newest) || r->nch == 0u) return 0u;
    const size_t   skip_raw = (r->w_now - newest) & r->mask;
    const uint64_t cap_raw  = (r->total_w >= (uint64_t)r->samples)
                            ? (uint64_t)r->samples : r->total_w;
    if (cap_raw < (uint64_t)skip_raw) return 0u;
    return (size_t)((cap_raw - (uint64_t)skip_raw) / (uint64_t)r->nch) + 1u;
}

uint32_t adc_ring_channel_rate_hz(void) {
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return 0u;
    return ADC_MAX_RATE_HZ / r.nch;
}

size_t adc_ring_depth(void) {
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return 0u;
    return r.valid_raw / r.nch;
}

bool adc_ring_view(uint chan, adc_ring_view_t *v) {
    if (!v || chan > 7) return false;
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return false;
    const size_t valid_ch = active_ring_valid_ch(&r, chan);
    if (valid_ch == 0u) return false;
    size_t newest;
    if (!active_ring_newest_of(&r, chan, &newest)) return false;
    v->base          = r.base;
    v->mask          = r.mask;
    v->newest        = newest;
    v->stride        = r.nch;
    v->rate_hz       = ADC_MAX_RATE_HZ / r.nch;
    v->w_at_snap     = r.w_now;
    v->gen           = r.gen;
    v->valid_samples = valid_ch;
    v->taken_us      = r.now_us;
    v->taken_total   = r.total_w;
    return true;
}

bool adc_ring_view_valid(const adc_ring_view_t *v, size_t oldest_k) {
    if (!v || v->valid_samples == 0u || oldest_k >= v->valid_samples) return false;
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return false;
    if (r.gen != v->gen || r.base != v->base || r.mask != v->mask || r.nch != v->stride) {
        return false;
    }
    if (r.now_us < v->taken_us) return false;
    // Raw distance from w_at_snap back to the oldest sample we touched
    // (including skip_raw >= 2 for the withheld newest issued slot).
    const uint64_t skip_raw = (uint64_t)((v->w_at_snap - v->newest) & v->mask);
    const uint64_t reached  = skip_raw + (uint64_t)oldest_k * (uint64_t)v->stride;
    // Modular, monotonic, AND conservative elapsed-time upper-bound advance so a
    // complete ring wrap (e.g. 2,048 us on 1,024-word s_idle_ring leaving
    // old_wr == new_wr) is ALWAYS detected and rejected (V151-F4 + V152-F4)!
    const uint64_t adv_mod  = (uint64_t)((r.w_now - v->w_at_snap) & r.mask);
    const uint64_t adv_mono = (r.total_w >= v->taken_total)
                            ? (r.total_w - v->taken_total) : (uint64_t)r.samples;
    const uint64_t dt_us    = r.now_us - v->taken_us;
    const uint64_t adv_time = (dt_us * (uint64_t)ADC_MAX_RATE_HZ) / 1000000ULL + 4ULL;
    uint64_t adv = adv_mono;
    if (adv_mod  > adv) adv = adv_mod;
    if (adv_time > adv) adv = adv_time;
    return (reached + adv) <= (uint64_t)r.samples;
}

bool adc_ring_avg(uint chan, uint n, uint16_t *out_code) {
    if (chan > 7 || n == 0) return false;
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return false;
    const size_t max_n = r.samples / r.nch;
    if (n > max_n) n = (uint)max_n;
    // V151-F4 + V152-F4: Refuse if fewer than `n` landed samples of `chan` have
    // been committed in the current generation (never average stale/in-flight!).
    if (active_ring_valid_ch(&r, chan) < (size_t)n) return false;
    size_t i_start;
    if (!active_ring_newest_of(&r, chan, &i_start)) return false;

    size_t i = i_start;
    uint32_t sum = 0;
    for (uint k = 0; k < n; k++) {
        sum += r.base[i] & 0x0FFFu;
        i = (i + r.samples - r.nch) & r.mask;
    }
    // F8 + V151-F4 + V152-F4: Refuse if active generation changed or lapped during read.
    adc_active_ring_t r_after;
    if (!active_ring_snapshot(&r_after) || r_after.gen != r.gen || r_after.now_us < r.now_us) {
        return false;
    }
    const uint64_t skip_raw = (uint64_t)((r.w_now - i_start) & r.mask);
    const uint64_t reached  = skip_raw + (uint64_t)(n - 1u) * (uint64_t)r.nch;
    const uint64_t dt_us    = r_after.now_us - r.now_us;
    const uint64_t adv_time = (dt_us * (uint64_t)ADC_MAX_RATE_HZ) / 1000000ULL;
    const uint64_t adv_mod  = (uint64_t)((r_after.w_now - r.w_now) & r.mask);
    const uint64_t adv      = (adv_time > adv_mod) ? adv_time : adv_mod;
    if (reached + adv > (uint64_t)r.samples) return false;
    if (out_code) *out_code = (uint16_t)(sum / n);
    return true;
}

size_t adc_ring_history(uint chan, uint16_t *dst, size_t n) {
    if (!dst || chan > 7 || n == 0) return 0;
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return 0;
    // V151-F4 + V152-F4: Clamp strictly to the landed valid prefix of `chan` in
    // this generation (returns 0 before first sample has landed!).
    const size_t valid_ch = active_ring_valid_ch(&r, chan);
    if (valid_ch == 0u) return 0;
    if (n > valid_ch) n = valid_ch;
    size_t i_start;
    if (!active_ring_newest_of(&r, chan, &i_start)) return 0;

    size_t i = i_start;
    size_t w_before = r.w_now;

    for (size_t k = 0; k < n; k++) {
        dst[k] = r.base[i] & 0x0FFFu;            // newest first
        i = (i + r.samples - r.nch) & r.mask;
    }

    // F8 + V151-F4 + V152-F4: Verify active ring generation stayed identical and did not wrap.
    adc_active_ring_t r_after;
    if (!active_ring_snapshot(&r_after) || r_after.gen != r.gen || r_after.now_us < r.now_us) {
        return 0;
    }

    const uint64_t adv_mod  = (uint64_t)((r_after.w_now - w_before) & r.mask);
    const uint64_t adv_mono = (r_after.total_w >= r.total_w)
                            ? (r_after.total_w - r.total_w) : (uint64_t)r.samples;
    const uint64_t dt_us    = r_after.now_us - r.now_us;
    const uint64_t adv_time = (dt_us * (uint64_t)ADC_MAX_RATE_HZ) / 1000000ULL;
    uint64_t advanced = adv_mono;
    if (adv_mod  > advanced) advanced = adv_mod;
    if (adv_time > advanced) advanced = adv_time;

    const uint64_t skip_raw = (uint64_t)((w_before - i_start) & r.mask);
    const uint64_t reached  = skip_raw + (uint64_t)(n - 1u) * (uint64_t)r.nch;
    if (advanced == 0u || reached + advanced <= (uint64_t)r.samples) return n;

    const uint64_t lost_raw = reached + advanced - (uint64_t)r.samples;
    const uint64_t lost     = (lost_raw + (uint64_t)r.nch - 1u) / (uint64_t)r.nch;
    return (lost >= (uint64_t)n) ? 0u : (n - (size_t)lost);
}

static bool ring_hw_bad(void) {
    if (s_ring_dma < 0) return true;
    const uint32_t fcs  = adc_hw->fcs;
    const uint32_t ctrl = dma_hw->ch[s_ring_dma].ctrl_trig;
    return (fcs & (ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS)) != 0u ||
           (ctrl & (DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS)) != 0u;
}

static void ring_cad_seed(uint64_t t_a, uint64_t t_b, uint64_t c_lo, uint64_t c_hi) {
    const int64_t p_lo = 2 * (int64_t)c_lo - (int64_t)t_b - 1;
    const int64_t p_hi = 2 * (int64_t)c_hi - (int64_t)t_a;
    s_ring_cad_head              = 0u;
    s_ring_cad_count             = 1u;
    s_ring_cad_hist[0].t_first_a = t_a;
    s_ring_cad_hist[0].t_last_b  = t_b;
    s_ring_cad_hist[0].p_lo_max  = p_lo;
    s_ring_cad_hist[0].p_hi_min  = p_hi;
    s_ring_cad_hist[0].p_lo_min  = p_lo;
    s_ring_cad_hist[0].p_hi_max  = p_hi;
    s_ring_cad_p_lo_max          = p_lo;
    s_ring_cad_p_hi_min          = p_hi;
    s_ring_cad_cache_gen         = s_ring_gen;
    s_ring_cad_cache_head        = 0u;
    s_ring_cad_cache_count       = 1u;
}

static void ring_cad_recompute_extrema(uint32_t gen) {
    int64_t lo_max = s_ring_cad_hist[s_ring_cad_head].p_lo_max;
    int64_t hi_min = s_ring_cad_hist[s_ring_cad_head].p_hi_min;
    for (size_t k = 1u; k < s_ring_cad_count; k++) {
        const adc_cad_entry_t *e = &s_ring_cad_hist[(s_ring_cad_head + k) % ADC_CAD_HIST_LEN];
        if (e->p_lo_max > lo_max) lo_max = e->p_lo_max;
        if (e->p_hi_min < hi_min) hi_min = e->p_hi_min;
    }
    s_ring_cad_p_lo_max    = lo_max;
    s_ring_cad_p_hi_min    = hi_min;
    s_ring_cad_cache_gen   = gen;
    s_ring_cad_cache_head  = s_ring_cad_head;
    s_ring_cad_cache_count = s_ring_cad_count;
}

void adc_ring_poll_wrap(void) {
    // V126-F3 + V132-F3 + V133-F3 + V134-F2 + V134-F3 + V135-F2 + v1.65 WP0.1:
    // Single-owner wrap & exact continuous-time bucketed phase-envelope update
    // over a bounded 35 ms sliding history window. Never drops observations and
    // always preserves the preceding boundary anchor straddling t_now - 35 ms.
    // Running extrema (s_ring_cad_p_lo_max / s_ring_cad_p_hi_min) are updated in
    // O(1) on merge/append and recomputed only on bucket eviction (~1 kHz) or
    // generation/head/count mismatch (bit-exact with full scan).
    const uint32_t irq = save_and_disable_interrupts();
    if (s_ring_on && s_ring_dma >= 0) {
        const uint32_t gen      = s_ring_gen;
        const uint64_t t_before = time_us_64();
        const size_t   w1       = ring_write_index();
        const uint32_t fifo_lvl = (adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB;
        const size_t   w2       = ring_write_index();
        const uint64_t t_after  = time_us_64();
        __dmb();
        if (s_ring_gen == gen && s_ring_on) {
            const size_t d1 = (w1 - s_ring_prev_w) & (ADC_RING_SAMPLES - 1u);
            const size_t d2 = (w2 - w1)            & (ADC_RING_SAMPLES - 1u);
            if (w1 < s_ring_prev_w || w2 < w1) s_ring_wrapped = true;
            s_ring_prev_w = w2;
            const uint64_t total_at_w1 = s_ring_total_samples + (uint64_t)d1;
            const uint64_t total_at_w2 = total_at_w1 + (uint64_t)d2;
            s_ring_total_samples       = total_at_w2;

            // v1.65 WP0.1: Keep active-ring retired ch1 progress continuously
            // tracked while ADC_MODE_ARMED owns s_ring[] so primed SHOT_ARMED
            // supply reads never experience a 100 ms observation gap or block
            // for 1,048 us (leaving IDLE/STANDBY and BURST/handoff untouched).
            if (t_after >= t_before && s_mode == ADC_MODE_ARMED &&
                !s_idle_handoff_active && !s_nb_stop_active && !s_mode_busy &&
                !s_ring_dma_unsafe && !s_capture_dma_unsafe &&
                s_active_base == s_ring && s_active_samples > 0u && s_ring_nch > 0u &&
                (adc_hw->cs & ADC_CS_START_MANY_BITS) != 0u) {
                active_ring_track_locked(w2, t_after, s_active_mask, s_ring_mask, s_ring_nch);
            }

            if (t_after < t_before) {
                s_ring_cadence_bad = true;
            }
            if (s_ring_last_poll_us != 0u &&
                (t_after < s_ring_last_poll_us ||
                 (t_after - s_ring_last_poll_us) >= ADC_ARMED_LAP_GUARD_US)) {
                s_ring_cadence_bad = true;
            }
            s_ring_last_poll_us = t_after;

            if (s_ring_cad_count > 0u && t_after >= t_before) {
                // V135-F2: Evict the oldest bucket ONLY when its successor has
                // ALSO completed strictly before the 35 ms window, preserving
                // the preceding boundary anchor across any gap straddling
                // t_before - ADC_ARMED_HISTORY_FLUSH_US.
                bool evicted = false;
                while (s_ring_cad_count > 1u) {
                    const adc_cad_entry_t *next =
                        &s_ring_cad_hist[(s_ring_cad_head + 1u) % ADC_CAD_HIST_LEN];
                    if (t_before > next->t_last_b &&
                        (t_before - next->t_last_b) > (uint64_t)ADC_ARMED_HISTORY_FLUSH_US) {
                        s_ring_cad_head = (s_ring_cad_head + 1u) % ADC_CAD_HIST_LEN;
                        s_ring_cad_count--;
                        evicted = true;
                    } else {
                        break;
                    }
                }

                const size_t     newest_idx = (s_ring_cad_head + s_ring_cad_count - 1u) % ADC_CAD_HIST_LEN;
                adc_cad_entry_t *tail       = &s_ring_cad_hist[newest_idx];
                if (t_before < tail->t_first_a) {
                    s_ring_cadence_bad = true;
                } else {
                    const uint64_t c_lo = ((total_at_w1 + (uint64_t)fifo_lvl) >= total_at_w2)
                                        ? (total_at_w1 + (uint64_t)fifo_lvl) : total_at_w2;
                    const uint64_t c_hi = ((total_at_w2 + (uint64_t)fifo_lvl) <= (total_at_w1 + 8u))
                                        ? (total_at_w2 + (uint64_t)fifo_lvl) : (total_at_w1 + 8u);
                    const int64_t  p_lo = 2 * (int64_t)c_lo - (int64_t)t_after  - 1;
                    const int64_t  p_hi = 2 * (int64_t)c_hi - (int64_t)t_before;

                    if (evicted ||
                        s_ring_cad_cache_gen   != gen ||
                        s_ring_cad_cache_head  != s_ring_cad_head ||
                        s_ring_cad_cache_count != s_ring_cad_count) {
                        ring_cad_recompute_extrema(gen);
                    }
                    if ((s_ring_cad_p_lo_max - p_hi) > (int64_t)ADC_ARMED_CADENCE_MAX_PHASE_US ||
                        (p_lo - s_ring_cad_p_hi_min) > (int64_t)ADC_ARMED_CADENCE_MAX_PHASE_US) {
                        s_ring_cadence_bad = true;
                    }

                    if ((t_before - tail->t_first_a) < (uint64_t)ADC_CAD_HIST_STEP_US) {
                        // V135-F2: Merge rapid observation into current bucket
                        // so ZERO in-window observations or phase extrema are lost.
                        if (t_after > tail->t_last_b) tail->t_last_b = t_after;
                        if (p_lo > tail->p_lo_max)    tail->p_lo_max = p_lo;
                        if (p_hi < tail->p_hi_min)    tail->p_hi_min = p_hi;
                        if (p_lo < tail->p_lo_min)    tail->p_lo_min = p_lo;
                        if (p_hi > tail->p_hi_max)    tail->p_hi_max = p_hi;
                        if (p_lo > s_ring_cad_p_lo_max) s_ring_cad_p_lo_max = p_lo;
                        if (p_hi < s_ring_cad_p_hi_min) s_ring_cad_p_hi_min = p_hi;
                    } else if (s_ring_cad_count == ADC_CAD_HIST_LEN) {
                        // Fail closed instead of evicting an unexpired bucket!
                        s_ring_cadence_bad = true;
                    } else {
                        const size_t dst = (s_ring_cad_head + s_ring_cad_count) % ADC_CAD_HIST_LEN;
                        s_ring_cad_hist[dst].t_first_a = t_before;
                        s_ring_cad_hist[dst].t_last_b  = t_after;
                        s_ring_cad_hist[dst].p_lo_max  = p_lo;
                        s_ring_cad_hist[dst].p_hi_min  = p_hi;
                        s_ring_cad_hist[dst].p_lo_min  = p_lo;
                        s_ring_cad_hist[dst].p_hi_max  = p_hi;
                        s_ring_cad_count++;
                        if (p_lo > s_ring_cad_p_lo_max) s_ring_cad_p_lo_max = p_lo;
                        if (p_hi < s_ring_cad_p_hi_min) s_ring_cad_p_hi_min = p_hi;
                        s_ring_cad_cache_count = s_ring_cad_count;
                    }
                }
            }
        }
    }
    restore_interrupts(irq);
}

// Summarize active 35 ms phase-envelope history READ-ONLY inside a short
// IRQ-masked bracket (0 bytes of stack array; <= 48 scalar iterations).
// V135-F2: Skip a bucket ONLY when its successor has ALSO completed strictly
// before t_open_before - 35 ms, preserving the straddling boundary anchor.
static void ring_cad_read_window_locked(uint64_t t_open_before,
                                        size_t *hist_active_out,
                                        bool *hist_rollback_out,
                                        int64_t *p_lo_max_out,
                                        int64_t *p_hi_min_out,
                                        int64_t *p_hi_max_out,
                                        int64_t *p_lo_min_out) {
    size_t  hist_active   = 0u;
    bool    hist_rollback = false;
    int64_t hist_p_lo_max = 0;
    int64_t hist_p_hi_min = 0;
    int64_t hist_p_hi_max = 0;
    int64_t hist_p_lo_min = 0;
    size_t  hk            = 0u;
    while (hk + 1u < s_ring_cad_count) {
        const adc_cad_entry_t *e =
            &s_ring_cad_hist[(s_ring_cad_head + hk) % ADC_CAD_HIST_LEN];
        if (t_open_before < e->t_first_a) {
            hist_rollback = true;
            break;
        }
        const adc_cad_entry_t *next =
            &s_ring_cad_hist[(s_ring_cad_head + hk + 1u) % ADC_CAD_HIST_LEN];
        if (t_open_before > next->t_last_b &&
            (t_open_before - next->t_last_b) > (uint64_t)ADC_ARMED_HISTORY_FLUSH_US) {
            hk++;
        } else {
            break;
        }
    }
    if (!hist_rollback) {
        for (; hk < s_ring_cad_count; hk++) {
            const adc_cad_entry_t *e =
                &s_ring_cad_hist[(s_ring_cad_head + hk) % ADC_CAD_HIST_LEN];
            if (t_open_before < e->t_first_a) {
                hist_rollback = true;
                hist_active   = 0u;
                break;
            }
            if (hist_active == 0u) {
                hist_p_lo_max = e->p_lo_max;
                hist_p_hi_min = e->p_hi_min;
                hist_p_hi_max = e->p_hi_max;
                hist_p_lo_min = e->p_lo_min;
            } else {
                if (e->p_lo_max > hist_p_lo_max) hist_p_lo_max = e->p_lo_max;
                if (e->p_hi_min < hist_p_hi_min) hist_p_hi_min = e->p_hi_min;
                if (e->p_hi_max > hist_p_hi_max) hist_p_hi_max = e->p_hi_max;
                if (e->p_lo_min < hist_p_lo_min) hist_p_lo_min = e->p_lo_min;
            }
            hist_active++;
        }
    }
    *hist_active_out   = hist_active;
    *hist_rollback_out = hist_rollback;
    *p_lo_max_out      = hist_p_lo_max;
    *p_hi_min_out      = hist_p_hi_min;
    *p_hi_max_out      = hist_p_hi_max;
    *p_lo_min_out      = hist_p_lo_min;
}

bool adc_armed_snapshot(size_t need_samples_per_ch, uint16_t *ch5_dst, uint16_t *ch7_dst, size_t cap_per_ch, adc_armed_snap_meta_t *meta) {
    if (!meta) return false;
    memset(meta, 0, sizeof(*meta));
    if ((!ch5_dst && !ch7_dst) || cap_per_ch == 0u || need_samples_per_ch == 0u) return false;

    // V130-F2 (Option B): ARMED uses 4-channel {5V_IN, TIA, DETECT, MIC} @ 125 ksps/ch
    // so +5V_IN remains continuously fresh during SHOT_ARMED.
    const uint armed_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                            (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);

    // V124-F1 + V125-F3 + V126-F3 + V127-N1: Opening IRQ-masked bracket binds
    // generation, ARMED {1,2,5,7} layout, READ-ONLY wrap state, t_guard_start,
    // w_before, and hw_bad_before atomically. Restores incoming PRIMASK BEFORE
    // the sample copy loop so the copy executes outside both brackets (when
    // called on Core 0 with interrupts enabled). Never writes wrap state.
    const uint32_t   irq_open    = save_and_disable_interrupts();
    const uint32_t   gen_before  = s_ring_gen;
    __dmb();
    const bool       on_before   = s_ring_on;
    const adc_mode_t mode_before = s_mode;
    const int        dma_before  = s_ring_dma;
    const uint       mask_before = s_ring_mask;
    const uint       nch_before  = s_ring_nch;

    if (!on_before || mode_before != ADC_MODE_ARMED || dma_before < 0 ||
        nch_before != 4u || mask_before != armed_mask) {
        restore_interrupts(irq_open);
        return false;
    }

    const size_t   prev_w_before      = s_ring_prev_w;
    const bool     wrapped_before     = s_ring_wrapped;
    const uint64_t total_before       = s_ring_total_samples;
    const uint64_t last_poll_before   = s_ring_last_poll_us;
    const bool     cadence_bad_before = s_ring_cadence_bad;
    const uint64_t t_open_before      = time_us_64();
    const size_t   w_before           = ring_write_index();
    const uint32_t fifo_lvl_before    = (adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB;
    const size_t   w_open_after       = ring_write_index();
    const bool     hw_bad_before      = ring_hw_bad();
    const uint64_t t_open_after       = time_us_64();
    size_t  hist_active   = 0u;
    bool    hist_rollback = false;
    int64_t hist_p_lo_max = 0;
    int64_t hist_p_hi_min = 0;
    int64_t hist_p_hi_max = 0;
    int64_t hist_p_lo_min = 0;
    ring_cad_read_window_locked(t_open_before, &hist_active, &hist_rollback,
                                &hist_p_lo_max, &hist_p_hi_min,
                                &hist_p_hi_max, &hist_p_lo_min);
    __dmb();
    const bool     gen_bad_before = (s_ring_gen != gen_before) || !s_ring_on ||
                                    (s_mode != ADC_MODE_ARMED) ||
                                    (s_ring_nch != nch_before) ||
                                    (s_ring_mask != mask_before);
    restore_interrupts(irq_open);

    const uint64_t t_guard_start = t_open_before;
    meta->t_snap_us = t_guard_start;

    // V132-F3 + V133-F3 + V134-F2 + V134-F3: Exact phase-envelope verification
    // over the active 35 ms sliding history window with strict 16-sample budget.
    const size_t   d1_open   = (w_before     - prev_w_before) & (ADC_RING_SAMPLES - 1u);
    const size_t   d2_open   = (w_open_after - w_before)      & (ADC_RING_SAMPLES - 1u);
    const uint64_t w1_tot    = total_before + (uint64_t)d1_open;
    const uint64_t w2_tot    = w1_tot       + (uint64_t)d2_open;
    const uint64_t c_lo_open = ((w1_tot + (uint64_t)fifo_lvl_before) >= w2_tot)
                             ? (w1_tot + (uint64_t)fifo_lvl_before) : w2_tot;
    const uint64_t c_hi_open = ((w2_tot + (uint64_t)fifo_lvl_before) <= (w1_tot + 8u))
                             ? (w2_tot + (uint64_t)fifo_lvl_before) : (w1_tot + 8u);
    const int64_t  snap_p_lo = 2 * (int64_t)c_lo_open - (int64_t)t_open_after  - 1;
    const int64_t  snap_p_hi = 2 * (int64_t)c_hi_open - (int64_t)t_open_before;

    bool cadence_bad = cadence_bad_before || (t_open_after < t_open_before) ||
                       hist_rollback || (hist_active == 0u);
    if (!cadence_bad && last_poll_before != 0u &&
        (t_open_after < last_poll_before ||
         (t_open_after - last_poll_before) >= ADC_ARMED_LAP_GUARD_US)) {
        cadence_bad = true;
    }
    if (!cadence_bad) {
        if ((hist_p_lo_max - snap_p_hi) > (int64_t)ADC_ARMED_CADENCE_MAX_PHASE_US ||
            (snap_p_lo - hist_p_hi_min) > (int64_t)ADC_ARMED_CADENCE_MAX_PHASE_US) {
            cadence_bad = true;
        }
    }

    if (hw_bad_before || gen_bad_before || cadence_bad) {
        meta->hw_err = true;
        return false;
    }

    // Ascending round-robin order over armed_mask = {1, 2, 5, 7}.
    _Static_assert(ADC_CH_5VIN < ADC_CH_TIA && ADC_CH_TIA < ADC_CH_DETECT &&
                   ADC_CH_DETECT < ADC_CH_MIC, "ARMED round-robin slot order");
    const size_t slot5 = 2u;
    const size_t slot7 = 3u;

    // V125-N1: Preserve the caller's original request count BEFORE clamping so
    // meta->truncated reports every shortening on successful copies.
    const size_t req_groups   = need_samples_per_ch;
    const size_t step         = (size_t)nch_before;           // 4
    const size_t depth        = ADC_RING_SAMPLES / step;      // 4096 samples/ch
    const size_t max_groups   = depth - 3u;                   // reserve 2 newest groups + align
    const size_t clamped_need = (req_groups > max_groups) ? max_groups : req_groups;
    const size_t mask         = ADC_RING_SAMPLES - 1u;

    // V124-F2 + V126-F3: Infer wrap locally (READ-ONLY) from the owner's wrap
    // state plus DMA WRITE_ADDR motion since the last poll in this generation.
    const bool wrapped = wrapped_before || (w_before < prev_w_before);

    if (!wrapped && w_before < (2u * step)) {
        meta->truncated = true;
        return false;
    }

    const size_t group_base = wrapped
                            ? (((w_before + ADC_RING_SAMPLES - (2u * step)) & ~(step - 1u)) & mask)
                            : ((w_before - (2u * step)) & ~(step - 1u));
    const size_t head_skip  = (w_before - group_base) & mask; // 8..11 raw slots behind w_before

    size_t avail_groups = wrapped ? max_groups : ((group_base / step) + 1u);
    if (avail_groups > max_groups) avail_groups = max_groups;
    const size_t usable_groups = (avail_groups < clamped_need) ? avail_groups : clamped_need;

    const uint8_t decim = (usable_groups > cap_per_ch) ? 2u : 1u;
    size_t out_n = usable_groups / decim;
    if (out_n > cap_per_ch) out_n = cap_per_ch;
    if (out_n == 0u) {
        meta->truncated = true;
        return false;
    }
    const bool truncated = (out_n * (size_t)decim) < req_groups;

    __dmb();
    size_t i5 = (group_base + slot5) & mask;
    size_t i7 = ch7_dst ? ((group_base + slot7) & mask) : 0u;

    // V124-F3: Inspect bit 15 (ADC conversion-error / unwritten-slot poison) on
    // every copied sample of every requested channel, including both halves of
    // every 2x box-filtered pair. Runs with interrupts ENABLED.
    bool conv_err = false;
    if (decim == 1u) {
        for (size_t k = 0; k < out_n; k++) {
            if (ch5_dst) {
                const uint16_t r5 = s_ring[i5];
                if (r5 & 0x8000u) conv_err = true;
                ch5_dst[k] = r5 & 0x0FFFu;
                i5 = (i5 + ADC_RING_SAMPLES - step) & mask;
            }
            if (ch7_dst) {
                const uint16_t r7 = s_ring[i7];
                if (r7 & 0x8000u) conv_err = true;
                ch7_dst[k] = r7 & 0x0FFFu;
                i7 = (i7 + ADC_RING_SAMPLES - step) & mask;
            }
        }
    } else {
        for (size_t k = 0; k < out_n; k++) {
            if (ch5_dst) {
                const uint16_t a5 = s_ring[i5];
                i5 = (i5 + ADC_RING_SAMPLES - step) & mask;
                const uint16_t b5 = s_ring[i5];
                i5 = (i5 + ADC_RING_SAMPLES - step) & mask;
                if ((a5 | b5) & 0x8000u) conv_err = true;
                ch5_dst[k] = (uint16_t)(((uint32_t)(a5 & 0x0FFFu) + (uint32_t)(b5 & 0x0FFFu)) / 2u);
            }
            if (ch7_dst) {
                const uint16_t a7 = s_ring[i7];
                i7 = (i7 + ADC_RING_SAMPLES - step) & mask;
                const uint16_t b7 = s_ring[i7];
                i7 = (i7 + ADC_RING_SAMPLES - step) & mask;
                if ((a7 | b7) & 0x8000u) conv_err = true;
                ch7_dst[k] = (uint16_t)(((uint32_t)(a7 & 0x0FFFu) + (uint32_t)(b7 & 0x0FFFu)) / 2u);
            }
        }
    }

    __dmb();
    // V124-F1 + V125-F3 + V126-F3 + V131-F3: Short IRQ-masked closing bracket
    // verifies w_after, t_guard_end, HW error flags, and same ARMED generation.
    // Also prove the ring DMA is actively advancing (not stationary/stalled):
    // if w_after == w_before right after the copy, poll up to
    // ADC_ARMED_MOTION_WAIT_US (32 us = 16 raw slots @ 500 ksps) for progress.
    uint32_t irq_close    = save_and_disable_interrupts();
    size_t   w_after      = ring_write_index();
    uint64_t t_guard_end  = time_us_64();
    __dmb();
    bool     hw_bad_after = ring_hw_bad() || (s_ring_gen != gen_before) ||
                            !s_ring_on || (s_mode != ADC_MODE_ARMED) ||
                            (s_ring_nch != nch_before) || (s_ring_mask != mask_before);
    restore_interrupts(irq_close);

    const bool     clock_bad0 = (t_guard_end < t_guard_start);
    const uint64_t elapsed0   = clock_bad0 ? UINT64_MAX : (t_guard_end - t_guard_start);
    if (!hw_bad_after && w_after == w_before && !clock_bad0 && elapsed0 < ADC_ARMED_LAP_GUARD_US) {
        const uint64_t t_wait0 = t_guard_end;
        for (unsigned spin = 0u; spin < 4096u && ring_write_index() == w_before; spin++) {
            if (s_ring_gen != gen_before || !s_ring_on || s_mode != ADC_MODE_ARMED) break;
            const uint64_t now_wait = time_us_64();
            if (now_wait < t_wait0 || (now_wait - t_wait0) >= ADC_ARMED_MOTION_WAIT_US) break;
        }
        irq_close    = save_and_disable_interrupts();
        w_after      = ring_write_index();
        t_guard_end  = time_us_64();
        __dmb();
        hw_bad_after = ring_hw_bad() || (s_ring_gen != gen_before) ||
                       !s_ring_on || (s_mode != ADC_MODE_ARMED) ||
                       (s_ring_nch != nch_before) || (s_ring_mask != mask_before);
        restore_interrupts(irq_close);
    }

    const size_t   advanced   = (w_after - w_before) & mask;
    const size_t   reached    = head_skip + (out_n * (size_t)decim - 1u) * step;
    const bool     clock_bad  = (t_guard_end < t_guard_start);
    const uint64_t elapsed_us = clock_bad ? UINT64_MAX : (t_guard_end - t_guard_start);
    const bool     lapped     = clock_bad || (elapsed_us >= ADC_ARMED_LAP_GUARD_US) ||
                                ((advanced != 0u) && (reached + advanced > ADC_RING_SAMPLES));
    if (advanced == 0u && !lapped) hw_bad_after = true; // V131-F3: stationary/stalled DMA ring fails closed

    // V131-F3 + V132-F3 + V133-F3 + V134-F2 + V134-F3: Conservative conversion-
    // time range [t_newest_min_us, t_newest_max_us] for the actual newest copied
    // ch5[0] sample (conversion index c_slot = w1_tot - (lag_slots - 1)),
    // enclosed by the phase envelope [p_lo_env, p_hi_env] across the active 35 ms
    // history and opening snapshot bracket (including FIFO occupancy, DMA drain
    // skew, read-bracket stalls on either side, time_us_64() floor truncation,
    // up to 2 raw slots for in-flight conversion/DMA pipeline, and decim == 2
    // box-filter midpoint offset of 4 us).
    const size_t  lag_slots      = head_skip - slot5;
    const int64_t decim_extra_us = (decim == 2u) ? 4 : 0;
    const int64_t p_hi_env       = (snap_p_hi > hist_p_hi_max) ? snap_p_hi : hist_p_hi_max;
    const int64_t p_lo_env       = (snap_p_lo < hist_p_lo_min) ? snap_p_lo : hist_p_lo_min;
    const int64_t c_slot         = (int64_t)w1_tot - (int64_t)(lag_slots - 1u);
    const int64_t t_min_i        = 2 * c_slot - p_hi_env - 4 - decim_extra_us;
    const int64_t t_max_i        = 2 * c_slot - p_lo_env - decim_extra_us;
    meta->t_newest_min_us = (t_min_i > 0) ? (uint64_t)t_min_i : 0u;
    meta->t_newest_max_us = (t_max_i > 0) ? (uint64_t)t_max_i : 0u;

    meta->decim    = decim;
    meta->rate_hz  = (ADC_MAX_RATE_HZ / (uint32_t)step) / decim;
    meta->lapped   = lapped;
    meta->hw_err   = hw_bad_after;
    meta->conv_err = conv_err;

    // V126-N1: On integrity failure, valid_samples == 0 and truncated == false
    // so callers distinguish integrity failures cleanly from shortened copies.
    if (hw_bad_after || conv_err) {
        meta->valid_samples = 0u;
        meta->truncated     = false;
        return false;
    }
    meta->valid_samples = out_n;
    meta->truncated     = truncated;
    return true;
}

// A published descriptor is not itself proof the converter and endless DMA
// are still enabled. Check both ends of a shot read; never wait for either.
static bool shot_stream_running(void) {
    const uint32_t live = DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS;
    return !s_mode_busy && !s_nb_stop_active && !s_ring_dma_unsafe && !s_capture_dma_unsafe &&
           !ring_hw_bad() && (adc_hw->cs & ADC_CS_START_MANY_BITS) != 0u &&
           (dma_hw->ch[s_ring_dma].ctrl_trig & live) == live;
}

bool adc_idle_ch5_baseline(uint16_t *scratch, size_t n,
                           uint16_t *mean_out, uint16_t *p2p_out) {
    if (n == 0u || !mean_out || !p2p_out) return false;
    const uint idle_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                           (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) return false;
    if (s_mode != ADC_MODE_IDLE || s_idle_handoff_active ||
        r.base != s_ring || r.nch != 4u || r.mask_ch != idle_mask || !shot_stream_running()) {
        return false;
    }
    if (active_ring_valid_ch(&r, ADC_CH_DETECT) < n) return false;
    size_t i_start = 0u;
    if (!active_ring_newest_of(&r, ADC_CH_DETECT, &i_start)) return false;

    __dmb();
    size_t i = i_start;
    uint32_t sum = 0u;
    uint16_t vmin = 4095u, vmax = 0u;
    bool conv_err = false;
    for (size_t k = 0u; k < n; k++) {
        const uint16_t raw = r.base[i];
        if (raw & 0x8000u) conv_err = true;
        const uint16_t v = raw & 0x0FFFu;
        if (scratch) scratch[k] = v;
        sum += v;
        if (v < vmin) vmin = v;
        if (v > vmax) vmax = v;
        i = (i + r.samples - r.nch) & r.mask;
    }
    __dmb();

    adc_active_ring_t r_after;
    if (!active_ring_snapshot(&r_after) || r_after.gen != r.gen ||
        s_mode != ADC_MODE_IDLE || s_idle_handoff_active ||
        r_after.now_us < r.now_us || !shot_stream_running() || conv_err) {
        return false;
    }
    const uint64_t skip_raw = (uint64_t)((r.w_now - i_start) & r.mask);
    const uint64_t reached  = skip_raw + (uint64_t)(n - 1u) * (uint64_t)r.nch;
    const uint64_t dt_us    = r_after.now_us - r.now_us;
    const uint64_t adv_time = (dt_us * (uint64_t)ADC_MAX_RATE_HZ) / 1000000ULL;
    const uint64_t adv_mod  = (uint64_t)((r_after.w_now - r.w_now) & r.mask);
    const uint64_t adv_mono = (r_after.total_w >= r.total_w)
                            ? (r_after.total_w - r.total_w) : (uint64_t)r.samples;
    uint64_t adv = adv_mono;
    if (adv_mod  > adv) adv = adv_mod;
    if (adv_time > adv) adv = adv_time;
    if (adv_mod == 0u || reached + adv > (uint64_t)r.samples) return false;

    *mean_out = (uint16_t)(sum / (uint32_t)n);
    *p2p_out  = (uint16_t)(vmax - vmin);
    return true;
}

bool adc_armed_cursor_sync(adc_armed_cursor_t *cur) {
    if (!cur) return false;
    memset(cur, 0, sizeof(*cur));

    const uint armed_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                            (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);

    const uint32_t   irq_open    = save_and_disable_interrupts();
    const uint32_t   gen_before  = s_ring_gen;
    __dmb();
    const bool       on_before   = s_ring_on;
    const adc_mode_t mode_before = s_mode;
    const int        dma_before  = s_ring_dma;
    const uint       mask_before = s_ring_mask;
    const uint       nch_before  = s_ring_nch;

    if (!on_before || mode_before != ADC_MODE_ARMED || dma_before < 0 ||
        nch_before != 4u || mask_before != armed_mask) {
        restore_interrupts(irq_open);
        return false;
    }

    const size_t   prev_w_before      = s_ring_prev_w;
    const uint64_t total_before       = s_ring_total_samples;
    const bool     cadence_bad_before = s_ring_cadence_bad;
    const uint64_t t_open_before      = time_us_64();
    const size_t   w_before           = ring_write_index();
    const bool     hw_bad_before      = !shot_stream_running();
    const uint64_t t_open_after       = time_us_64();
    __dmb();
    const bool     gen_bad_before = (s_ring_gen != gen_before) || !s_ring_on ||
                                    (s_mode != ADC_MODE_ARMED) ||
                                    (s_ring_nch != nch_before) ||
                                    (s_ring_mask != mask_before);
    restore_interrupts(irq_open);

    if (hw_bad_before || gen_bad_before || cadence_bad_before ||
        t_open_after < t_open_before) {
        return false;
    }

    const size_t   mask           = ADC_RING_SAMPLES - 1u;
    const size_t   d1_open        = (w_before - prev_w_before) & mask;
    const uint64_t w1_tot         = total_before + (uint64_t)d1_open;
    const uint64_t retired_groups = (w1_tot >= 12u) ? ((w1_tot - 8u) / 4u) : 0u;

    cur->sync_us      = t_open_after;
    cur->gen          = gen_before;
    cur->next_group   = retired_groups;
    cur->last_read_us = t_open_after;
    cur->synced       = true;
    cur->post_sync    = false;
    return true;
}

bool adc_armed_read_ch5_ch7_since(adc_armed_cursor_t *cur,
                                  uint16_t *dst, uint16_t *ch7_dst,
                                  size_t max_samples,
                                  adc_armed_ch5_batch_t *batch) {
    if (!batch) return false;
    memset(batch, 0, sizeof(*batch));
    if (!cur || (!dst && !ch7_dst) || max_samples == 0u) return false;

    const uint armed_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                            (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);

    // Strictly READ-ONLY on wrap/cadence tracker state (identical ownership
    // contract to adc_armed_snapshot()). Opening IRQ-masked bracket binds
    // generation, layout, write index, FIFO level, HW flags, and 35 ms phase
    // envelope; sample copy runs outside both brackets with interrupts enabled.
    const uint32_t   irq_open    = save_and_disable_interrupts();
    const uint32_t   gen_before  = s_ring_gen;
    __dmb();
    const bool       on_before   = s_ring_on;
    const adc_mode_t mode_before = s_mode;
    const int        dma_before  = s_ring_dma;
    const uint       mask_before = s_ring_mask;
    const uint       nch_before  = s_ring_nch;

    if (!on_before || mode_before != ADC_MODE_ARMED || dma_before < 0 ||
        nch_before != 4u || mask_before != armed_mask) {
        restore_interrupts(irq_open);
        batch->hw_err = true;
        return false;
    }

    const size_t   prev_w_before      = s_ring_prev_w;
    const uint64_t total_before       = s_ring_total_samples;
    const uint64_t last_poll_before   = s_ring_last_poll_us;
    const bool     cadence_bad_before = s_ring_cadence_bad;
    const uint64_t t_open_before      = time_us_64();
    const size_t   w_before           = ring_write_index();
    const uint32_t fifo_lvl_before    = (adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB;
    const size_t   w_open_after       = ring_write_index();
    const bool     hw_bad_before      = !shot_stream_running();
    const uint64_t t_open_after       = time_us_64();
    size_t  hist_active   = 0u;
    bool    hist_rollback = false;
    int64_t hist_p_lo_max = 0;
    int64_t hist_p_hi_min = 0;
    int64_t hist_p_hi_max = 0;
    int64_t hist_p_lo_min = 0;
    ring_cad_read_window_locked(t_open_before, &hist_active, &hist_rollback,
                                &hist_p_lo_max, &hist_p_hi_min,
                                &hist_p_hi_max, &hist_p_lo_min);
    __dmb();
    const bool     gen_bad_before = (s_ring_gen != gen_before) || !s_ring_on ||
                                    (s_mode != ADC_MODE_ARMED) ||
                                    (s_ring_nch != nch_before) ||
                                    (s_ring_mask != mask_before);
    restore_interrupts(irq_open);

    batch->t_before_us = t_open_before;
    batch->t_after_us  = t_open_after;
    batch->rate_hz     = ADC_MAX_RATE_HZ / 4u;

    if (hw_bad_before || gen_bad_before || t_open_after < t_open_before || hist_rollback) {
        batch->hw_err = true;
        return false;
    }

    if (!cur->synced || cur->gen != gen_before) {
        batch->overrun = true;
        batch->hw_err = cur->gen != gen_before;
        cur->synced    = false;
        return false;
    }

    const size_t   mask           = ADC_RING_SAMPLES - 1u;
    const size_t   d1_open        = (w_before     - prev_w_before) & mask;
    const size_t   d2_open        = (w_open_after - w_before)      & mask;
    const uint64_t w1_tot         = total_before + (uint64_t)d1_open;
    const uint64_t w2_tot         = w1_tot       + (uint64_t)d2_open;
    // Group g occupies raw slots {4g+0: ch1, 4g+1: ch2, 4g+2: ch5, 4g+3: ch7}.
    // Withholding ADC_RING_INFLIGHT_WORDS (8) raw slots behind w1_tot guarantees
    // every group g < retired_groups has ch5 at 4g+2 <= w1_tot - 10 (> 8 words
    // past the RP2350 DMA 8-entry write FIFO across all w1_tot % 4 alignments).
    const uint64_t retired_groups = (w1_tot >= 12u) ? ((w1_tot - 8u) / 4u) : 0u;

    // Clock rollback against previous read/poll is a hardware clock fault.
    if (t_open_before < cur->last_read_us ||
        (last_poll_before != 0u && t_open_after < last_poll_before)) {
        batch->hw_err = true;
        return false;
    }

    // Detect wall-clock poll gap >= ADC_ARMED_LAP_GUARD_US (28 ms < 32.768 ms
    // ring revolution) as a fail-closed cursor overrun before trusting modular
    // write-index deltas.
    const bool cursor_gap = (t_open_after - cur->last_read_us) >= ADC_ARMED_LAP_GUARD_US;
    const bool poll_gap   = (last_poll_before != 0u) &&
                            ((t_open_after - last_poll_before) >= ADC_ARMED_LAP_GUARD_US);
    if (cursor_gap || poll_gap) {
        batch->overrun    = true;
        cur->next_group   = retired_groups;
        cur->last_read_us = t_open_after;
        return false;
    }

    // Continuous-time phase-envelope check (matches adc_armed_snapshot()).
    const uint64_t c_lo_open = ((w1_tot + (uint64_t)fifo_lvl_before) >= w2_tot)
                             ? (w1_tot + (uint64_t)fifo_lvl_before) : w2_tot;
    const uint64_t c_hi_open = ((w2_tot + (uint64_t)fifo_lvl_before) <= (w1_tot + 8u))
                             ? (w2_tot + (uint64_t)fifo_lvl_before) : (w1_tot + 8u);
    const int64_t  snap_p_lo = 2 * (int64_t)c_lo_open - (int64_t)t_open_after  - 1;
    const int64_t  snap_p_hi = 2 * (int64_t)c_hi_open - (int64_t)t_open_before;

    if (cadence_bad_before || hist_active == 0u ||
        (hist_p_lo_max - snap_p_hi) > (int64_t)ADC_ARMED_CADENCE_MAX_PHASE_US ||
        (snap_p_lo - hist_p_hi_min) > (int64_t)ADC_ARMED_CADENCE_MAX_PHASE_US) {
        batch->hw_err = true;
        return false;
    }

    if (retired_groups < cur->next_group) {
        batch->overrun = true;
        batch->hw_err  = true;
        return false;
    }

    const uint64_t unread = retired_groups - cur->next_group;
    if (unread >= (uint64_t)ADC_ARMED_CURSOR_GUARD_GROUPS) {
        batch->overrun    = true;
        cur->next_group   = retired_groups;
        cur->last_read_us = t_open_after;
        return false;
    }
    if (unread == 0u) {
        // Healthy, no newly retired ch5 group yet. Do not advance last_read_us
        // so a permanently stalled ring trips the 28 ms / cadence guards.
        return true;
    }

    const size_t   to_copy     = (unread > (uint64_t)max_samples) ? max_samples : (size_t)unread;
    const uint64_t first_group = cur->next_group;
    const size_t   step        = 4u;
    const size_t   slot5       = 2u;

    __dmb();
    bool   conv_err     = false;
    bool   mic_conv_err = false;
    size_t idx          = (size_t)(((first_group * (uint64_t)step) + (uint64_t)slot5) & (uint64_t)mask);
    for (size_t k = 0u; k < to_copy; k++) {
        if (dst) {
            const uint16_t raw = s_ring[idx];
            if (raw & 0x8000u) conv_err = true;
            dst[k] = raw & 0x0FFFu;
        }
        if (ch7_dst) {
            const uint16_t raw7 = s_ring[(idx + 1u) & mask];
            if (raw7 & 0x8000u) mic_conv_err = true;
            ch7_dst[k] = raw7; // preserve bit 15 for non-fatal mic skipping
        }
        idx = (idx + step) & mask;
    }
    __dmb();

    // Short IRQ-masked closing bracket verifies zero HW errors, same ARMED
    // generation, and that DMA did not overtake our oldest copied slot.
    const uint32_t irq_close    = save_and_disable_interrupts();
    const size_t   w_after      = ring_write_index();
    const uint64_t t_close      = time_us_64();
    __dmb();
    const bool     hw_bad_after = !shot_stream_running() || (s_ring_gen != gen_before) ||
                                  !s_ring_on || (s_mode != ADC_MODE_ARMED) ||
                                  (s_ring_nch != 4u) || (s_ring_mask != armed_mask);
    restore_interrupts(irq_close);

    batch->t_after_us = t_close;

    const size_t   advanced        = (w_after - w_before) & mask;
    const uint64_t first_raw_slot  = first_group * (uint64_t)step + (uint64_t)slot5;
    const uint64_t age_at_open_raw = (w1_tot >= first_raw_slot)
                                   ? (w1_tot - first_raw_slot) : (uint64_t)ADC_RING_SAMPLES;
    const bool     clock_bad       = (t_close < t_open_before);
    const uint64_t elapsed_us      = clock_bad ? UINT64_MAX : (t_close - t_open_before);
    const bool     lapped          = clock_bad || (elapsed_us >= ADC_ARMED_LAP_GUARD_US) ||
                                     ((age_at_open_raw + (uint64_t)advanced) >= (uint64_t)ADC_RING_SAMPLES);

    if (hw_bad_after || clock_bad) {
        batch->hw_err = true;
        return false;
    }
    if (lapped) {
        batch->overrun = true;
        cur->synced    = false;
        return false;
    }
    if (conv_err) {
        batch->conv_err   = true;
        cur->next_group   = first_group + (uint64_t)to_copy;
        cur->last_read_us = t_close;
        return false;
    }

    // Exact conversion-time interval for dst[0] (1-based conversion index
    // c_slot = 4 * first_group + 3), matching adc_armed_snapshot()'s phase
    // envelope [p_lo_env, p_hi_env] and 2-slot pipeline margin.
    const int64_t p_hi_env = (snap_p_hi > hist_p_hi_max) ? snap_p_hi : hist_p_hi_max;
    const int64_t p_lo_env = (snap_p_lo < hist_p_lo_min) ? snap_p_lo : hist_p_lo_min;
    const int64_t c_slot0  = (int64_t)(first_group * (uint64_t)step + (uint64_t)slot5 + 1u);
    const int64_t t_min_i  = 2 * c_slot0 - p_hi_env - 4;
    const int64_t t_max_i  = 2 * c_slot0 - p_lo_env;
    batch->t_first_min_us  = (t_min_i > 0) ? (uint64_t)t_min_i : 0u;
    batch->t_first_max_us  = (t_max_i > 0) ? (uint64_t)t_max_i : 0u;
    if (batch->t_first_max_us < batch->t_first_min_us) {
        batch->t_first_max_us = batch->t_first_min_us;
    }

    // The DMA retirement guard leaves pre-arm conversions in flight at sync.
    // Never use one of those old quiet samples to authorize a pulse already
    // high at arm. Skip until the *earliest* conversion time is after sync;
    // once any post-sync group has been published, latch post_sync so a wider
    // later phase envelope can never re-skip a strictly newer group and create
    // a spurious group-continuity overrun in detect_adc_feed_batch().
    size_t skip = 0u;
    if (!cur->post_sync && batch->t_first_min_us <= cur->sync_us) {
        const uint64_t step_us = 1000000u / (ADC_MAX_RATE_HZ / 4u);
        const uint64_t old = (cur->sync_us - batch->t_first_min_us) / step_us + 1u;
        skip = old < to_copy ? (size_t)old : to_copy;
        if (skip < to_copy) {
            if (dst) {
                memmove(dst, dst + skip, (to_copy - skip) * sizeof(*dst));
            }
            if (ch7_dst) {
                memmove(ch7_dst, ch7_dst + skip, (to_copy - skip) * sizeof(*ch7_dst));
            }
        }
        batch->t_first_min_us += skip * step_us;
        batch->t_first_max_us += skip * step_us;
    }
    if (skip < to_copy) cur->post_sync = true;
    batch->count        = to_copy - skip;
    batch->first_group  = first_group + skip;
    batch->mic_conv_err = mic_conv_err;
    batch->more_pending = (unread > (uint64_t)to_copy);
    cur->next_group     = first_group + (uint64_t)to_copy;
    cur->last_read_us   = t_close;
    return true;
}

bool adc_armed_read_ch5_since(adc_armed_cursor_t *cur,
                              uint16_t *dst, size_t max_samples,
                              adc_armed_ch5_batch_t *batch) {
    return adc_armed_read_ch5_ch7_since(cur, dst, NULL, max_samples, batch);
}

// ---------------------------------------------------------------------------

void adc_engine_init(void) {
    adc_init();

    // Only initialise pins that are genuinely analog inputs. GPIO43 and GPIO44
    // are ADC-capable but are driven as digital outputs on this board
    // (RPI5_SHUTDOWN and Threshold_PWM) -- calling adc_gpio_init() on them would
    // disable their digital drivers and break both features.
    adc_gpio_init(ADC_FIRST_GPIO + ADC_CH_CURRENT);
    adc_gpio_init(ADC_FIRST_GPIO + ADC_CH_5VIN);
    adc_gpio_init(ADC_FIRST_GPIO + ADC_CH_TIA);
    adc_gpio_init(ADC_FIRST_GPIO + ADC_CH_DETECT);
    adc_gpio_init(ADC_FIRST_GPIO + ADC_CH_MIC);

    if (s_dma_chan < 0) s_dma_chan = dma_claim_unused_channel(true);
    if (s_ring_dma < 0) s_ring_dma = dma_claim_unused_channel(true);

    // SysTick as a free-running 24-bit cycle counter for adc_ring_snapshot():
    // processor clock, no exception. Nothing else in this firmware uses it.
    systick_hw->csr = 0u;
    systick_hw->rvr = 0x00FFFFFFu;
    systick_hw->cvr = 0u;                    // any write clears it; reloads next cycle
    systick_hw->csr = M33_SYST_CSR_CLKSOURCE_BITS | M33_SYST_CSR_ENABLE_BITS;

    ring_stop();
    adc_quiesce();
    s_mode = ADC_MODE_OFF;
    s_mode_busy = false;
}

// F5: Start a ring mode when the ring is ALREADY stopped (zero ring_stop() /
// dma_stop_safely() call). Caller holds s_mode_busy == true and !s_ring_on.
static void adc_engine_start_mode_stopped(adc_mode_t m) {
    adc_quiesce();

    adc_mode_t final_mode = ADC_MODE_OFF;
    uint mask = 0u;
    uint32_t rate = 0u;
    switch (m) {
        case ADC_MODE_IDLE:
            mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                   (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
            rate = ADC_MAX_RATE_HZ;   // 125 ksps per channel
            break;
        case ADC_MODE_ARMED:
            // V130-F2 (Option B): keep ch1 (5V_IN) in the identical 4-channel
            // round-robin order {1,2,5,7} so adc_5vin_read() stays FRESH while armed.
            mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                   (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
            rate = ADC_MAX_RATE_HZ;   // 125 ksps per channel
            break;
        case ADC_MODE_BURST:
            mask = (1u << ADC_CH_CURRENT);
            rate = ADC_MAX_RATE_HZ;   // 500 ksps
            break;
        default:
            goto done;
    }

    // Start the sequence on a known channel so the interleave phase is defined.
    adc_select_input(mask_lowest_channel(mask));
    adc_set_round_robin(mask);
    // Every ring mode runs back to back, which set_rate() always accepts; were
    // it ever refused, the ADC stays off rather than run at a stale divider.
    if (!set_rate(rate, NULL)) {
        adc_set_round_robin(0);
        goto done;
    }
    // dreq_en=true and threshold 1 so the DMA ring is fed. err_in_fifo=true: a
    // sample flagged with the error bit tells us the FIFO overran, which we
    // treat as a hard fault rather than letting the channel phase rotate.
    adc_fifo_setup(true, true, 1, true, false);
    // So FCS.OVER at a freeze means an overflow in THIS mode (adc_ring_freeze_copy).
    fifo_clear_sticky();

    // Ring BEFORE adc_run(), so the first conversion is captured and the
    // channel phase in the buffer matches the round-robin start. Poison only
    // ARMED (V125-N2) so BURST and IDLE keep 1.23 switch latency.
    // Publish `final_mode = m` even if ring_start() refused an unsafe DMA
    // channel (V127-F1), so the failed ring stays distinguishable from a
    // deliberate ADC_MODE_OFF while adc_run() is skipped when !s_ring_on.
    ring_start(mask, m == ADC_MODE_ARMED);
    if (s_ring_on) {
        const uint32_t irq_t0 = save_and_disable_interrupts();
        const uint64_t t_a = time_us_64();
        adc_run(true);
        const uint64_t t_b = time_us_64();
        s_ring_t0_us        = t_b;
        s_ring_last_poll_us = t_b;
        ring_cad_seed(t_a, (t_b >= t_a) ? t_b : t_a, 0u, 0u);
        restore_interrupts(irq_t0);
    }
    final_mode = m;

done:
    ;
    const uint32_t irq_exit = save_and_disable_interrupts();
    __dmb();
    s_mode = final_mode;
    s_mode_busy = false;
    restore_interrupts(irq_exit);
}

void adc_engine_set_mode(adc_mode_t m) {
    // V126-N2 + V130-F3 + V149-F5 + V153-F4: Enforce single-writer non-reentrancy
    // under IRQ mask, refuse while bench capture owns ADC, NEVER treat m == s_mode
    // as a no-op if a non-blocking stop is pending / handoff is active / converter
    // is stopped, and ATOMICALLY cancel/retire any leftover pre-stop alarm BEFORE
    // stopping or reconfiguring DMA so an obsolete alarm can never hijack the new mode!
    const uint32_t irq_enter = save_and_disable_interrupts();
    const bool force_rearm = s_nb_stop_active || s_idle_handoff_active ||
                             (s_ring_on && (adc_hw->cs & ADC_CS_START_MANY_BITS) == 0u);
    if (s_mode_busy || s_bench_capture || (m == s_mode && !force_rearm)) {
        restore_interrupts(irq_enter);
        return;
    }
    adc_retire_stop_alarm_locked();
    s_ch1_loss_deadline_us = 0u;
    s_nb_stop_active       = false;
    s_nb_stop_gen          = s_nb_stop_gen + 1u;
    s_nb_stop_ready        = false;
    s_nb_want_idle         = false;
    s_frozen_burst_held    = false;
    s_idle_handoff_active  = false;
    s_mode_busy            = true;
    s_mode                 = ADC_MODE_OFF;
    __dmb();
    restore_interrupts(irq_enter);

    ring_stop();
    // V156-F2: Prove bounded ADC_CS_READY_BITS == 1 and empty FIFO BEFORE
    // touching AINSEL/RROBIN so an in-flight conversion from the prior mode can
    // never complete after re-phasing and shift ch2 into ch1's supply slot!
    if (!adc_quiesce_sync()) {
        const uint32_t irq_fail = save_and_disable_interrupts();
        s_ring_dma_unsafe        = true;
        s_supply_stalled_latched = true;
        s_mode                   = ADC_MODE_OFF;
        s_mode_busy              = false;
        __dmb();
        restore_interrupts(irq_fail);
        return;
    }
    adc_engine_start_mode_stopped(m);
}

bool adc_engine_start_burst_nb(void) {
    // V152-F3 + V153-N3: Run bounded BURST startup (bounded FIFO drain, register
    // setup, non-poisoned ring_start, adc_run) and pre-BURST alarm generation bind
    // atomically under the same-core IRQ mask so a due pre-BURST alarm cannot
    // interleave mid-reconfiguration.
    const uint32_t irq = save_and_disable_interrupts();
    if (s_mode_busy || s_bench_capture || s_ring_on || s_nb_stop_active ||
        s_ring_dma_unsafe || s_capture_dma_unsafe || s_burst_hw_stopped) {
        restore_interrupts(irq);
        return false;
    }
    s_nb_want_idle        = false;
    s_nb_stop_ready       = false;
    s_frozen_burst_held   = false;
    s_idle_handoff_active = false;
    s_mode_busy           = true;
    s_mode                = ADC_MODE_OFF;
    __dmb();

    adc_engine_start_mode_stopped(ADC_MODE_BURST);
    const bool ok = (s_mode == ADC_MODE_BURST && s_ring_on);
    if (ok && s_burst_pre_stop_armed && s_burst_stop_alarm >= 0) {
        s_burst_hw_arm_gen     = s_ring_gen;
        s_burst_pre_stop_armed = false;
    }
    restore_interrupts(irq);
    return ok;
}

adc_mode_t adc_engine_mode(void) {
    return s_mode;
}

static uint32_t s_freeze_flags;
uint32_t adc_ring_freeze_flags(void) { return s_freeze_flags; }
uint32_t adc_ring_generation(void)   { return s_ring_gen; }

// See the header. Nothing races the copy because nothing is converting.
size_t adc_ring_freeze_copy(uint chan, uint64_t since_us, uint16_t *dst, size_t cap,
                            bool *overran, uint64_t *stop_us, size_t *written) {
    if (overran) *overran = false;
    if (stop_us) *stop_us = 0;
    if (written) *written = 0;
    if (!s_ring_on || !dst || chan > 7 || cap == 0) {
        s_freeze_flags = ADC_FREEZE_NOT_RUNNING;
        if (overran) *overran = true;
        return 0;
    }

    // The stop instant is what anchors every copied sample in time, so nothing
    // may run between reading the clock and stopping the conversions -- a USB
    // interrupt landing there would shift the caller's baseline/pulse split.
    // CS is read in the same breath: the ADC must still have been free-running
    // (START_MANY, EN) at the instant it was stopped (adc_engine.h, "WHY A
    // FREEZE'S RECORD IS COMPLETE").
    // If the F2/F3 hardware stop alarm already froze this generation in SRAM,
    // use its exact IRQ-captured (cs, now) witness directly.
    uint32_t flags = 0u;
    uint32_t cs = 0u;
    uint64_t now = 0u;
    bool hw_already_stopped = false;
    uint32_t irq = save_and_disable_interrupts();
    if (s_burst_hw_stopped && s_burst_hw_stop_gen == s_ring_gen) {
        cs  = s_burst_hw_stop_cs;
        now = s_burst_hw_stop_us;
        hw_already_stopped = true;
    } else {
        cs  = adc_hw->cs;
        now = time_us_64();
        adc_run(false);
    }
    restore_interrupts(irq);
    if (stop_us) *stop_us = now;
    if ((cs & ADC_CS_START_MANY_BITS) == 0u || (cs & ADC_CS_EN_BITS) == 0u)
        flags |= ADC_FREEZE_NOT_RUNNING;

    // Then, as the datasheet prescribes after clearing START_MANY (12.4.3.5):
    // wait for READY (the last conversion finished), then for the DMA to take
    // what is left in the FIFO. Both bounded; either failing makes the record
    // unusable. Skip the 2 us settle wait when the hardware alarm already
    // stopped conversions earlier and READY is already set.
    if (!hw_already_stopped || (adc_hw->cs & ADC_CS_READY_BITS) == 0u) {
        busy_wait_us(2);
    }
    for (int k = 0; k < 20 && (adc_hw->cs & ADC_CS_READY_BITS) == 0u; k++) busy_wait_us(1);
    if ((adc_hw->cs & ADC_CS_READY_BITS) == 0u) flags |= ADC_FREEZE_NOT_READY;
    for (int k = 0; k < 50 && adc_fifo_get_level() != 0; k++) busy_wait_us(1);
    if (adc_fifo_get_level() != 0u) flags |= ADC_FREEZE_NOT_DRAINED;

    // Completion barrier (independent review round 5, 2026-10-12). WRITE_ADDR
    // advances when a transfer is ISSUED, and with this ring's address wrapping
    // the RP2350 does not adjust it for transfers still in flight -- so the
    // newest slot's write may not have landed yet. A completed safe stop has
    // flushed every in-flight transfer (they "cannot be revoked"); only then is
    // the index final and every slot behind it written. A stop that did not
    // complete, or a bus error on a read or write, makes the record unusable.
    const dma_stop_t st = dma_stop_safely((uint)s_ring_dma);
    if (!st.completed) { s_ring_dma_unsafe = true; flags |= ADC_FREEZE_STOP_FAILED; }
    s_ring_on = false;
    if (st.read_error || st.write_error) flags |= ADC_FREEZE_DMA_ERROR;
    const uint32_t fcs = adc_hw->fcs;
    if (fcs & ADC_FCS_OVER_BITS)  flags |= ADC_FREEZE_FIFO_OVER;
    if (fcs & ADC_FCS_UNDER_BITS) flags |= ADC_FREEZE_FIFO_UNDER;

    const size_t w = ring_write_index();
    const size_t prev_w = s_ring_prev_w;
    const size_t delta_w = (w - prev_w) & (ADC_RING_SAMPLES - 1u);
    if (w < prev_w) s_ring_wrapped = true;
    s_ring_prev_w = w;
    s_ring_total_samples += (uint64_t)delta_w;
    if (written) *written = w;

    size_t got = 0;
    size_t newest;
    if (ring_newest_of(chan, &newest)) {
        // Only what THIS mode wrote. The clock gives an upper bound -- the SAR
        // runs at ADC_MAX_RATE_HZ aggregate, so at most (now - t0) x rate raw
        // slots, less two of margin, never the whole ring. The DMA's write index
        // gives a lower bound (once the ring has wrapped in this mode, all
        // ADC_RING_SAMPLES slots were written by this mode).
        uint64_t raw = ((now - s_ring_t0_us) * (uint64_t)ADC_MAX_RATE_HZ) / 1000000u;
        raw = raw > 2u ? raw - 2u : 0u;
        if (raw > ADC_RING_SAMPLES - 1u) raw = ADC_RING_SAMPLES - 1u;
        const size_t written_eff = s_ring_wrapped ? (size_t)ADC_RING_SAMPLES : w;
        size_t avail = adc_ring_copy_avail(raw, written_eff, s_ring_nch);
        // And only back to since_us.
        uint64_t per_ch_hz = (uint64_t)ADC_MAX_RATE_HZ / s_ring_nch;
        size_t want = since_us < now ? (size_t)(((now - since_us) * per_ch_hz) / 1000000u) : 0u;
        got = want < avail ? want : avail;
        if (got > cap) got = cap;

        // Bit 15 of a FIFO word is that conversion's ERROR flag (FCS.ERR): the
        // result is undefined and must be discarded (12.4.3.4).
        size_t i = newest;
        for (size_t k = 0; k < got; k++) {
            uint16_t v = s_ring[i];
            if (v & 0x8000u) flags |= ADC_FREEZE_CONV_ERROR;
            dst[got - 1u - k] = v & 0x0FFFu;          // oldest first
            i = (i + ADC_RING_SAMPLES - s_ring_nch) & (ADC_RING_SAMPLES - 1);
        }
    }
    s_freeze_flags = flags;
    if (overran) *overran = flags != 0u;

    adc_ring_cancel_burst_stop();
    ring_stop();
    adc_quiesce();
    s_mode = ADC_MODE_OFF;
    return got;
}

// ---------------------------------------------------------------------------
// F3 + F4 + F5 + F6: Non-blocking ring stop, copy, and unified IDLE recovery.
// Zero busy_wait_us(), zero unbounded SDK adc_fifo_drain() READY loop, zero
// 100 us dma_stop_safely() spin!
// ---------------------------------------------------------------------------
static bool     s_nb_dma_aborted  = false;
static uint32_t s_nb_flags        = 0u;
static uint64_t s_nb_stop_us      = 0u;
static uint64_t s_nb_poll_t0_us   = 0u;
static uint64_t s_nb_dma_t0_us    = 0u;
static size_t   s_nb_written      = 0u;
static uint     s_nb_saved_mask   = 0u;
static uint     s_nb_saved_nch    = 0u;
static uint64_t s_nb_saved_t0_us  = 0u;
static bool     s_nb_saved_wrap   = false;

void adc_ring_nb_stop_begin(void) {
    s_nb_stop_active = false;
    s_nb_dma_aborted = false;
    s_nb_stop_ready  = false;
    s_nb_flags       = 0u;
    s_nb_stop_us     = 0u;
    s_nb_written     = 0u;

    // F3 + V153-F1/F6: If SRAM adc_burst_stop_cb() ALREADY froze s_ring[] and
    // handed off +5V_IN sampling to s_idle_ring[] (s_frozen_burst_held == true),
    // harvest the frozen BURST metadata (including saved READY/FIFO/DMA flags!)
    // WITHOUT disturbing s_idle_ring[]!
    uint32_t irq = save_and_disable_interrupts();
    const bool hw_handed_off = s_frozen_burst_held && s_burst_hw_stopped &&
                               (s_burst_hw_stop_gen == s_frozen_burst_gen);
    if (hw_handed_off) {
        const uint32_t cs       = s_burst_hw_stop_cs;
        const uint32_t fcs      = s_burst_hw_stop_fcs;
        const uint32_t hw_flags = s_burst_hw_stop_flags;
        const bool     dfail    = s_burst_hw_dma_failed;
        s_nb_stop_us     = s_burst_hw_stop_us;
        s_nb_written     = s_burst_hw_stop_w;
        s_nb_saved_mask  = (1u << ADC_CH_CURRENT);
        s_nb_saved_nch   = 1u;
        s_nb_saved_t0_us = s_burst_hw_stop_t0_us;
        s_nb_saved_wrap  = s_burst_hw_stop_wrap;
        restore_interrupts(irq);

        s_nb_flags = hw_flags;
        if ((cs & ADC_CS_START_MANY_BITS) == 0u || (cs & ADC_CS_EN_BITS) == 0u)
            s_nb_flags |= ADC_FREEZE_NOT_RUNNING;
        if (fcs & ADC_FCS_OVER_BITS)  s_nb_flags |= ADC_FREEZE_FIFO_OVER;
        if (fcs & ADC_FCS_UNDER_BITS) s_nb_flags |= ADC_FREEZE_FIFO_UNDER;
        if (dfail && (s_nb_flags & (ADC_FREEZE_STOP_FAILED | ADC_FREEZE_DMA_ERROR)) == 0u)
            s_nb_flags |= ADC_FREEZE_STOP_FAILED;
        s_freeze_flags  = s_nb_flags;
        s_nb_stop_ready = !dfail;
        return;
    }
    if (!s_ring_on) {
        restore_interrupts(irq);
        s_nb_flags = ADC_FREEZE_NOT_RUNNING;
        return;
    }

    const uint32_t cs  = adc_hw->cs;
    const uint64_t now = time_us_64();
    adc_run(false);
    s_nb_stop_gen    = s_nb_stop_gen + 1u;
    s_nb_stop_active = true;
    restore_interrupts(irq);

    if ((cs & ADC_CS_START_MANY_BITS) == 0u || (cs & ADC_CS_EN_BITS) == 0u) {
        s_nb_flags |= ADC_FREEZE_NOT_RUNNING;
    }
    s_nb_stop_us     = now;
    s_nb_poll_t0_us  = time_us_64();
    s_nb_saved_mask  = s_ring_mask;
    s_nb_saved_nch   = s_ring_nch;
    s_nb_saved_t0_us = s_ring_t0_us;
    s_nb_saved_wrap  = s_ring_wrapped;
}

bool adc_ring_nb_stop_pending(void) {
    return s_nb_stop_active;
}

// F5 + V152-F3 + V153-F4: Non-blocking IDLE start helper (ZERO call to
// adc_engine_set_mode / ring_stop / dma_stop_safely!). Runs atomically under
// same-core IRQ mask and retires any pending recovery alarm cleanly.
static void adc_engine_start_idle_if_stopped(void) {
    const uint32_t irq = save_and_disable_interrupts();
    if (s_mode_busy || s_bench_capture || s_ring_on || s_nb_stop_active ||
        s_ring_dma_unsafe || s_capture_dma_unsafe || s_burst_hw_stopped) {
        restore_interrupts(irq);
        return;
    }
    adc_retire_stop_alarm_locked();
    s_ch1_loss_deadline_us = 0u;
    s_nb_want_idle         = false;
    s_nb_stop_ready        = false;
    s_frozen_burst_held    = false;
    s_idle_handoff_active  = false;
    s_mode_busy            = true;
    s_mode                 = ADC_MODE_OFF;
    __dmb();
    adc_engine_start_mode_stopped(ADC_MODE_IDLE);
    restore_interrupts(irq);
}

// V154-F5: Atomically convert an active BURST/pre-stop alarm to recovery (or
// arm a fresh <= 31,500 us recovery alarm when stopping healthy s_idle_ring[])
// AND commit NB-stop initiation inside ONE same-core IRQ-masked section (zero
// PRIMASK unmask gap between alarm conversion and adc_run(false)!).
// Returns:
//   1 = NB stop committed on the current acquisition; caller should poll NB stop.
//   0 = Recovery alarm ALREADY fired & resumed healthy IDLE (or ring already off);
//       caller MUST NOT stop the newly recovered stream!
//  -1 = Fresh recovery alarm allocation failed; existing stream left untouched.
static int adc_ring_convert_and_begin_nb_stop(bool stop_idle_handoff) {
    const uint32_t irq = save_and_disable_interrupts();
    if (!s_ring_on || s_nb_stop_active) {
        restore_interrupts(irq);
        return s_nb_stop_active ? 1 : 0;
    }
    if (!stop_idle_handoff && s_mode == ADC_MODE_IDLE &&
        (adc_hw->cs & ADC_CS_START_MANY_BITS) != 0u) {
        // Recovery alarm already fired and resumed a healthy IDLE stream!
        restore_interrupts(irq);
        return 0;
    }
    if (stop_idle_handoff && (!s_idle_handoff_active || s_frozen_burst_held)) {
        restore_interrupts(irq);
        return 0;
    }

    if (!stop_idle_handoff && s_burst_stop_alarm >= 0 && !s_burst_hw_stopped) {
        // Preserve existing <= 31,500 us BURST/pre-stop alarm IN PLACE (zero cancel, zero alloc!)
        s_burst_pre_stop_armed = true;
        s_burst_pre_stop_tok   = s_pre_stop_token;
    } else {
        // Allocate a fresh <= 31,500 us recovery alarm while STILL masked (never
        // extending past an existing tighter s_ch1_loss_deadline_us)!
        uint64_t eff = time_us_64() + (uint64_t)ADC_PRE_STOP_RECOVERY_US;
        if (s_ch1_loss_deadline_us != 0u && s_ch1_loss_deadline_us < eff) {
            eff = s_ch1_loss_deadline_us;
        } else if (s_ch1_loss_deadline_us == 0u) {
            s_ch1_loss_deadline_us = eff;
        }
        const alarm_id_t old_aid        = s_burst_stop_alarm;
        const bool       old_pre        = s_burst_pre_stop_armed;
        const uint32_t   old_pre_tok    = s_burst_pre_stop_tok;
        const uint32_t   old_global_tok = s_pre_stop_token;
        const uint32_t   new_tok        = s_pre_stop_token + 1u;
        s_pre_stop_token       = new_tok;
        s_burst_pre_stop_tok   = new_tok;
        s_burst_pre_stop_armed = true;
        s_burst_stop_accepting = true;
        s_burst_hw_stopped     = false;
        s_burst_hw_dma_failed  = false;
        s_burst_hw_stop_flags  = 0u;
        s_burst_hw_snap_ok     = false;
        s_burst_hw_arm_gen     = 0u;
        const alarm_id_t aid = alarm_pool_add_alarm_at(
            alarm_pool_get_default(), from_us_since_boot(eff),
            adc_burst_stop_cb, NULL, true);
        s_burst_stop_accepting = false;
        if (aid < 0) {
            s_pre_stop_token       = old_global_tok;
            s_burst_pre_stop_tok   = old_pre_tok;
            s_burst_pre_stop_armed = old_pre;
            s_burst_stop_alarm     = old_aid;
            if (old_aid < 0) s_ch1_loss_deadline_us = 0u;
            restore_interrupts(irq);
            return -1;
        }
        if (old_aid >= 0 && old_aid != aid) {
            (void)cancel_alarm(old_aid);
        }
        if (s_burst_hw_stopped) {
            if (aid >= 0) (void)cancel_alarm(aid);
            s_burst_stop_alarm = -1;
            restore_interrupts(irq);
            return 0;
        }
        s_burst_stop_alarm = aid;
    }

    // STILL IRQ-MASKED (zero unmask gap!): stop conversions and commit NB stop.
    const uint32_t cs  = adc_hw->cs;
    const uint64_t now = time_us_64();
    adc_run(false);
    s_nb_dma_aborted = false;
    s_nb_stop_ready  = false;
    s_nb_flags       = 0u;
    if ((cs & ADC_CS_START_MANY_BITS) == 0u || (cs & ADC_CS_EN_BITS) == 0u) {
        s_nb_flags |= ADC_FREEZE_NOT_RUNNING;
    }
    s_nb_stop_us     = now;
    s_nb_poll_t0_us  = now;
    s_nb_written     = 0u;
    s_nb_saved_mask  = s_ring_mask;
    s_nb_saved_nch   = s_ring_nch;
    s_nb_saved_t0_us = s_ring_t0_us;
    s_nb_saved_wrap  = s_ring_wrapped;
    s_nb_stop_gen    = s_nb_stop_gen + 1u;
    s_nb_stop_active = true;
    restore_interrupts(irq);
    return 1;
}

// F5 + V152-F2/F5 + V153-F3/F6 + V154-F5: Unified cancel/finish path independent
// of old published s_mode. Strictly non-blocking: NEVER calls adc_engine_set_mode() /
// dma_stop_safely(), switches identical 4-ch ARMED -> IDLE in place with zero
// ch1 gap, restores normal 4,096-sample/ch s_ring[] once s_frozen_burst_held is
// released (whether consumed OR discarded!), and performs alarm conversion +
// stop initiation atomically inside ONE IRQ-masked critical section!
void adc_engine_ensure_idle_nb(void) {
    if (s_ring_dma_unsafe || s_capture_dma_unsafe || s_bench_capture) return;
    if (s_nb_stop_active) {
        // V153-F3: Preserve any existing recovery alarm & original absolute deadline!
        (void)adc_ring_convert_stop_to_recovery();
        s_nb_want_idle = true;
        adc_nb_stop_t nbs = adc_ring_nb_stop_poll();
        if (nbs == ADC_NB_STOP_DONE) {
            s_nb_want_idle = false;
            adc_engine_start_idle_if_stopped();
        } else if (nbs == ADC_NB_STOP_FAIL) {
            s_nb_want_idle = false;
        }
        return;
    }

    // V152-F2: ADC_MODE_ARMED runs the hardware-identical 4-ch {1,2,5,7} 500 ksps
    // s_ring[] DMA stream as ADC_MODE_IDLE -- promote to IDLE in place with ZERO
    // ADC/DMA stop and ZERO ch1 blackout!
    if (s_mode == ADC_MODE_ARMED) {
        const uint32_t irq = save_and_disable_interrupts();
        if (s_mode == ADC_MODE_ARMED && s_ring_on && !s_idle_handoff_active &&
            !s_nb_stop_active && !s_mode_busy &&
            (adc_hw->cs & ADC_CS_START_MANY_BITS) != 0u) {
            adc_retire_stop_alarm_locked();
            s_ch1_loss_deadline_us = 0u;
            s_mode                 = ADC_MODE_IDLE;
            s_nb_want_idle         = false;
            restore_interrupts(irq);
            return;
        }
        restore_interrupts(irq);
    }

    // V152-F5 + V153-F6 + V154-F5 + V155-F4: If SRAM handoff resumed +5V_IN into
    // temporary 256-sample/ch s_idle_ring[], leave it running while the shot or
    // frozen BURST still holds ownership; once BOTH are released, atomically arm
    // a <= 31,500 us pre-stop alarm AND begin NB stop to restore 4,096-sample/ch
    // primary s_ring[] IDLE!
    if (s_idle_handoff_active && s_ring_on) {
        if (s_shot_adc_owned || s_frozen_burst_held) {
            s_nb_want_idle = false;
            return;
        }
        const int rc = adc_ring_convert_and_begin_nb_stop(true);
        if (rc <= 0) {
            s_nb_want_idle = false;
            return;
        }
        s_nb_want_idle = true;
        adc_nb_stop_t nbs = adc_ring_nb_stop_poll();
        if (nbs == ADC_NB_STOP_DONE) {
            s_nb_want_idle = false;
            adc_engine_start_idle_if_stopped();
        } else if (nbs == ADC_NB_STOP_FAIL) {
            s_nb_want_idle = false;
        }
        return;
    }

    if (s_mode == ADC_MODE_IDLE && s_ring_on &&
        (adc_hw->cs & ADC_CS_START_MANY_BITS) != 0u) {
        s_nb_want_idle = false;
        return;
    }
    if (s_ring_on) {
        // V153-F3 + V154-F5: Atomically convert the already-armed BURST stop alarm
        // IN PLACE into recovery AND commit NB stop inside ONE IRQ-masked bracket
        // (zero unmask gap where a due recovery ISR could start healthy IDLE and
        // then be stopped again!).
        const int rc = adc_ring_convert_and_begin_nb_stop(false);
        if (rc <= 0) {
            s_nb_want_idle = false;
            return;
        }
        s_nb_want_idle = true;
        adc_nb_stop_t nbs = adc_ring_nb_stop_poll();
        if (nbs == ADC_NB_STOP_DONE) {
            s_nb_want_idle = false;
            adc_engine_start_idle_if_stopped();
        } else if (nbs == ADC_NB_STOP_FAIL) {
            s_nb_want_idle = false;
        }
        return;
    }
    s_nb_want_idle = false;
    adc_engine_start_idle_if_stopped();
}

void adc_engine_service(void) {
    if (!s_nb_want_idle) {
        // V153-F6: Once shot ownership and frozen-record ownership are both
        // released, automatically drive restoration from temporary s_idle_ring[]
        // back to normal 4,096-sample/ch s_ring[] until it succeeds or faults.
        if (!s_shot_adc_owned && !s_frozen_burst_held && s_idle_handoff_active &&
            s_ring_on && !s_nb_stop_active && !s_mode_busy &&
            !s_ring_dma_unsafe && !s_capture_dma_unsafe && !s_bench_capture) {
            adc_engine_ensure_idle_nb();
        }
        return;
    }
    if (!s_nb_stop_active) {
        s_nb_want_idle = false;
        if (!s_ring_dma_unsafe && !s_capture_dma_unsafe && !s_bench_capture &&
            !s_ring_on) {
            adc_engine_start_idle_if_stopped();
        }
        return;
    }
    adc_nb_stop_t nbs = adc_ring_nb_stop_poll();
    if (nbs == ADC_NB_STOP_DONE) {
        s_nb_want_idle = false;
        adc_engine_start_idle_if_stopped();
    } else if (nbs == ADC_NB_STOP_FAIL) {
        s_nb_want_idle = false;
    }
}

adc_nb_stop_t adc_ring_nb_stop_poll(void) {
    uint32_t my_gen = 0u;
    {
        const uint32_t irq0 = save_and_disable_interrupts();
        if (!s_nb_stop_active) {
            const bool rdy = s_nb_stop_ready;
            restore_interrupts(irq0);
            return rdy ? ADC_NB_STOP_DONE : ADC_NB_STOP_FAIL;
        }
        my_gen = s_nb_stop_gen;
        restore_interrupts(irq0);
    }

    const uint64_t now = time_us_64();
    const uint64_t dt  = (now >= s_nb_poll_t0_us) ? (now - s_nb_poll_t0_us) : 0u;

    if (!s_nb_dma_aborted) {
        // 1. Wait non-blockingly for the last conversion to finish (READY == 1).
        if ((adc_hw->cs & ADC_CS_READY_BITS) == 0u) {
            if (dt < 25u) return ADC_NB_STOP_WAIT;
            s_nb_flags |= ADC_FREEZE_NOT_READY;
        }
        // 2. Wait non-blockingly for DMA to drain remaining FIFO words.
        if (adc_fifo_get_level() != 0u) {
            if (dt < 75u) return ADC_NB_STOP_WAIT;
            s_nb_flags |= ADC_FREEZE_NOT_DRAINED;
        }
        // 3. V152-F3: Verify foreground still owns this NB stop under IRQ mask
        // before issuing non-blocking DMA channel disable + abort (RP2350-E5 safe).
        const uint32_t irq3 = save_and_disable_interrupts();
        if (!s_nb_stop_active || s_nb_stop_gen != my_gen) {
            restore_interrupts(irq3);
            return ADC_NB_STOP_FAIL;
        }
        if (s_ring_dma >= 0) {
            dma_stop_nb_begin((uint)s_ring_dma);
        }
        s_nb_dma_aborted = true;
        s_nb_dma_t0_us   = now;
        restore_interrupts(irq3);
    }

    // 4. Poll DMA CHAN_ABORT + BUSY completion non-blockingly (<= 100 us).
    dma_stop_t st = { true, false, false, 0u };
    if (s_ring_dma >= 0 && !dma_stop_nb_poll((uint)s_ring_dma, &st)) {
        const uint64_t ddt = (now >= s_nb_dma_t0_us) ? (now - s_nb_dma_t0_us) : 0u;
        if (ddt < 100u) return ADC_NB_STOP_WAIT;
        const uint32_t irq_to = save_and_disable_interrupts();
        if (!s_nb_stop_active || s_nb_stop_gen != my_gen) {
            restore_interrupts(irq_to);
            return ADC_NB_STOP_FAIL;
        }
        s_ring_dma_unsafe = true;
        s_nb_flags |= ADC_FREEZE_STOP_FAILED;
        s_nb_stop_active = false;
        s_nb_stop_gen    = s_nb_stop_gen + 1u;
        s_freeze_flags = s_nb_flags;
        adc_retire_stop_alarm_locked();
        s_ch1_loss_deadline_us = 0u;
        s_burst_hw_stopped     = false;
        s_frozen_burst_held    = false;
        s_ring_gen             = s_ring_gen + 1u;
        s_active_gen           = s_active_gen + 1u;
        s_active_base          = NULL;
        s_active_samples       = 0u;
        s_active_mask          = 0u;
        s_active_prev_w        = 0u;
        s_active_total_w       = 0u;
        s_active_start_us      = 0u;
        s_active_last_us       = 0u;
        s_active_ch1_retired     = 0u;
        s_active_ch1_last_us     = 0u;
        s_active_prev_obs_us     = 0u;
        s_active_gap_unconfirmed = false;
        s_idle_handoff_active  = false;
        s_ring_on              = false;
        adc_quiesce();
        s_mode                 = ADC_MODE_OFF;
        restore_interrupts(irq_to);
        return ADC_NB_STOP_FAIL;
    }

    // V152-F3: Arbitrate stop-completion ownership atomically under same-core
    // IRQ mask! If SRAM adc_burst_stop_cb() fired right after dma_stop_nb_poll()
    // observed DMA idle and already restarted s_idle_ring[] (clearing
    // s_nb_stop_active and bumping s_nb_stop_gen), return immediately WITHOUT
    // clearing ISR handoff metadata, calling adc_quiesce(), or touching DMA!
    const uint32_t irq_fin = save_and_disable_interrupts();
    if (!s_nb_stop_active || s_nb_stop_gen != my_gen) {
        restore_interrupts(irq_fin);
        return ADC_NB_STOP_FAIL;
    }

    if (st.read_error || st.write_error) s_nb_flags |= ADC_FREEZE_DMA_ERROR;
    const uint32_t fcs = adc_hw->fcs;
    if (fcs & ADC_FCS_OVER_BITS)  s_nb_flags |= ADC_FREEZE_FIFO_OVER;
    if (fcs & ADC_FCS_UNDER_BITS) s_nb_flags |= ADC_FREEZE_FIFO_UNDER;
    if ((adc_hw->cs & ADC_CS_READY_BITS) == 0u) s_nb_flags |= ADC_FREEZE_NOT_READY;
    if (((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u) {
        adc_fifo_drain_bounded();
        if (((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u) {
            s_nb_flags |= ADC_FREEZE_NOT_DRAINED;
        }
    }

    // V155-F2: If converter READY or FIFO drain failed (or a DMA bus error
    // occurred), stopping DMA does NOT prove the old conversion completed!
    // Quarantine immediately so NO caller re-selects AINSEL/RROBIN and
    // publishes a phase-rotated 4-ch primary or alternate ring!
    if ((s_nb_flags & (ADC_FREEZE_NOT_READY | ADC_FREEZE_NOT_DRAINED | ADC_FREEZE_DMA_ERROR)) != 0u) {
        s_ring_dma_unsafe        = true;
        s_supply_stalled_latched = true;
        adc_retire_stop_alarm_locked();
        s_ch1_loss_deadline_us   = 0u;
        s_burst_hw_stopped       = false;
        s_ring_gen               = s_ring_gen + 1u;
        s_active_gen             = s_active_gen + 1u;
        s_active_base            = NULL;
        s_active_samples         = 0u;
        s_active_mask            = 0u;
        s_active_prev_w          = 0u;
        s_active_total_w         = 0u;
        s_active_start_us        = 0u;
        s_active_last_us         = 0u;
        s_active_ch1_retired     = 0u;
        s_active_ch1_last_us     = 0u;
        s_active_prev_obs_us     = 0u;
        s_active_gap_unconfirmed = false;
        s_idle_handoff_active    = false;
        s_ring_on                = false;
        adc_quiesce();
        s_mode                   = ADC_MODE_OFF;
        s_nb_stop_active         = false;
        s_nb_stop_gen            = s_nb_stop_gen + 1u;
        s_nb_stop_ready          = false;
        s_freeze_flags           = s_nb_flags;
        restore_interrupts(irq_fin);
        return ADC_NB_STOP_FAIL;
    }

    if (!s_idle_handoff_active) {
        const size_t w = ring_write_index();
        const size_t prev_w = s_ring_prev_w;
        const size_t delta_w = (w - prev_w) & (ADC_RING_SAMPLES - 1u);
        if (w < prev_w) s_ring_wrapped = true;
        s_ring_prev_w = w;
        s_ring_total_samples += (uint64_t)delta_w;
        s_nb_saved_wrap = s_ring_wrapped;
        s_nb_written    = w;
    }

    // V151-F2 + V153-F4: Preserve an already-armed pre-BURST recovery alarm
    // across normal non-blocking stop completion so there is zero gap; retire
    // any non-pre-burst alarm cleanly!
    if (!s_burst_pre_stop_armed) {
        adc_retire_stop_alarm_locked();
        s_burst_hw_stopped    = false;
        s_burst_hw_dma_failed = false;
        s_burst_hw_stop_flags = 0u;
        s_burst_hw_snap_ok    = false;
        s_burst_hw_arm_gen    = 0u;
    }
    s_ring_gen            = s_ring_gen + 1u;
    s_active_gen          = s_active_gen + 1u;
    s_active_base         = NULL;
    s_active_samples      = 0u;
    s_active_mask         = 0u;
    s_active_prev_w       = 0u;
    s_active_total_w      = 0u;
    s_active_start_us     = 0u;
    s_active_last_us      = 0u;
    s_active_ch1_retired     = 0u;
    s_active_ch1_last_us     = 0u;
    s_active_prev_obs_us     = 0u;
    s_active_gap_unconfirmed = false;
    s_idle_handoff_active = false;
    s_ring_on             = false;
    adc_quiesce();
    s_mode                = ADC_MODE_OFF;
    s_nb_stop_active      = false;
    s_nb_stop_gen         = s_nb_stop_gen + 1u;
    s_nb_stop_ready       = true;
    s_freeze_flags        = s_nb_flags;
    restore_interrupts(irq_fin);
    return ADC_NB_STOP_DONE;
}

size_t adc_ring_nb_copy(uint chan, uint64_t since_us, uint16_t *dst, size_t cap,
                        bool *overran, uint64_t *stop_us, size_t *written) {
    if (overran) *overran = false;
    if (stop_us) *stop_us = s_nb_stop_us;
    if (written) *written = s_nb_written;
    if (!s_nb_stop_ready || !dst || chan > 7 || cap == 0 || s_nb_saved_nch == 0u) {
        s_freeze_flags = s_nb_flags ? s_nb_flags : ADC_FREEZE_NOT_RUNNING;
        if (overran) *overran = true;
        return 0u;
    }

    uint32_t flags = s_nb_flags;
    size_t got = 0u;

    // Locate newest slot for `chan` using the saved pre-stop layout.
    if ((s_nb_saved_mask & (1u << chan)) != 0u) {
        uint slot = 0u;
        for (uint c = 0u; c < chan; c++) {
            if (s_nb_saved_mask & (1u << c)) slot++;
        }
        const size_t full_groups = s_nb_written / s_nb_saved_nch;
        const size_t newest = ((full_groups > 0u ? (full_groups - 1u) * s_nb_saved_nch
                                                 : (ADC_RING_SAMPLES - s_nb_saved_nch))
                              + slot) & (ADC_RING_SAMPLES - 1u);

        uint64_t raw = ((s_nb_stop_us - s_nb_saved_t0_us) * (uint64_t)ADC_MAX_RATE_HZ) / 1000000u;
        raw = raw > 2u ? raw - 2u : 0u;
        if (raw > ADC_RING_SAMPLES - 1u) raw = ADC_RING_SAMPLES - 1u;
        const size_t written_eff = s_nb_saved_wrap ? (size_t)ADC_RING_SAMPLES : s_nb_written;
        const size_t avail = adc_ring_copy_avail(raw, written_eff, s_nb_saved_nch);
        const uint64_t per_ch_hz = (uint64_t)ADC_MAX_RATE_HZ / s_nb_saved_nch;
        const size_t want = since_us < s_nb_stop_us
                          ? (size_t)(((s_nb_stop_us - since_us) * per_ch_hz) / 1000000u) : 0u;
        got = want < avail ? want : avail;
        if (got > cap) got = cap;

        if (s_nb_saved_nch == 1u && got > 0u) {
            // V159-F1: Contiguous 2-segment 32-bit word copy+OR+mask for 1-ch
            // BURST records (2 samples per iteration, zero per-sample modulo
            // arithmetic, preserving exact bit-15 ADC_FREEZE_CONV_ERROR and
            // 12-bit masking!).
            const size_t oldest = (newest + ADC_RING_SAMPLES + 1u - got) & (ADC_RING_SAMPLES - 1u);
            const size_t tail   = ADC_RING_SAMPLES - oldest;
            const size_t first  = (got < tail) ? got : tail;
            const size_t seg_n[2]   = { first, got - first };
            const uint16_t *seg_s[2] = { &s_ring[oldest], &s_ring[0] };
            uint16_t *seg_d[2]      = { dst, dst + first };
            uint32_t err_or = 0u;
            for (unsigned seg = 0u; seg < 2u; seg++) {
                const uint16_t *sp = seg_s[seg];
                uint16_t       *dp = seg_d[seg];
                const size_t    sn = seg_n[seg];
                size_t k = 0u;
                for (; k + 3u < sn; k += 4u) {
                    uint32_t w0, w1;
                    memcpy(&w0, &sp[k], sizeof(w0));
                    memcpy(&w1, &sp[k + 2u], sizeof(w1));
                    err_or |= w0 | w1;
                    w0 &= 0x0FFF0FFFu;
                    w1 &= 0x0FFF0FFFu;
                    memcpy(&dp[k], &w0, sizeof(w0));
                    memcpy(&dp[k + 2u], &w1, sizeof(w1));
                }
                for (; k + 1u < sn; k += 2u) {
                    uint32_t w;
                    memcpy(&w, &sp[k], sizeof(w));
                    err_or |= w;
                    w &= 0x0FFF0FFFu;
                    memcpy(&dp[k], &w, sizeof(w));
                }
                if (k < sn) {
                    const uint16_t v = sp[k];
                    err_or |= (uint32_t)v;
                    dp[k] = (uint16_t)(v & 0x0FFFu);
                }
            }
            if ((err_or & 0x80008000u) != 0u) flags |= ADC_FREEZE_CONV_ERROR;
        } else {
            size_t i = newest;
            for (size_t k = 0u; k < got; k++) {
                uint16_t v = s_ring[i];
                if (v & 0x8000u) flags |= ADC_FREEZE_CONV_ERROR;
                dst[got - 1u - k] = v & 0x0FFFu;
                i = (i + ADC_RING_SAMPLES - s_nb_saved_nch) & (ADC_RING_SAMPLES - 1u);
            }
        }
    }

    s_nb_stop_ready     = false;
    s_frozen_burst_held = false;
    s_freeze_flags      = flags;
    if (overran) *overran = (flags != 0u);
    return got;
}

// ---------------------------------------------------------------------------
// `adc ringtest`. The switch live mode makes before every firing, watched from
// outside: IDLE -> BURST, then poll the DMA's write index for a fixed window.
// Board 1 (2026-10-12) showed ~200 us of BURST with nothing written; this says
// whether that is the switch itself, and how long it lasts.
// ---------------------------------------------------------------------------
static const uint32_t k_probe_at_us[ADC_PROBE_POINTS] = { 0u, 10u, 25u, 50u, 100u, 200u, 400u, 800u };

bool adc_ring_probe(adc_ring_probe_t *p) {
    if (!p) return false;
    memset(p, 0, sizeof(*p));
    p->first_us = p->ready_us = UINT32_MAX;
    if (s_shot_adc_owned || s_bench_capture ||
        s_mode != ADC_MODE_IDLE || !s_ring_on || s_ring_dma < 0) return false;

    uint64_t t_call = time_us_64();
    adc_engine_set_mode(ADC_MODE_BURST);
    uint64_t t0 = time_us_64();
    p->switch_us = (uint32_t)(t0 - t_call);

    uint32_t next = 0;
    for (;;) {
        uint32_t dt = (uint32_t)(time_us_64() - t0);
        size_t   w  = ring_write_index();
        if (w > 0u && p->first_us == UINT32_MAX) p->first_us = dt;
        if (w >= STROBE_LIVE_RING_READY_SAMPLES && p->ready_us == UINT32_MAX) p->ready_us = dt;
        while (next < ADC_PROBE_POINTS && dt >= k_probe_at_us[next]) {
            p->at_us[next] = dt;            // when it was actually read
            p->written_at[next] = w;
            next++;
        }
        if (dt >= ADC_PROBE_WINDOW_US) { p->written_end = w; p->window_us = dt; break; }
    }
    p->over = (adc_hw->fcs & ADC_FCS_OVER_BITS) != 0u;
    for (size_t k = 0; k < ADC_PROBE_HEAD; k++) {
        p->head[k] = s_ring[k] & 0x0FFFu;
        if (s_ring[k] & 0x8000u) p->conv_err = true;
    }

    // The live coverage relation, measured with nothing fired: pairs of snapshots
    // taken exactly as run_live() takes them, ADC_PROBE_PAIR_US apart -- warm,
    // then with the XIP cache invalidated just before the first one.
    for (int c = 0; c < 2; c++) {
        adc_ring_pair_t *q = &p->pair[c];
        adc_ring_snap_t a, b;
        if (c == 1) xip_cache_invalidate_all();
        uint32_t irq = save_and_disable_interrupts();
        bool ok_a = adc_ring_snapshot(&a);
        restore_interrupts(irq);
        busy_wait_us(ADC_PROBE_PAIR_US);
        irq = save_and_disable_interrupts();
        bool ok_b = adc_ring_snapshot(&b);
        restore_interrupts(irq);
        q->cps = adc_cycles_per_sample();
        q->ok  = ok_a && ok_b && a.gen == b.gen && b.w >= a.w;
        if (q->ok) {
            q->samples = b.w - a.w;
            q->span_lo = adc_systick_elapsed(a.tick_lo, b.tick_lo);
            q->b1      = a.bracket;
            q->b2      = b.bracket;
        }
    }

    adc_engine_set_mode(ADC_MODE_IDLE);
    return true;
}

// ---------------------------------------------------------------------------

// Shared bounded single-channel read (including the deliberate OFF supply path). If ring_stop()
// latches s_ring_dma_unsafe, abort immediately with 0 direct conversions and
// leave *out untouched.
static bool adc_read_avg_safe(uint chan, uint n, uint16_t *out) {
    if (s_shot_adc_owned || s_bench_capture || s_ring_dma_unsafe || s_capture_dma_unsafe) return false;
    if (chan > 7 || !((ADC_VALID_MASK >> chan) & 1u)) return false;
    if (n < 1) n = 1;
    if (n > 4096) n = 4096;

    adc_mode_t prev = s_mode;
    ring_stop();
    if (s_ring_dma_unsafe) {
        adc_quiesce();
        return false;
    }
    // V158-F2: Bounded READY + FIFO drain BEFORE baseline selection, and
    // time-/iteration-bounded single-conversion reads (zero unbounded SDK
    // adc_read() READY loop!) for all `n` baseline samples.
    if (!adc_quiesce_sync()) {
        s_ring_dma_unsafe        = true;
        s_supply_stalled_latched = true;
        s_mode                   = ADC_MODE_OFF;
        return false;
    }
    adc_select_input(chan);
    (void)set_rate(ADC_MAX_RATE_HZ, NULL);

    uint32_t sum = 0;
    for (uint i = 0; i < n; i++) {
        uint16_t code = 0u;
        if (!adc_read_single_bounded(&code)) {
            s_ring_dma_unsafe        = true;
            s_supply_stalled_latched = true;
            s_mode                   = ADC_MODE_OFF;
            return false;
        }
        sum += code;
    }

    s_mode = ADC_MODE_OFF;
    if (prev != ADC_MODE_OFF) adc_engine_set_mode(prev);
    if (out) *out = (uint16_t)(sum / n);
    return true;
}

uint16_t adc_read_avg(uint chan, uint n) {
    uint16_t code = 0u;
    (void)adc_read_avg_safe(chan, n, &code);
    return code;
}

float adc_read_volts(uint chan, uint n) {
    return adc_code_to_volts(adc_read_avg(chan, n));
}

bool adc_5vin_latch_ok(float fresh_volts) {
    return fresh_volts >= V5_MIN_FOR_LATCH && s_5vin_last_code > V5IN_USB_RAW_MAX;
}

bool adc_5vin_sustained_ok(float fresh_volts) {
    // Do not let display calibration turn documented USB-only samples into
    // evidence of an external supply after J1 is removed from a latched board.
    return fresh_volts >= V5_MIN_SUSTAINED && s_5vin_last_code > V5IN_USB_RAW_MAX;
}

bool adc_5vin_sustained_recover_ok(float fresh_volts) {
    // Schmitt hysteresis above V5IN_USB_RAW_MAX so 1-LSB / ordinary ADC chatter
    // around the boundary cannot reset the 500 ms debounce or admit blind capture.
    return fresh_volts >= V5_MIN_SUSTAINED &&
           s_5vin_last_code > (V5IN_USB_RAW_MAX + V5IN_USB_RAW_RECOVER_HYST);
}

static void v5in_record(float v, uint16_t code) {
    s_5vin_last_code = code;
    s_5vin_last    = v;
    s_5vin_last_ms = to_ms_since_boot(get_absolute_time());
    s_5vin_valid   = true;
}

adc_supply_health_t adc_5vin_reentry_poll(adc_ring_snap_t *witness) {
    // adc_5vin_read() may synchronously restart a faulty ring. A shot may
    // refuse on that fault, but must never perform that recovery in shot_step.
    adc_active_ring_t r;
    if (!witness || !s_shot_adc_owned || s_mode != ADC_MODE_IDLE || s_supply_stalled_latched)
        return ADC_SUPPLY_UNHEALTHY;
    if (!active_ring_snapshot(&r) || r.nch != 4u || !shot_stream_running()) goto invalid;

    // Prove forward motion between calls, rather than spinning for an index
    // change. An empty/old generation or a long observation gap starts over.
    const bool same = witness->t_us != 0u && witness->gen == r.gen;
    if (same && (r.now_us < witness->t_us || r.total_w < witness->total_samples))
        goto invalid;
    if (same && r.total_w == witness->total_samples) {
        if (r.now_us - witness->t_us > 16u) goto invalid;
        return ADC_SUPPLY_NEEDS_CONFIRM;
    }
    const bool moving = same && r.now_us - witness->t_us < V5IN_FRESH_TIMEOUT_US;
    witness->gen = r.gen;
    witness->t_us = r.now_us;
    witness->total_samples = r.total_w;
    if (!moving || r.gap_unconfirmed || r.total_w < (V5IN_FRESH_SAMPLES + 1u) * r.nch + ADC_RING_INFLIGHT_WORDS)
        return ADC_SUPPLY_NEEDS_CONFIRM;

    adc_ring_view_t v;
    uint16_t code;
    if (!adc_ring_view(ADC_CH_5VIN, &v) || v.gen != r.gen || v.valid_samples < V5IN_FRESH_SAMPLES ||
        adc_5vin_from_ring(v.base, v.mask, v.w_at_snap, v.stride,
                           (unsigned)(v.newest % v.stride), V5IN_FRESH_SAMPLES,
                           false, &code) != ADC_5VIN_FRESH ||
        !adc_ring_view_valid(&v, V5IN_FRESH_SAMPLES - 1u) ||
        adc_ring_supply_health() != ADC_SUPPLY_HEALTHY)
        goto invalid;
    const float volts = adc_code_to_volts(code) * V5IN_DIVIDER * s_5vin_scale;
    v5in_record(volts, code);
    return adc_5vin_sustained_recover_ok(volts) ? ADC_SUPPLY_HEALTHY : ADC_SUPPLY_UNHEALTHY;

invalid:
    // Keep an unreadable observation latched just as adc_5vin_read() does;
    // leave recovery to the normal supply monitor. Low voltage is readable.
    s_supply_stalled_latched = true;
    return ADC_SUPPLY_UNHEALTHY;
}

// V153-F1 + V154-F2: Restart a faulty resumed s_idle_ring[] supply stream
// strictly ON s_idle_ring[] without touching s_ring[], s_ring_gen, or
// s_frozen_burst_held! Proves READY == 1, FIFO empty, and clean RP2350-E5 DMA
// stop BEFORE touching AINSEL or RROBIN so a late conversion can never rotate
// the 4-ch phase and alias ch2 as ch1! On failure, quarantines the ring while
// keeping s_ring[] / s_frozen_burst_held intact for shot judgment.
static void adc_restart_idle_handoff_ring(void) {
    if (s_ring_dma < 0 || s_ring_dma_unsafe || s_capture_dma_unsafe || s_mode_busy) return;
    const uint32_t irq0 = save_and_disable_interrupts();
    s_mode_busy = true;
    __dmb();
    restore_interrupts(irq0);

    adc_run(false);

    // V154-F2: Bounded READY wait BEFORE disabling DMA or touching AINSEL/RROBIN!
    for (uint32_t k = 0u; k < 64u && (adc_hw->cs & ADC_CS_READY_BITS) == 0u; k++) {
        __nop();
    }
    const bool ready1 = ((adc_hw->cs & ADC_CS_READY_BITS) != 0u);
    for (uint32_t k = 0u; k < 64u && ((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) != 0u; k++) {
        __nop();
    }

    const dma_stop_t st = dma_stop_safely((uint)s_ring_dma);
    // Drain any residual FIFO words only AFTER READY was checked, then re-verify
    // READY == 1 and FIFO level == 0 before reconfiguring AINSEL/RROBIN!
    adc_fifo_drain_bounded();
    const bool ready2     = ((adc_hw->cs & ADC_CS_READY_BITS) != 0u);
    const bool fifo_empty = (((adc_hw->fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) == 0u);
    const bool restart_ok = ready1 && ready2 && fifo_empty &&
                            st.completed && !st.read_error && !st.write_error;
    if (!restart_ok) {
        const uint32_t irq_fail = save_and_disable_interrupts();
        s_ring_dma_unsafe        = true;
        s_supply_stalled_latched = true;
        s_active_base            = NULL;
        s_active_samples         = 0u;
        s_active_mask            = 0u;
        s_active_prev_w          = 0u;
        s_active_total_w         = 0u;
        s_active_start_us        = 0u;
        s_active_last_us         = 0u;
        s_active_ch1_retired     = 0u;
        s_active_ch1_last_us     = 0u;
        s_active_prev_obs_us     = 0u;
        s_active_gap_unconfirmed = false;
        s_active_gen             = s_active_gen + 1u;
        s_idle_handoff_active    = false;
        s_ring_on                = false;
        s_mode                   = ADC_MODE_OFF;
        s_mode_busy              = false;
        restore_interrupts(irq_fail);
        return;
    }

    adc_set_round_robin(0);
    const uint idle_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                           (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
    adc_select_input(ADC_CH_5VIN);
    adc_set_round_robin(idle_mask);
    (void)set_rate(ADC_MAX_RATE_HZ, NULL);
    adc_fifo_setup(true, true, 1, true, false);
    fifo_clear_sticky();

    const uint ch = (uint)s_ring_dma;
    dma_clear_errors(ch);
    dma_channel_config c = dma_channel_get_default_config(ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_ring(&c, true, 11u); // 2048 B = 1024 uint16_t
    channel_config_set_dreq(&c, DREQ_ADC);
    dma_channel_set_config(ch, &c, false);
    dma_channel_set_read_addr(ch, &adc_hw->fifo, false);
    dma_channel_set_write_addr(ch, s_idle_ring, false);

    const uint32_t irq1 = save_and_disable_interrupts();
    const uint64_t t_hand = time_us_64();
    s_ring_mask           = idle_mask;
    s_ring_nch            = 4u;
    s_active_base         = s_idle_ring;
    s_active_samples      = ADC_IDLE_RING_SAMPLES;
    s_active_mask         = ADC_IDLE_RING_SAMPLES - 1u;
    s_active_prev_w       = 0u;
    s_active_total_w      = 0u;
    s_active_start_us        = t_hand;
    s_active_last_us         = t_hand;
    s_active_ch1_retired     = 0u;
    s_active_ch1_last_us     = 0u;
    s_active_prev_obs_us     = t_hand;
    s_active_gap_unconfirmed = false;
    s_active_gen             = s_active_gen + 1u;
    s_idle_handoff_active = true;
    s_mode                = ADC_MODE_IDLE;
    s_ring_on             = true;
    dma_channel_set_trans_count(ch, dma_encode_endless_transfer_count(), true);
    adc_run(true);
    s_mode_busy           = false;
    restore_interrupts(irq1);
}

adc_5vin_status_t adc_5vin_read(float *volts) {
    if (volts) *volts = s_5vin_last;          // the last good value, for display

    // V127-F1 + V128-F2: Once a ring DMA stop fails to complete, the channel is
    // permanently unsafe (and s_mode_busy temporarily parks s_mode at OFF
    // during a mode transition). Never mask an unsafe ring DMA behind
    // s_bench_capture or fall back to synchronous direct conversions: fail
    // closed as STALLED so the power FSM treats the supply as unreadable.
    if (s_ring_dma_unsafe || s_capture_dma_unsafe || s_mode_busy) {
        s_supply_stalled_latched = true;
        return ADC_5VIN_STALLED;
    }

    // A healthy bench capture owns the ADC: deliberately not sampling ch1.
    if (s_bench_capture) return ADC_5VIN_NOT_SAMPLED;

    // No ring at all (deliberate boot / ADC_MODE_OFF with healthy DMA): a
    // blocking read is fresh by construction -- it commands its own conversions.
    // Do not disrupt a shot or promote a failed direct conversion to FRESH.
    if (s_mode == ADC_MODE_OFF) {
        if (s_shot_adc_owned) {
            s_supply_stalled_latched = true;
            return ADC_5VIN_STALLED;
        }
        adc_hw->cs = (adc_hw->cs & ~ADC_CS_START_ONCE_BITS) | ADC_CS_ERR_STICKY_BITS;
        uint16_t code;
        if (!adc_read_avg_safe(ADC_CH_5VIN, 256u, &code)) {
            s_supply_stalled_latched = true;
            return ADC_5VIN_STALLED;
        }
        const float v = adc_code_to_volts(code) * V5IN_DIVIDER * s_5vin_scale;
        if (adc_hw->cs & ADC_CS_ERR_STICKY_BITS) {
            s_supply_stalled_latched = true;
            return ADC_5VIN_INVALID;
        }
        s_supply_stalled_latched = false;
        v5in_record(v, code);
        if (volts) *volts = v;
        return ADC_5VIN_FRESH;
    }
    // F8: Read coherent active-ring descriptor (s_ring or s_idle_ring).
    adc_active_ring_t r;
    if (!active_ring_snapshot(&r)) {
        s_supply_stalled_latched = true;
        return ADC_5VIN_STALLED;
    }
    // ch1 is not in this mode's round-robin -- BURST is {0}.
    const int slot = ring_slot_in_mask(r.mask_ch, ADC_CH_5VIN);
    if (slot < 0) return ADC_5VIN_NOT_SAMPLED;

    const uint16_t *rbuf = r.base;
    const size_t    mask = r.mask;
    const size_t    nch  = r.nch;
    const size_t    need = (size_t)V5IN_FRESH_SAMPLES * nch + (size_t)ADC_RING_INFLIGHT_WORDS + nch;
    const uint32_t  dma_err_bits = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS |
                                   DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS |
                                   DMA_CH0_CTRL_TRIG_AHB_ERROR_BITS;

    // V162-F1 + V161-F2 + v1.65 WP0.1 + v1.65 Final-Gate F1:
    //   - Whenever !power_rails_ready() (ALL PS_STANDBY 5.05 V latch-admission
    //     reads, PS_POWERING_ON 4.60 V under-load checks, PS_PI_BOOTING,
    //     PS_SHUTTING_DOWN, PS_FORCE_OFF, PS_FAULT -- REGARDLESS of shot_state()
    //     or shot_busy(), including a PS_STANDBY + SHOT_LOGGING overlap after
    //     emergency stop!) OR shot_state() == SHOT_IDLE (idle monitoring, CLI
    //     `v5in`): ALWAYS wait for the full `need = 524` NEW raw words strictly
    //     AFTER this call begins (1,048 us) so every averaged ch1 sample is
    //     acquired post-request and >= 9 raw words behind `w` (NEVER taking the
    //     1-word rolling path or the unprimed shot_busy() NOT_SAMPLED early
    //     return; 100% preserving PS_STANDBY USB-only refusal and immediate
    //     stall detection!).
    //   - Whenever power_rails_ready() AND (SHOT_ARMED or SHOT_SETTLING):
    //     the latch is ALREADY closed and a 1,048-2,270 us blocking spin on
    //     100 ms supply polls / Pi LINK_STATUS polls would blind optical ball
    //     detection (~100-227 mm @ 100 m/s!). When the 4-ch ARMED ring is
    //     continuously tracked and primed (`!r.gap_unconfirmed && r.total_w >=
    //     need` with `last_us` within `V5IN_FRESH_TIMEOUT_US` and
    //     `s_armed_reprime_words == 0u`), prove >= 1 live word advance within
    //     <= 16 us (else ADC_5VIN_STALLED), average the retirement-safe trailing
    //     128 ch1 samples, and enforce full pre- and post-sum V155-F3
    //     closing-bracket validation. If unprimed or after a >= 3 ms observation
    //     gap, fall through to the 524-word re-confirmation so periodic
    //     `supply_lost()` is never blinded!
    //   - Whenever power_rails_ready() AND shot_busy() (in-flight shot with
    //     rails up, 30 us Phase B launch window): identical to V162-F1 -- if
    //     ineligible, NEVER fall through to the 1,048 us blocking wait; verify
    //     DMA/FCS/newest-ch1 and >= 1 live advance within <= 16 us and return
    //     ADC_5VIN_NOT_SAMPLED (or fail closed as STALLED/INVALID).
    const bool rails_up = power_rails_ready();
    const bool in_flight_fast_ok = rails_up && shot_busy();
    const bool armed_fast_ok =
        rails_up &&
        (shot_state() == SHOT_ARMED || shot_state() == SHOT_SETTLING) &&
        s_mode == ADC_MODE_ARMED && s_armed_reprime_words == 0u;
    const bool shot_fast_eligible =
        (in_flight_fast_ok || armed_fast_ok) && !r.gap_unconfirmed &&
        (r.total_w >= (uint64_t)need) &&
        (r.last_us != 0u) && (r.now_us >= r.last_us) &&
        ((r.now_us - r.last_us) < (uint64_t)V5IN_FRESH_TIMEOUT_US);

    if (in_flight_fast_ok && !shot_fast_eligible) {
        const uint32_t fcs0  = adc_hw->fcs;
        const uint32_t ctrl0 = dma_hw->ch[s_ring_dma].ctrl_trig;
        const bool dma_running0 =
            (ctrl0 & (DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS)) ==
            (DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS);
        const bool hw_bad0 =
            (fcs0 & (ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS)) != 0u ||
            (ctrl0 & dma_err_bits) != 0u;
        if (!dma_running0) {
            s_supply_stalled_latched = true;
            return ADC_5VIN_STALLED;
        }
        if (hw_bad0) {
            s_supply_stalled_latched = true;
            if (s_idle_handoff_active) adc_restart_idle_handoff_ring();
            else adc_engine_set_mode(s_mode);
            return s_ring_dma_unsafe ? ADC_5VIN_STALLED : ADC_5VIN_INVALID;
        }
        // Never hide a conversion-error-tagged retired ch1 sample (0x8000) behind NOT_SAMPLED!
        if (r.total_w > (uint64_t)ADC_RING_INFLIGHT_WORDS + (uint64_t)slot) {
            size_t ch1_idx = 0u;
            if (active_ring_newest_of(&r, ADC_CH_5VIN, &ch1_idx) &&
                (r.base[ch1_idx] & 0x8000u) != 0u) {
                s_supply_stalled_latched = true;
                return ADC_5VIN_INVALID;
            }
        }
        const size_t   w0_p = r.w_now;
        const uint64_t t0_p = time_us_64();
        adc_active_ring_t cur_p;
        for (;;) {
            if (!active_ring_snapshot(&cur_p) || cur_p.gen != r.gen) {
                s_supply_stalled_latched = true;
                return ADC_5VIN_STALLED;
            }
            if (((cur_p.w_now - w0_p) & mask) >= 1u) return ADC_5VIN_NOT_SAMPLED;
            if (time_us_64() - t0_p > 16u) {
                s_supply_stalled_latched = true;
                return ADC_5VIN_STALLED;
            }
        }
    }

    const size_t   wait_words   = shot_fast_eligible ? 1u : need;
    const uint64_t wait_timeout = shot_fast_eligible ? 16u : (uint64_t)V5IN_FRESH_TIMEOUT_US;
    const size_t   w0 = r.w_now;
    const uint64_t t0 = time_us_64();
    adc_active_ring_t cur;
    size_t w;
    for (;;) {
        if (!active_ring_snapshot(&cur) || cur.gen != r.gen) {
            s_supply_stalled_latched = true;
            return ADC_5VIN_STALLED;
        }
        w = cur.w_now;
        if (((w - w0) & mask) >= wait_words) break;
        if (time_us_64() - t0 > wait_timeout) {
            s_supply_stalled_latched = true;
            return ADC_5VIN_STALLED;
        }
    }

    // Integrity (review round 6): a FIFO overflow since the ring started has LOST
    // conversions, so the round-robin may have rotated and "ch1's slots" may hold
    // another channel; an underflow or a DMA bus error makes the ring untrusted
    // too. Read the sticky flags BEFORE summing, AND re-verify them plus
    // generation and overwrite distance AFTER summing (V155-F3)!
    const uint32_t fcs  = adc_hw->fcs;
    const uint32_t ctrl = dma_hw->ch[s_ring_dma].ctrl_trig;
    const bool hw_bad =
        (fcs & (ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS)) != 0u ||
        (ctrl & dma_err_bits) != 0u;

    const uint64_t t_before_sum = cur.now_us;
    const uint64_t total_before = cur.total_w;
    uint16_t code = 0;
    adc_5vin_status_t st = adc_5vin_from_ring(rbuf, mask, w, (unsigned)nch, (unsigned)slot,
                                              V5IN_FRESH_SAMPLES, hw_bad, &code);
    bool post_hw_bad = hw_bad;
    if (st == ADC_5VIN_FRESH) {
        // V155-F3: Closing-bracket validation AFTER summing the 128 samples!
        // Reject if generation changed, new FCS/DMA errors occurred, or writer
        // advance (modular, monotonic, or elapsed-time upper bound) could have
        // overwritten the oldest summed ch1 slot during preemption!
        adc_active_ring_t after;
        const bool after_ok = active_ring_snapshot(&after);
        const uint32_t fcs2  = adc_hw->fcs;
        const uint32_t ctrl2 = (s_ring_dma >= 0) ? dma_hw->ch[s_ring_dma].ctrl_trig : 0u;
        const bool hw_bad2 =
            (fcs2 & (ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS)) != 0u ||
            (ctrl2 & dma_err_bits) != 0u;
        const uint64_t span_raw = (uint64_t)ADC_RING_INFLIGHT_WORDS + (uint64_t)nch +
                                  (uint64_t)(V5IN_FRESH_SAMPLES - 1u) * (uint64_t)nch;
        bool lapped = !after_ok || after.gen != r.gen || after.base != r.base ||
                      after.mask != r.mask || after.nch != r.nch ||
                      after.now_us < t_before_sum;
        if (!lapped) {
            const uint64_t adv_mod  = (uint64_t)((after.w_now - w) & mask);
            const uint64_t adv_mono = (after.total_w >= total_before)
                                    ? (after.total_w - total_before) : (uint64_t)r.samples;
            const uint64_t dt_sum   = after.now_us - t_before_sum;
            const uint64_t adv_time = (dt_sum * (uint64_t)ADC_MAX_RATE_HZ) / 1000000ULL + 4ULL;
            uint64_t adv = adv_mono;
            if (adv_mod  > adv) adv = adv_mod;
            if (adv_time > adv) adv = adv_time;
            if (span_raw + adv > (uint64_t)r.samples) lapped = true;
        }
        if (hw_bad2 || lapped) {
            post_hw_bad = post_hw_bad || hw_bad2;
            st = ADC_5VIN_INVALID;
        }
    }

    if (st != ADC_5VIN_FRESH) {
        // V155-F1: Latch unhealthy on BOTH ADC_5VIN_STALLED and ADC_5VIN_INVALID
        // so Phase B never launches on a conversion-error or lapped supply read!
        s_supply_stalled_latched = true;
        // Re-establish the channel sequence -- a restart clears the sticky flags
        // and starts the round-robin from a known channel -- so a later reading
        // can be trusted. This one is not: the caller sees INVALID (or STALLED
        // if restart quarantined!).
        // V153-F1 + V154-F2: If a frozen BURST capture is still held in s_ring[]
        // (or we are running on s_idle_ring[]), restart strictly on s_idle_ring[]
        // with bounded READY/drain/abort proof so s_ring[] is NEVER touched and
        // AINSEL can NEVER rotate onto ch2!
        if (post_hw_bad) {
            if (s_idle_handoff_active || s_frozen_burst_held) {
                adc_restart_idle_handoff_ring();
                if (s_ring_dma_unsafe) {
                    return ADC_5VIN_STALLED;
                }
            } else {
                const adc_mode_t m = s_mode;
                s_mode = ADC_MODE_OFF;
                adc_engine_set_mode(m);
            }
        }
        return st;
    }
    s_supply_stalled_latched = false;
    const float v = adc_code_to_volts(code) * V5IN_DIVIDER * s_5vin_scale;
    v5in_record(v, code);
    if (volts) *volts = v;
    return ADC_5VIN_FRESH;
}

float adc_read_5vin_volts(void) {
    float v = 0.0f;
    (void)adc_5vin_read(&v);
    return v;
}

uint32_t adc_5vin_age_ms(void) {
    if (!s_5vin_valid) return UINT32_MAX;
    return to_ms_since_boot(get_absolute_time()) - s_5vin_last_ms;
}

bool adc_set_5vin_scale(float s) {
    if (!adc_5vin_scale_valid(s)) return false;
    s_5vin_scale = s;
    return true;
}

float adc_get_5vin_scale(void) {
    return s_5vin_scale;
}

float adc_default_5vin_scale(void) {
    return V5IN_SCALE_DEFAULT;
}

// ---------------------------------------------------------------------------

bool adc_rail_latched(void) {
    const pstate_t ps = power_fsm_state();
    return gpio_get_out_level(PIN_LATCH_CONTROL) ||
           ps == PS_POWERING_ON || ps == PS_PI_BOOTING ||
           ps == PS_RUNNING || ps == PS_BENCH_RUNNING ||
           ps == PS_SHUTTING_DOWN;
}

uint32_t adc_capture_duration_ms(size_t n_samples, uint32_t rate_hz) {
    uint32_t div;
    if (!n_samples || !adc_div_for_rate(ADC_CLK_HZ, ADC_MAX_RATE_HZ, rate_hz, &div)) return UINT32_MAX;
    // Use the programmed 16.8 divider, not its nearest-Hz display value.
    const uint64_t n = n_samples < ADC_CAPTURE_MAX_SAMPLES ? n_samples : ADC_CAPTURE_MAX_SAMPLES;
    const uint32_t period = div ? 256u + div : 96u * 256u;
    const uint32_t per_ms = ((uint32_t)ADC_CLK_HZ / 1000u) * 256u;
    return (uint32_t)((n * period + per_ms - 1u) / per_ms);
}

// v1.65 r3 (r2 F1): While the switched +5V rail is latched, refuse any
// supply-blind capture whose worst-case duration exceeds
// ADC_LATCHED_CAPTURE_MAX_MS (200 ms, well below V5_LOW_DEBOUNCE_MS = 500 ms),
// during PS_POWERING_ON settle, or whenever a fresh +5V_IN reading is not
// >= V5_MIN_SUSTAINED (preventing back-to-back short captures from starving
// power_fsm's supply_lost() monitor). No capture starts on refusal; the entry
// supply read retains its ordinary error recovery.
static bool adc_capture_latched_admit(uint64_t worst_case_ms) {
    if (worst_case_ms > (uint64_t)ADC_LATCHED_CAPTURE_MAX_MS) return false;
    if (power_fsm_state() == PS_POWERING_ON) return false;
    float v5 = 0.0f;
    return adc_5vin_read(&v5) == ADC_5VIN_FRESH && adc_5vin_sustained_recover_ok(v5);
}

size_t adc_capture(uint chan_mask, size_t n_samples, uint32_t rate_hz) {
    if (s_shot_adc_owned || s_bench_capture) return 0;
    chan_mask &= ADC_VALID_MASK;
    if (chan_mask == 0) return 0;
    if (n_samples == 0) return 0;
    if (n_samples > ADC_CAPTURE_MAX_SAMPLES) n_samples = ADC_CAPTURE_MAX_SAMPLES;
    if (s_dma_chan < 0 || s_capture_dma_unsafe || s_ring_dma_unsafe) return 0;

    // Round down to a whole number of round-robin cycles so the caller never
    // gets a partial interleave group at the end. Checked BEFORE the ring is
    // stopped, so an early return cannot leave it down.
    uint nch = mask_popcount(chan_mask);
    n_samples -= (n_samples % nch);
    if (n_samples == 0) return 0;
    // A rate the divider cannot make is refused here, before the ring is touched.
    const uint32_t acq_ms = adc_capture_duration_ms(n_samples, rate_hz);
    const bool latched = adc_rail_latched();
    if (acq_ms == UINT32_MAX || (latched && !adc_capture_latched_admit(acq_ms))) return 0;
    const uint64_t start_us = time_us_64();  // before relinquishing the supply ring

    // Bench command: deliberately disruptive. It takes the ADC for itself, so
    // the ring stops and is restarted by the set_mode(IDLE) at the end. While
    // a HEALTHY capture owns the ADC, 5V_IN is NOT_SAMPLED, not STALLED; if the
    // ring stop fails (s_ring_dma_unsafe), refuse capture immediately (V128-F2).
    ring_stop();
    if (s_ring_dma_unsafe) {
        adc_quiesce();
        return 0;
    }
    s_bench_capture = true;

    // V157-N2: Prove bounded READY == 1 and empty FIFO BEFORE selecting
    // AINSEL/RROBIN so an in-flight conversion from the prior ring mode can
    // never complete before FIFO enable and rotate multichannel capture slots!
    if (!adc_quiesce_sync()) {
        s_overran                = true;
        s_ring_dma_unsafe        = true;
        s_supply_stalled_latched = true;
        s_bench_capture          = false;
        return 0;
    }
    adc_select_input(mask_lowest_channel(chan_mask));
    adc_set_round_robin(chan_mask);
    uint32_t actual_hz = 0u;
    (void)set_rate(rate_hz, &actual_hz);        // accepted: checked above
    // dreq_en, threshold 1, err_in_fifo, no 8-bit shift (we want 12 bits).
    adc_fifo_setup(true, true, 1, true, false);
    fifo_clear_sticky();
    dma_clear_errors((uint)s_dma_chan);

    dma_channel_config c = dma_channel_get_default_config(s_dma_chan);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_dreq(&c, DREQ_ADC);

    dma_channel_configure(s_dma_chan, &c, s_buf, &adc_hw->fifo, (uint32_t)n_samples, true);

    // A finite transfer count does not bound a DMA waiting for a missing DREQ.
    // Off-rail, allow the full acquisition plus startup slack. On-rail never
    // spin for longer than the latched budget, even with a stalled converter.
    const uint64_t wait_us = (uint64_t)(latched ? ADC_LATCHED_CAPTURE_MAX_MS : acq_ms + 2u) * 1000u;
    adc_run(true);
    // Wait for the DMA, watching the FIFO's sticky flags WHILE it still needs
    // samples: once it has its count the ADC keeps converting into a FIFO nobody
    // drains, and an OVER set after that is not a loss in the capture. Busy and
    // FCS are read together, interrupts off, so "busy, then OVER" cannot be
    // confused with "done, then OVER" (eight more conversions, >= 16 us).
    bool lost = false;
    for (;;) {
        uint32_t irq = save_and_disable_interrupts();
        const bool     busy = dma_channel_is_busy(s_dma_chan);
        const uint32_t f    = adc_hw->fcs;
        restore_interrupts(irq);
        if (f & (ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS)) lost = true;
        if (!busy) break;
        if (time_us_64() - start_us >= wait_us) {
            n_samples = 0u;  // never publish or touch a partial DMA record
            lost = true;
            break;           // bounded RP2350-E5 abort below, quarantine if not stopped
        }
    }
    // V131-F2: Stop the ADC and explicitly disable capture DMA (EN=0, CHAIN_TO
    // self, pre-abort TRANS_COUNT captured, flushed) BEFORE re-enabling the
    // ring so (capture.EN && ring.EN) is NEVER true.
    adc_run(false);
    const dma_stop_t st = dma_stop_safely((uint)s_dma_chan);
    adc_fifo_drain_bounded();
    if (!st.completed) {
        s_capture_dma_unsafe = true;
        lost = true;
        n_samples = 0u;  // W1-15: never publish or touch a buffer owned by live DMA
    } else if (st.read_error || st.write_error || st.remaining != 0u) {
        lost = true;
        n_samples = 0u;  // W1-15: bus error or incomplete transfer count -> never return full count
    }

    // "Overran" = the capture cannot be trusted: conversions lost to a FIFO
    // overflow (which also rotates a round-robin's phase), a read of an empty
    // FIFO, a DMA bus error, or a sample carrying the conversion-error bit (bit
    // 15: an undefined result). Bit 15 alone used to be read as "overrun"; it is
    // not one (review round 2), and a real overflow went unflagged.
    s_overran = lost;
    for (size_t i = 0; i < n_samples; i++) {
        if (s_buf[i] & 0x8000u) { s_overran = true; }
        s_buf[i] &= 0x0FFFu;
    }
    if (s_overran) fault_raise(FAULT_ADC_OVERRUN);

    s_buf_count = n_samples;
    s_buf_mask  = chan_mask;
    s_buf_rate  = actual_hz;    // what the divider runs at, not the request
    s_buf_start = 0;            // linear fill: the same modulo walk still works
    s_trig_off  = SIZE_MAX;     // "this one was not triggered"

    s_bench_capture = false;
    s_mode = ADC_MODE_OFF;
    adc_engine_set_mode(ADC_MODE_IDLE);
    return n_samples;
}

// ---------------------------------------------------------------------------
// Triggered capture. See the long note in adc_engine.h for why this has to run
// the DMA continuously rather than starting it when the signal gets loud.
// ---------------------------------------------------------------------------

adc_trig_result_t adc_capture_triggered(uint chan, size_t n_samples, uint32_t rate_hz, uint16_t threshold, float pre_frac, uint32_t timeout_ms, adc_wait_poll_fn poll, uint16_t *out_base, size_t *out_trig) {
    if (s_shot_adc_owned || s_bench_capture) return ADC_TRIG_ERROR;
    if (chan > 7 || !((ADC_VALID_MASK >> chan) & 1u)) return ADC_TRIG_ERROR;
    if (s_dma_chan < 0 || s_capture_dma_unsafe || s_ring_dma_unsafe) return ADC_TRIG_ERROR;
    if (n_samples == 0 || n_samples > ADC_CAPTURE_MAX_SAMPLES)
        n_samples = ADC_CAPTURE_MAX_SAMPLES;
    if (pre_frac < 0.0f) pre_frac = 0.0f;
    if (pre_frac > 0.9f) pre_frac = 0.9f;

    size_t pre  = (size_t)(n_samples * pre_frac);
    size_t post = n_samples - pre;
    if (post == 0) return ADC_TRIG_ERROR;
    // A rate the divider cannot make is refused here, before the ADC is touched.
    const uint32_t COUNT0 = 0x0FFFFFFFu;
    uint32_t div_chk = 0u;
    if (!adc_div_for_rate(ADC_CLK_HZ, ADC_MAX_RATE_HZ, rate_hz, &div_chk)) return ADC_TRIG_ERROR;
    const uint32_t acq_ms = adc_capture_duration_ms(n_samples, rate_hz);
    const bool latched = adc_rail_latched();
    if (acq_ms == UINT32_MAX || (latched && !adc_capture_latched_admit((uint64_t)timeout_ms + acq_ms)))
        return ADC_TRIG_ERROR;
    // W1-15: Reject timeouts that could exhaust the finite COUNT0 transfer count
    // (0x0FFFFFFF samples = 536.87 s at 500 ksps) before touching the ADC ring.
    {
        const uint32_t eff_hz = rate_of_div(div_chk);
        const uint64_t worst_ms = (uint64_t)timeout_ms + (uint64_t)acq_ms + 1000u;
        if (eff_hz == 0u || worst_ms > ((uint64_t)(COUNT0 - ADC_CAPTURE_MAX_SAMPLES) * 1000u) / eff_hz)
            return ADC_TRIG_ERROR;
    }
    const uint64_t blind_start_us = time_us_64();

    // Baseline BEFORE arming. Taking it from the ring afterwards would race the
    // wrap -- at 500 ksps the whole buffer is only 32.8 ms deep. If ring_stop()
    // latches s_ring_dma_unsafe here, abort with 0 direct reads and leave
    // *out_base untouched (V129-N1).
    uint16_t base = 0u;
    if (!adc_read_avg_safe(chan, 256, &base)) return ADC_TRIG_ERROR;
    if (out_base) *out_base = base;

    // Up to timeout_ms with the ADC taken -- and poll() services the power FSM
    // meanwhile -- so 5V_IN reads NOT_SAMPLED during a HEALTHY capture. If the
    // required ring stop failed (either during baseline or here), refuse to
    // enter capture so the unsafe ring DMA stays visible as STALLED (V128-F2).
    ring_stop();
    if (s_ring_dma_unsafe) {
        adc_quiesce();
        return ADC_TRIG_ERROR;
    }
    s_bench_capture = true;
    if (!adc_quiesce_sync()) {
        s_overran                = true;
        s_ring_dma_unsafe        = true;
        s_supply_stalled_latched = true;
        s_bench_capture          = false;
        return ADC_TRIG_ERROR;
    }
    adc_select_input(chan);
    adc_set_round_robin(0);          // single channel: no interleave
    uint32_t actual_hz = 0u;
    (void)set_rate(rate_hz, &actual_hz);        // accepted: checked above
    adc_fifo_setup(true, true, 1, true, false);
    fifo_clear_sticky();
    dma_clear_errors((uint)s_dma_chan);

    dma_channel_config c = dma_channel_get_default_config(s_dma_chan);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_dreq(&c, DREQ_ADC);
    // Wrap the WRITE address over the whole buffer. s_buf is aligned to its own
    // size for exactly this reason.
    channel_config_set_ring(&c, true, ADC_CAPTURE_RING_BITS);

    // Run up to COUNT0 (timeout_ms + acq_ms already verified strictly below
    // COUNT0 - ADC_CAPTURE_MAX_SAMPLES above).
    dma_channel_configure(s_dma_chan, &c, s_buf, &adc_hw->fifo, COUNT0, true);
    adc_run(true);

    const size_t      CAP     = ADC_CAPTURE_MAX_SAMPLES;
    uint32_t          t0      = to_ms_since_boot(get_absolute_time());
    uint64_t          scanned = 0;        // absolute sample index already checked
    uint64_t          trig    = UINT64_MAX;
    adc_trig_result_t res     = ADC_TRIG_TIMEOUT;

    for (;;) {
        // Include baseline, pre-trigger wait, and post-trigger fill in ONE on-rail budget.
        if (latched && time_us_64() - blind_start_us >= (uint64_t)ADC_LATCHED_CAPTURE_MAX_MS * 1000u) break;
        uint64_t written = COUNT0 - dma_channel_hw_addr(s_dma_chan)->transfer_count;
        if (written >= (uint64_t)COUNT0) { res = ADC_TRIG_ERROR; break; }

        if (trig == UINT64_MAX) {
            // Never scan a sample the DMA has already overwritten. If we fell a
            // whole buffer behind, that history is gone -- skip forward rather
            // than trigger on data that is no longer there.
            if (written > CAP && scanned < written - CAP) scanned = written - CAP;

            for (uint64_t i = scanned; i < written; i++) {
                uint16_t v = s_buf[i % CAP] & 0x0FFFu;
                int      d = (int)v - (int)base;
                if (d < 0) d = -d;
                if (d >= (int)threshold) { trig = i; break; }
            }
            scanned = written;

            // Do not arm until the pre-trigger history actually exists, or a
            // sound in the first few ms returns a buffer padded with whatever
            // was in SRAM.
            if (trig != UINT64_MAX && trig < pre) trig = UINT64_MAX;
        }

        if (trig != UINT64_MAX && written >= trig + post) { res = ADC_TRIG_OK; break; }
        if (to_ms_since_boot(get_absolute_time()) - t0 > timeout_ms) break;
        if (poll && poll()) { res = ADC_TRIG_ABORTED; break; }
    }

    // The FIFO's sticky flags BEFORE the ADC/DMA stops: after DMA stops draining,
    // any extra conversion into a full FIFO would set OVER without real loss.
    // Stop the ADC first so no new DREQ fires while dma_stop_safely() clears
    // CTRL.EN and snapshots pre-abort TRANS_COUNT (CHAN_ABORT zeroes TRANS_COUNT
    // on RP2354B silicon).
    const uint32_t fcs_run = adc_hw->fcs;
    adc_run(false);
    const dma_stop_t st = dma_stop_safely((uint)s_dma_chan);   // RP2350-E5 sequence
    adc_fifo_drain_bounded();

    // An unfinished stop leaves the channel -- and so the buffer -- in an unknown
    // state: do not process the buffer, report an error, and never restart that
    // channel (review round 6). A bus error voids the capture too.
    if (!st.completed) {
        s_capture_dma_unsafe = true;
        res = ADC_TRIG_ERROR;
    } else if (st.read_error || st.write_error) {
        res = ADC_TRIG_ERROR;
    } else if (res == ADC_TRIG_OK) {
        // W1-15: Prove from the pre-abort retired transfer count (captured after
        // CTRL.EN=0 + settle, before CHAN_ABORT zeroes TRANS_COUNT) that
        // [trig - pre, trig + post) was never overwritten by a ring wrap.
        const uint64_t written_final = (uint64_t)COUNT0 - (uint64_t)st.remaining;
        if (st.remaining > COUNT0 || written_final < trig + post ||
            (written_final - (trig - pre)) > (uint64_t)CAP) {
            s_overran = true;
            fault_raise(FAULT_ADC_OVERRUN);
            res = ADC_TRIG_ERROR;
        }
    }

    if (res == ADC_TRIG_OK) {
        s_buf_start = (size_t)((trig - pre) % CAP);
        s_buf_count = pre + post;
        s_trig_off  = pre;
        if (out_trig) *out_trig = pre;

        // As adc_capture(): lost conversions, a phantom read, or a conversion
        // error anywhere in the captured [trig - pre, trig + post) window.
        s_overran = (fcs_run & (ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS)) != 0u;
        for (size_t i = 0; i < s_buf_count; i++) {
            const size_t idx = (s_buf_start + i) & (CAP - 1u);
            if (s_buf[idx] & 0x8000u) s_overran = true;
            s_buf[idx] &= 0x0FFFu;
        }
        if (s_overran) fault_raise(FAULT_ADC_OVERRUN);

        s_buf_mask = (1u << chan);
        s_buf_rate = actual_hz;      // what the divider runs at, not the request
    }

    s_bench_capture = false;
    s_mode = ADC_MODE_OFF;
    adc_engine_set_mode(ADC_MODE_IDLE);
    return res;
}

const uint16_t *adc_capture_buffer(void) { return s_buf; }
size_t          adc_capture_count(void)  { return s_buf_count; }
uint            adc_capture_mask(void)   { return s_buf_mask; }
uint32_t        adc_capture_rate(void)   { return s_buf_rate; }
size_t          adc_capture_start(void)  { return s_buf_start; }
size_t          adc_capture_trig_offset(void) { return s_trig_off; }
bool            adc_capture_overran(void){ return s_overran; }
