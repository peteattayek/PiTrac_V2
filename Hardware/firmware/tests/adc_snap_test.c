// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Host tests for the VERBATIM mask_lowest_channel(), mask_popcount(),
// ring_stop(), ring_start(), ring_slot_of(), ring_hw_bad(),
// adc_ring_poll_wrap(), adc_armed_snapshot(), adc_engine_set_mode(),
// adc_read_avg(), adc_read_volts(), v5in_record(), and adc_5vin_read()
// copied out of src/adc_engine.c by extract_functions.py, run end-to-end with
// detect_shot.c, power_fsm.c, and telemetry.c for V124-F1..F3, V125-F3/N1/N2,
// V126-F3/N1/N2, and V127-F1.

#include "adc_engine.h"
#include "adc_ring_math.h"
#include "beam.h"
#include "board.h"
#include "camera.h"
#include "detect.h"
#include "detect_shot.h"
#include "power_fsm.h"
#include "safe_state.h"
#include "strobe.h"
#include "telemetry.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *test_name;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #condition); \
        return false; \
    } \
} while (0)

// Minimal hardware register & static-state stand-ins matching adc_engine.c.
#define ADC_CS_START_ONCE_BITS             (1u << 2)
#define ADC_CS_ERR_STICKY_BITS             (1u << 10)
#define ADC_FCS_OVER_BITS                  (1u << 11)
#define ADC_FCS_UNDER_BITS                 (1u << 10)
#define DMA_CH0_CTRL_TRIG_READ_ERROR_BITS  (1u << 30)
#define DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS (1u << 29)
#define ADC_MAX_RATE_HZ                    ADC_RATE_MAX_HZ
#define DMA_SIZE_16                        1u
#define DREQ_ADC                           48u

typedef unsigned int uint;
typedef struct { uint32_t cs; uint32_t fcs; uint32_t fifo; } mock_adc_hw_t;
typedef struct { uint32_t ctrl_trig; uint32_t transfer_count; } mock_dma_ch_t;
typedef struct { mock_dma_ch_t ch[12]; } mock_dma_hw_t;
typedef struct { bool completed; bool read_error; bool write_error; } dma_stop_t;
typedef struct { uint32_t dummy; } dma_channel_config;

static mock_adc_hw_t  mock_adc;
static mock_dma_hw_t  mock_dma;
static mock_adc_hw_t *const adc_hw = &mock_adc;
static mock_dma_hw_t *const dma_hw = &mock_dma;

static uint16_t            s_ring[ADC_RING_SAMPLES];
static int                 s_ring_dma = 0;
static int                 s_dma_chan = 1;
static uint16_t            s_buf[ADC_CAPTURE_MAX_SAMPLES];
static size_t              s_buf_start = 0u;
static size_t              s_trig_off  = SIZE_MAX;
static size_t              s_buf_count = 0u;
static uint                s_buf_mask  = 0u;
static uint32_t            s_buf_rate  = 0u;
static bool                s_overran   = false;
static bool                s_capture_dma_unsafe = false;
static volatile bool       s_ring_on  = true;
static volatile uint       s_ring_mask = (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
static volatile uint       s_ring_nch  = 2u;
static volatile adc_mode_t s_mode      = ADC_MODE_ARMED;
static volatile uint32_t   s_ring_gen  = 1u;
static volatile size_t     s_ring_prev_w = 0u;
static volatile bool       s_ring_wrapped = false;
static volatile bool       s_mode_busy = false;
static uint64_t            s_ring_t0_us = 0u;
static bool                s_ring_dma_unsafe = false;
static bool                s_bench_capture = false;
static float               s_5vin_scale = 1.0f;
static float               s_5vin_last  = 0.0f;
static uint32_t            s_5vin_last_ms = 0u;
static bool                s_5vin_valid = false;

// Minimal power_fsm hardware stand-ins for V127-F1 power-FSM boundary checks.
static bool     pf_pins[48];
static uint32_t pf_clock_ms;
static fault_t  pf_fault;
static unsigned pf_latch_rises;
static bool     pf_uart_on;

absolute_time_t get_absolute_time(void) { return (uint64_t)pf_clock_ms * 1000u; }
uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
bool gpio_get(unsigned pin) { return pin < 48u ? pf_pins[pin] : false; }
bool gpio_get_out_level(unsigned pin) { return pin < 48u ? pf_pins[pin] : false; }
void gpio_put(unsigned pin, bool value) {
    if (pin < 48u) {
        if (pin == PIN_LATCH_CONTROL && value && !pf_pins[pin]) pf_latch_rises++;
        pf_pins[pin] = value;
    }
}
bool beam_enable(bool on) { (void)on; return true; }
void detect_hpf_safe_off(void) {}
void strobe_safe_off(void) {}
void camera_safe_off(void) {}
void fault_raise(fault_t value) { if (pf_fault == FAULT_NONE) pf_fault = value; }
void fault_clear(void) { pf_fault = FAULT_NONE; }
fault_t fault_current(void) { return pf_fault; }
void safe_state_pi_shutdown_line(pi_line_t mode) { (void)mode; }
void safe_state_pi_uart_lines(bool connect) { pf_uart_on = connect; }
bool safe_state_pi_uart_connected(void) { return pf_uart_on; }

typedef void (*hook_fn_t)(void);

// Scriptable observation hooks for ring_write_index(), time_us_64(), IRQs, and
// adc_set_round_robin(). Models RP2354B Core 0 interrupt masking faithfully:
// any pending IRQ raised while irq_depth > 0 is held off until restore_interrupts()
// unmasks back to 0 (proving atomicity of short critical sections while confirming
// interrupts stay UNMASKED during the 16 KB sample copy!).
typedef struct {
    size_t    w_seq[8];
    unsigned  w_len, w_idx;
    uint64_t  t_seq[8];
    unsigned  t_len, t_idx;
    bool      use_sim_clock;
    uint64_t  sim_clock_us;
    uint64_t  stall_after_w[4];
    uint64_t  stall_before_w[4];
    char      obs_order[32];
    unsigned  obs_n;
    int       inject_at_w;
    uint32_t  inject_fcs;
    uint32_t  inject_dma_ctrl;
    bool      inject_bump_gen;
    int       hook_at_t;       // fire hook_fn during time_us_64() call index == hook_at_t
    int       hook_at_w;       // fire hook_fn during ring_write_index() call index == hook_at_w
    int       hook_at_unlock;  // fire hook_fn right after restore_interrupts() call index == hook_at_unlock
    bool      hook_is_irq;     // if true, hook_fn is deferred while irq_depth > 0
    bool      hook_deferred;
    hook_fn_t hook_fn;
    hook_fn_t rr_hook_fn;      // fire inside adc_set_round_robin() (V126-N2 nested setter test)
    bool      in_hook;
    unsigned  irq_depth;
    unsigned  unlock_idx;
    uint      last_rr_mask;
    unsigned  dmb_count;
    unsigned  dma_stops;
    unsigned  dma_starts;
    unsigned  capture_dma_starts;
    bool      dma_stop_fails;
    bool      dma_stop_fails_ring_only;
    bool      ring_auto_advance;
    size_t    ring_auto_step;
    size_t    ring_auto_w;
    uint16_t  direct_adc_code;
    unsigned  direct_adc_reads;
    bool      inject_cs_err_sticky;
    unsigned  adc_runs_on;
} script_t;

static script_t sc;

static void reset_fixture(bool wrapped, size_t prev_w) {
    memset(&mock_adc, 0, sizeof mock_adc);
    memset(&mock_dma, 0, sizeof mock_dma);
    memset(&sc, 0, sizeof sc);
    memset(pf_pins, 0, sizeof pf_pins);
    pf_pins[PIN_PWR_TOGGLE] = true; // active-low button released
    pf_clock_ms       = 0u;
    pf_fault          = FAULT_NONE;
    pf_latch_rises    = 0u;
    pf_uart_on        = false;
    sc.inject_at_w    = -1;
    sc.hook_at_t      = -1;
    sc.hook_at_w      = -1;
    sc.hook_at_unlock = -1;
    s_ring_dma           = 0;
    s_dma_chan           = 1;
    s_buf_start          = 0u;
    s_trig_off           = SIZE_MAX;
    s_buf_count          = 0u;
    s_buf_mask           = 0u;
    s_buf_rate           = 0u;
    s_overran            = false;
    s_capture_dma_unsafe = false;
    s_ring_on            = true;
    s_ring_mask       = (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
    s_ring_nch        = 2u;
    s_mode            = ADC_MODE_ARMED;
    s_ring_gen        = 1u;
    s_ring_prev_w     = prev_w;
    s_ring_wrapped    = wrapped;
    s_mode_busy       = false;
    s_ring_t0_us      = 0u;
    s_ring_dma_unsafe = false;
    s_bench_capture   = false;
    s_5vin_scale      = 1.0f;
    s_5vin_last       = 0.0f;
    s_5vin_last_ms    = 0u;
    s_5vin_valid      = false;
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 100u;
}

static void record_obs(char c) {
    if (!sc.in_hook && sc.obs_n < sizeof(sc.obs_order) - 1u) {
        sc.obs_order[sc.obs_n++] = c;
        sc.obs_order[sc.obs_n] = '\0';
    }
}

static void trigger_hook(void) {
    if (sc.in_hook || !sc.hook_fn) return;
    if (sc.hook_is_irq && sc.irq_depth > 0u) {
        sc.hook_deferred = true;
        return;
    }
    sc.in_hook = true;
    sc.hook_fn();
    sc.in_hook = false;
}

static uint32_t save_and_disable_interrupts(void) {
    uint32_t prev = sc.irq_depth;
    sc.irq_depth++;
    record_obs('L');
    return prev;
}

static void restore_interrupts(uint32_t prev) {
    unsigned uidx = sc.unlock_idx++;
    sc.irq_depth = prev;
    record_obs('U');
    if (sc.irq_depth == 0u && sc.hook_deferred && sc.hook_fn && !sc.in_hook) {
        sc.hook_deferred = false;
        sc.in_hook = true;
        sc.hook_fn();
        sc.in_hook = false;
    }
    if (sc.irq_depth == 0u && !sc.in_hook && sc.hook_fn && (int)uidx == sc.hook_at_unlock) {
        sc.in_hook = true;
        sc.hook_fn();
        sc.in_hook = false;
    }
}

static size_t ring_write_index(void) {
    if (sc.ring_auto_advance) {
        size_t ret = sc.ring_auto_w & (ADC_RING_SAMPLES - 1u);
        sc.ring_auto_w = (sc.ring_auto_w + (sc.ring_auto_step ? sc.ring_auto_step : 4u))
                         & (ADC_RING_SAMPLES - 1u);
        return ret;
    }
    unsigned call_idx = sc.w_idx;
    unsigned idx = call_idx < sc.w_len ? call_idx : (sc.w_len ? sc.w_len - 1u : 0u);
    if (sc.use_sim_clock && call_idx < 4u) sc.sim_clock_us += sc.stall_before_w[call_idx];
    record_obs('W');
    if ((int)call_idx == sc.inject_at_w) {
        mock_adc.fcs |= sc.inject_fcs;
        mock_dma.ch[0].ctrl_trig |= sc.inject_dma_ctrl;
        if (sc.inject_bump_gen) s_ring_gen = s_ring_gen + 1u;
    }
    if ((int)call_idx == sc.hook_at_w) trigger_hook();
    size_t ret = sc.w_seq[idx] & (ADC_RING_SAMPLES - 1u);
    if (sc.use_sim_clock && call_idx < 4u) sc.sim_clock_us += sc.stall_after_w[call_idx];
    sc.w_idx++;
    return ret;
}

static uint64_t time_us_64(void) {
    if (sc.in_hook) return sc.use_sim_clock ? sc.sim_clock_us : 0u;
    unsigned call_idx = sc.t_idx;
    record_obs('T');
    if ((int)call_idx == sc.hook_at_t) trigger_hook();
    if (sc.use_sim_clock) {
        sc.t_idx++;
        return sc.sim_clock_us;
    }
    unsigned idx = call_idx < sc.t_len ? call_idx : (sc.t_len ? sc.t_len - 1u : 0u);
    sc.t_idx++;
    return sc.t_seq[idx];
}

static void __dmb(void) { sc.dmb_count++; }

// Minimal DMA / ADC stand-ins for verbatim ring_stop(), ring_start(),
// adc_engine_set_mode(), adc_read_avg(), and adc_5vin_read().
static dma_stop_t dma_stop_safely(uint ch) {
    sc.dma_stops++;
    bool fail = sc.dma_stop_fails;
    if (sc.dma_stop_fails_ring_only) {
        fail = (ch == (uint)s_ring_dma);
    }
    dma_stop_t st = { !fail, false, false };
    return st;
}
static uint16_t adc_read(void) {
    // Emulate RP2350 CS.ERR_STICKY write-1-to-clear semantics: adc_5vin_read()
    // writes 1 to ERR_STICKY before calling adc_read_volts(); clear it on read
    // unless the test injects an actual conversion error during conversion.
    if (sc.direct_adc_reads == 0u && (mock_adc.cs & ADC_CS_ERR_STICKY_BITS)) {
        mock_adc.cs &= ~ADC_CS_ERR_STICKY_BITS;
    }
    if (sc.inject_cs_err_sticky) {
        mock_adc.cs |= ADC_CS_ERR_STICKY_BITS;
    }
    sc.direct_adc_reads++;
    return sc.direct_adc_code;
}
static void dma_clear_errors(uint ch) {
    mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_READ_ERROR_BITS |
                                   DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS);
}
static dma_channel_config dma_channel_get_default_config(int ch) {
    (void)ch;
    dma_channel_config c = { 0u };
    return c;
}
static void channel_config_set_transfer_data_size(dma_channel_config *c, uint sz) { (void)c; (void)sz; }
static void channel_config_set_read_increment(dma_channel_config *c, bool inc) { (void)c; (void)inc; }
static void channel_config_set_write_increment(dma_channel_config *c, bool inc) { (void)c; (void)inc; }
static void channel_config_set_ring(dma_channel_config *c, bool wr, uint bits) { (void)c; (void)wr; (void)bits; }
static void channel_config_set_dreq(dma_channel_config *c, uint dreq) { (void)c; (void)dreq; }
static void dma_channel_set_config(int ch, const dma_channel_config *c, bool trig) { (void)ch; (void)c; (void)trig; }
static void dma_channel_set_read_addr(int ch, const volatile void *a, bool trig) { (void)ch; (void)a; (void)trig; }
static void dma_channel_set_write_addr(int ch, volatile void *a, bool trig) { (void)ch; (void)a; (void)trig; }
static uint32_t dma_encode_endless_transfer_count(void) { return 0xF0000000u; }
static void dma_channel_set_trans_count(int ch, uint32_t cnt, bool trig) {
    (void)ch; (void)cnt;
    if (trig) sc.dma_starts++;
}
static mock_dma_ch_t *dma_channel_hw_addr(int ch) { return &mock_dma.ch[ch]; }
static void dma_channel_configure(int ch, const dma_channel_config *c,
                                  volatile void *dst, const volatile void *src,
                                  size_t count, bool trig) {
    (void)c; (void)dst; (void)src;
    mock_dma.ch[ch].transfer_count = (uint32_t)count;
    if (trig) {
        sc.dma_starts++;
        if (ch == s_dma_chan) sc.capture_dma_starts++;
    }
}
static bool dma_channel_is_busy(int ch) { (void)ch; return false; }
static void adc_fifo_drain(void) {}
static void adc_quiesce(void) {}
static void adc_select_input(uint ch) { (void)ch; }
static void adc_set_round_robin(uint mask) {
    sc.last_rr_mask = mask;
    if (sc.rr_hook_fn && !sc.in_hook) {
        hook_fn_t fn = sc.rr_hook_fn;
        sc.rr_hook_fn = NULL;
        sc.in_hook = true;
        fn();
        sc.in_hook = false;
    }
}
static bool set_rate(uint32_t rate, uint32_t *actual) { (void)rate; if (actual) *actual = rate; return true; }
static void adc_fifo_setup(bool en, bool dreq, uint thresh, bool err, bool shift) {
    (void)en; (void)dreq; (void)thresh; (void)err; (void)shift;
}
static void fifo_clear_sticky(void) {
    mock_adc.fcs &= ~(ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS);
}
static void adc_run(bool run) { if (run) sc.adc_runs_on++; }

// Verbatim extracted functions from src/adc_engine.c!
#include "adc_snap_extract.c"

// Populate the reviewer's exact synthetic 40.0 m/s square bump in ch5:
// newest-first indices 20..269 inclusive = 2100, baseline = 100 elsewhere.
static void populate_bump(size_t pair_base, uint16_t or_mask_ch5, uint16_t or_mask_ch7) {
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = (i & 1u) ? (uint16_t)(2048u | or_mask_ch7)
                             : (uint16_t)(100u  | or_mask_ch5);
    }
    for (size_t k = 20u; k <= 269u; k++) {
        size_t slot5 = (pair_base + ADC_RING_SAMPLES - 2u * k) & (ADC_RING_SAMPLES - 1u);
        s_ring[slot5] = (uint16_t)(2100u | or_mask_ch5);
    }
}

// V124-F1: Full-ring revolution (32,768 us) aliases w_after == w_before.
static bool f1_full_revolution_stall_bracketed(void) {
    static uint16_t ch5[16], ch7[16];
    adc_armed_snap_meta_t m;

    // 1. Exact V124-F1 counterexample: stall IMMEDIATELY AFTER w_before (100 -> wrap -> 100),
    //    4 us more to copy. TWWT bracket catches elapsed = 32772 us >= 28000 us -> lapped=true!
    reset_fixture(true, 100u);
    sc.use_sim_clock = true; sc.sim_clock_us = 0u;
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.stall_after_w[0] = 32768u;
    sc.stall_before_w[1] = 4u;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(strcmp(sc.obs_order, "LTWULWTU") == 0);
    CHECK(m.lapped && m.valid_samples == 8u && m.t_snap_us == 0u);

    // 2. Stall BEFORE w_before (between t_guard_start and w_before).
    reset_fixture(true, 100u);
    sc.use_sim_clock = true; sc.sim_clock_us = 0u;
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.stall_before_w[0] = 32768u;
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(strcmp(sc.obs_order, "LTWULWTU") == 0 && m.lapped);

    // 3. Stall AFTER w_after (between w_after and t_guard_end).
    reset_fixture(true, 100u);
    sc.use_sim_clock = true; sc.sim_clock_us = 0u;
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.stall_after_w[1] = 32768u;
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(strcmp(sc.obs_order, "LTWULWTU") == 0 && m.lapped);

    // 4. Exact boundary: 28000 us -> lapped=true; 27999 us with small advance -> lapped=false.
    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 104u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 29000u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(m.lapped);

    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 104u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 28999u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(!m.lapped);

    // 5. Non-monotonic clock rollback (t_end < t_start) -> conservative lapped=true.
    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 102u; sc.w_len = 2u;
    sc.t_seq[0] = 5000u; sc.t_seq[1] = 4999u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(m.lapped && sc.dmb_count >= 4u);
    return true;
}

// V124-F2: Newly started ARMED ring must NEVER return prior-mode SRAM slots.
static bool f2_fresh_ring_bounds_and_wrap(void) {
    static uint16_t ch5[4096], ch7[4096];
    adc_armed_snap_meta_t m;

    // 1. Exact V124-F2 counterexample: preload valid 40 m/s bump in prior-mode slots
    //    at pair_base=16382, fresh ring (wrapped=false, prev_w=0), only slots 0..1 written (w=2).
    reset_fixture(false, 0u);
    populate_bump(16382u, 0u, 0u);
    sc.w_seq[0] = 2u; sc.w_seq[1] = 2u; sc.w_len = 2u;
    sc.t_seq[0] = 10u; sc.t_seq[1] = 14u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(2048u, ch5, NULL, 4096u, &m));
    CHECK(m.valid_samples == 0u && m.truncated);

    // w=0, 1, 3 also have zero settled pairs in current generation.
    for (size_t w = 0u; w < 4u; w++) {
        reset_fixture(false, 0u);
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = 10u; sc.t_seq[1] = 12u; sc.t_len = 2u;
        CHECK(!adc_armed_snapshot(8u, ch5, NULL, 4096u, &m));
        CHECK(m.valid_samples == 0u && m.truncated);
    }

    // 2. Exact first usable pair (w=4 and w=5): only slot pair {0, 1} is usable!
    for (size_t w = 4u; w <= 5u; w++) {
        reset_fixture(false, 0u);
        for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x8000u; // poison tail
        s_ring[0] = 1234u; s_ring[1] = 2345u; // ONLY current-generation settled pair
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = 10u; sc.t_seq[1] = 12u; sc.t_len = 2u;
        CHECK(adc_armed_snapshot(1u, ch5, ch7, 4096u, &m));
        CHECK(m.valid_samples == 1u && !m.truncated && !m.conv_err && !m.lapped);
        CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

        reset_fixture(false, 0u);
        for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x8000u;
        s_ring[0] = 1234u; s_ring[1] = 2345u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = 10u; sc.t_seq[1] = 12u; sc.t_len = 2u;
        CHECK(adc_armed_snapshot(2048u, ch5, ch7, 4096u, &m));
        CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err);
        detect_shot_snap_t ds = {
            .ch5 = ch5, .ch7 = NULL, .len = m.valid_samples, .mic_len = 0u,
            .rate_hz = m.rate_hz, .decim = m.decim, .lapped = m.lapped,
            .hw_err = m.hw_err, .conv_err = m.conv_err, .t_snap_us = m.t_snap_us
        };
        detect_shot_refined_t r;
        CHECK(detect_shot_refine(&ds, 1000u, 1u, 50u, 40.0f, &r) == DQ_NO_ADC);
        CHECK(!r.speed_valid);
    }

    // 3. Partial pre-wrap history (w=504 -> 251 settled pairs) with 2048 requested.
    reset_fixture(false, 0u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = (i < 504u) ? 100u : 0x8000u;
    sc.w_seq[0] = 504u; sc.w_seq[1] = 506u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1020u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(2048u, ch5, NULL, 4096u, &m));
    CHECK(m.valid_samples == 251u && m.truncated && !m.conv_err);
    {
        detect_shot_snap_t ds = {
            .ch5 = ch5, .ch7 = NULL, .len = m.valid_samples, .mic_len = 0u,
            .rate_hz = m.rate_hz, .decim = m.decim, .lapped = m.lapped,
            .hw_err = m.hw_err, .conv_err = m.conv_err, .t_snap_us = m.t_snap_us
        };
        detect_shot_refined_t r;
        uint16_t q = detect_shot_refine(&ds, 1000u, 1u, 50u, 40.0f, &r);
        CHECK((q & DQ_WINDOW_CLIP) != 0u && !r.speed_valid);
    }

    // 4. Pre-wrap 2x decimation with odd available pairs (w=8201 -> 4099 pairs -> 2049 outputs).
    reset_fixture(false, 0u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = (i < 8201u) ? 100u : 0x8000u;
    sc.w_seq[0] = 8201u; sc.w_seq[1] = 8210u; sc.w_len = 2u;
    sc.t_seq[0] = 16400u; sc.t_seq[1] = 16500u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(6000u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 2049u && m.truncated && !m.conv_err);

    // 5. Around wrap: poll sees w=16000, then w=20 -> snapshot crosses index 0 cleanly.
    reset_fixture(false, 0u);
    sc.w_seq[0] = 16000u; sc.w_seq[1] = 20u; sc.w_len = 2u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_wrapped && s_ring_prev_w == 16000u);
    adc_ring_poll_wrap();
    CHECK(s_ring_wrapped && s_ring_prev_w == 20u);

    populate_bump(16u, 0u, 0u);
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 20u; sc.w_seq[1] = 120u; sc.w_len = 2u;
    sc.t_seq[0] = 40000u; sc.t_seq[1] = 40200u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(2048u, ch5, NULL, 4096u, &m));
    CHECK(m.valid_samples == 2048u && !m.truncated && !m.lapped && !m.conv_err && !m.hw_err);
    {
        detect_shot_snap_t ds = {
            .ch5 = ch5, .ch7 = NULL, .len = m.valid_samples, .mic_len = 0u,
            .rate_hz = m.rate_hz, .decim = m.decim, .lapped = m.lapped,
            .hw_err = m.hw_err, .conv_err = m.conv_err, .t_snap_us = m.t_snap_us
        };
        detect_shot_refined_t r;
        CHECK(detect_shot_refine(&ds, 1000u, 1u, 50u, 40.0f, &r) == DQ_OK);
        CHECK(r.speed_valid && fabsf(r.speed_mps - 40.0f) < 0.05f);
    }
    return true;
}

// V124-F3: Conversion-error bit 15 (either channel, either half of 2x pair) and
// FIFO OVER/UNDER, DMA bus errors, or mid-copy ring restart fail closed!
static bool f3_errors_and_phase_loss_fail_closed(void) {
    static uint16_t ch5[4096], ch7[4096];
    adc_armed_snap_meta_t m;

    // 1. Exact V124-F3 counterexample: populated ring at w=6000, bit 15 on ch5 words.
    reset_fixture(true, 6000u);
    populate_bump(5996u, 0x8000u, 0u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6100u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(2048u, ch5, NULL, 4096u, &m));
    CHECK(m.conv_err && m.valid_samples == 0u);

    // 2. Single bit-15 error in FIRST half vs SECOND half of a 2x box-filtered ch5 pair!
    for (unsigned half = 0u; half < 2u; half++) {
        reset_fixture(true, 6000u);
        s_ring[5996u - 2u * half] |= 0x8000u;
        sc.w_seq[0] = 6000u; sc.w_seq[1] = 6100u; sc.w_len = 2u;
        sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
        CHECK(!adc_armed_snapshot(5000u, ch5, NULL, 4096u, &m));
        CHECK(m.decim == 2u && m.conv_err && m.valid_samples == 0u);
    }

    // 3. Bit-15 error in ch7 (1x and both halves of 2x): fails when requested, ignored if NULL.
    reset_fixture(true, 6000u);
    s_ring[5997u] |= 0x8000u;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(!m.conv_err && m.valid_samples == 16u);

    reset_fixture(true, 6000u);
    s_ring[5997u] |= 0x8000u;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(16u, ch5, ch7, 4096u, &m));
    CHECK(m.conv_err && m.valid_samples == 0u);

    for (unsigned half = 0u; half < 2u; half++) {
        reset_fixture(true, 6000u);
        s_ring[5997u - 2u * half] |= 0x8000u;
        sc.w_seq[0] = 6000u; sc.w_seq[1] = 6100u; sc.w_len = 2u;
        sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
        CHECK(!adc_armed_snapshot(5000u, ch5, ch7, 4096u, &m));
        CHECK(m.decim == 2u && m.conv_err && m.valid_samples == 0u);
    }

    // 4. FCS.OVER, FCS.UNDER, DMA READ/WRITE_ERROR, and mid-copy restart -> all fail closed!
    reset_fixture(true, 6000u);
    mock_adc.fcs = ADC_FCS_OVER_BITS;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    sc.inject_at_w = 1; sc.inject_fcs = ADC_FCS_OVER_BITS;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    mock_adc.fcs = ADC_FCS_UNDER_BITS;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    mock_dma.ch[0].ctrl_trig = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    mock_dma.ch[0].ctrl_trig = DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    sc.inject_at_w = 1; sc.inject_bump_gen = true;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);
    return true;
}

// Modeled writer helpers for V125-F3 concurrency tests.
static void hook_switch_armed_to_burst_real(void) {
    adc_engine_set_mode(ADC_MODE_BURST);
    for (size_t i = 0; i < 100u; i++) s_ring[i] = 700u;
}

static void hook_switch_armed_to_burst_raw(void) {
    ring_stop();
    ring_start(1u << ADC_CH_CURRENT, false);
    s_mode = ADC_MODE_BURST;
    for (size_t i = 0; i < 100u; i++) s_ring[i] = 700u;
}

static void hook_aba_armed_burst_armed(void) {
    adc_engine_set_mode(ADC_MODE_BURST);
    adc_engine_set_mode(ADC_MODE_ARMED);
    for (size_t i = 0; i < 100u; i++) s_ring[i] = 700u;
}

static void hook_bump_gen_only(void) {
    s_ring_gen = s_ring_gen + 1u;
    s_ring_prev_w = 0u;
    s_ring_wrapped = false;
}

// V125-F3: Single-generation binding rejects overlapping mode transitions on
// EITHER side of setup, during index reads, during ABA, or at t_guard_end,
// and never corrupts the new generation's wrap state!
static bool v125_f3_mode_switch_single_gen(void) {
    static uint16_t ch5[16], ch7[16];
    adc_armed_snap_meta_t m;

    // 1. Exact V125-F3 counterexample via REAL adc_engine_set_mode(BURST) inside first time_us_64()!
    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1220u; sc.t_len = 2u;
    sc.hook_at_t = 0; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped); // BURST wrap state uncorrupted!

    // 2. Exact V125-F3 counterexample via raw ring_stop + ring_start(1, false) + s_mode=BURST!
    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1220u; sc.t_len = 2u;
    sc.hook_at_t = 0; sc.hook_fn = hook_switch_armed_to_burst_raw;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);

    // 3. ABA transition (ARMED -> BURST -> ARMED) inside first time_us_64():
    //    mode, mask, nch, on are all ARMED again, YET gen mismatch MUST reject!
    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1220u; sc.t_len = 2u;
    sc.hook_at_t = 0; sc.hook_fn = hook_aba_armed_burst_armed;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && s_ring_prev_w == 0u && !s_ring_wrapped);

    // 4. Transition during w_before, during w_after, AND during second time_us_64()!
    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1220u; sc.t_len = 2u;
    sc.hook_at_w = 0; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && s_ring_prev_w == 0u && !s_ring_wrapped);

    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1220u; sc.t_len = 2u;
    sc.hook_at_w = 1; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && m.rate_hz == 250000u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);

    reset_fixture(true, 100u);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1220u; sc.t_len = 2u;
    sc.hook_at_t = 1; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && m.rate_hz == 250000u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);

    // 5. Already in BURST before entry -> refused cleanly!
    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_BURST);
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1220u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 0u);

    // 6. adc_ring_poll_wrap() generation safety: generation change mid-poll
    //    must NOT corrupt the new generation's s_ring_prev_w / s_ring_wrapped!
    reset_fixture(false, 5000u);
    sc.w_seq[0] = 10u; sc.w_len = 1u;
    sc.hook_at_w = 0; sc.hook_fn = hook_bump_gen_only;
    adc_ring_poll_wrap();
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);
    return true;
}

// V125-N1 + V125-N2: Truthful truncated across all shortening causes, and
// 0x8000 ring poisoning restricted strictly to ADC_MODE_ARMED (BURST/IDLE skip!).
static bool v125_n1_n2_truncated_and_burst_no_poison(void) {
    static uint16_t ch5[4096];
    adc_armed_snap_meta_t m;

    // --- V125-N1: truncated = (valid_samples * decim) < original need ---
    // 1. Ring capacity clamp: need=9000, cap=4096 -> 4094 @ 2x (8188 < 9000) -> truncated=true!
    reset_fixture(true, 6000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(9000u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 4094u && m.truncated && m.rate_hz == 125000u);

    // 2. Output cap clamp: need=3000, cap=1000 -> 1000 @ 2x (2000 < 3000) -> truncated=true!
    reset_fixture(true, 6000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(3000u, ch5, NULL, 1000u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 1000u && m.truncated);

    // 3. Odd 2x rounding: need=6001, cap=4096 -> 3000 @ 2x (6000 < 6001) -> truncated=true!
    reset_fixture(true, 6000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(6001u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 3000u && m.truncated);

    // 4. Exact even 2x fit: need=6000 & need=8188, cap=4096 -> truncated=false!
    reset_fixture(true, 6000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(6000u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 3000u && !m.truncated);

    reset_fixture(true, 6000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8188u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 4094u && !m.truncated);

    // 8189 -> 4094 @ 2x (8188 < 8189) -> truncated=true!
    reset_fixture(true, 6000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50200u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8189u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 4094u && m.truncated);

    // --- V125-N2: 0x8000 ring poison runs ONLY on ARMED, NEVER on BURST or IDLE ---
    reset_fixture(true, 100u);
    s_mode = ADC_MODE_OFF;
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x0555u;
    adc_engine_set_mode(ADC_MODE_ARMED);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on && s_ring_nch == 2u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) CHECK(s_ring[i] == 0x8000u);

    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x0555u;
    s_ring_prev_w = 999u; s_ring_wrapped = true;
    adc_engine_set_mode(ADC_MODE_BURST);
    CHECK(s_mode == ADC_MODE_BURST && s_ring_on && s_ring_nch == 1u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) CHECK(s_ring[i] == 0x0555u); // NOT poisoned!

    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x0333u;
    adc_engine_set_mode(ADC_MODE_IDLE);
    CHECK(s_mode == ADC_MODE_IDLE && s_ring_on && s_ring_nch == 4u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) CHECK(s_ring[i] == 0x0333u); // NOT poisoned!
    return true;
}

static void hook_restart_armed_4slots(void) {
    adc_engine_set_mode(ADC_MODE_BURST);
    adc_engine_set_mode(ADC_MODE_ARMED);
    s_ring[0] = 1234u; s_ring[1] = 2345u;
    s_ring[2] = 1111u; s_ring[3] = 2222u;
}

static void hook_poll_at_w8(void) {
    // Save/restore script write sequence so poll reads w=8 cleanly.
    size_t saved_w0 = sc.w_seq[0];
    unsigned saved_idx = sc.w_idx, saved_len = sc.w_len;
    int saved_hw = sc.hook_at_w;
    sc.w_seq[0] = 8u; sc.w_len = 1u; sc.w_idx = 0u;
    sc.hook_at_w = -1;
    adc_ring_poll_wrap();
    sc.w_seq[0] = saved_w0; sc.w_len = saved_len; sc.w_idx = saved_idx;
    sc.hook_at_w = saved_hw;
}

static void hook_nested_set_burst(void) {
    adc_engine_set_mode(ADC_MODE_BURST);
}

// V126-F3 + V126-N1 + V126-N2: Single-owner wrap tracker + serialized short
// critical sections (never masking interrupts across the sample copy), newer
// poll overtaking snapshot without false wrap, 4-way metadata contract, and
// nested adc_engine_set_mode() exclusion.
static bool v126_f3_single_owner_wrap_and_metadata(void) {
    static uint16_t ch5[4096], ch7[4096];
    adc_armed_snap_meta_t m;

    // Keep IRQ stand-ins referenced even if compiled against pre-1.27 source.
    { uint32_t q = save_and_disable_interrupts(); restore_interrupts(q); }

    // 0. Uninterrupted control: restart ARMED, write 4 raw slots, request 8 pairs at w=4.
    reset_fixture(false, 5000u);
    hook_restart_armed_4slots();
    sc.obs_n = 0u; sc.obs_order[0] = '\0';
    sc.w_seq[0] = 4u; sc.w_seq[1] = 4u; sc.w_len = 2u;
    sc.t_seq[0] = 100u; sc.t_seq[1] = 104u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(strcmp(sc.obs_order, "LTWULWTU") == 0); // IRQs unmasked across sample copy!
    CHECK(m.valid_samples == 1u && m.truncated && !m.lapped && !m.hw_err && !m.conv_err);
    CHECK(m.decim == 1u && m.rate_hz == 250000u);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u && !s_ring_wrapped && s_ring_prev_w == 0u);

    // 1. V126-F3 poll case: old adc_ring_poll_wrap() at prev_w=5000, w=6000;
    //    IRQ requests ARMED->BURST->ARMED + 4 raw slots during ring_write_index().
    //    Poll's IRQ-masked critical section ("LWU") finishes BEFORE the restart runs!
    reset_fixture(false, 5000u);
    sc.w_seq[0] = 6000u; sc.w_len = 1u;
    sc.hook_at_w = 0; sc.hook_is_irq = true; sc.hook_fn = hook_restart_armed_4slots;
    adc_ring_poll_wrap();
    CHECK(strcmp(sc.obs_order, "LWU") == 0);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 0u);
    // Next snapshot on restarted ring at w=4 MUST match uninterrupted control!
    sc.obs_n = 0u; sc.obs_order[0] = '\0';
    sc.hook_at_w = -1; sc.hook_fn = NULL; sc.hook_is_irq = false;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 4u; sc.w_seq[1] = 4u; sc.w_len = 2u;
    sc.t_seq[0] = 100u; sc.t_seq[1] = 104u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err && !s_ring_wrapped);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

    // 2. V126-F3 snapshot case A: old snapshot at prev_w=5000, w_before=6000, w_after=6002
    //    interrupted during unlocked sample copy (right after opening unlock) by
    //    ARMED->BURST->ARMED + 4 raw slots. Old snapshot rejects; next snapshot at w=4
    //    returns 1 valid pair, truncated, NO false wrap!
    reset_fixture(false, 5000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1010u; sc.t_len = 2u;
    sc.hook_at_unlock = 0; sc.hook_fn = hook_restart_armed_4slots;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && !m.truncated);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 0u);
    sc.hook_at_unlock = -1; sc.hook_fn = NULL;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 4u; sc.w_seq[1] = 4u; sc.w_len = 2u;
    sc.t_seq[0] = 2000u; sc.t_seq[1] = 2004u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err && !s_ring_wrapped);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

    // 3. V126-F3 snapshot case B: restart IRQ raised during w_after read (closing CS)
    //    still leaves new generation clean for next call at w=4!
    reset_fixture(false, 5000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6002u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1010u; sc.t_len = 2u;
    sc.hook_at_w = 1; sc.hook_is_irq = true; sc.hook_fn = hook_restart_armed_4slots;
    (void)adc_armed_snapshot(8u, ch5, ch7, 16u, &m);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 0u);
    sc.hook_at_w = -1; sc.hook_fn = NULL; sc.hook_is_irq = false;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 4u; sc.w_seq[1] = 4u; sc.w_len = 2u;
    sc.t_seq[0] = 2000u; sc.t_seq[1] = 2004u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err && !s_ring_wrapped);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

    // 4. V126-F3 same-generation overtaking: newer poll at w=8 runs while snapshot
    //    that observed w_before=4 is copying -> MUST NOT falsely mark ring wrapped!
    reset_fixture(false, 0u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x8000u;
    for (size_t i = 0; i < 8u; i++) s_ring[i] = (uint16_t)(1000u + i);
    sc.w_seq[0] = 4u; sc.w_seq[1] = 8u; sc.w_len = 2u;
    sc.t_seq[0] = 100u; sc.t_seq[1] = 108u; sc.t_len = 2u;
    sc.hook_at_unlock = 0; sc.hook_fn = hook_poll_at_w8;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 8u);
    // Subsequent snapshot at w=8 returns 3 settled pairs ({4,5},{2,3},{0,1}), no wrap!
    sc.hook_at_unlock = -1; sc.hook_fn = NULL;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 8u; sc.w_seq[1] = 8u; sc.w_len = 2u;
    sc.t_seq[0] = 200u; sc.t_seq[1] = 204u; sc.t_len = 2u;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 3u && m.truncated && !m.conv_err && !s_ring_wrapped);

    // 5. V126-N1: 4-way metadata contract (ineligible vs pre-wrap-0 vs integrity vs short OK).
    // 5a. Ineligible (already BURST): false, valid=0, hw_err=0, conv_err=0, truncated=0.
    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_BURST);
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 0u && !m.hw_err && !m.conv_err && !m.truncated);

    // 5b. Pre-wrap zero settled pairs (w=2): false, valid=0, hw_err=0, conv_err=0, truncated=1.
    reset_fixture(false, 0u);
    sc.w_seq[0] = 2u; sc.w_seq[1] = 2u; sc.w_len = 2u;
    sc.t_seq[0] = 10u; sc.t_seq[1] = 12u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(m.valid_samples == 0u && !m.hw_err && !m.conv_err && m.truncated);

    // 5c. Integrity failure (conv_err on poisoned ch5, even when need > cap):
    //     false, valid=0, conv_err=1, truncated=0 (do not mix truncation with error!).
    reset_fixture(true, 6000u);
    s_ring[5996u] |= 0x8000u;
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6010u; sc.w_len = 2u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50020u; sc.t_len = 2u;
    CHECK(!adc_armed_snapshot(9000u, ch5, NULL, 4096u, &m));
    CHECK(m.valid_samples == 0u && m.conv_err && !m.hw_err && !m.truncated);

    // 6. V126-N2: Nested adc_engine_set_mode(BURST) inside outer ARMED transition
    //    MUST be refused so hardware round-robin mask never diverges from s_ring_mask!
    reset_fixture(true, 100u);
    s_mode = ADC_MODE_OFF;
    sc.rr_hook_fn = hook_nested_set_burst;
    adc_engine_set_mode(ADC_MODE_ARMED);
    const uint armed_mask = (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on && !s_mode_busy);
    CHECK(sc.last_rr_mask == armed_mask && s_ring_mask == armed_mask && s_ring_nch == 2u);
    return true;
}

// V127-F1: Incomplete ring DMA stop MUST keep the supply monitor fail-closed
// (ADC_5VIN_STALLED, 0 direct conversions, power_fsm refuses latch / drops rail),
// while preserving legitimate boot/OFF direct reads and healthy IDLE ring reads!
static bool v127_f1_unsafe_dma_supply_monitor_and_fsm(void) {
    float v = 0.0f;

    // 1. Exact V127-F1 regression: ARMED with running ring -> request IDLE while
    //    dma_stop_safely() returns completed=false. Channel is latched unsafe and
    //    NOT restarted; reported mode is IDLE; adc_5vin_read() takes 0 direct
    //    conversions and returns STALLED; real power_fsm STANDBY refuses latch!
    reset_fixture(true, 100u);
    sc.dma_stop_fails  = true;
    sc.direct_adc_code = 3250u;
    s_5vin_scale       = 1.0f;
    adc_engine_set_mode(ADC_MODE_IDLE);
    CHECK(s_ring_dma_unsafe && !s_ring_on && s_mode == ADC_MODE_IDLE);
    CHECK(sc.dma_starts == 0u && sc.adc_runs_on == 0u);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);
    CHECK(sc.direct_adc_reads == 0u);

    telemetry_init(NULL, TELE_BOOT_POWER_ON);
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_FAULT);
    CHECK(fault_current() == FAULT_SUPPLY_UNREADABLE);
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && pf_latch_rises == 0u && sc.direct_adc_reads == 0u);

    // 2. Defense-in-depth: even after a deliberate transition to ADC_MODE_OFF,
    //    an already-unsafe ring DMA MUST still return STALLED (0 direct reads),
    //    never falling back to synchronous direct conversions!
    adc_engine_set_mode(ADC_MODE_OFF);
    CHECK(s_ring_dma_unsafe && s_mode == ADC_MODE_OFF && !s_ring_on);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED && sc.direct_adc_reads == 0u);
    pf_fault = FAULT_NONE;
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_FAULT && fault_current() == FAULT_SUPPLY_UNREADABLE);
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && pf_latch_rises == 0u && sc.direct_adc_reads == 0u);

    // 3. Positive control 1: legitimate boot / deliberate ADC_MODE_OFF with healthy
    //    DMA (s_ring_dma_unsafe == false) -> 256 direct conversions -> FRESH 5.2381 V,
    //    and real power_fsm STANDBY closes the latch!
    reset_fixture(false, 0u);
    s_mode = ADC_MODE_OFF;
    s_ring_on = false;
    sc.direct_adc_code = 3250u;
    s_5vin_scale = 1.0f;
    CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH);
    CHECK(sc.direct_adc_reads == 256u);
    CHECK(fabsf(v - 5.238095f) < 0.001f);

    sc.direct_adc_reads = 0u;
    telemetry_init(NULL, TELE_BOOT_POWER_ON);
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(pf_latch_rises == 1u && fault_current() == FAULT_NONE && sc.direct_adc_reads == 256u);

    // Sticky conversion error during deliberate OFF direct read -> INVALID, latch refused!
    reset_fixture(false, 0u);
    s_mode = ADC_MODE_OFF;
    s_ring_on = false;
    sc.direct_adc_code = 3250u;
    sc.inject_cs_err_sticky = true;
    CHECK(adc_5vin_read(&v) == ADC_5VIN_INVALID && sc.direct_adc_reads == 256u);
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_FAULT && fault_current() == FAULT_SUPPLY_UNREADABLE);
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && pf_latch_rises == 0u);

    // 4. Positive control 2: healthy IDLE ring -> 0 direct conversions, FRESH 5.2381 V
    //    from ring, power_fsm closes latch, settles into BENCH_RUNNING, and THEN an
    //    unsafe-DMA stop during running trips FAULT_SUPPLY_UNREADABLE and opens latch!
    reset_fixture(false, 0u);
    s_mode = ADC_MODE_OFF;
    s_ring_on = false;
    s_5vin_scale = 1.0f;
    sc.direct_adc_code = 3250u;
    adc_engine_set_mode(ADC_MODE_IDLE);
    CHECK(!s_ring_dma_unsafe && s_ring_on && s_mode == ADC_MODE_IDLE && s_ring_nch == 4u);
    // In IDLE {1, 2, 5, 7}, ch1 is slot 0 of every 4-sample group.
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = ((i & 3u) == 0u) ? 3250u : 100u;
    }
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 16u;
    CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH);
    CHECK(sc.direct_adc_reads == 0u && fabsf(v - 5.238095f) < 0.001f);

    telemetry_init(NULL, TELE_BOOT_POWER_ON);
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    // Advance past RAIL_SETTLE_MS and PI_DETECT_WINDOW_MS into BENCH_RUNNING.
    pf_clock_ms += RAIL_SETTLE_MS;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    pf_clock_ms += PI_DETECT_WINDOW_MS;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_BENCH_RUNNING && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(sc.direct_adc_reads == 0u);

    // Now model incomplete DMA stop while running (IDLE -> ARMED -> IDLE with stop failure).
    adc_engine_set_mode(ADC_MODE_ARMED);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on);
    sc.dma_stop_fails = true;
    adc_engine_set_mode(ADC_MODE_IDLE);
    CHECK(s_ring_dma_unsafe && !s_ring_on && s_mode == ADC_MODE_IDLE);
    // Step sustained supply monitor across debounce: MUST raise FAULT_SUPPLY_UNREADABLE
    // and drop the latch with ZERO direct conversions!
    for (unsigned step = 0u; step < 20u && pf_pins[PIN_LATCH_CONTROL]; step++) {
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
    }
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_SUPPLY_UNREADABLE);
    CHECK(sc.direct_adc_reads == 0u);

    // 5. Defense-in-depth: mid-switch s_mode_busy == true never triggers direct read!
    reset_fixture(false, 0u);
    s_mode = ADC_MODE_OFF;
    s_ring_on = false;
    s_mode_busy = true;
    sc.direct_adc_code = 3250u;
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED && sc.direct_adc_reads == 0u);
    return true;
}

static unsigned v128_poll_calls;
static unsigned v128_not_sampled_seen;
static unsigned v128_stalled_seen;
static bool v128_inject_unsafe_in_poll;

static bool v128_trig_poll(void) {
    v128_poll_calls++;
    if (v128_inject_unsafe_in_poll) {
        s_ring_dma_unsafe = true;
    }
    float v = 0.0f;
    adc_5vin_status_t st = adc_5vin_read(&v);
    if (st == ADC_5VIN_NOT_SAMPLED) v128_not_sampled_seen++;
    if (st == ADC_5VIN_STALLED)     v128_stalled_seen++;
    pf_clock_ms += V5_MONITOR_INTERVAL_MS;
    power_fsm_step();
    return false;
}

static bool enter_healthy_bench_running(void) {
    reset_fixture(false, 0u);
    s_mode = ADC_MODE_OFF;
    s_ring_on = false;
    s_5vin_scale = 1.0f;
    sc.direct_adc_code = 3250u;
    adc_engine_set_mode(ADC_MODE_IDLE);
    CHECK(!s_ring_dma_unsafe && s_ring_on && s_mode == ADC_MODE_IDLE && s_ring_nch == 4u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = ((i & 3u) == 0u) ? 3250u : 100u;
    }
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 16u;
    telemetry_init(NULL, TELE_BOOT_POWER_ON);
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    pf_clock_ms += RAIL_SETTLE_MS;
    power_fsm_step();
    pf_clock_ms += PI_DETECT_WINDOW_MS;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_BENCH_RUNNING && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(fault_current() == FAULT_NONE);
    return true;
}

// V128-F2 + V128-N1: Triggered / block capture MUST NOT mask an unsafe ring DMA
// channel behind s_bench_capture (NOT_SAMPLED) or continue as healthy after its
// required ring stop failed. Healthy capture retains NOT_SAMPLED, and running
// supply faults follow the existing 500 ms debounce (6th 100 ms monitor step).
static bool v128_f2_capture_vs_unsafe_dma_fsm(void) {
    float v = 0.0f;
    uint16_t base = 0u;
    size_t trig = 0u;

    // 1. Exact V128-F2 counterexample: healthy BENCH_RUNNING on IDLE ring, then
    //    adc_capture_triggered() where ONLY the ring DMA stop fails (capture
    //    channel stops cleanly). Capture MUST abort with ADC_TRIG_ERROR before
    //    entering the timed wait (s_bench_capture == false, capture DMA not
    //    armed), and the supply monitor MUST see STALLED and drop the latch on
    //    the 6th 100 ms step (existing 500 ms debounce; V128-N1).
    CHECK(enter_healthy_bench_running());
    sc.dma_stop_fails_ring_only = true;
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = false;
    adc_trig_result_t r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 2000u, v128_trig_poll, &base, &trig);
    CHECK(r == ADC_TRIG_ERROR);
    CHECK(s_ring_dma_unsafe && !s_ring_on && !s_bench_capture);
    CHECK(sc.capture_dma_starts == 0u && v128_poll_calls == 0u);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);
    // Exact 500 ms debounce check: steps 1..5 stay BENCH_RUNNING; step 6 drops latch!
    for (unsigned step = 1u; step <= 5u; step++) {
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
        CHECK(pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_NONE);
    }
    pf_clock_ms += V5_MONITOR_INTERVAL_MS;
    power_fsm_step();
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_SUPPLY_UNREADABLE);

    // 2. Entry refusal when s_ring_dma_unsafe is already latched: neither
    //    adc_capture_triggered() nor adc_capture() may perform baseline reads,
    //    stop/arm DMA, or set s_bench_capture.
    sc.capture_dma_starts = 0u;
    sc.direct_adc_reads   = 0u;
    sc.dma_stops          = 0u;
    CHECK(adc_capture_triggered(ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f,
                                2000u, v128_trig_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(!s_bench_capture && sc.capture_dma_starts == 0u && sc.direct_adc_reads == 0u);
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(!s_bench_capture && sc.capture_dma_starts == 0u && sc.dma_stops == 0u);

    // 3. adc_capture() post-ring-stop refusal: ring stop fails inside adc_capture().
    CHECK(enter_healthy_bench_running());
    sc.dma_stop_fails_ring_only = true;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(s_ring_dma_unsafe && !s_ring_on && !s_bench_capture && sc.capture_dma_starts == 0u);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);

    // 4. Active-capture precedence (defense in depth): even if s_ring_dma_unsafe
    //    becomes true WHILE s_bench_capture == true during a triggered wait,
    //    adc_5vin_read() MUST report STALLED (never NOT_SAMPLED) and the real
    //    power FSM MUST drop the latch after the 500 ms debounce during capture!
    CHECK(enter_healthy_bench_running());
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = true;
    r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 2000u, v128_trig_poll, &base, &trig);
    v128_inject_unsafe_in_poll = false;
    CHECK(r == ADC_TRIG_TIMEOUT);
    CHECK(v128_poll_calls >= 6u && v128_not_sampled_seen == 0u && v128_stalled_seen == v128_poll_calls);
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_SUPPLY_UNREADABLE);
    CHECK(!s_bench_capture && !s_ring_on && s_ring_dma_unsafe);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);

    // 5. Positive control: HEALTHY triggered capture returns NOT_SAMPLED on all
    //    21 poll steps across the 2000 ms timeout, keeps BENCH_RUNNING and latch
    //    up with FAULT_NONE, and cleanly restores the healthy IDLE ring on exit!
    CHECK(enter_healthy_bench_running());
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = false;
    r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 2000u, v128_trig_poll, &base, &trig);
    CHECK(r == ADC_TRIG_TIMEOUT);
    CHECK(v128_poll_calls == 21u && v128_not_sampled_seen == 21u && v128_stalled_seen == 0u);
    CHECK(power_fsm_state() == PS_BENCH_RUNNING && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(fault_current() == FAULT_NONE);
    CHECK(!s_bench_capture && !s_ring_dma_unsafe && s_ring_on && s_mode == ADC_MODE_IDLE);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH);
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(f1_full_revolution_stall_bracketed),
        TEST(f2_fresh_ring_bounds_and_wrap),
        TEST(f3_errors_and_phase_loss_fail_closed),
        TEST(v125_f3_mode_switch_single_gen),
        TEST(v125_n1_n2_truncated_and_burst_no_poison),
        TEST(v126_f3_single_owner_wrap_and_metadata),
        TEST(v127_f1_unsafe_dma_supply_monitor_and_fsm),
        TEST(v128_f2_capture_vs_unsafe_dma_fsm),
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
