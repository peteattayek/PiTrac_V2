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
#include "shot.h"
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
#define ADC_CS_READY_BITS                  (1u << 8)
#define ADC_CS_ERR_STICKY_BITS             (1u << 10)
#define ADC_FCS_OVER_BITS                  (1u << 11)
#define ADC_FCS_UNDER_BITS                 (1u << 10)
#define ADC_FCS_LEVEL_BITS                 (0xFu << 16)
#define ADC_FCS_LEVEL_LSB                  16u
#define DMA_CH0_CTRL_TRIG_EN_BITS          (1u << 0)
#define DMA_CH0_CTRL_TRIG_BUSY_BITS        (1u << 24)
#define DMA_CH0_CTRL_TRIG_READ_ERROR_BITS  (1u << 30)
#define DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS (1u << 29)
#define ADC_MAX_RATE_HZ                    ADC_RATE_MAX_HZ
#define DMA_SIZE_16                        1u
#define DREQ_ADC                           48u

typedef unsigned int uint;
typedef struct { uint32_t cs; uint32_t result; uint32_t fcs; uint32_t fifo; } mock_adc_hw_t;
typedef struct { uint32_t ctrl_trig; uint32_t transfer_count; } mock_dma_ch_t;
typedef struct { mock_dma_ch_t ch[12]; } mock_dma_hw_t;
typedef struct { bool completed; bool read_error; bool write_error; uint32_t remaining; } dma_stop_t;
typedef struct { uint32_t ctrl; } dma_channel_config;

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
static volatile uint       s_ring_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                                         (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
static volatile uint       s_ring_nch  = 4u;
static volatile adc_mode_t s_mode      = ADC_MODE_ARMED;
static volatile uint32_t   s_ring_gen  = 1u;
static volatile size_t     s_ring_prev_w = 0u;
#define ADC_CS_START_MANY_BITS (1u << 3)
static volatile bool       s_ring_wrapped = false;
static uint16_t            s_idle_ring[ADC_IDLE_RING_SAMPLES];
static volatile bool       s_idle_handoff_active = false;
static volatile uint32_t   s_nb_stop_gen = 0u;
static volatile bool       s_nb_stop_ready = false;
static volatile bool       s_frozen_burst_held = false;
static volatile uint64_t   s_ch1_loss_deadline_us = 0u;
static volatile bool       s_supply_stalled_latched = false;
#ifndef DMA_CH0_CTRL_TRIG_AHB_ERROR_BITS
#define DMA_CH0_CTRL_TRIG_AHB_ERROR_BITS (1u << 31)
#endif
static void adc_retire_stop_alarm_locked(void) {}
static void adc_restart_idle_handoff_ring(void) {}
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
bool shot_busy(void) { return false; }
shot_state_t shot_state(void) { return SHOT_IDLE; }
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
static bool                s_nb_stop_active = false;
static bool                g_v157_n2_inflight_conv = false;
static uint32_t            g_v157_n2_conv_polls = 0u;
static bool                g_v157_n2_ready_stuck_low = false;
static bool                g_v157_n2_phase_shifted = false;
static uint32_t            g_v158_f2_conv_count = 0u;
static uint32_t            g_v158_f2_fail_on_conv = 0u;
static uint32_t            g_v158_f2_ready_polls = 0u;
static uint16_t            g_v158_f2_result_code = 1234u;
static void                tight_loop_contents(void) {
    g_v158_f2_ready_polls++;
    if (g_v157_n2_inflight_conv && !g_v157_n2_ready_stuck_low) {
        if (g_v157_n2_conv_polls > 0u) g_v157_n2_conv_polls--;
        if (g_v157_n2_conv_polls == 0u) {
            g_v157_n2_inflight_conv = false;
            mock_adc.cs |= ADC_CS_READY_BITS;
        }
    }
}
static bool                s_nb_want_idle = false;
static bool                adc_fifo_is_empty(void) { return true; }
static uint16_t            adc_fifo_get(void) { return 0u; }
static size_t              ring_write_index_idle(void) { return 0u; }
typedef struct {
    uint64_t t_first_a;
    uint64_t t_last_b;
    int64_t  p_lo_max;
    int64_t  p_hi_min;
    int64_t  p_lo_min;
    int64_t  p_hi_max;
} adc_cad_entry_t;
static adc_cad_entry_t     s_ring_cad_hist[48];
static volatile size_t     s_ring_cad_head = 0u;
static volatile size_t     s_ring_cad_count = 0u;
static volatile uint64_t   s_ring_total_samples = 0u;
static volatile uint64_t   s_ring_last_poll_us = 0u;
static volatile bool       s_ring_cadence_bad = false;
static volatile bool       s_mode_busy = false;
static uint64_t            s_ring_t0_us = 0u;
static bool                s_ring_dma_unsafe = false;
static bool                s_bench_capture = false;
static volatile bool       s_shot_adc_owned = false;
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
    bool      dma_stop_fails_capture_only;
    unsigned  dma_stop_fail_on_call; // if >0, fail only the N-th ring stop call (1-based)
    unsigned  ring_stop_calls;
    bool      ring_auto_advance;
    size_t    ring_auto_step;
    size_t    ring_auto_w;
    uint      selected_chan;
    unsigned  finite_busy_ms;       // advance 1 ms per still-BUSY finite capture poll
    uint32_t  finite_leave_rem;     // W1-15: leave transfer_count == this when BUSY drops
    uint32_t  capture_err_on_stop;  // W1-15: inject DMA READ/WRITE_ERROR bits on capture stop
    uint32_t  trig_extra_on_stop;   // W1-15: advance triggered capture DMA count during stop
    bool      capture_adc_running_on_stop; // 1.79: true if ADC START_MANY still set on capture stop
    uint16_t  direct_adc_code;
    unsigned  direct_adc_reads;
    bool      inject_cs_err_sticky;
    unsigned  adc_runs_on;
    bool      dma_en[12];            // V131-F2: true HW CTRL.EN state per channel
    bool      dma_busy[12];          // V131-F2: true HW CTRL.BUSY state per channel
    bool      dma_overlap_seen;      // latched true if capture.EN && ring.EN ever coexist
} script_t;

static script_t sc;

static void reset_fixture(bool wrapped, size_t prev_w) {
    memset(&mock_adc, 0, sizeof mock_adc);
    mock_adc.cs = ADC_CS_READY_BITS;
    g_v157_n2_inflight_conv = false;
    g_v157_n2_conv_polls = 0u;
    g_v157_n2_ready_stuck_low = false;
    g_v157_n2_phase_shifted = false;
    g_v158_f2_conv_count = 0u;
    g_v158_f2_fail_on_conv = 0u;
    g_v158_f2_ready_polls = 0u;
    g_v158_f2_result_code = 1234u;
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
    s_ring_mask       = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                        (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
    s_ring_nch        = 4u;
    s_mode            = ADC_MODE_ARMED;
    s_ring_gen        = 1u;
    s_ring_prev_w        = prev_w;
    s_ring_wrapped       = wrapped;
    s_ring_total_samples = 0u;
    s_ring_last_poll_us  = 0u;
    s_ring_cad_head      = 0u;
    s_ring_cad_count     = 0u;
    s_ring_cadence_bad   = false;
    s_shot_adc_owned       = false;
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
    // V158-F2 hardware-faithful single-conversion register model: when
    // adc_read_single_bounded() asserts START_ONCE, complete conversion unless
    // g_v158_f2_fail_on_conv holds READY low mid-baseline!
    if (mock_adc.cs & ADC_CS_START_ONCE_BITS) {
        mock_adc.cs &= ~ADC_CS_START_ONCE_BITS;
        g_v158_f2_conv_count++;
        if (sc.use_sim_clock) {
            sc.sim_clock_us += 2u;
            pf_clock_ms = (uint32_t)(sc.sim_clock_us / 1000u);
        }
        if (g_v158_f2_fail_on_conv > 0u && g_v158_f2_conv_count == g_v158_f2_fail_on_conv) {
            g_v157_n2_ready_stuck_low = true;
            mock_adc.cs &= ~ADC_CS_READY_BITS;
        } else {
            sc.direct_adc_reads++;
            mock_adc.result = sc.selected_chan == ADC_CH_5VIN ? sc.direct_adc_code : g_v158_f2_result_code;
            if (sc.inject_cs_err_sticky) mock_adc.cs |= ADC_CS_ERR_STICKY_BITS;
            mock_adc.cs |= ADC_CS_READY_BITS;
        }
    }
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
    } else if (sc.dma_stop_fails_capture_only) {
        fail = (ch == (uint)s_dma_chan);
    } else if (sc.dma_stop_fail_on_call > 0u && ch == (uint)s_ring_dma) {
        sc.ring_stop_calls++;
        fail = (sc.ring_stop_calls == sc.dma_stop_fail_on_call);
    }
    uint32_t rem = 0u;
    if (ch == (uint)s_dma_chan) {
        sc.capture_adc_running_on_stop = (adc_hw->cs & ADC_CS_START_MANY_BITS) != 0u;
    }
    if (!fail && ch < 12u) {
        sc.dma_en[ch]   = false;
        sc.dma_busy[ch] = false;
        mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS);
        if (ch == (uint)s_dma_chan) {
            if (sc.capture_err_on_stop) mock_dma.ch[ch].ctrl_trig |= sc.capture_err_on_stop;
            if (sc.trig_extra_on_stop && mock_dma.ch[ch].transfer_count >= sc.trig_extra_on_stop) {
                mock_dma.ch[ch].transfer_count -= sc.trig_extra_on_stop;
            }
        }
        // 1.79: Record pre-abort TRANS_COUNT after CTRL.EN=0 + settle, then
        // zero transfer_count to model RP2354B CHAN_ABORT hardware behavior.
        rem = mock_dma.ch[ch].transfer_count;
        mock_dma.ch[ch].transfer_count = 0u;
    }
    const uint32_t after = (ch < 12u) ? mock_dma.ch[ch].ctrl_trig : 0u;
    dma_stop_t st = {
        !fail,
        (after & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS) != 0u,
        (after & DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS) != 0u,
        rem,
    };
    return st;
}
static void dma_clear_errors(uint ch) {
    mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_READ_ERROR_BITS |
                                   DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS);
}
static void check_dma_en_nonoverlap(void) {
    if (s_ring_dma >= 0 && s_dma_chan >= 0 &&
        sc.dma_en[s_ring_dma] && sc.dma_en[s_dma_chan]) {
        sc.dma_overlap_seen = true;
    }
}
static dma_channel_config dma_channel_get_default_config(int ch) {
    (void)ch;
    // SDK 2.3.0 hardware/dma.h:430-440 sets EN=true in default config!
    dma_channel_config c = { DMA_CH0_CTRL_TRIG_EN_BITS };
    return c;
}
static void channel_config_set_transfer_data_size(dma_channel_config *c, uint sz) { (void)c; (void)sz; }
static void channel_config_set_read_increment(dma_channel_config *c, bool inc) { (void)c; (void)inc; }
static void channel_config_set_write_increment(dma_channel_config *c, bool inc) { (void)c; (void)inc; }
static void channel_config_set_ring(dma_channel_config *c, bool wr, uint bits) { (void)c; (void)wr; (void)bits; }
static void channel_config_set_dreq(dma_channel_config *c, uint dreq) { (void)c; (void)dreq; }
static void dma_channel_set_config(int ch, const dma_channel_config *c, bool trig) {
    if (ch >= 0 && ch < 12 && c) {
        const bool en = (c->ctrl & DMA_CH0_CTRL_TRIG_EN_BITS) != 0u;
        sc.dma_en[ch] = en;
        if (en) mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_EN_BITS;
        else    mock_dma.ch[ch].ctrl_trig &= ~DMA_CH0_CTRL_TRIG_EN_BITS;
        if (trig && en) {
            sc.dma_busy[ch] = true;
            mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_BUSY_BITS;
        }
        check_dma_en_nonoverlap();
    }
}
static void dma_channel_set_read_addr(int ch, const volatile void *a, bool trig) { (void)ch; (void)a; (void)trig; }
static void dma_channel_set_write_addr(int ch, volatile void *a, bool trig) { (void)ch; (void)a; (void)trig; }
static uint32_t dma_encode_endless_transfer_count(void) { return 0xF0000000u; }
static void dma_channel_set_trans_count(int ch, uint32_t cnt, bool trig) {
    if (ch >= 0 && ch < 12) mock_dma.ch[ch].transfer_count = cnt;
    if (trig && ch >= 0 && ch < 12) {
        sc.dma_starts++;
        if (sc.dma_en[ch]) {
            sc.dma_busy[ch] = true;
            mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_BUSY_BITS;
        }
        check_dma_en_nonoverlap();
    }
}
static mock_dma_ch_t *dma_channel_hw_addr(int ch) { return &mock_dma.ch[ch]; }
static void dma_channel_configure(int ch, const dma_channel_config *c,
                                  volatile void *dst, const volatile void *src,
                                  size_t count, bool trig) {
    (void)dst; (void)src;
    if (ch >= 0 && ch < 12) {
        mock_dma.ch[ch].transfer_count = (uint32_t)count;
        const bool en = c && ((c->ctrl & DMA_CH0_CTRL_TRIG_EN_BITS) != 0u);
        sc.dma_en[ch] = en;
        if (en) mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_EN_BITS;
        else    mock_dma.ch[ch].ctrl_trig &= ~DMA_CH0_CTRL_TRIG_EN_BITS;
        if (trig && en) {
            sc.dma_starts++;
            if (ch == s_dma_chan) sc.capture_dma_starts++;
            sc.dma_busy[ch] = true;
            mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_BUSY_BITS;
        }
        check_dma_en_nonoverlap();
    }
}
// V131-F2: dma_channel_is_busy() ONLY models BUSY deassertion on finite
// transfer completion; it MUST NEVER clear CTRL.EN!
static bool dma_channel_is_busy(int ch) {
    if (ch == s_dma_chan && sc.finite_busy_ms) {
        sc.finite_busy_ms--;
        sc.sim_clock_us += 1000u;
        pf_clock_ms++;
        return true;
    }
    if (ch >= 0 && ch < 12) {
        sc.dma_busy[ch] = false;
        mock_dma.ch[ch].ctrl_trig &= ~DMA_CH0_CTRL_TRIG_BUSY_BITS;
        mock_dma.ch[ch].transfer_count = (ch == s_dma_chan) ? sc.finite_leave_rem : 0u;
    }
    return false;
}
static void adc_fifo_drain(void) {}
static void adc_select_input(uint ch) { sc.selected_chan = ch; }
static void adc_set_round_robin(uint mask) {
    sc.last_rr_mask = mask;
    if (mask != 0u && g_v157_n2_inflight_conv) {
        g_v157_n2_inflight_conv = false;
        g_v157_n2_phase_shifted = true;
        mock_adc.cs |= ADC_CS_READY_BITS;
    }
    if (mask != 0u && sc.rr_hook_fn && !sc.in_hook) {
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
static void adc_run(bool run) {
    const uint32_t rdy = (g_v157_n2_ready_stuck_low || (!run && g_v157_n2_inflight_conv))
                       ? 0u : ADC_CS_READY_BITS;
    if (run) {
        sc.adc_runs_on++;
        adc_hw->cs = (adc_hw->cs & ~ADC_CS_READY_BITS) | ADC_CS_START_MANY_BITS | rdy;
        if (s_bench_capture && sc.last_rr_mask == 0x6u && s_buf_count == 0u) {
            // Populate multichannel capture buffer for V157-N2 (ch1=1000, ch2=2000;
            // rotated to 2000, 1000 if a late conversion shifted AINSEL!)
            for (size_t i = 0u; i < 16u; i += 2u) {
                s_buf[i + 0u] = g_v157_n2_phase_shifted ? 2000u : 1000u;
                s_buf[i + 1u] = g_v157_n2_phase_shifted ? 1000u : 2000u;
            }
        }
    } else {
        adc_hw->cs = (adc_hw->cs & ~(ADC_CS_START_MANY_BITS | ADC_CS_READY_BITS)) | rdy;
    }
}

// Verbatim extracted functions from src/adc_engine.c!
#include "adc_snap_extract.c"

// Populate a synthetic 40.0 m/s square bump in ch5 (slot 2 of 4-ch {1,2,5,7}):
// 1000 us @ 125 ksps = 125 samples, newest-first indices 10..134 inclusive = 2100,
// baseline = 100 elsewhere; ch1 (slot 0) = 3250 (healthy +5V_IN), ch2 (slot 1) = 512,
// ch7 (slot 3) = 2048.
static void populate_bump(size_t group_base, uint16_t or_mask_ch5, uint16_t or_mask_ch7) {
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        switch (i & 3u) {
            case 0u: s_ring[i] = 3250u; break;
            case 1u: s_ring[i] = 512u; break;
            case 2u: s_ring[i] = (uint16_t)(100u  | or_mask_ch5); break;
            default: s_ring[i] = (uint16_t)(2048u | or_mask_ch7); break;
        }
    }
    for (size_t k = 10u; k <= 134u; k++) {
        size_t slot5 = (group_base + 2u + ADC_RING_SAMPLES - 4u * k) & (ADC_RING_SAMPLES - 1u);
        s_ring[slot5] = (uint16_t)(2100u | or_mask_ch5);
    }
}

// Helper for steady 500 ksps cadence anchor + [w1, w2, w_after] & [t_open_before, t_open_after, t_close] sequence.
static void set_snap_seq(size_t w0, size_t w1, uint64_t t0, uint64_t t1) {
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = w0; sc.w_seq[1] = w0; sc.w_seq[2] = w1; sc.w_len = 3u;
    sc.t_seq[0] = t0; sc.t_seq[1] = t0; sc.t_seq[2] = t1; sc.t_len = 3u;
    const size_t d = (w0 - s_ring_prev_w) & (ADC_RING_SAMPLES - 1u);
    const uint64_t dt = (uint64_t)d * 2u;
    const uint64_t t_anchor = (t0 > dt) ? (t0 - dt) : 1u;
    ring_cad_seed(t_anchor, t_anchor, s_ring_total_samples, s_ring_total_samples);
    s_ring_last_poll_us = t_anchor;
}

// V124-F1: Full-ring revolution (32,768 us) aliases w_after == w_before.
static bool f1_full_revolution_stall_bracketed(void) {
    static uint16_t ch5[16], ch7[16];
    adc_armed_snap_meta_t m;

    // 1. Exact V124-F1 counterexample: stall IMMEDIATELY AFTER w_before (100 -> wrap -> 100),
    //    4 us more to copy. Opening/closing bracket catches elapsed = 32772 us >= 28000 us -> lapped=true!
    reset_fixture(true, 100u);
    ring_cad_seed(1000u, 1000u, 0u, 0u); s_ring_last_poll_us = 1000u;
    sc.use_sim_clock = true; sc.sim_clock_us = 1000u;
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_seq[2] = 100u; sc.w_len = 3u;
    sc.stall_before_w[2] = 32772u;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(strcmp(sc.obs_order, "LTWWTULWTU") == 0);
    CHECK(m.lapped && m.valid_samples == 8u && m.t_snap_us == 1000u);

    // 2. Stall BEFORE w_before (between t_open_before and w_before): opening bracket sees >= 28 ms gap.
    reset_fixture(true, 100u);
    ring_cad_seed(1000u, 1000u, 0u, 0u); s_ring_last_poll_us = 1000u;
    sc.use_sim_clock = true; sc.sim_clock_us = 1000u;
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_seq[2] = 100u; sc.w_len = 3u;
    sc.stall_before_w[0] = 32768u;
    CHECK(!adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(m.hw_err); // V132-F3: >=28 ms gap inside opening bracket fails closed immediately!

    // 3. Stall AFTER w_after (between w_after and t_guard_end).
    reset_fixture(true, 100u);
    ring_cad_seed(1000u, 1000u, 0u, 0u); s_ring_last_poll_us = 1000u;
    sc.use_sim_clock = true; sc.sim_clock_us = 1000u;
    sc.w_seq[0] = 100u; sc.w_seq[1] = 100u; sc.w_seq[2] = 100u; sc.w_len = 3u;
    sc.stall_after_w[2] = 32768u;
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(strcmp(sc.obs_order, "LTWWTULWTU") == 0 && m.lapped);

    // 4. Exact boundary: 28000 us -> lapped=true; 27999 us with small advance -> lapped=false.
    reset_fixture(true, 100u);
    set_snap_seq(100u, 104u, 1000u, 29000u);
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(m.lapped);

    reset_fixture(true, 100u);
    set_snap_seq(100u, 104u, 1000u, 28999u);
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(!m.lapped);

    // 5. Non-monotonic clock rollback (t_end < t_start) -> conservative lapped=true.
    reset_fixture(true, 100u);
    set_snap_seq(100u, 102u, 5000u, 4999u);
    CHECK(adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(m.lapped && sc.dmb_count >= 4u);
    return true;
}

// V124-F2: Newly started ARMED ring must NEVER return prior-mode SRAM slots.
static bool f2_fresh_ring_bounds_and_wrap(void) {
    static uint16_t ch5[4096], ch7[4096];
    adc_armed_snap_meta_t m;

    // 1. Exact V124-F2 counterexample: preload valid 40 m/s bump in prior-mode slots
    //    at group_base=16380, fresh ring (wrapped=false, prev_w=0), only slots 0..3 written (w=4).
    reset_fixture(false, 0u);
    populate_bump(16380u, 0u, 0u);
    set_snap_seq(4u, 4u, 100u, 104u);
    CHECK(!adc_armed_snapshot(2048u, ch5, NULL, 4096u, &m));
    CHECK(m.valid_samples == 0u && m.truncated);

    // w=0..7 also have zero settled 4-ch groups in current generation (reserve 2 newest groups = 8 slots).
    for (size_t w = 0u; w < 8u; w++) {
        reset_fixture(false, 0u);
        set_snap_seq(w, w, 100u, 102u);
        CHECK(!adc_armed_snapshot(8u, ch5, NULL, 4096u, &m));
        CHECK(m.valid_samples == 0u && m.truncated);
    }

    // 2. Exact first usable 4-ch group (w=8..11): only group {0,1,2,3} (ch5=slot 2, ch7=slot 3) is usable!
    for (size_t w = 8u; w <= 11u; w++) {
        reset_fixture(false, 0u);
        for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x8000u; // poison tail
        s_ring[0] = 3250u; s_ring[1] = 512u; s_ring[2] = 1234u; s_ring[3] = 2345u;
        set_snap_seq(w, w + 1u, 100u, 102u);
        CHECK(adc_armed_snapshot(1u, ch5, ch7, 4096u, &m));
        CHECK(m.valid_samples == 1u && !m.truncated && !m.conv_err && !m.lapped);
        CHECK(m.rate_hz == 125000u && m.decim == 1u);
        CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

        reset_fixture(false, 0u);
        for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x8000u;
        s_ring[0] = 3250u; s_ring[1] = 512u; s_ring[2] = 1234u; s_ring[3] = 2345u;
        set_snap_seq(w, w + 1u, 100u, 102u);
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

    // 3. Partial pre-wrap history (w=1008 -> 251 settled 4-ch groups) with 2048 requested.
    reset_fixture(false, 0u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = (i < 1008u) ? 100u : 0x8000u;
    set_snap_seq(1008u, 1012u, 3000u, 3020u);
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

    // 4. Pre-wrap 2x decimation when cap_per_ch < usable_groups (w=8201 -> 2049 groups, cap=1024 -> 1024 @ 2x).
    reset_fixture(false, 0u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = (i < 8201u) ? 100u : 0x8000u;
    set_snap_seq(8201u, 8210u, 20000u, 20100u);
    CHECK(adc_armed_snapshot(3000u, ch5, NULL, 1024u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 1024u && m.rate_hz == 62500u && m.truncated && !m.conv_err);

    // 5. Around wrap: poll sees w=16000, then w=24 -> snapshot crosses index 0 cleanly.
    reset_fixture(false, 0u);
    ring_cad_seed(1000u, 1000u, 0u, 0u); s_ring_last_poll_us = 1000u;
    sc.w_seq[0] = 16000u; sc.w_seq[1] = 16000u; sc.w_seq[2] = 24u; sc.w_seq[3] = 24u; sc.w_len = 4u;
    sc.t_seq[0] = 33000u; sc.t_seq[1] = 33000u; sc.t_seq[2] = 33816u; sc.t_seq[3] = 33816u; sc.t_len = 4u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_wrapped && s_ring_prev_w == 16000u);
    // Reset cadence_bad from the 32ms synthetic jump in poll 0, then verify wrap on poll 1.
    s_ring_cadence_bad = false;
    ring_cad_seed(33000u, 33000u, s_ring_total_samples, s_ring_total_samples);
    adc_ring_poll_wrap();
    CHECK(s_ring_wrapped && s_ring_prev_w == 24u);

    populate_bump(16u, 0u, 0u);
    set_snap_seq(24u, 120u, 40000u, 40200u);
    CHECK(adc_armed_snapshot(2048u, ch5, NULL, 4096u, &m));
    CHECK(m.valid_samples == 2048u && !m.truncated && !m.lapped && !m.conv_err && !m.hw_err);
    CHECK(m.rate_hz == 125000u && m.decim == 1u);
    {
        detect_shot_snap_t ds = {
            .ch5 = ch5, .ch7 = NULL, .len = m.valid_samples, .mic_len = 0u,
            .rate_hz = m.rate_hz, .decim = m.decim, .lapped = m.lapped,
            .hw_err = m.hw_err, .conv_err = m.conv_err, .t_snap_us = m.t_snap_us
        };
        detect_shot_refined_t r;
        CHECK(detect_shot_refine(&ds, 1000u, 1u, 80u, 40.0f, &r) == DQ_OK);
        CHECK(r.speed_valid && fabsf(r.speed_mps - 40.0f) < 0.05f);
    }
    return true;
}

// V124-F3: Conversion-error bit 15 (either channel, either half of 2x pair) and
// FIFO OVER/UNDER, DMA bus errors, or mid-copy ring restart fail closed!
static bool f3_errors_and_phase_loss_fail_closed(void) {
    static uint16_t ch5[4096], ch7[4096];
    adc_armed_snap_meta_t m;

    // 1. Exact V124-F3 counterexample: populated ring at w=6000 (group_base=5992), bit 15 on ch5 words.
    reset_fixture(true, 6000u);
    populate_bump(5992u, 0x8000u, 0u);
    set_snap_seq(6000u, 6100u, 50000u, 50200u);
    CHECK(!adc_armed_snapshot(2048u, ch5, NULL, 4096u, &m));
    CHECK(m.conv_err && m.valid_samples == 0u);

    // 2. Single bit-15 error in FIRST half vs SECOND half of a 2x box-filtered ch5 pair (cap=1024 < need=2000)!
    for (unsigned half = 0u; half < 2u; half++) {
        reset_fixture(true, 6000u);
        s_ring[5992u + 2u - 4u * half] |= 0x8000u;
        set_snap_seq(6000u, 6100u, 50000u, 50200u);
        CHECK(!adc_armed_snapshot(2000u, ch5, NULL, 1024u, &m));
        CHECK(m.decim == 2u && m.conv_err && m.valid_samples == 0u);
    }

    // 3. Bit-15 error in ch7 (slot 3; 1x and both halves of 2x): fails when requested, ignored if NULL.
    reset_fixture(true, 6000u);
    s_ring[5992u + 3u] |= 0x8000u;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(!m.conv_err && m.valid_samples == 16u);

    reset_fixture(true, 6000u);
    s_ring[5992u + 3u] |= 0x8000u;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(!adc_armed_snapshot(16u, ch5, ch7, 4096u, &m));
    CHECK(m.conv_err && m.valid_samples == 0u);

    for (unsigned half = 0u; half < 2u; half++) {
        reset_fixture(true, 6000u);
        s_ring[5992u + 3u - 4u * half] |= 0x8000u;
        set_snap_seq(6000u, 6100u, 50000u, 50200u);
        CHECK(!adc_armed_snapshot(2000u, ch5, ch7, 1024u, &m));
        CHECK(m.decim == 2u && m.conv_err && m.valid_samples == 0u);
    }

    // 4. FCS.OVER, FCS.UNDER, DMA READ/WRITE_ERROR, and mid-copy restart -> all fail closed!
    reset_fixture(true, 6000u);
    mock_adc.fcs = ADC_FCS_OVER_BITS;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    sc.inject_at_w = 2; sc.inject_fcs = ADC_FCS_OVER_BITS;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    mock_adc.fcs = ADC_FCS_UNDER_BITS;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    mock_dma.ch[0].ctrl_trig = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    mock_dma.ch[0].ctrl_trig = DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(!adc_armed_snapshot(16u, ch5, NULL, 4096u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);

    reset_fixture(true, 6000u);
    sc.inject_at_w = 2; sc.inject_bump_gen = true;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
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
    set_snap_seq(100u, 104u, 1000u, 1220u);
    sc.hook_at_t = 0; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped); // BURST wrap state uncorrupted!

    // 2. Exact V125-F3 counterexample via raw ring_stop + ring_start(1, false) + s_mode=BURST!
    reset_fixture(true, 100u);
    set_snap_seq(100u, 104u, 1000u, 1220u);
    sc.hook_at_t = 0; sc.hook_fn = hook_switch_armed_to_burst_raw;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);

    // 3. ABA transition (ARMED -> BURST -> ARMED) inside first time_us_64():
    //    mode, mask, nch, on are all ARMED again, YET gen mismatch MUST reject!
    reset_fixture(true, 100u);
    set_snap_seq(100u, 104u, 1000u, 1220u);
    sc.hook_at_t = 0; sc.hook_fn = hook_aba_armed_burst_armed;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && s_ring_prev_w == 0u && !s_ring_wrapped);

    // 4. Transition during w_before, during w_after, AND during second time_us_64()!
    reset_fixture(true, 100u);
    set_snap_seq(100u, 104u, 1000u, 1220u);
    sc.hook_at_w = 0; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && s_ring_prev_w == 0u && !s_ring_wrapped);

    reset_fixture(true, 100u);
    set_snap_seq(100u, 104u, 1000u, 1220u);
    sc.hook_at_w = 2; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && m.rate_hz == 125000u);
    CHECK(s_ring_prev_w == 0u && !s_ring_wrapped);

    reset_fixture(true, 100u);
    set_snap_seq(100u, 104u, 1000u, 1220u);
    sc.hook_at_t = 2; sc.hook_fn = hook_switch_armed_to_burst_real;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && m.rate_hz == 125000u);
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
    // 1. Ring capacity clamp (4-ch depth=4096, max_groups=4093): need=5000, cap=4096 -> 4093 @ 1x -> truncated=true!
    reset_fixture(true, 6000u);
    set_snap_seq(6000u, 6004u, 50000u, 50200u);
    CHECK(adc_armed_snapshot(5000u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 1u && m.valid_samples == 4093u && m.truncated && m.rate_hz == 125000u);

    // 2. Output cap clamp: need=3000, cap=1000 -> 1000 @ 2x (2000 < 3000) -> truncated=true!
    reset_fixture(true, 6000u);
    set_snap_seq(6000u, 6004u, 50000u, 50200u);
    CHECK(adc_armed_snapshot(3000u, ch5, NULL, 1000u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 1000u && m.truncated && m.rate_hz == 62500u);

    // 3. Odd 2x rounding: need=3001, cap=2000 -> 1500 @ 2x (3000 < 3001) -> truncated=true!
    reset_fixture(true, 6000u);
    set_snap_seq(6000u, 6004u, 50000u, 50200u);
    CHECK(adc_armed_snapshot(3001u, ch5, NULL, 2000u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 1500u && m.truncated);

    // 4. Exact 1x fit at max_groups=4093 & exact even 2x fit (need=3000, cap=2000) -> truncated=false!
    reset_fixture(true, 6000u);
    set_snap_seq(6000u, 6004u, 50000u, 50200u);
    CHECK(adc_armed_snapshot(3000u, ch5, NULL, 2000u, &m));
    CHECK(m.decim == 2u && m.valid_samples == 1500u && !m.truncated);

    reset_fixture(true, 6000u);
    set_snap_seq(6000u, 6004u, 50000u, 50200u);
    CHECK(adc_armed_snapshot(4093u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 1u && m.valid_samples == 4093u && !m.truncated);

    // 4094 -> 4093 @ 1x (4093 < 4094) -> truncated=true!
    reset_fixture(true, 6000u);
    set_snap_seq(6000u, 6004u, 50000u, 50200u);
    CHECK(adc_armed_snapshot(4094u, ch5, NULL, 4096u, &m));
    CHECK(m.decim == 1u && m.valid_samples == 4093u && m.truncated);

    // --- V125-N2: 0x8000 ring poison runs ONLY on ARMED (4-ch Option B), NEVER on BURST or IDLE ---
    reset_fixture(true, 100u);
    s_mode = ADC_MODE_OFF;
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x0555u;
    adc_engine_set_mode(ADC_MODE_ARMED);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on && s_ring_nch == 4u);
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

static void hook_restart_armed_8slots(void) {
    adc_engine_set_mode(ADC_MODE_BURST);
    adc_engine_set_mode(ADC_MODE_ARMED);
    s_ring[0] = 3250u; s_ring[1] = 512u; s_ring[2] = 1234u; s_ring[3] = 2345u;
    s_ring[4] = 3250u; s_ring[5] = 512u; s_ring[6] = 1111u; s_ring[7] = 2222u;
}

static void hook_poll_at_w16(void) {
    // Save/restore script write/clock sequence so poll reads w=16 cleanly at t=104.
    size_t saved_w0 = sc.w_seq[0];
    unsigned saved_idx = sc.w_idx, saved_len = sc.w_len;
    int saved_hw = sc.hook_at_w;
    bool saved_sim = sc.use_sim_clock;
    uint64_t saved_clk = sc.sim_clock_us;
    sc.w_seq[0] = 16u; sc.w_len = 1u; sc.w_idx = 0u;
    sc.hook_at_w = -1;
    sc.use_sim_clock = true; sc.sim_clock_us = 104u;
    adc_ring_poll_wrap();
    sc.use_sim_clock = saved_sim; sc.sim_clock_us = saved_clk;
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

    // 0. Uninterrupted control: restart ARMED, write 8 raw slots (2 4-ch groups), request 8 at w=8.
    reset_fixture(false, 5000u);
    hook_restart_armed_8slots();
    sc.obs_n = 0u; sc.obs_order[0] = '\0';
    set_snap_seq(8u, 10u, 100u, 104u);
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(strcmp(sc.obs_order, "LTWWTULWTU") == 0); // IRQs unmasked across sample copy!
    CHECK(m.valid_samples == 1u && m.truncated && !m.lapped && !m.hw_err && !m.conv_err);
    CHECK(m.decim == 1u && m.rate_hz == 125000u);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u && !s_ring_wrapped && s_ring_prev_w == 0u);

    // 1. V126-F3 poll case: old adc_ring_poll_wrap() at prev_w=5000, w=6000;
    //    IRQ requests ARMED->BURST->ARMED + 8 raw slots during ring_write_index().
    reset_fixture(false, 5000u);
    sc.w_seq[0] = 6000u; sc.w_seq[1] = 6000u; sc.w_len = 2u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1000u; sc.t_len = 2u;
    sc.hook_at_w = 0; sc.hook_is_irq = true; sc.hook_fn = hook_restart_armed_8slots;
    adc_ring_poll_wrap();
    CHECK(strcmp(sc.obs_order, "LTWWTU") == 0);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 0u);
    sc.obs_n = 0u; sc.obs_order[0] = '\0';
    sc.hook_at_w = -1; sc.hook_fn = NULL; sc.hook_is_irq = false;
    set_snap_seq(8u, 10u, 100u, 104u);
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err && !s_ring_wrapped);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

    // 2. V126-F3 snapshot case A: interrupted during unlocked sample copy.
    reset_fixture(false, 5000u);
    set_snap_seq(6000u, 6004u, 3000u, 3010u);
    sc.hook_at_unlock = 0; sc.hook_fn = hook_restart_armed_8slots;
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.hw_err && m.valid_samples == 0u && !m.truncated);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 0u);
    sc.hook_at_unlock = -1; sc.hook_fn = NULL;
    set_snap_seq(8u, 10u, 2000u, 2004u);
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err && !s_ring_wrapped);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

    // 3. V126-F3 snapshot case B: restart IRQ raised during w_after read (closing CS).
    reset_fixture(false, 5000u);
    set_snap_seq(6000u, 6004u, 3000u, 3010u);
    sc.hook_at_w = 1; sc.hook_is_irq = true; sc.hook_fn = hook_restart_armed_8slots;
    (void)adc_armed_snapshot(8u, ch5, ch7, 16u, &m);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 0u);
    sc.hook_at_w = -1; sc.hook_fn = NULL; sc.hook_is_irq = false;
    set_snap_seq(8u, 10u, 2000u, 2004u);
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err && !s_ring_wrapped);
    CHECK(ch5[0] == 1234u && ch7[0] == 2345u);

    // 4. V126-F3 same-generation overtaking: newer poll at w=16 runs while snapshot
    //    that observed w_before=8 is copying -> MUST NOT falsely mark ring wrapped!
    reset_fixture(false, 0u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) s_ring[i] = 0x8000u;
    for (size_t i = 0; i < 16u; i++) s_ring[i] = (uint16_t)(1000u + i);
    set_snap_seq(8u, 16u, 100u, 108u);
    sc.hook_at_unlock = 0; sc.hook_fn = hook_poll_at_w16;
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 1u && m.truncated && !m.conv_err && !m.hw_err);
    CHECK(!s_ring_wrapped && s_ring_prev_w == 16u);
    // Subsequent snapshot at w=16 returns 3 settled 4-ch groups ({8..11},{4..7},{0..3}), no wrap!
    sc.hook_at_unlock = -1; sc.hook_fn = NULL;
    set_snap_seq(16u, 18u, 200u, 204u);
    CHECK(adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 3u && m.truncated && !m.conv_err && !s_ring_wrapped);

    // 5. V126-N1: 4-way metadata contract (ineligible vs pre-wrap-0 vs integrity vs short OK).
    // 5a. Ineligible (already BURST): false, valid=0, hw_err=0, conv_err=0, truncated=0.
    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_BURST);
    CHECK(!adc_armed_snapshot(8u, ch5, ch7, 16u, &m));
    CHECK(m.valid_samples == 0u && !m.hw_err && !m.conv_err && !m.truncated);

    // 5b. Pre-wrap zero settled groups (w=4): false, valid=0, hw_err=0, conv_err=0, truncated=1.
    reset_fixture(false, 0u);
    set_snap_seq(4u, 4u, 100u, 102u);
    CHECK(!adc_armed_snapshot(8u, ch5, NULL, 16u, &m));
    CHECK(m.valid_samples == 0u && !m.hw_err && !m.conv_err && m.truncated);

    // 5c. Integrity failure (conv_err on poisoned ch5, even when need > cap):
    //     false, valid=0, conv_err=1, truncated=0 (do not mix truncation with error!).
    reset_fixture(true, 6000u);
    s_ring[5992u + 2u] |= 0x8000u;
    set_snap_seq(6000u, 6010u, 50000u, 50020u);
    CHECK(!adc_armed_snapshot(9000u, ch5, NULL, 4096u, &m));
    CHECK(m.valid_samples == 0u && m.conv_err && !m.hw_err && !m.truncated);

    // 6. V126-N2: Nested adc_engine_set_mode(BURST) inside outer ARMED transition
    //    MUST be refused so hardware round-robin mask never diverges from s_ring_mask!
    reset_fixture(true, 100u);
    s_mode = ADC_MODE_OFF;
    sc.rr_hook_fn = hook_nested_set_burst;
    adc_engine_set_mode(ADC_MODE_ARMED);
    const uint armed_mask = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                            (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on && !s_mode_busy);
    CHECK(sc.last_rr_mask == armed_mask && s_ring_mask == armed_mask && s_ring_nch == 4u);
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
    sc.direct_adc_reads = 0u;
    base = 0xCAFEu;
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = false;
    adc_trig_result_t r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 150u, v128_trig_poll, &base, &trig);
    CHECK(r == ADC_TRIG_ERROR);
    CHECK(s_ring_dma_unsafe && !s_ring_on && !s_bench_capture);
    CHECK(sc.capture_dma_starts == 0u && v128_poll_calls == 0u);
    CHECK(sc.direct_adc_reads == 0u && base == 0xCAFEu); // V129-N1: 0 baseline reads, out_base untouched!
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
    //    bump s_ring_gen via ring_stop(), arm capture DMA, or set s_bench_capture.
    sc.capture_dma_starts = 0u;
    sc.direct_adc_reads   = 0u;
    sc.dma_stops          = 0u;
    const uint32_t gen_before_refuse = s_ring_gen;
    CHECK(adc_capture_triggered(ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f,
                                150u, v128_trig_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(!s_bench_capture && sc.capture_dma_starts == 0u && sc.direct_adc_reads == 0u);
    CHECK(s_ring_gen == gen_before_refuse);
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(!s_bench_capture && sc.capture_dma_starts == 0u && sc.dma_stops == 0u);
    CHECK(s_ring_gen == gen_before_refuse);

    // 2b. Second-stop failure: baseline ring_stop() succeeds (call 1), then
    //     acquisition ring_stop() fails (call 2) -> MUST still abort with
    //     ADC_TRIG_ERROR, 0 capture DMA starts, 0 wait callbacks, !s_bench_capture!
    CHECK(enter_healthy_bench_running());
    sc.dma_stop_fail_on_call = 2u;
    v128_poll_calls = 0u;
    r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 150u, v128_trig_poll, &base, &trig);
    CHECK(r == ADC_TRIG_ERROR);
    CHECK(s_ring_dma_unsafe && !s_ring_on && !s_bench_capture);
    CHECK(sc.capture_dma_starts == 0u && v128_poll_calls == 0u);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);

    // 3. adc_capture() post-ring-stop refusal: ring stop fails inside adc_capture().
    CHECK(enter_healthy_bench_running());
    sc.dma_stop_fails_ring_only = true;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(s_ring_dma_unsafe && !s_ring_on && !s_bench_capture && sc.capture_dma_starts == 0u);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);

    // 4. Active-capture precedence (defense in depth): even if s_ring_dma_unsafe
    //    becomes true WHILE s_bench_capture == true during a triggered wait,
    //    adc_5vin_read() MUST report STALLED (never NOT_SAMPLED) and the real
    //    power FSM MUST drop the latch after the 500 ms debounce!
    CHECK(enter_healthy_bench_running());
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = true;
    r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 150u, v128_trig_poll, &base, &trig);
    v128_inject_unsafe_in_poll = false;
    CHECK(r == ADC_TRIG_TIMEOUT);
    CHECK(v128_poll_calls == 2u && v128_not_sampled_seen == 0u && v128_stalled_seen == v128_poll_calls);
    for (unsigned step = 0u; step < 6u && pf_pins[PIN_LATCH_CONTROL]; step++) {
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
    }
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_SUPPLY_UNREADABLE);
    CHECK(!s_bench_capture && !s_ring_on && s_ring_dma_unsafe);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);

    // 5a. Positive control (latched BENCH_RUNNING, bounded <= 200 ms): HEALTHY
    //     triggered capture returns NOT_SAMPLED on all poll steps, keeps
    //     BENCH_RUNNING and latch up with FAULT_NONE, and restores IDLE ring!
    CHECK(enter_healthy_bench_running());
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = false;
    r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 150u, v128_trig_poll, &base, &trig);
    CHECK(r == ADC_TRIG_TIMEOUT);
    CHECK(v128_poll_calls == 2u && v128_not_sampled_seen == 2u && v128_stalled_seen == 0u);
    CHECK(power_fsm_state() == PS_BENCH_RUNNING && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(fault_current() == FAULT_NONE);
    CHECK(!s_bench_capture && !s_ring_dma_unsafe && s_ring_on && s_mode == ADC_MODE_IDLE);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH);

    // 5b. Positive control (unlatched PS_STANDBY, full 2,000 ms timeout): HEALTHY
    //     triggered capture returns NOT_SAMPLED on all 21 poll steps across
    //     2,000 ms and cleanly restores the healthy IDLE ring on exit!
    power_request_force_off();
    power_fsm_step();
    CHECK(power_fsm_state() == PS_STANDBY && !pf_pins[PIN_LATCH_CONTROL]);
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 2000u, v128_trig_poll, &base, &trig);
    CHECK(r == ADC_TRIG_TIMEOUT);
    CHECK(v128_poll_calls == 21u && v128_not_sampled_seen == 21u && v128_stalled_seen == 0u);
    CHECK(power_fsm_state() == PS_STANDBY && !pf_pins[PIN_LATCH_CONTROL]);
    CHECK(fault_current() == FAULT_NONE);
    CHECK(!s_bench_capture && !s_ring_dma_unsafe && s_ring_on && s_mode == ADC_MODE_IDLE);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH);
    return true;
}

// V130-F2 (Option B): Integrated test linking REAL src/power_fsm.c (unchanged)
// + verbatim adc_engine.c in 4-ch ADC_MODE_ARMED {1,2,5,7} @ 125 ksps/ch:
//   1. Positive control: healthy +5V_IN (5.24 V) in ADC_MODE_ARMED stays
//      ADC_5VIN_FRESH continuously and keeps PS_RUNNING past 1000 ms.
//   2. Voltage drop: modeled +5V_IN drop (< V5_MIN_SUSTAINED) while in
//      ADC_MODE_ARMED stays ADC_5VIN_FRESH continuously and trips power_fsm's
//      500 ms low-supply debounce cleanly (FAULT_UNDERVOLT + orderly shutdown).
static bool v130_f2_armed_5vin_monitor_with_real_power_fsm(void) {
    reset_fixture(false, 0u);
    s_mode = ADC_MODE_OFF;
    s_ring_on = false;
    s_5vin_scale = 1.0f;
    sc.direct_adc_code = 3250u; // 5.238 V
    adc_engine_set_mode(ADC_MODE_IDLE);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = ((i & 3u) == 0u) ? 3250u : 100u;
    }
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 16u;

    // Boot real power_fsm into PS_RUNNING with a live Pi present.
    telemetry_init(NULL, TELE_BOOT_POWER_ON);
    power_fsm_init();
    pf_pins[PIN_PI_3V3_SENSE] = true;
    pf_pins[PIN_RPI5_ON]      = true;
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON);
    pf_clock_ms += RAIL_SETTLE_MS;
    power_fsm_step();
    pf_clock_ms += PI_DETECT_WINDOW_MS;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_PI_BOOTING || power_fsm_state() == PS_RUNNING);
    pf_clock_ms += 100u;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_RUNNING && power_pi_present() && power_rails_ready());

    // Enter 4-ch ADC_MODE_ARMED (simulating shot_arm(true)).
    adc_engine_set_mode(ADC_MODE_ARMED);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on && s_ring_nch == 4u);
    // Populate 4-ch ARMED ring with healthy +5V_IN (3250 -> 5.238 V) in slot 0.
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = ((i & 3u) == 0u) ? 3250u : 100u;
    }

    // 1. Positive control: 1200 ms in ADC_MODE_ARMED with healthy +5V_IN -> FRESH, stays RUNNING!
    for (unsigned step = 0u; step < 12u; step++) {
        float v = 0.0f;
        CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH && v > V5_MIN_SUSTAINED);
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
        CHECK(power_fsm_state() == PS_RUNNING && fault_current() == FAULT_NONE);
    }

    // 2. Drop +5V_IN to ~4.50 V (code 2790 -> 4.497 V < V5_MIN_SUSTAINED 4.75 V) while STILL in ADC_MODE_ARMED!
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        if ((i & 3u) == 0u) s_ring[i] = 2790u;
    }
    for (unsigned step = 1u; step <= 5u; step++) {
        float v = 0.0f;
        CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH && v < V5_MIN_SUSTAINED);
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
        CHECK(power_fsm_state() == PS_RUNNING && fault_current() == FAULT_NONE);
    }
    // 6th 100 ms monitor step crosses the 500 ms debounce -> trips supply loss!
    pf_clock_ms += V5_MONITOR_INTERVAL_MS;
    power_fsm_step();
    CHECK(power_fsm_state() != PS_RUNNING);
    CHECK(fault_current() == FAULT_SUPPLY_LOST);
    return true;
}

static bool v132_n2_timeout_poll(void) {
    pf_clock_ms += 20u;
    return false;
}

static bool v130_f3_overlap_poll(void) {
    // Simulate a yield callback trying to switch ADC mode while capture DMA is
    // active! Must be refused by adc_engine_set_mode() so ring DMA never overlaps
    // capture DMA on DREQ_ADC.
    adc_engine_set_mode(ADC_MODE_ARMED);
    pf_clock_ms += 100u;
    return true; // abort wait after one poll
}

// V130-F3: Exclusive ADC ownership and zero DMA channel-enable overlap between
// ring DMA (s_ring_dma) and bench capture DMA (s_dma_chan).
static bool v130_f3_zero_dma_overlap_and_shot_exclusivity(void) {
    // 1. While shot owns the ADC (s_shot_adc_owned == true), disruptive bench
    //    operations refuse immediately with ZERO capture DMA starts.
    CHECK(enter_healthy_bench_running());
    adc_engine_set_mode(ADC_MODE_ARMED);
    s_shot_adc_owned = true;
    sc.capture_dma_starts = 0u;
    sc.dma_overlap_seen = false;
    uint16_t base = 0u;
    size_t trig = 0u;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(adc_capture_triggered(ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f,
                                150u, v130_f3_overlap_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(adc_read_avg(ADC_CH_DETECT, 16u) == 0u);
    CHECK(sc.capture_dma_starts == 0u && !sc.dma_overlap_seen);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on);
    s_shot_adc_owned = false;

    // 2. While a bench capture is active (s_bench_capture == true), a yield
    //    callback invoking adc_engine_set_mode(ADC_MODE_IDLE) is refused so
    //    ring DMA NEVER starts while capture DMA is enabled!
    CHECK(enter_healthy_bench_running());
    sc.dma_overlap_seen = false;
    adc_trig_result_t r = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 150u,
        v130_f3_overlap_poll, &base, &trig);
    CHECK(r == ADC_TRIG_ABORTED);
    CHECK(!sc.dma_overlap_seen);
    CHECK(!s_bench_capture && s_mode == ADC_MODE_IDLE && s_ring_on);
    return true;
}

// V131-F2: With EN and BUSY modeled separately (finite transfer completion clears
// BUSY while leaving EN=1), verify strict (capture.EN && ring.EN) == false across:
//   1. Successful plain adc_capture() -> ADC_MODE_IDLE -> ADC_MODE_ARMED
//   2. Triggered capture timeout -> ADC_MODE_IDLE
//   3. Capture DMA stop-failure -> s_capture_dma_unsafe=true, ring stays OFF,
//      zero EN overlap, and adc_5vin_read() reports ADC_5VIN_STALLED.
static bool v131_f2_plain_capture_dma_en_nonoverlap_and_stop_fail(void) {
    // 1. Successful plain adc_capture() -> IDLE -> ARMED: capture EN MUST be 0
    //    before ring EN becomes 1!
    CHECK(enter_healthy_bench_running());
    sc.dma_overlap_seen = false;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 256u);
    CHECK(!sc.dma_overlap_seen);
    CHECK(!sc.dma_en[s_dma_chan] && sc.dma_en[s_ring_dma]);
    CHECK(s_mode == ADC_MODE_IDLE && s_ring_on);

    adc_engine_set_mode(ADC_MODE_ARMED);
    CHECK(!sc.dma_overlap_seen);
    CHECK(!sc.dma_en[s_dma_chan] && sc.dma_en[s_ring_dma]);
    CHECK(s_mode == ADC_MODE_ARMED && s_ring_on);

    // 2a. V132-N2: Real triggered capture TIMEOUT -> IDLE: zero EN overlap.
    CHECK(enter_healthy_bench_running());
    sc.dma_overlap_seen = false;
    uint16_t base = 0u;
    size_t trig = 0u;
    adc_trig_result_t tr_tmo = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 50u,
        v132_n2_timeout_poll, &base, &trig);
    CHECK(tr_tmo == ADC_TRIG_TIMEOUT);
    CHECK(!sc.dma_overlap_seen);
    CHECK(!sc.dma_en[s_dma_chan] && sc.dma_en[s_ring_dma]);

    // 2b. Triggered capture ABORTED -> IDLE: zero EN overlap.
    CHECK(enter_healthy_bench_running());
    sc.dma_overlap_seen = false;
    adc_trig_result_t tr = adc_capture_triggered(
        ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f, 0u,
        v130_f3_overlap_poll, &base, &trig);
    CHECK(tr == ADC_TRIG_ABORTED);
    CHECK(!sc.dma_overlap_seen);
    CHECK(!sc.dma_en[s_dma_chan] && sc.dma_en[s_ring_dma]);

    // 3. Capture stop failure in plain adc_capture(): capture EN stays 1, so
    //    s_capture_dma_unsafe latches, adc_capture() returns 0 (W1-15: never
    //    publish/touch a live-DMA buffer), and ring_start() refuses to enable ring!
    CHECK(enter_healthy_bench_running());
    sc.dma_overlap_seen = false;
    sc.dma_stop_fails_capture_only = true;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(s_capture_dma_unsafe);
    CHECK(!sc.dma_overlap_seen);
    CHECK(sc.dma_en[s_dma_chan] && !sc.dma_en[s_ring_dma] && !s_ring_on);
    float v = 0.0f;
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);
    return true;
}

// V131-F3: Stationary DMA ring (advanced == 0 over motion wait) MUST fail closed
// with hw_err=true instead of certifying a stale bump; moving ring MUST succeed
// and report conservative [t_newest_min_us, t_newest_max_us] reflecting ch5 lag.
static bool v131_f3_stationary_ring_rejected_and_ch5_slot_lag(void) {
    uint16_t ch5[512], ch7[512];
    adc_armed_snap_meta_t meta;

    // 1. Negative control: stationary DMA ring (w_before = w_after = 8192 across
    //    the entire 32 us motion wait). Even with valid data and no error flags,
    //    adc_armed_snapshot() MUST reject it with hw_err == true!
    reset_fixture(true, 8192u);
    ring_cad_seed(20000u, 20000u, 0u, 0u);
    sc.w_seq[0] = 8192u; sc.w_seq[1] = 8192u; sc.w_len = 2u;
    sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20005u; sc.t_seq[3] = 20040u; sc.t_len = 4u;
    CHECK(!adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(meta.hw_err && meta.valid_samples == 0u);

    // 2. Positive control: live moving ring (w_before=8192 -> w_after=8200,
    //    elapsed=16 us, FIFO level=0). head_skip=8, slot5=2 -> lag_slots=6
    //    (slot 8186 = 5 periods before slot 8191; with 2-slot pipeline and +1 us
    //    time_us_64() floor truncation -> t_newest_min=19986, t_newest_max=19991).
    reset_fixture(true, 8180u);
    ring_cad_seed(19976u, 19976u, 0u, 0u); // 12 samples in 24 us @ 500 ksps
    sc.w_seq[0] = 8192u; sc.w_seq[1] = 8192u; sc.w_seq[2] = 8200u; sc.w_len = 3u;
    sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20016u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && !meta.lapped && meta.valid_samples == 256u);
    CHECK(meta.t_snap_us == 20000u);
    CHECK(meta.t_newest_min_us == 19986u && meta.t_newest_max_us == 19991u);
    return true;
}

// V132-F3: Prove conversion-time bounds under RP2350 8-sample ADC FIFO backlog
// (without overflow) AND reject paused/resumed converter via continuous 500 ksps
// cadence tracking.
static bool v132_f3_fifo_backlog_and_pause_resume_cadence(void) {
    uint16_t ch5[512], ch7[512];
    adc_armed_snap_meta_t meta;

    // 1. FIFO backlog without overflow: exact reviewer numerical example!
    reset_fixture(true, 8180u);
    ring_cad_seed(19970u, 19970u, 0u, 0u); // 15 conversions (12 issued + 3 in FIFO) in 30 us
    mock_adc.fcs = (3u << ADC_FCS_LEVEL_LSB); // 3 queued words, no OVER/UNDER
    sc.w_seq[0] = 8192u; sc.w_seq[1] = 8192u; sc.w_seq[2] = 8200u; sc.w_len = 3u;
    sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20016u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && !meta.lapped && meta.valid_samples == 256u);
    CHECK(meta.t_newest_min_us <= 19984u && 19984u <= meta.t_newest_max_us);

    // 2. Pause/resume negative control: 5 ms pause (2500 missing samples) -> fails closed!
    reset_fixture(true, 8000u);
    ring_cad_seed(15000u, 15000u, 0u, 0u);
    s_ring_last_poll_us = 15000u;
    sc.w_seq[0] = 8010u; sc.w_seq[1] = 8010u; sc.w_seq[2] = 8018u; sc.w_len = 3u;
    sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20016u; sc.t_len = 3u;
    CHECK(!adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(meta.hw_err && meta.valid_samples == 0u);

    // 3. Pause caught earlier by adc_ring_poll_wrap() latches s_ring_cadence_bad
    //    even if cadence later resumes steadily for 1 ms!
    reset_fixture(true, 8000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    sc.w_seq[0] = 8020u; sc.w_seq[1] = 8020u; sc.w_len = 2u;
    sc.t_seq[0] = 15000u; sc.t_seq[1] = 15000u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(s_ring_cadence_bad);
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 8520u; sc.w_seq[1] = 8520u; sc.w_seq[2] = 8528u; sc.w_len = 3u;
    sc.t_seq[0] = 16000u; sc.t_seq[1] = 16000u; sc.t_seq[2] = 16016u; sc.t_len = 3u;
    CHECK(!adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(meta.hw_err && meta.valid_samples == 0u);
    return true;
}

// V133-F3: Exact reviewer 48 us pause counterexample rejected; smaller admitted
// pause widens t_newest_min_us to enclose real conversion time; repeated short
// pauses across 1 ms polls accumulate across the 35 ms window; DMA draining
// between w1 and FCS.LEVEL widens FIFO upper bound so true conversion time stays
// strictly enclosed.
static bool v133_f3_deficit_propagation_repeated_pauses_and_fifo_drain(void) {
    uint16_t ch5[512], ch7[512];
    adc_armed_snap_meta_t meta;

    // 1. Exact V133-F3 reviewer 48 us pause counterexample:
    //    prev_w=8180 @ 19928, w_open=8192 @ 20000 -> 12 actual vs 36 expected
    //    (24-sample / 48 us deficit > 16-sample limit) -> MUST fail closed!
    reset_fixture(true, 8180u);
    ring_cad_seed(19928u, 19928u, 0u, 0u);
    s_ring_last_poll_us = 19928u;
    sc.w_seq[0] = 8192u; sc.w_seq[1] = 8192u; sc.w_seq[2] = 8200u; sc.w_len = 3u;
    sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20016u; sc.t_len = 3u;
    CHECK(!adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(meta.hw_err && meta.valid_samples == 0u);

    // 2. Smaller 10 us (5-sample) admitted pause: prev_w=8180 @ 19966, w_open=8192
    //    @ 20000 -> 12 actual vs 17 expected (5-sample deficit <= 16). Accepted,
    //    and t_newest_min_us shifts 10 us earlier (19986 -> 19976) so slot 8186
    //    converted at 19980 lies strictly inside [t_newest_min_us, t_newest_max_us]!
    reset_fixture(true, 8180u);
    ring_cad_seed(19966u, 19966u, 0u, 0u);
    s_ring_last_poll_us = 19966u;
    sc.w_seq[0] = 8192u; sc.w_seq[1] = 8192u; sc.w_seq[2] = 8200u; sc.w_len = 3u;
    sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20016u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.valid_samples == 256u);
    CHECK(meta.t_newest_min_us <= 19976u && 19980u <= meta.t_newest_max_us);

    // 3. Repeated short pauses across 1 ms polls (NOT forgotten on re-anchoring!):
    //    Two 5-sample deficits across two 1 ms polls accumulate to 10 samples (20 us),
    //    widening t_newest_min_us on a subsequent clean snapshot; two more push
    //    cumulative deficit over 16 samples -> latches s_ring_cadence_bad!
    reset_fixture(true, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    // Poll 1: +1000 us (expected 500), actual 495 -> deficit 5 (10 us phase drop).
    sc.w_seq[0] = 1495u; sc.w_seq[1] = 1495u; sc.w_len = 2u;
    sc.t_seq[0] = 11000u; sc.t_seq[1] = 11000u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_cadence_bad && s_ring_cad_count == 2u);
    // Poll 2: +1000 us (expected 500), actual 495 -> cumulative deficit 10 (20 us).
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 1990u; sc.w_seq[1] = 1990u; sc.w_len = 2u;
    sc.t_seq[0] = 12000u; sc.t_seq[1] = 12000u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_cadence_bad && s_ring_cad_count == 3u);
    // Snapshot 24 us later with steady 12 samples STILL propagates the 10-sample
    // (20 us) historical deficit into t_newest_min_us (slot 1994 converted as early
    // as 11990 us if pauses happened after slot 1994)!
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 2002u; sc.w_seq[1] = 2002u; sc.w_seq[2] = 2010u; sc.w_len = 3u;
    sc.t_seq[0] = 12024u; sc.t_seq[1] = 12024u; sc.t_seq[2] = 12040u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.t_newest_min_us <= 11990u && 12010u <= meta.t_newest_max_us);
    // Two more 5-sample deficit polls -> cumulative 20 > 16 -> cadence_bad!
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 2485u; sc.w_seq[1] = 2485u; sc.w_len = 2u;
    sc.t_seq[0] = 13000u; sc.t_seq[1] = 13000u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 2980u; sc.w_seq[1] = 2980u; sc.w_len = 2u;
    sc.t_seq[0] = 14000u; sc.t_seq[1] = 14000u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(s_ring_cadence_bad);

    // 4. Changing/draining FIFO between w1 and FCS.LEVEL:
    //    w1=8192, DMA drains 3 words before FCS.LEVEL=0 is read (w2=8195).
    //    True conversion time of slot 8186 (with 3 words queued at w1) is 19984 us.
    reset_fixture(true, 8180u);
    ring_cad_seed(19970u, 19970u, 0u, 0u); // 15 conversions in 30 us (12 issued + 3 drained)
    s_ring_last_poll_us = 19970u;
    mock_adc.fcs = 0u; // FIFO drained to 0 by the time FCS.LEVEL is read!
    sc.w_seq[0] = 8192u; sc.w_seq[1] = 8195u; sc.w_seq[2] = 8200u; sc.w_len = 3u;
    sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20016u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(256u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.valid_samples == 256u);
    CHECK(meta.t_newest_min_us <= 19984u && 19984u <= meta.t_newest_max_us);
    return true;
}

// V134-F2: Carry full [t_a, t_b] and [c_lo, c_hi] intervals across re-anchoring
// in adc_ring_poll_wrap() -> adc_armed_snapshot(). Verify known conversion
// timestamps are strictly enclosed under stalls on BOTH sides of register reads.
static bool v134_f2_reanchor_bracket_stalls_both_sides(void) {
    uint16_t ch5[512], ch7[512];
    adc_armed_snap_meta_t meta;

    // 1. Exact V134-F2 reviewer counterexample:
    //    Start reference at 10000 us, prev_w=1000. Poll opens at 11000 us with
    //    w1=w2=1500, FIFO empty (500 conversions: slot 1499 at 11000 us, slot
    //    1494 at 10990 us). Hold conversions through closing read at 11012 us.
    //    Immediate snapshot at 11012 us with w1=w2=1500, then advances 8 slots
    //    by 11028 us. MUST enclose true slot 1494 timestamp 10990 us!
    reset_fixture(true, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    sc.w_seq[0] = 1500u; sc.w_seq[1] = 1500u; sc.w_len = 2u;
    sc.t_seq[0] = 11000u; sc.t_seq[1] = 11012u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_cadence_bad);

    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 1500u; sc.w_seq[1] = 1500u; sc.w_seq[2] = 1508u; sc.w_len = 3u;
    sc.t_seq[0] = 11012u; sc.t_seq[1] = 11012u; sc.t_seq[2] = 11028u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.valid_samples == 64u);
    CHECK(meta.t_newest_min_us <= 10990u && 10990u <= meta.t_newest_max_us);

    // 2. Stall on the BEFORE-read side of poll (between t_before=11000 and w1)
    //    while ADC keeps running steadily at 500 ksps (w1=w2=1506 at t=11012,
    //    slot 1505 at 11012 us, group_base=1496, ch5[0]=slot 1498 at 10998 us):
    //    MUST NOT falsely flag cadence_bad, and snapshot MUST enclose 10998 us!
    reset_fixture(true, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    sc.w_seq[0] = 1506u; sc.w_seq[1] = 1506u; sc.w_len = 2u;
    sc.t_seq[0] = 11000u; sc.t_seq[1] = 11012u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_cadence_bad);

    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 1506u; sc.w_seq[1] = 1506u; sc.w_seq[2] = 1514u; sc.w_len = 3u;
    sc.t_seq[0] = 11012u; sc.t_seq[1] = 11012u; sc.t_seq[2] = 11028u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.valid_samples == 64u);
    CHECK(meta.t_newest_min_us <= 10998u && 10998u <= meta.t_newest_max_us);

    // 3. Stall inside snapshot's OWN opening bracket:
    //    3a. AFTER w1 while converter pauses (t_open=[11000,11012], w1=w2=1500,
    //        slot 1494 true time 10990 us): MUST enclose 10990 us!
    reset_fixture(true, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    sc.w_seq[0] = 1500u; sc.w_seq[1] = 1500u; sc.w_seq[2] = 1508u; sc.w_len = 3u;
    sc.t_seq[0] = 11000u; sc.t_seq[1] = 11012u; sc.t_seq[2] = 11028u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.t_newest_min_us <= 10990u && 10990u <= meta.t_newest_max_us);

    //    3b. BEFORE w1 while converter runs (t_open=[11000,11012], w1=w2=1506,
    //        slot 1498 true time 10998 us): MUST enclose 10998 us!
    reset_fixture(true, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    sc.w_seq[0] = 1506u; sc.w_seq[1] = 1506u; sc.w_seq[2] = 1514u; sc.w_len = 3u;
    sc.t_seq[0] = 11000u; sc.t_seq[1] = 11012u; sc.t_seq[2] = 11028u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.t_newest_min_us <= 10998u && 10998u <= meta.t_newest_max_us);

    //    3c. BETWEEN w1 and w2 while converter runs (t_open=[11000,11012],
    //        w1=1500, w2=1506, slot 1494 true time 10990 us): MUST enclose 10990 us!
    reset_fixture(true, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    sc.w_seq[0] = 1500u; sc.w_seq[1] = 1506u; sc.w_seq[2] = 1514u; sc.w_len = 3u;
    sc.t_seq[0] = 11000u; sc.t_seq[1] = 11012u; sc.t_seq[2] = 11028u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
    CHECK(!meta.hw_err && meta.t_newest_min_us <= 10990u && 10990u <= meta.t_newest_max_us);
    return true;
}

// V134-F3: Exact phase-envelope cadence across odd & even poll intervals, both
// clock phases, empty & moving FIFOs, ring wrap, sustained slightly slow/fast
// streams, strict non-expanding 16-conversion budget, and sliding-window aging.
static bool v134_f3_exact_phase_odd_even_and_strict_16_budget(void) {
    uint16_t ch5[512], ch7[512];
    adc_armed_snap_meta_t meta;

    // 1. Exact V134-F3 perfect 500 ksps clock polled at 10000 + 1001*j us for
    //    j = 1..60 (crossing multiple 16384-sample ring wraps!), BOTH clock
    //    phases (phase=0: floor(1001*j/2), phase=1: floor((1001*j+1)/2)),
    //    AND both empty FIFO and moving non-empty FIFO (level 0..4 with DMA drain):
    //    MUST NEVER accumulate rounding drift or latch s_ring_cadence_bad!
    for (int mode = 0; mode < 3; mode++) {
        const uint64_t phase_off = (mode == 1) ? 1u : 0u;
        const bool moving_fifo   = (mode == 2);
        reset_fixture(false, 1000u);
        ring_cad_seed(10000u, 10000u, 0u, 0u);
        s_ring_last_poll_us = 10000u;
        for (uint64_t j = 1u; j <= 60u; j++) {
            const uint64_t t = 10000u + 1001u * j;
            const uint64_t c_tot = (1001u * j + phase_off) / 2u;
            const uint32_t lvl = moving_fifo ? (uint32_t)(j % 5u) : 0u;
            const uint64_t drain = (moving_fifo && lvl >= 2u) ? 2u : 0u;
            const size_t w1 = (size_t)((1000u + c_tot - (uint64_t)lvl - drain) & (ADC_RING_SAMPLES - 1u));
            const size_t w2 = (size_t)((1000u + c_tot - (uint64_t)lvl)         & (ADC_RING_SAMPLES - 1u));
            mock_adc.fcs = (lvl << ADC_FCS_LEVEL_LSB);
            sc.w_idx = 0u; sc.t_idx = 0u;
            sc.w_seq[0] = w1; sc.w_seq[1] = w2; sc.w_len = 2u;
            sc.t_seq[0] = t;  sc.t_seq[1] = t;  sc.t_len = 2u;
            adc_ring_poll_wrap();
            CHECK(!s_ring_cadence_bad);
        }
        CHECK(s_ring_wrapped);
        // Immediate moving snapshot after 60 odd polls succeeds & encloses true ch5[0] time!
        const uint64_t t_snap = 10000u + 1001u * 60u;
        const uint64_t c_snap = (1001u * 60u + phase_off) / 2u;
        const size_t ws = (size_t)((1000u + c_snap) & (ADC_RING_SAMPLES - 1u));
        mock_adc.fcs = 0u;
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = ws; sc.w_seq[1] = ws; sc.w_seq[2] = (ws + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
        sc.t_seq[0] = t_snap; sc.t_seq[1] = t_snap; sc.t_seq[2] = t_snap + 16u; sc.t_len = 3u;
        CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
        CHECK(!meta.hw_err && meta.valid_samples == 64u);
        // Exact true conversion time of ch5[0] (slot behind ws):
        const size_t gb = ((ws + ADC_RING_SAMPLES - 8u) & ~(size_t)3u) & (ADC_RING_SAMPLES - 1u);
        const size_t lag = ((ws - gb) & (ADC_RING_SAMPLES - 1u)) - 2u;
        const uint64_t true_t = t_snap - (uint64_t)(lag - 1u) * 2u;
        CHECK(meta.t_newest_min_us <= true_t && true_t <= meta.t_newest_max_us);
    }

    // 2. Even poll intervals (10000 + 1000*j us) across ring wrap: succeeds!
    reset_fixture(false, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    for (uint64_t j = 1u; j <= 40u; j++) {
        const uint64_t t = 10000u + 1000u * j;
        const size_t w = (size_t)((1000u + 500u * j) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t; sc.t_seq[1] = t; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(!s_ring_cadence_bad);
    }
    CHECK(s_ring_wrapped);

    // 3. Exact V134-F3 vanishing-deficit counterexample: feed only 500 conversions
    //    every 1001 us (losing 0.5 conv/poll across ring wrap). MUST latch
    //    s_ring_cadence_bad by poll 35 and fail subsequent snapshot with hw_err!
    reset_fixture(false, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    for (uint64_t j = 1u; j <= 35u; j++) {
        const uint64_t t = 10000u + 1001u * j;
        const size_t w = (size_t)((1000u + 500u * j) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t; sc.t_seq[1] = t; sc.t_len = 2u;
        adc_ring_poll_wrap();
    }
    CHECK(s_ring_wrapped && s_ring_cadence_bad);
    {
        const uint64_t t = 10000u + 1001u * 35u;
        const size_t w = (size_t)((1000u + 500u * 35u) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_seq[2] = (w + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
        sc.t_seq[0] = t; sc.t_seq[1] = t; sc.t_seq[2] = t + 16u; sc.t_len = 3u;
        CHECK(!adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
        CHECK(meta.hw_err && meta.valid_samples == 0u);
    }

    // 4. Sustained slightly fast stream (501 conversions every 1001 us across
    //    ring wrap): MUST latch s_ring_cadence_bad by poll 35!
    reset_fixture(false, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    for (uint64_t j = 1u; j <= 35u; j++) {
        const uint64_t t = 10000u + 1001u * j;
        const size_t w = (size_t)((1000u + 501u * j) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t; sc.t_seq[1] = t; sc.t_len = 2u;
        adc_ring_poll_wrap();
    }
    CHECK(s_ring_wrapped && s_ring_cadence_bad);

    // 5. Exact V134-F3 threshold mismatch + strict 16-conversion budget boundary
    //    over a single 10000 us interval (nominal = 5000 conversions):
    //    - 4965 (35 missing): MUST FAIL (hw_err=1)!
    //    - 4983 (17 missing): MUST FAIL (hw_err=1)!
    //    - 4984 (16 missing): MUST SUCCEED and enclose earliest possible time!
    //    - 5016 (16 extra):   MUST SUCCEED!
    //    - 5017 (17 extra):   MUST FAIL (hw_err=1)!
    const struct { size_t convs; bool expect_ok; } budget_cases[] = {
        { 4965u, false },
        { 4983u, false },
        { 4984u, true  },
        { 5016u, true  },
        { 5017u, false },
    };
    for (size_t bi = 0; bi < sizeof(budget_cases) / sizeof(budget_cases[0]); bi++) {
        reset_fixture(true, 1000u);
        ring_cad_seed(10000u, 10000u, 0u, 0u);
        s_ring_last_poll_us = 10000u;
        const size_t w = (1000u + budget_cases[bi].convs) & (ADC_RING_SAMPLES - 1u);
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_seq[2] = (w + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
        sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_seq[2] = 20016u; sc.t_len = 3u;
        const bool ok = adc_armed_snapshot(64u, ch5, ch7, 512u, &meta);
        CHECK(ok == budget_cases[bi].expect_ok);
        CHECK(meta.hw_err == !budget_cases[bi].expect_ok);
    }

    // 6. Sliding-window aging: an admitted 10-sample (20 us) pause at t=11000
    //    remains visible at t=44000 (33 ms later), then ages out cleanly by
    //    t=47000 (36 ms later, > ADC_ARMED_HISTORY_FLUSH_US = 35 ms)!
    reset_fixture(false, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    uint64_t c_acc = 0u;
    for (uint64_t j = 1u; j <= 37u; j++) {
        const uint64_t t = 10000u + 1000u * j;
        c_acc += (j == 1u) ? 490u : 500u; // single 10-sample pause during [10000, 11000]
        const size_t w = (size_t)((1000u + c_acc) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t; sc.t_seq[1] = t; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(!s_ring_cadence_bad);
        if (j == 34u) {
            // 34 ms since t=10000 (still in 35 ms window): pre-pause p=-10000 is active!
            sc.w_idx = 0u; sc.t_idx = 0u;
            sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_seq[2] = (w + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
            sc.t_seq[0] = t; sc.t_seq[1] = t; sc.t_seq[2] = t + 16u; sc.t_len = 3u;
            CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
            CHECK((meta.t_newest_max_us - meta.t_newest_min_us) >= 20u);
        }
    }
    // At j=37 (t=47000, 36 ms after pause ended at 11000): pre-pause entry aged out!
    {
        const uint64_t t = 10000u + 1000u * 37u;
        const size_t w = (size_t)((1000u + c_acc) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_seq[2] = (w + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
        sc.t_seq[0] = t; sc.t_seq[1] = t; sc.t_seq[2] = t + 16u; sc.t_len = 3u;
        CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
        CHECK((meta.t_newest_max_us - meta.t_newest_min_us) <= 6u);
    }
    return true;
}

// V135-F2: Bucketed continuous-time phase-envelope & boundary-anchor retention:
//   1. Exact reviewer control 10000 -> (10002, 1001) -> (20000, 5990) ->
//      44999/45000/45001/45002 (20 missing conversions) MUST ALL fail closed!
//   2. Same exact control WITHOUT the 10002 poll (straddling 10000..20000 gap)
//      MUST ALSO fail closed on all four timestamps!
//   3. Adjacent expiry tick boundary: 10-conv pause completed by (11000, 1490)
//      remains active at t=46000 (35000 us after 11000 -> second 10-conv drop
//      fails), then provably expires at t=46001 (35001 us -> accepted!).
//   4. Rapid (< 1000 us) observations merge phase extrema into the active
//      bucket so NO transient phase excursion is ever dropped.
//   5. Nonuniform service cadence across multiple 16384-sample ring wraps on a
//      healthy 500 ksps clock succeeds cleanly and encloses true ch5[0] time.
//   6. Bucket-table saturation fails closed (never silently overwrites history).
static bool v135_f2_bucketed_phase_envelope_and_boundary_expiry(void) {
    uint16_t ch5[512], ch7[512];
    adc_armed_snap_meta_t meta;

    // 1 & 2. Exact V135-F2 control WITH and WITHOUT the early (10002, 1001) poll!
    const uint64_t snap_times[4] = { 44999u, 45000u, 45001u, 45002u };
    for (int with_early = 0; with_early < 2; with_early++) {
        for (size_t ti = 0; ti < 4u; ti++) {
            const uint64_t ts = snap_times[ti];
            reset_fixture(true, 1000u);
            ring_cad_seed(10000u, 10000u, 0u, 0u);
            s_ring_last_poll_us = 10000u;

            if (with_early) {
                sc.w_idx = 0u; sc.t_idx = 0u;
                sc.w_seq[0] = 1001u; sc.w_seq[1] = 1001u; sc.w_len = 2u;
                sc.t_seq[0] = 10002u; sc.t_seq[1] = 10002u; sc.t_len = 2u;
                adc_ring_poll_wrap();
                CHECK(!s_ring_cadence_bad);
            }

            // Poll at (20000, 5990): 10 missing conversions.
            sc.w_idx = 0u; sc.t_idx = 0u;
            sc.w_seq[0] = 5990u; sc.w_seq[1] = 5990u; sc.w_len = 2u;
            sc.t_seq[0] = 20000u; sc.t_seq[1] = 20000u; sc.t_len = 2u;
            adc_ring_poll_wrap();
            CHECK(!s_ring_cadence_bad);

            // Snapshot at ts with 20 missing conversions total:
            const size_t w = (size_t)((1000u + (ts - 10000u) / 2u - 20u) & (ADC_RING_SAMPLES - 1u));
            sc.w_idx = 0u; sc.t_idx = 0u;
            sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_seq[2] = (w + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
            sc.t_seq[0] = ts; sc.t_seq[1] = ts; sc.t_seq[2] = ts + 16u; sc.t_len = 3u;
            CHECK(!adc_armed_snapshot(32u, ch5, ch7, 512u, &meta));
            CHECK(meta.hw_err && meta.valid_samples == 0u);
        }
    }

    // 3. Adjacent expiry tick boundary: 10-conv pause completed by (11000, 1490),
    //    followed by steady polls at 21000, 31000, 41000.
    //    At t=46000 (dt since 11000 = 35000): pre-pause bucket 10000 STILL active
    //      -> another 10-conv shortfall (20 total) FAILS!
    //    At t=46001 (dt since 11000 = 35001 > 35000): bucket 10000 expired cleanly
    //      -> second 10-conv shortfall (only 10 inside [11001, 46001]) SUCCEEDS!
    for (int step = 0; step < 2; step++) {
        const uint64_t ts = (step == 0) ? 46000u : 46001u;
        const bool expect_ok = (step == 1);
        reset_fixture(true, 1000u);
        ring_cad_seed(10000u, 10000u, 0u, 0u);
        s_ring_last_poll_us = 10000u;

        // First 10-conv loss observed at t=11000
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = 1490u; sc.w_seq[1] = 1490u; sc.w_len = 2u;
        sc.t_seq[0] = 11000u; sc.t_seq[1] = 11000u; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(!s_ring_cadence_bad);

        // Steady polls at 21000, 31000, 41000 (crossing ring wrap)
        const uint64_t steady_t[3] = { 21000u, 31000u, 41000u };
        for (size_t i = 0; i < 3u; i++) {
            const size_t wp = (size_t)((1000u + (steady_t[i] - 10000u) / 2u - 10u) & (ADC_RING_SAMPLES - 1u));
            sc.w_idx = 0u; sc.t_idx = 0u;
            sc.w_seq[0] = wp; sc.w_seq[1] = wp; sc.w_len = 2u;
            sc.t_seq[0] = steady_t[i]; sc.t_seq[1] = steady_t[i]; sc.t_len = 2u;
            adc_ring_poll_wrap();
            CHECK(!s_ring_cadence_bad);
        }
        CHECK(s_ring_wrapped);

        // Snapshot at ts with second 10-conv drop (20 missing relative to 10000, 10 relative to 11000)
        const size_t ws = (size_t)((1000u + (ts - 10000u) / 2u - 20u) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = ws; sc.w_seq[1] = ws; sc.w_seq[2] = (ws + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
        sc.t_seq[0] = ts; sc.t_seq[1] = ts; sc.t_seq[2] = ts + 16u; sc.t_len = 3u;
        const bool ok = adc_armed_snapshot(32u, ch5, ch7, 512u, &meta);
        CHECK(ok == expect_ok && meta.hw_err == !expect_ok);
    }

    // 4. Rapid (< 1000 us) observations with transient phase excursion merged
    //    into bucket 0: seed at 10000 (p=0), rapid poll at 10200 with +10 extra
    //    conversions (p_lo=+20 merged into bucket 0!), poll at 10600 back to p=0,
    //    then poll at 15000 with -10 missing (p_hi=-20 -> total spread 40 > 32):
    //    MUST latch s_ring_cadence_bad because rapid observation at 10200 was NOT dropped!
    reset_fixture(true, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 1110u; sc.w_seq[1] = 1110u; sc.w_len = 2u; // +10 extra at +200 us
    sc.t_seq[0] = 10200u; sc.t_seq[1] = 10200u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_cadence_bad && s_ring_cad_count == 1u);
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 1300u; sc.w_seq[1] = 1300u; sc.w_len = 2u; // back to nominal at +600 us
    sc.t_seq[0] = 10600u; sc.t_seq[1] = 10600u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(!s_ring_cadence_bad && s_ring_cad_count == 1u);
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 3490u; sc.w_seq[1] = 3490u; sc.w_len = 2u; // -10 missing at +5000 us -> 20 conv drop from 10200!
    sc.t_seq[0] = 15000u; sc.t_seq[1] = 15000u; sc.t_len = 2u;
    adc_ring_poll_wrap();
    CHECK(s_ring_cadence_bad);

    // 5. Nonuniform service cadence (mix of 2 us, 13 us, 300 us, 1001 us, 7000 us,
    //    15000 us steps across > 80 ms and multiple 16384-sample ring wraps) on
    //    a healthy 500 ksps clock -> NEVER falsely trips cadence_bad and encloses
    //    true ch5[0] conversion time!
    reset_fixture(false, 1000u);
    ring_cad_seed(10000u, 10000u, 0u, 0u);
    s_ring_last_poll_us = 10000u;
    const uint64_t dt_seq[] = { 2u, 13u, 300u, 1001u, 7u, 999u, 7000u, 15000u, 5u, 12000u, 1003u, 14000u, 50u, 15000u, 10001u, 8000u };
    uint64_t t_cur = 10000u;
    for (size_t i = 0; i < sizeof(dt_seq) / sizeof(dt_seq[0]); i++) {
        t_cur += dt_seq[i];
        const uint64_t c_tot = (t_cur - 10000u) / 2u;
        const size_t wp = (size_t)((1000u + c_tot) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = wp; sc.w_seq[1] = wp; sc.w_len = 2u;
        sc.t_seq[0] = t_cur; sc.t_seq[1] = t_cur; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(!s_ring_cadence_bad);
    }
    CHECK(s_ring_wrapped);
    {
        const uint64_t c_tot = (t_cur - 10000u) / 2u;
        const size_t ws = (size_t)((1000u + c_tot) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = ws; sc.w_seq[1] = ws; sc.w_seq[2] = (ws + 8u) & (ADC_RING_SAMPLES - 1u); sc.w_len = 3u;
        sc.t_seq[0] = t_cur; sc.t_seq[1] = t_cur; sc.t_seq[2] = t_cur + 16u; sc.t_len = 3u;
        CHECK(adc_armed_snapshot(64u, ch5, ch7, 512u, &meta));
        CHECK(!meta.hw_err && meta.valid_samples == 64u);
        const size_t gb = ((ws + ADC_RING_SAMPLES - 8u) & ~(size_t)3u) & (ADC_RING_SAMPLES - 1u);
        const size_t lag = ((ws - gb) & (ADC_RING_SAMPLES - 1u)) - 2u;
        const uint64_t true_t = t_cur - (uint64_t)(lag - 1u) * 2u;
        CHECK(meta.t_newest_min_us <= true_t && true_t <= meta.t_newest_max_us);
    }

    // 6. Bucket-table saturation fails closed (never silently drops unexpired history):
    //    populate 48 un-evictable buckets (each with t_last_b inside window) and
    //    try to open a 49th bucket -> MUST latch s_ring_cadence_bad!
    reset_fixture(true, 1000u);
    s_ring_cad_head = 0u;
    s_ring_cad_count = ADC_CAD_HIST_LEN;
    for (size_t k = 0; k < ADC_CAD_HIST_LEN; k++) {
        s_ring_cad_hist[k].t_first_a = 10000u + k * 1000u;
        s_ring_cad_hist[k].t_last_b  = 57000u; // all still inside 35 ms of t=58000!
        s_ring_cad_hist[k].p_lo_max  = -10001;
        s_ring_cad_hist[k].p_hi_min  = -10000;
        s_ring_cad_hist[k].p_lo_min  = -10001;
        s_ring_cad_hist[k].p_hi_max  = -10000;
    }
    s_ring_last_poll_us = 57000u;
    s_ring_total_samples = 23500u;
    s_ring_prev_w = (1000u + 23500u) & (ADC_RING_SAMPLES - 1u);
    {
        const size_t w = (1000u + 24000u) & (ADC_RING_SAMPLES - 1u);
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = 58000u; sc.t_seq[1] = 58000u; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(s_ring_cadence_bad);
    }
    return true;
}

// V157-N2: Standalone multichannel adc_capture(0x6, 16, 500000) MUST prove
// bounded READY == 1 and empty FIFO via adc_quiesce_sync() BEFORE selecting
// AINSEL/RROBIN so a late conversion cannot rotate ch1/ch2 (2000, 1000 instead
// of 1000, 2000), and stuck READY == 0 refuses cleanly without returning data!
static bool v157_n2_adc_capture_proves_ready_before_rephase(void) {
    // (a) Late in-flight conversion at capture start -> waited out, unrotated 1000, 2000!
    reset_fixture(true, 100u);
    g_v157_n2_inflight_conv = true;
    g_v157_n2_conv_polls    = 2u;
    CHECK(adc_capture(0x6u, 16u, 500000u) == 16u);
    CHECK(!g_v157_n2_phase_shifted && !s_overran);
    CHECK(s_buf[0] == 1000u && s_buf[1] == 2000u);

    // (b) Quiescent control -> 1000, 2000!
    reset_fixture(true, 100u);
    CHECK(adc_capture(0x6u, 16u, 500000u) == 16u);
    CHECK(!g_v157_n2_phase_shifted && !s_overran);
    CHECK(s_buf[0] == 1000u && s_buf[1] == 2000u);

    // (c) Permanently stuck READY == 0 -> refuses cleanly, quarantines, returns 0!
    reset_fixture(true, 100u);
    g_v157_n2_ready_stuck_low = true;
    mock_adc.cs &= ~ADC_CS_READY_BITS;
    CHECK(adc_capture(0x6u, 16u, 500000u) == 0u);
    CHECK(s_overran && s_ring_dma_unsafe && !s_bench_capture);
    return true;
}

static unsigned g_v158_f2_poll_calls;
static bool v158_f2_cancel_poll(void) { g_v158_f2_poll_calls++; return true; }

// V158-F2: adc_capture_triggered() baseline (256 samples in adc_read_avg_safe)
// MUST be time- and iteration-bounded on READY == 0 both at entry AND
// mid-baseline (never spinning forever on SDK adc_read()), leaving *out_base
// untouched and returning ADC_TRIG_ERROR while preserving healthy baseline +
// operator cancellation!
static bool v158_f2_triggered_baseline_bounded_ready(void) {
    // (a) Stuck READY == 0 at entry -> bounded refusal, 0 conversions, base untouched!
    reset_fixture(true, 100u);
    g_v157_n2_ready_stuck_low = true;
    mock_adc.cs &= ~ADC_CS_READY_BITS;
    g_v158_f2_poll_calls = 0u;
    uint16_t base = 0xCAFEu;
    size_t trig = 0u;
    CHECK(adc_capture_triggered(ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f,
                                1000u, v158_f2_cancel_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(base == 0xCAFEu && s_ring_dma_unsafe);
    CHECK(g_v158_f2_conv_count == 0u && g_v158_f2_ready_polls == 4000u);
    CHECK(g_v158_f2_poll_calls == 0u);

    // (b) Stuck READY == 0 mid-baseline (conversion #10 of 256) -> bounded refusal, base untouched!
    reset_fixture(true, 100u);
    g_v158_f2_fail_on_conv = 10u;
    g_v158_f2_poll_calls   = 0u;
    base = 0xCAFEu;
    CHECK(adc_capture_triggered(ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f,
                                1000u, v158_f2_cancel_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(base == 0xCAFEu && s_ring_dma_unsafe);
    CHECK(g_v158_f2_conv_count == 10u && g_v158_f2_ready_polls == 4000u);
    CHECK(g_v158_f2_poll_calls == 0u);

    // (c) Healthy baseline (1234) + operator cancellation -> 256 reads, 1 poll, ADC_TRIG_ABORTED!
    reset_fixture(true, 100u);
    g_v158_f2_result_code = 1234u;
    g_v158_f2_poll_calls  = 0u;
    base = 0u;
    CHECK(adc_capture_triggered(ADC_CH_DETECT, 256u, 500000u, 100u, 0.25f,
                                1000u, v158_f2_cancel_poll, &base, &trig) == ADC_TRIG_ABORTED);
    CHECK(base == 1234u && g_v158_f2_conv_count == 256u && g_v158_f2_poll_calls == 1u);
    CHECK(!s_ring_dma_unsafe);
    return true;
}

// v1.65 WP0.1: O(1) cadence extrema cache in adc_ring_poll_wrap() MUST remain
// bit-identical to a full brute-force scan across merges (< 1 ms), new-bucket
// appends, 35 ms evictions, wrap around ADC_CAD_HIST_LEN, phase excursions,
// and external bucket pokes.
static bool v165_cadence_o1_cache_parity_and_eviction(void) {
    reset_fixture(false, 1000u);
    uint64_t t_base = 10000u;
    ring_cad_seed(t_base, t_base, 0u, 0u);
    s_ring_last_poll_us = t_base;
    s_ring_total_samples = 0u;
    s_ring_prev_w = 1000u;

    // 1. Run 180 polls over 45 ms (250 us step -> 4 merges per bucket, then new
    //    bucket every 1 ms, then continuous evictions past 35 ms + circular wrap).
    //    Inject small deterministic jitter in [-4, +4] samples (<= 8 us << 32 us).
    uint64_t t_cur = t_base;
    for (int step = 1; step <= 180; step++) {
        t_cur += 250u;
        const int64_t jitter = ((step % 5) - 2) * 2; // -4..+4 samples
        const uint64_t c_ideal = (t_cur - t_base) / 2u;
        const uint64_t c_tot = (uint64_t)((int64_t)c_ideal + jitter);
        const size_t w = (size_t)((1000u + c_tot) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t_cur; sc.t_seq[1] = t_cur; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(!s_ring_cadence_bad);
        CHECK(s_ring_cad_count >= 1u && s_ring_cad_count <= ADC_CAD_HIST_LEN);

        // Brute-force extrema over all active buckets MUST match O(1) cache!
        int64_t bf_lo_max = s_ring_cad_hist[s_ring_cad_head].p_lo_max;
        int64_t bf_hi_min = s_ring_cad_hist[s_ring_cad_head].p_hi_min;
        for (size_t k = 1u; k < s_ring_cad_count; k++) {
            const adc_cad_entry_t *e = &s_ring_cad_hist[(s_ring_cad_head + k) % ADC_CAD_HIST_LEN];
            if (e->p_lo_max > bf_lo_max) bf_lo_max = e->p_lo_max;
            if (e->p_hi_min < bf_hi_min) bf_hi_min = e->p_hi_min;
        }
        CHECK(s_ring_cad_p_lo_max == bf_lo_max);
        CHECK(s_ring_cad_p_hi_min == bf_hi_min);
        CHECK(s_ring_cad_cache_gen == s_ring_gen);
        CHECK(s_ring_cad_cache_head == s_ring_cad_head);
        CHECK(s_ring_cad_cache_count == s_ring_cad_count);
    }
    CHECK(s_ring_cad_head > 0u); // proved evictions actually ran

    // 2. Eviction retires an old outlier bucket: push a +12 sample (+24 us) early
    //    shift (still legal <= 32 us), advance 37 ms at nominal 0 shift so that
    //    bucket evicts, then step -12 samples (-24 us -> 48 us total span vs
    //    evicted bucket, ONLY 24 us vs surviving window) -> MUST stay clean!
    reset_fixture(false, 1000u);
    t_base = 10000u;
    ring_cad_seed(t_base, t_base, 12u, 12u); // +24 us early phase
    s_ring_last_poll_us = t_base;
    s_ring_total_samples = 12u;
    s_ring_prev_w = 1012u;
    t_cur = t_base;
    for (int ms = 1; ms <= 38; ms++) {
        t_cur += 1000u;
        const uint64_t c_tot = (t_cur - t_base) / 2u; // back to nominal 0 phase
        const size_t w = (size_t)((1000u + c_tot) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t_cur; sc.t_seq[1] = t_cur; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(!s_ring_cadence_bad);
    }
    // Now step to -12 samples (-24 us vs nominal): would fail if old +24 us
    // bucket was still stuck in the cache, MUST pass because eviction recomputed!
    t_cur += 1000u;
    {
        const uint64_t c_tot = (t_cur - t_base) / 2u - 12u;
        const size_t w = (size_t)((1000u + c_tot) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t_cur; sc.t_seq[1] = t_cur; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(!s_ring_cadence_bad);
    }

    // 3. Exceeding 32 us deficit (17 samples = 34 us) MUST still latch cadence_bad!
    t_cur += 1000u;
    {
        const uint64_t c_tot = (t_cur - t_base) / 2u - 17u;
        const size_t w = (size_t)((1000u + c_tot) & (ADC_RING_SAMPLES - 1u));
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t_cur; sc.t_seq[1] = t_cur; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(s_ring_cadence_bad);
    }

    // 4. External bucket poke (changing s_ring_cad_count without seed) invalidates
    //    the cache and still catches an excursion against the poked bucket!
    reset_fixture(false, 1000u);
    t_base = 10000u;
    ring_cad_seed(t_base, t_base, 0u, 0u);
    s_ring_cad_hist[1].t_first_a = t_base + 1000u;
    s_ring_cad_hist[1].t_last_b  = t_base + 1000u;
    s_ring_cad_hist[1].p_lo_max  = -9960; // +40 us higher than nominal (-10000)
    s_ring_cad_hist[1].p_hi_min  = -9960;
    s_ring_cad_hist[1].p_lo_min  = -9960;
    s_ring_cad_hist[1].p_hi_max  = -9960;
    s_ring_cad_count = 2u; // deliberately desyncs cache_count (1) != count (2)
    s_ring_last_poll_us = t_base + 1000u;
    s_ring_total_samples = 500u;
    s_ring_prev_w = 1500u;
    {
        const size_t w = 1750u;
        sc.w_idx = 0u; sc.t_idx = 0u;
        sc.w_seq[0] = w; sc.w_seq[1] = w; sc.w_len = 2u;
        sc.t_seq[0] = t_base + 1500u; sc.t_seq[1] = t_base + 1500u; sc.t_len = 2u;
        adc_ring_poll_wrap();
        CHECK(s_ring_cadence_bad);
        CHECK(s_ring_cad_p_lo_max == -9960);
    }
    return true;
}

static bool enter_healthy_pi_running(uint16_t code_5v) {
    reset_fixture(false, 0u);
    s_mode = ADC_MODE_OFF;
    s_ring_on = false;
    s_5vin_scale = 1.0f;
    sc.direct_adc_code = code_5v;
    adc_engine_set_mode(ADC_MODE_IDLE);
    CHECK(!s_ring_dma_unsafe && s_ring_on && s_mode == ADC_MODE_IDLE && s_ring_nch == 4u);
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = ((i & 3u) == 0u) ? code_5v : 100u;
    }
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 16u;
    telemetry_init(NULL, TELE_BOOT_POWER_ON);
    power_fsm_init();
    pf_pins[PIN_PI_3V3_SENSE] = true;
    pf_pins[PIN_RPI5_ON]      = true;
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    pf_clock_ms += RAIL_SETTLE_MS;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_PI_BOOTING);
    pf_clock_ms += 10u;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_RUNNING && power_pi_present() && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(fault_current() == FAULT_NONE);
    return true;
}

static uint16_t v165_r2_drop_code = 0u;
static bool v165_r2_poll_drop_on_first(void) {
    v128_poll_calls++;
    if (v165_r2_drop_code != 0u) {
        for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
            if ((i & 3u) == 0u) s_ring[i] = v165_r2_drop_code;
        }
        sc.direct_adc_code = v165_r2_drop_code;
        v165_r2_drop_code = 0u;
    }
    pf_clock_ms += V5_MONITOR_INTERVAL_MS;
    power_fsm_step();
    return false;
}

// v1.65 r3 (r2 F1): While the switched +5V rail is latched, supply-blind bench
// captures MUST NOT suspend sustained +5V_IN supervision across long trigger
// waits (e.g., 30 s default mic capture), long blocking acquisitions (22.4 s),
// integer-overflowed timeouts, or back-to-back short captures! Full long
// captures stay available when unlatched (PS_STANDBY).
static bool v165_r2_f1_latched_captures_bounded_and_anti_starve(void) {
    const uint16_t code_519 = 3220u; // ~5.19 V
    const uint16_t code_465 = 2885u; // ~4.65 V (< V5_MIN_SUSTAINED 4.90 V)
    uint16_t base = 0u;
    size_t   trig = 0u;
    float    v    = 0.0f;

    // (a) Exact r2 F1 Case 2 in PS_RUNNING (Pi present): quiet 30 s triggered mic
    //     capture, 1 s triggered capture, UINT32_MAX overflow probe, 22.4 s block
    //     capture, and 201 ms block capture MUST ALL be refused with 0 DMA starts
    //     and undisturbed IDLE ring; dropping +5V_IN to 4.65 V cuts the latch!
    CHECK(enter_healthy_pi_running(code_519));
    sc.capture_dma_starts = 0u;
    base = 0xBEEFu;
    CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_MAX_SAMPLES, 500000u,
                                80u, 0.25f, 30000u, v128_trig_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_MAX_SAMPLES, 500000u,
                                80u, 0.25f, 1000u, v128_trig_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(adc_capture_triggered(ADC_CH_MIC, 256u, 500000u,
                                80u, 0.25f, UINT32_MAX, v128_trig_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(adc_capture(1u << ADC_CH_DETECT, ADC_CAPTURE_MAX_SAMPLES, 733u) == 0u);
    CHECK(adc_capture(1u << ADC_CH_DETECT, 2010u, 10000u) == 0u); // 201 ms > 200 ms cap
    CHECK(sc.capture_dma_starts == 0u && base == 0xBEEFu);
    CHECK(s_mode == ADC_MODE_IDLE && s_ring_on && !s_bench_capture);

    // Drop +5V_IN to 4.65 V -> uninterrupted IDLE ring cuts latch on 6th tick (500 ms debounce).
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        if ((i & 3u) == 0u) s_ring[i] = code_465;
    }
    for (unsigned step = 1u; step <= 5u; step++) {
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
        CHECK(pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_NONE);
    }
    pf_clock_ms += V5_MONITOR_INTERVAL_MS;
    power_fsm_step();
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_SUPPLY_LOST);

    // (b) Steady-good 5.19 V control in PS_RUNNING: bounded captures <= 200 ms
    //     (including exact 200 ms boundary) succeed and keep latch UP with FAULT_NONE.
    CHECK(enter_healthy_pi_running(code_519));
    CHECK(adc_capture(1u << ADC_CH_DETECT, 4096u, 500000u) == 4096u); // 8.2 ms
    CHECK(adc_capture(1u << ADC_CH_DETECT, 2000u, 10000u) == 2000u);  // 200 ms exact
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = false;
    CHECK(adc_capture_triggered(ADC_CH_MIC, 256u, 500000u, 80u, 0.25f, 150u,
                                v128_trig_poll, &base, &trig) == ADC_TRIG_TIMEOUT);
    CHECK(power_fsm_state() == PS_RUNNING && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(fault_current() == FAULT_NONE && s_mode == ADC_MODE_IDLE && s_ring_on);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH && v > 5.10f);

    // (c) Back-to-back short-capture starvation test in PS_RUNNING:
    //     Supply drops to 4.65 V DURING Capture #1 (150 ms). Caller immediately
    //     hammers repeated short triggered and block captures while power_fsm
    //     ticks every 100 ms: every post-drop capture MUST be refused and the
    //     latch MUST open on FAULT_SUPPLY_LOST!
    CHECK(enter_healthy_pi_running(code_519));
    v128_poll_calls = 0u;
    v165_r2_drop_code = code_465;
    CHECK(adc_capture_triggered(ADC_CH_MIC, 256u, 500000u, 80u, 0.25f, 150u,
                                v165_r2_poll_drop_on_first, &base, &trig) == ADC_TRIG_TIMEOUT);
    sc.capture_dma_starts = 0u;
    for (unsigned step = 0u; step < 8u && pf_pins[PIN_LATCH_CONTROL]; step++) {
        CHECK(adc_capture_triggered(ADC_CH_MIC, 256u, 500000u, 80u, 0.25f, 150u,
                                    v128_trig_poll, &base, &trig) == ADC_TRIG_ERROR);
        CHECK(adc_capture(1u << ADC_CH_DETECT, 4096u, 500000u) == 0u);
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
    }
    CHECK(sc.capture_dma_starts == 0u);
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && fault_current() == FAULT_SUPPLY_LOST);

    // (d) PS_BENCH_RUNNING (no Pi, latched) also refuses > 200 ms captures,
    //     PS_POWERING_ON refuses all captures during soft-start, and PS_STANDBY
    //     (unlatched) preserves full 22.4 s block and 30 s triggered captures!
    CHECK(enter_healthy_bench_running());
    CHECK(adc_capture_triggered(ADC_CH_DETECT, ADC_CAPTURE_MAX_SAMPLES, 500000u,
                                80u, 0.25f, 30000u, v128_trig_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(adc_capture(1u << ADC_CH_DETECT, ADC_CAPTURE_MAX_SAMPLES, 733u) == 0u);
    power_request_force_off();
    power_fsm_step();
    CHECK(power_fsm_state() == PS_STANDBY && !pf_pins[PIN_LATCH_CONTROL]);
    // Full 22.4 s block capture and 2,000 ms triggered capture succeed when unlatched!
    CHECK(adc_capture(1u << ADC_CH_DETECT, ADC_CAPTURE_MAX_SAMPLES, 733u) == ADC_CAPTURE_MAX_SAMPLES);
    v128_poll_calls = v128_not_sampled_seen = v128_stalled_seen = 0u;
    v128_inject_unsafe_in_poll = false;
    CHECK(adc_capture_triggered(ADC_CH_MIC, 256u, 500000u, 80u, 0.25f, 2000u,
                                v128_trig_poll, &base, &trig) == ADC_TRIG_TIMEOUT);
    CHECK(v128_poll_calls == 21u);
    // During PS_POWERING_ON (latch closed, settling), even short capture is refused.
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(adc_capture(1u << ADC_CH_DETECT, 64u, 500000u) == 0u);
    return true;
}

static uint64_t r3_trigger_at_us;
static bool r3_capture_tick(void) {
    sc.sim_clock_us += 20u;  // 10 samples at 500 ksps
    pf_clock_ms = (uint32_t)(sc.sim_clock_us / 1000u);
    uint32_t written = 0x0FFFFFFFu - mock_dma.ch[s_dma_chan].transfer_count;
    for (unsigned i = 0; i < 10u; i++)
        s_buf[(written + i) % ADC_CAPTURE_MAX_SAMPLES] = sc.sim_clock_us >= r3_trigger_at_us ? 1500u : 1234u;
    mock_dma.ch[s_dma_chan].transfer_count -= 10u;
    return false;
}

static bool v165_r3_capture_deadlines_and_off_mode(void) {
    CHECK(adc_capture_duration_ms(0u, 10000u) == UINT32_MAX);
    CHECK(adc_capture_duration_ms(10u, 0u) == UINT32_MAX);
    CHECK(adc_capture_duration_ms(1u, ADC_RATE_MAX_HZ + 1u) == UINT32_MAX);
    CHECK(adc_capture_duration_ms(SIZE_MAX, 500000u) == 33u);
    CHECK(adc_capture_duration_ms(2000u, 10000u) == ADC_LATCHED_CAPTURE_MAX_MS);
    // Nearest-Hz display says 745; the hardware divider puts 149 samples just over 200 ms.
    CHECK(adc_capture_duration_ms(149u, 745u) == 201u);
    CHECK(enter_healthy_pi_running(3220u));
    CHECK(!adc_capture(1u << ADC_CH_MIC, 149u, 745u) && sc.capture_dma_starts == 0u);

    for (unsigned fail_stop = 0u; fail_stop < 2u; fail_stop++) {
        CHECK(enter_healthy_pi_running(3220u));
        sc.use_sim_clock = true;
        sc.finite_busy_ms = 2000u;  // stuck DREQ; safety net also bounds a broken test
        sc.dma_stop_fails_capture_only = fail_stop != 0u;
        const uint64_t t0 = sc.sim_clock_us;
        CHECK(adc_capture(1u << ADC_CH_MIC, 2000u, 10000u) == 0u);
        CHECK(sc.capture_dma_starts == 1u && sc.sim_clock_us - t0 == 200000u);
        CHECK(!s_bench_capture && s_overran && s_buf_count == 0u && !sc.dma_overlap_seen);
        CHECK(s_capture_dma_unsafe == (fail_stop != 0u));
        CHECK(fail_stop ? !s_ring_on : (s_ring_on && s_mode == ADC_MODE_IDLE));
        // After a clean stop the restored ch1 sees USB voltage; an unsafe stop
        // stays quarantined. Either way the real monitor opens the latch.
        for (size_t i = 0u; i < ADC_RING_SAMPLES; i += 4u) s_ring[i] = 2885u;
        for (unsigned k = 0; k < 8u && pf_pins[PIN_LATCH_CONTROL]; k++) {
            pf_clock_ms += V5_MONITOR_INTERVAL_MS;
            power_fsm_step();
        }
        CHECK(!pf_pins[PIN_LATCH_CONTROL]);
    }

    // Each admitted request budgets 199 ms wait + 1 ms capture. Include the
    // real 256-conversion baseline and post-trigger samples in wall time too.
    for (unsigned late = 0u; late < 2u; late++) {
        CHECK(enter_healthy_pi_running(3220u));
        sc.use_sim_clock = true;
        const uint64_t t0 = (uint64_t)pf_clock_ms * 1000u + 600u;
        sc.sim_clock_us = t0;
        r3_trigger_at_us = t0 + (late ? 199500u : 198000u);
        uint16_t base = 0u;
        size_t trig = SIZE_MAX;
        adc_trig_result_t r = adc_capture_triggered(ADC_CH_MIC, 500u, 500000u, 80u, 0.25f,
                                                    199u, r3_capture_tick, &base, &trig);
        CHECK(base == 1234u && sc.capture_dma_starts == 1u && g_v158_f2_conv_count == 256u);
        CHECK(late ? (r == ADC_TRIG_TIMEOUT && trig == SIZE_MAX) : (r == ADC_TRIG_OK && trig == 125u));
        CHECK(sc.sim_clock_us - t0 <= 200020u && s_ring_on && s_mode == ADC_MODE_IDLE);
    }

    // Direct OFF-mode adc_5vin_read() mid-read READY failure must return STALLED
    // on the failing call itself (never FRESH) and latch s_ring_dma_unsafe.
    CHECK(enter_healthy_pi_running(3220u));
    adc_engine_set_mode(ADC_MODE_OFF);
    sc.direct_adc_reads = 0u;
    g_v158_f2_conv_count = 0u;
    g_v158_f2_fail_on_conv = 10u;
    float v = 0.0f;
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);
    CHECK(sc.direct_adc_reads == 9u && s_ring_dma_unsafe);

    CHECK(enter_healthy_pi_running(3220u));
    adc_engine_set_mode(ADC_MODE_OFF);
    sc.direct_adc_reads = 0u;
    g_v158_f2_conv_count = 0u;
    g_v158_f2_fail_on_conv = 10u;  // mid-entry OFF read: no FRESH result or capture DMA
    CHECK(!adc_capture(1u << ADC_CH_MIC, 256u, 500000u));
    CHECK(sc.capture_dma_starts == 0u && sc.direct_adc_reads == 9u && s_ring_dma_unsafe);
    CHECK(adc_5vin_read(&v) == ADC_5VIN_STALLED);
    return true;
}

// W1-2: USB-only raw code 2833 cannot clear V5_MIN_FOR_LATCH (5.05 V) under ANY
// accepted adc_set_5vin_scale() trim; out-of-envelope trims (e.g. 1.14, 0.55, NaN)
// are rejected, while Board 5's real trim (1.0688) works on a 5.20 V supply.
static bool w1_2_usb_only_refusal_vs_adc5vcal_scale(void) {
    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_IDLE);
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 64u;
    sc.ring_auto_w       = 100u;
    telemetry_test_power_on();
    telemetry_init(NULL, TELE_BOOT_POWER_ON);
    power_fsm_init();
    CHECK(power_fsm_state() == PS_STANDBY);

    // Out-of-envelope trims MUST be rejected cleanly.
    CHECK(adc_set_5vin_scale(1.0688f));
    CHECK(fabsf(adc_get_5vin_scale() - 1.0688f) < 1e-6f);
    CHECK(!adc_set_5vin_scale(1.14f));
    CHECK(!adc_set_5vin_scale(1.10f));
    CHECK(!adc_set_5vin_scale(0.55f));
    CHECK(!adc_set_5vin_scale(0.94f));
    CHECK(!adc_set_5vin_scale(NAN));
    CHECK(fabsf(adc_get_5vin_scale() - 1.0688f) < 1e-6f);

    // USB-only raw code 2833 MUST fail latch check under BOTH Board 5's 1.0688
    // AND the maximum accepted trim V5IN_SCALE_MAX (1.095f)!
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = ((i & 3u) == 0u) ? 2833u : 100u;
    }
    const float trims[2] = { 1.0688f, V5IN_SCALE_MAX };
    for (int t = 0; t < 2; t++) {
        CHECK(adc_set_5vin_scale(trims[t]));
        float v = 0.0f;
        CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH);
        CHECK(v < V5_MIN_FOR_LATCH);
        pf_fault = FAULT_NONE;
        power_fsm_init();
        CHECK(power_request_on());
        power_fsm_step();
        CHECK(power_fsm_state() == PS_FAULT && pf_fault == FAULT_USB_POWER_ONLY);
        CHECK(!pf_pins[PIN_LATCH_CONTROL]);
    }

    // Real 5.20 V supply (raw code 3018) with Board 5's trim 1.0688 latches cleanly!
    CHECK(adc_set_5vin_scale(1.0688f));
    for (size_t i = 0; i < ADC_RING_SAMPLES; i++) {
        s_ring[i] = ((i & 3u) == 0u) ? 3018u : 100u;
    }
    pf_fault = FAULT_NONE;
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(pf_fault == FAULT_NONE);

    // Pull J1 AFTER a good latch. At maximum legal trim raw 2833 is displayed
    // as ~5.00 V: it must neither admit a blind capture nor sustain the latch.
    pf_clock_ms += RAIL_SETTLE_MS;
    power_fsm_step();
    pf_clock_ms += PI_DETECT_WINDOW_MS;
    power_fsm_step();
    CHECK(power_fsm_state() == PS_BENCH_RUNNING);
    CHECK(adc_set_5vin_scale(V5IN_SCALE_MAX));
    CHECK(adc_capture_latched_admit(1u)); // real supply is still admitted
    for (size_t i = 0u; i < ADC_RING_SAMPLES; i += 4u) s_ring[i] = 2833u;
    float displayed = 0.0f;
    CHECK(adc_5vin_read(&displayed) == ADC_5VIN_FRESH && displayed > V5_MIN_SUSTAINED);
    for (uint32_t t = 0u; t < V5_LOW_DEBOUNCE_MS; t += V5_MONITOR_INTERVAL_MS) {
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
        CHECK(pf_pins[PIN_LATCH_CONTROL]);
    }
    CHECK(!adc_capture_latched_admit(1u));
    pf_clock_ms += V5_MONITOR_INTERVAL_MS;
    power_fsm_step();
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && pf_fault == FAULT_SUPPLY_LOST);
    return true;
}

static bool w1_15_trig_wrap_poll(void) {
    // Advance written past trig + post cleanly so loop hits ADC_TRIG_OK,
    // while sc.trig_extra_on_stop simulates DMA wrapping over [trig-pre, ...) before stop!
    uint32_t written = 0x0FFFFFFFu - mock_dma.ch[s_dma_chan].transfer_count;
    const uint32_t step = 4096u;
    for (uint32_t k = 0; k < step; k++) {
        uint32_t idx = written + k;
        s_buf[idx % ADC_CAPTURE_MAX_SAMPLES] = (idx == 4096u) ? 1600u : 1234u;
    }
    mock_dma.ch[s_dma_chan].transfer_count -= step;
    sc.sim_clock_us += 2000u;
    pf_clock_ms += 2u;
    return false;
}

// W1-15: adc_capture() requires clean DMA stop + no bus error + transfer_count == 0;
// adc_capture_triggered() rejects timeouts exceeding COUNT0 and rejects wrap
// overwrite of [trig-pre, trig+post) proven from final retired count.
static bool w1_15_capture_integrity_and_count0_wrap(void) {
    // 1. Plain adc_capture() with DMA bus error -> returns 0 (never full n_samples).
    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_IDLE);
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 64u;
    sc.ring_auto_w       = 100u;
    power_fsm_init();
    sc.capture_err_on_stop = DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(s_overran && pf_fault == FAULT_ADC_OVERRUN);

    // 2. Plain adc_capture() with nonzero remaining transfer_count -> returns 0
    //    even though CHAN_ABORT zeroes post-abort transfer_count to 0!
    sc.capture_err_on_stop = 0u;
    sc.finite_leave_rem    = 17u;
    pf_fault               = FAULT_NONE;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
    CHECK(mock_dma.ch[s_dma_chan].transfer_count == 0u);
    CHECK(s_overran && pf_fault == FAULT_ADC_OVERRUN);
    sc.finite_leave_rem    = 0u;

    // 3. Triggered capture timeout exceeding COUNT0 (536.87 s at 500 ksps) ->
    //    refused upfront with 0 DMA starts!
    sc.capture_dma_starts = 0u;
    uint16_t base = 0u;
    size_t trig = 0u;
    CHECK(adc_capture_triggered(ADC_CH_MIC, 256u, 500000u, 100u, 0.25f,
                                600000u, w1_15_trig_wrap_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(sc.capture_dma_starts == 0u);

    // 4. Triggered capture wrap overwrite before DMA stop: n_samples == CAP
    //    (16384), pre = 4096, post = 12288, trig = 4096. Extra 10 samples during
    //    stop makes written_final - (trig - pre) == 16394 > CAP -> MUST fail
    //    with ADC_TRIG_ERROR + FAULT_ADC_OVERRUN!
    pf_fault = FAULT_NONE;
    sc.direct_adc_code = 1234u;
    sc.trig_extra_on_stop = 10u;
    CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_MAX_SAMPLES, 500000u, 100u, 0.25f,
                                2000u, w1_15_trig_wrap_poll, &base, &trig) == ADC_TRIG_ERROR);
    CHECK(s_overran && pf_fault == FAULT_ADC_OVERRUN);

    // Control: zero wrap overwrite (n_samples = 8192, headroom 8192 >= 10) succeeds!
    pf_fault = FAULT_NONE;
    sc.trig_extra_on_stop = 10u;
    CHECK(adc_capture_triggered(ADC_CH_MIC, 8192u, 500000u, 100u, 0.25f,
                                2000u, w1_15_trig_wrap_poll, &base, &trig) == ADC_TRIG_OK);
    CHECK(!s_overran && pf_fault == FAULT_NONE);
    return true;
}

static uint32_t g_v177_err_idx = UINT32_MAX;
static bool     g_v177_poison_headroom = false;

static uint16_t v177_expected_sample(uint32_t idx) {
    if (idx == 12288u) return 1600u; // trigger point: |1600 - 1234| = 366 >= 100
    // Distinct 12-bit pattern with |v - 1234| <= 34 < 100 threshold.
    return (uint16_t)(1200u + (idx & 0x3Fu));
}

static bool v177_fw1_trig_poll(void) {
    // Advances 256 samples per poll so written hits trig + post = 12288 + 11520 = 23808
    // cleanly (93 polls). Window [8448, 23808) wraps across the 16384-sample ring boundary,
    // leaving unused headroom slots [7424, 8448) in s_buf[].
    const uint32_t written = 0x0FFFFFFFu - mock_dma.ch[s_dma_chan].transfer_count;
    const uint32_t step = 256u;
    for (uint32_t k = 0u; k < step; k++) {
        const uint32_t idx = written + k;
        uint16_t v = v177_expected_sample(idx);
        if (idx == g_v177_err_idx) v |= 0x8000u;
        s_buf[idx % ADC_CAPTURE_MAX_SAMPLES] = v;
    }
    mock_dma.ch[s_dma_chan].transfer_count -= step;
    if (g_v177_poison_headroom && written + step == 23808u) {
        // Simulate stale / post-window 0x8000 conversion-error bits in unused headroom slots.
        for (uint32_t slot = 7424u; slot < 8448u; slot++) {
            s_buf[slot] = (uint16_t)(0x8000u | 0x0555u);
        }
    }
    sc.sim_clock_us += 200u;
    pf_clock_ms += 1u;
    return false;
}

// 1.77 FW-1: ADC_CAPTURE_TRIG_MAX_SAMPLES (15360) tolerates up to 1024 extra retired
// DMA samples during stop with exact pre/post sample recovery across ring wrap and
// ignores 0x8000 conversion-error bits in unused headroom slots, while still catching
// 0x8000 inside [trig - pre, trig + post) and still failing W1-15 at > 1024 extra samples.
static bool v177_fw1_trig_headroom_and_window_scan(void) {
    _Static_assert(ADC_CAPTURE_TRIG_HEADROOM == 1024u, "triggered stopping headroom must be 1024");
    _Static_assert(ADC_CAPTURE_TRIG_MAX_SAMPLES == 15360u, "triggered capture max samples must be 15360");

    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_IDLE);
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 64u;
    sc.ring_auto_w       = 100u;
    power_fsm_init();
    sc.direct_adc_code   = 1234u;

    uint16_t base = 0u;
    size_t   trig = 0u;

    // 1. Post-stop overrun within headroom (10 and exact boundary 1024 extra samples),
    //    with 0x8000 bits planted in every unused headroom slot -> MUST PASS cleanly!
    const uint32_t ok_extras[2] = { 10u, ADC_CAPTURE_TRIG_HEADROOM };
    for (size_t ei = 0u; ei < 2u; ei++) {
        pf_fault = FAULT_NONE;
        g_v177_err_idx = UINT32_MAX;
        g_v177_poison_headroom = true;
        sc.trig_extra_on_stop = ok_extras[ei];
        CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_TRIG_MAX_SAMPLES, 500000u,
                                    100u, 0.25f, 2000u, v177_fw1_trig_poll, &base, &trig)
              == ADC_TRIG_OK);
        CHECK(!s_overran && pf_fault == FAULT_NONE);
        CHECK(base == 1234u && trig == 3840u && s_trig_off == 3840u);
        CHECK(s_buf_count == ADC_CAPTURE_TRIG_MAX_SAMPLES);
        CHECK(s_buf_start == 8448u);
        for (size_t i = 0u; i < ADC_CAPTURE_TRIG_MAX_SAMPLES; i++) {
            const uint16_t got = s_buf[(s_buf_start + i) % ADC_CAPTURE_MAX_SAMPLES];
            const uint16_t exp = v177_expected_sample(8448u + (uint32_t)i);
            CHECK(got == exp);
        }
    }

    // 2. 0x8000 conversion-error bit INSIDE captured [trig - pre, trig + post) at both
    //    endpoints (first slot 8448 and last slot 23807) MUST still set s_overran + fault
    //    and mask bit 15 off in s_buf!
    const uint32_t in_win_errs[2] = { 8448u, 23807u };
    for (size_t ei = 0u; ei < 2u; ei++) {
        pf_fault = FAULT_NONE;
        g_v177_err_idx = in_win_errs[ei];
        g_v177_poison_headroom = false;
        sc.trig_extra_on_stop = 16u;
        CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_TRIG_MAX_SAMPLES, 500000u,
                                    100u, 0.25f, 2000u, v177_fw1_trig_poll, &base, &trig)
              == ADC_TRIG_OK);
        CHECK(s_overran && pf_fault == FAULT_ADC_OVERRUN);
        for (size_t i = 0u; i < ADC_CAPTURE_TRIG_MAX_SAMPLES; i++) {
            const uint16_t got = s_buf[(s_buf_start + i) % ADC_CAPTURE_MAX_SAMPLES];
            CHECK((got & 0x8000u) == 0u);
            CHECK(got == v177_expected_sample(8448u + (uint32_t)i));
        }
    }

    // 3. Exceeding headroom by 1 sample (1025 > 1024) wraps into [trig - pre, trig + post)
    //    and MUST still fail W1-15 with ADC_TRIG_ERROR + FAULT_ADC_OVERRUN!
    pf_fault = FAULT_NONE;
    g_v177_err_idx = UINT32_MAX;
    g_v177_poison_headroom = false;
    sc.trig_extra_on_stop = ADC_CAPTURE_TRIG_HEADROOM + 1u;
    CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_TRIG_MAX_SAMPLES, 500000u,
                                100u, 0.25f, 2000u, v177_fw1_trig_poll, &base, &trig)
          == ADC_TRIG_ERROR);
    CHECK(s_overran && pf_fault == FAULT_ADC_OVERRUN);
    sc.trig_extra_on_stop = 0u;
    return true;
}

// F2: Recorded Board 1 USB-only raw code 2851 (4.885 V @ 1.0630) at accepted
// Board 4 trim (1.0781) and max legal trim (1.085), PLUS alternating boundary
// codes (2833/2834, 2851/2852, 2875/2876, 2875/2891) across 2 s MUST neither
// cold-latch, sustain the latch, nor admit blind capture; true external supplies
// with Board 5 (1.0688) and Board 4 (1.0781) trims MUST continue to work.
static bool f2_usb_2851_and_alternating_boundary_veto(void) {
    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_IDLE);
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 64u;
    sc.ring_auto_w       = 100u;
    telemetry_test_power_on();
    telemetry_init(NULL, TELE_BOOT_POWER_ON);

    // 1. Scale envelope rejects 1.086 (above tightened 1.085 max) and accepts 1.0781 & 1.0688.
    CHECK(adc_set_5vin_scale(1.0781f));
    CHECK(adc_set_5vin_scale(V5IN_SCALE_MAX));
    CHECK(!adc_set_5vin_scale(1.090f));
    CHECK(!adc_set_5vin_scale(1.095f));

    // 2. Cold latch refuses recorded USB-only raw 2851 and V5IN_USB_RAW_MAX (2875)
    //    under BOTH Board 4 trim (1.0781) and V5IN_SCALE_MAX (1.085)!
    const uint16_t usb_codes[2] = { 2851u, V5IN_USB_RAW_MAX };
    const float    trims[2]     = { 1.0781f, V5IN_SCALE_MAX };
    for (int ci = 0; ci < 2; ci++) {
        for (int ti = 0; ti < 2; ti++) {
            CHECK(adc_set_5vin_scale(trims[ti]));
            for (size_t i = 0u; i < ADC_RING_SAMPLES; i++) {
                s_ring[i] = ((i & 3u) == 0u) ? usb_codes[ci] : 100u;
            }
            pf_fault = FAULT_NONE;
            power_fsm_init();
            CHECK(power_request_on());
            power_fsm_step();
            CHECK(power_fsm_state() == PS_FAULT && pf_fault == FAULT_USB_POWER_ONLY);
            CHECK(!pf_pins[PIN_LATCH_CONTROL]);
        }
    }

    // 3. Sustained supply drop to recorded USB-only raw 2851 at accepted Board 4
    //    trim (1.0781 -> displays ~4.954 V > 4.90 V) MUST refuse blind capture
    //    AND drop the latch cleanly within 500 ms (NOT hold BENCH_RUNNING for 2 s)!
    CHECK(adc_set_5vin_scale(1.0781f));
    for (size_t i = 0u; i < ADC_RING_SAMPLES; i++) s_ring[i] = ((i & 3u) == 0u) ? 2996u : 100u;
    pf_fault = FAULT_NONE;
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    pf_clock_ms += RAIL_SETTLE_MS; power_fsm_step();
    pf_clock_ms += PI_DETECT_WINDOW_MS; power_fsm_step();
    CHECK(power_fsm_state() == PS_BENCH_RUNNING && pf_pins[PIN_LATCH_CONTROL]);
    CHECK(adc_capture_latched_admit(1u)); // real Board 4 5.206 V external supply admitted!

    for (size_t i = 0u; i < ADC_RING_SAMPLES; i += 4u) s_ring[i] = 2851u;
    float displayed = 0.0f;
    CHECK(adc_5vin_read(&displayed) == ADC_5VIN_FRESH && displayed > V5_MIN_SUSTAINED);
    CHECK(!adc_capture_latched_admit(1u)); // blind capture REFUSED!
    for (uint32_t elapsed = 0u; elapsed < 2000u && pf_pins[PIN_LATCH_CONTROL]; elapsed += V5_MONITOR_INTERVAL_MS) {
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
    }
    CHECK(!pf_pins[PIN_LATCH_CONTROL] && pf_fault == FAULT_SUPPLY_LOST);

    // 4. Alternating boundary codes across 2 s at max legal trim (1.085):
    //    (a) 2833/2834, (b) 2851/2852, (c) 2875/2876, (d) 2875/2891 -> ALL drop latch!
    const uint16_t pairs[4][2] = {
        { 2833u, 2834u },
        { 2851u, 2852u },
        { V5IN_USB_RAW_MAX, (uint16_t)(V5IN_USB_RAW_MAX + 1u) },
        { V5IN_USB_RAW_MAX, (uint16_t)(V5IN_USB_RAW_MAX + V5IN_USB_RAW_RECOVER_HYST) },
    };
    for (int pi = 0; pi < 4; pi++) {
        CHECK(adc_set_5vin_scale(1.0688f));
        for (size_t i = 0u; i < ADC_RING_SAMPLES; i++) s_ring[i] = ((i & 3u) == 0u) ? 3018u : 100u;
        pf_fault = FAULT_NONE;
        power_fsm_init();
        CHECK(power_request_on());
        power_fsm_step();
        pf_clock_ms += RAIL_SETTLE_MS; power_fsm_step();
        pf_clock_ms += PI_DETECT_WINDOW_MS; power_fsm_step();
        CHECK(power_fsm_state() == PS_BENCH_RUNNING && pf_pins[PIN_LATCH_CONTROL]);
        CHECK(adc_set_5vin_scale(V5IN_SCALE_MAX));
        for (uint32_t step = 0u; step < 20u && pf_pins[PIN_LATCH_CONTROL]; step++) {
            const uint16_t code = pairs[pi][step & 1u];
            for (size_t i = 0u; i < ADC_RING_SAMPLES; i += 4u) s_ring[i] = code;
            CHECK(!adc_capture_latched_admit(1u));
            pf_clock_ms += V5_MONITOR_INTERVAL_MS;
            power_fsm_step();
        }
        CHECK(!pf_pins[PIN_LATCH_CONTROL] && pf_fault == FAULT_SUPPLY_LOST);
    }

    // 5. Positive control: true external supply (5.05 V and 5.20 V) with Board 5
    //    trim (1.0688) latches, survives brief sag recovery, holds 2 s, and admits capture!
    CHECK(adc_set_5vin_scale(1.0688f));
    for (size_t i = 0u; i < ADC_RING_SAMPLES; i++) s_ring[i] = ((i & 3u) == 0u) ? 2932u : 100u; // 5.05 V on Board 5
    pf_fault = FAULT_NONE;
    power_fsm_init();
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(power_fsm_state() == PS_POWERING_ON && pf_pins[PIN_LATCH_CONTROL]);
    pf_clock_ms += RAIL_SETTLE_MS; power_fsm_step();
    pf_clock_ms += PI_DETECT_WINDOW_MS; power_fsm_step();
    CHECK(power_fsm_state() == PS_BENCH_RUNNING);
    // Brief 200 ms dip to 2851 then recover to 2932 (5.05 V) -> recovers cleanly!
    for (size_t i = 0u; i < ADC_RING_SAMPLES; i += 4u) s_ring[i] = 2851u;
    pf_clock_ms += V5_MONITOR_INTERVAL_MS; power_fsm_step();
    pf_clock_ms += V5_MONITOR_INTERVAL_MS; power_fsm_step();
    CHECK(pf_pins[PIN_LATCH_CONTROL]);
    for (size_t i = 0u; i < ADC_RING_SAMPLES; i += 4u) s_ring[i] = 2932u;
    for (int k = 0; k < 20; k++) {
        pf_clock_ms += V5_MONITOR_INTERVAL_MS;
        power_fsm_step();
        CHECK(pf_pins[PIN_LATCH_CONTROL] && pf_fault == FAULT_NONE);
    }
    CHECK(adc_capture_latched_admit(1u));
    return true;
}

// Option B (1.67): Incremental ch5 DMA ring cursor (`adc_armed_cursor_sync`,
// `adc_armed_read_ch5_since`) and `adc_idle_ch5_baseline` integrity, wrap,
// 8-word RP2350 in-flight guard, bit-15 poison, HW errors, overrun, and lap.
static bool option_b_ch5_cursor_read_integrity_and_overrun(void) {
    static uint16_t buf[512];
    static uint16_t mic[512];
    adc_armed_cursor_t cur;
    adc_armed_ch5_batch_t batch;

    // 1. adc_idle_ch5_baseline(): flat quiet baseline succeeds; mid-ball high p2p
    //    reported accurately; bit-15 ERR fails closed; wrong mode fails closed.
    reset_fixture(false, 0u);
    adc_engine_set_mode(ADC_MODE_IDLE);
    for (size_t i = 0u; i < ADC_RING_SAMPLES; i += 4u) {
        s_ring[i + 0u] = 3250u;
        s_ring[i + 1u] = 500u;
        s_ring[i + 2u] = 100u;
        s_ring[i + 3u] = 2048u;
    }
    s_active_total_w = 2048u;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 2048u; sc.w_seq[1] = 2052u; sc.w_len = 2u;
    sc.t_seq[0] = 5000u; sc.t_seq[1] = 5008u; sc.t_len = 2u;
    uint16_t mean_v = 0u, p2p_v = 0u;
    CHECK(adc_idle_ch5_baseline(buf, 256u, &mean_v, &p2p_v));
    CHECK(mean_v == 100u && p2p_v == 0u);

    // A flat window from a writer which has not moved is not a settled baseline.
    sc.w_idx = sc.t_idx = 0u; sc.w_seq[1] = sc.w_seq[0];
    CHECK(!adc_idle_ch5_baseline(NULL, 256u, &mean_v, &p2p_v));
    sc.w_seq[1] = 2052u;

    // Mid-ball disturbance inside newest 256 samples reports p2p > 64:
    s_ring[(2048u - 12u - 40u + 2u) & (ADC_RING_SAMPLES - 1u)] = 500u;
    sc.w_idx = 0u; sc.t_idx = 0u;
    CHECK(adc_idle_ch5_baseline(NULL, 256u, &mean_v, &p2p_v));
    CHECK(p2p_v == 400u);

    // Bit-15 ERR on any ch5 sample in window fails closed!
    s_ring[(2048u - 12u - 40u + 2u) & (ADC_RING_SAMPLES - 1u)] = 0x8100u;
    sc.w_idx = 0u; sc.t_idx = 0u;
    CHECK(!adc_idle_ch5_baseline(NULL, 256u, &mean_v, &p2p_v));

    // Insufficient retired groups (< 256) fails closed!
    s_ring[(2048u - 12u - 40u + 2u) & (ADC_RING_SAMPLES - 1u)] = 100u;
    s_active_prev_w  = 500u;
    s_active_total_w = 500u;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 500u; sc.w_seq[1] = 504u; sc.w_len = 2u;
    CHECK(!adc_idle_ch5_baseline(NULL, 256u, &mean_v, &p2p_v));

    // 2. adc_armed_cursor_sync() & chronological incremental reads across ring wrap!
    reset_fixture(false, 0u);
    CHECK(adc_engine_mode() == ADC_MODE_ARMED);
    mock_adc.cs |= ADC_CS_START_MANY_BITS;
    mock_dma.ch[s_ring_dma].ctrl_trig |= DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS;
    // Sync at w = 0 (fresh ARMED start): next_group == 0.
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 0u; sc.w_len = 1u;
    sc.t_seq[0] = 1000u; sc.t_seq[1] = 1000u; sc.t_len = 2u;
    ring_cad_seed(1000u, 1000u, 0u, 0u);
    s_ring_last_poll_us = 1000u;
    CHECK(adc_armed_cursor_sync(&cur));
    CHECK(cur.synced && cur.gen == s_ring_gen && cur.next_group == 0u);

    // 8-word RP2350 DMA in-flight guard: at w = 11 (only 11 raw slots issued),
    // retired_groups = 0 -> returns true with count == 0!
    for (size_t g = 0u; g < 10u; g++) s_ring[g * 4u + 2u] = (uint16_t)(100u + g);
    set_snap_seq(11u, 11u, 1022u, 1022u);
    CHECK(adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
    CHECK(batch.count == 0u && !batch.overrun && !batch.hw_err && !batch.conv_err);
    CHECK(cur.next_group == 0u);

    // Advance to w = 32 (8 groups issued -> retired_groups = (32 - 8)/4 = 6: groups 0..5,
    // newest ch5 at raw slot 22 = 10 raw slots > 8 behind w=32!).
    // Request max_samples = 4 -> reads groups 0..3 with more_pending == true!
    set_snap_seq(32u, 32u, 1064u, 1064u);
    CHECK(adc_armed_read_ch5_since(&cur, buf, 4u, &batch));
    CHECK(batch.count == 4u && batch.first_group == 0u && batch.more_pending);
    CHECK(batch.rate_hz == 125000u && !batch.overrun && !batch.hw_err && !batch.conv_err);
    CHECK(buf[0] == 100u && buf[1] == 101u && buf[2] == 102u && buf[3] == 103u);
    CHECK(batch.t_first_min_us <= batch.t_first_max_us);
    CHECK(cur.next_group == 4u);

    // Next read drains groups 4..5 with more_pending == false!
    set_snap_seq(32u, 32u, 1064u, 1064u);
    CHECK(adc_armed_read_ch5_since(&cur, buf, 4u, &batch));
    CHECK(batch.count == 2u && batch.first_group == 4u && !batch.more_pending);
    CHECK(buf[0] == 104u && buf[1] == 105u && cur.next_group == 6u);

    // 3. Wrap across 16384 -> 0 boundary: advance total_samples near wrap.
    reset_fixture(true, 16368u); // group 4092 (4 raw groups left before wrap)
    mock_adc.cs |= ADC_CS_START_MANY_BITS;
    mock_dma.ch[s_ring_dma].ctrl_trig |= DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS;
    s_ring_total_samples = 16368u;
    s_ring_prev_w        = 16368u;
    for (size_t g = 4088u; g < 4106u; g++) {
        size_t idx = (g * 4u + 2u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = (uint16_t)(500u + (g - 4088u));
        s_ring[idx + 1u] = (uint16_t)((1700u + g - 4088u) | (g == 4096u ? 0x8000u : 0u));
    }
    ring_cad_seed(50000u, 50000u, 16368u, 16368u);
    s_ring_last_poll_us = 50000u;
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 16368u; sc.w_len = 1u;
    sc.t_seq[0] = 50000u; sc.t_seq[1] = 50000u; sc.t_len = 2u;
    CHECK(adc_armed_cursor_sync(&cur));
    CHECK(cur.next_group == 4090u); // (16368 - 8) / 4 = 4090

    // DMA wraps from 16368 -> 40 (56 raw slots = 14 groups; retired_groups = 4104).
    // Read max_samples = 3 first (groups 4090..4092): skips pre-sync 4090, 4091
    // and publishes group 4092 (latching cur.post_sync == true).
    set_snap_seq(40u, 40u, 50112u, 50112u);
    CHECK(adc_armed_read_ch5_ch7_since(&cur, buf, mic, 3u, &batch));
    // Groups 4090 and 4091 were sampled before sync even though they had not
    // yet retired. They must not be used as post-arm quiet evidence.
    CHECK(batch.count == 1u && batch.first_group == 4092u && batch.more_pending && cur.post_sync);
    CHECK(batch.t_first_min_us > 50000u && batch.t_first_min_us <= 50006u && batch.t_first_max_us >= 50006u);
    CHECK(buf[0] == 504u && cur.next_group == 4093u);
    CHECK(mic[0] == 1704u && !batch.mic_conv_err);

    // Next batch experiences a 20 us ISR between t_open_before (50112) and
    // DMA WRITE_ADDR (w advances 40 -> 50 by t_open_after = 50132), legally
    // widening snap_p_hi by 20 us (within the 32 us cadence band) so raw
    // t_first_min_us for group 4093 dips to 49990 <= sync_us (50000).
    // Because post_sync is already latched, group 4093 MUST NOT be skipped
    // (no artificial group gap -> no spurious FSM overrun)!
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 50u; sc.w_seq[1] = 50u; sc.w_seq[2] = 50u; sc.w_len = 3u;
    sc.t_seq[0] = 50112u; sc.t_seq[1] = 50132u; sc.t_seq[2] = 50132u; sc.t_len = 3u;
    CHECK(adc_armed_read_ch5_ch7_since(&cur, buf, mic, 256u, &batch));
    CHECK(batch.t_first_min_us <= cur.sync_us && batch.t_first_max_us >= 50014u);
    CHECK(batch.count == 13u && batch.first_group == 4093u && !batch.more_pending);
    CHECK(batch.mic_conv_err && !batch.conv_err);
    for (size_t k = 0u; k < 13u; k++) {
        CHECK(buf[k] == (uint16_t)(505u + k));
        CHECK(mic[k] == (uint16_t)((1705u + k) | (k == 3u ? 0x8000u : 0u)));
    }
    CHECK(cur.next_group == 4106u);

    // Fault injected only at the closing WRITE_ADDR observation must not
    // publish any of the copied samples or advance the committed cursor.
    for (unsigned fault = 0u; fault < 4u; fault++) {
        set_snap_seq(64u, 68u, 50160u, 50168u);
        sc.inject_at_w = 2;
        sc.inject_fcs = fault == 0u ? ADC_FCS_UNDER_BITS : 0u;
        sc.inject_dma_ctrl = fault == 1u ? DMA_CH0_CTRL_TRIG_READ_ERROR_BITS :
                             fault == 2u ? DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS : 0u;
        sc.inject_bump_gen = fault == 3u;
        CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
        CHECK(batch.hw_err && !batch.count && cur.next_group == 4106u);
        mock_adc.fcs &= ~sc.inject_fcs;
        mock_dma.ch[s_ring_dma].ctrl_trig &= ~sc.inject_dma_ctrl;
        s_ring_gen = cur.gen; // restore independent probe fixture only
    }
    sc.inject_at_w = -1; sc.inject_fcs = sc.inject_dma_ctrl = 0u; sc.inject_bump_gen = false;

    // 4. Bit-15 poison on a copied sample fails closed with conv_err == true!
    s_ring[(4107u * 4u + 2u) & (ADC_RING_SAMPLES - 1u)] = 0x8000u;
    set_snap_seq(64u, 64u, 50160u, 50160u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
    CHECK(batch.conv_err && batch.count == 0u && !batch.hw_err);

    // 5. Cursor overrun (unread >= ADC_ARMED_CURSOR_GUARD_GROUPS = 2048 groups) fails closed!
    cur.next_group = 0u;
    s_ring_total_samples = 12000u;
    s_ring_prev_w        = 12000u;
    cur.last_read_us     = 60000u;
    set_snap_seq(12000u, 12000u, 60100u, 60100u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
    CHECK(batch.overrun && !batch.hw_err && batch.count == 0u);
    CHECK(cur.next_group == (12000u - 8u) / 4u);

    // 6. Wall-clock gap >= 28 ms fails closed as overrun!
    cur.last_read_us = 60100u;
    set_snap_seq(12064u, 12064u, 90000u, 90000u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
    CHECK(batch.overrun && !batch.hw_err && batch.count == 0u);

    // 7. FCS.OVER fails closed with hw_err == true!
    mock_adc.fcs |= ADC_FCS_OVER_BITS;
    cur.last_read_us = 90000u;
    set_snap_seq(12080u, 12080u, 90032u, 90032u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
    CHECK(batch.hw_err && batch.count == 0u);
    mock_adc.fcs &= ~ADC_FCS_OVER_BITS;

    // A lost hardware START_MANY or halted DMA channel fails immediately,
    // even with a clean sticky status and an apparently valid backlog.
    mock_adc.cs &= ~ADC_CS_START_MANY_BITS;
    set_snap_seq(12080u, 12080u, 90032u, 90032u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch) && batch.hw_err && !batch.count);
    mock_adc.cs |= ADC_CS_START_MANY_BITS;
    mock_dma.ch[s_ring_dma].ctrl_trig &= ~DMA_CH0_CTRL_TRIG_BUSY_BITS;
    set_snap_seq(12080u, 12080u, 90032u, 90032u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch) && batch.hw_err && !batch.count);
    mock_dma.ch[s_ring_dma].ctrl_trig |= DMA_CH0_CTRL_TRIG_BUSY_BITS;

    // 8. Closing-bracket ring lap during copy (w jumps 16360 raw slots) -> overrun + !synced!
    s_ring_total_samples = 12080u;
    s_ring_prev_w        = 12080u;
    cur.next_group       = (12080u - 8u) / 4u - 10u;
    cur.last_read_us     = 90032u;
    for (size_t i = 0u; i < ADC_RING_SAMPLES; i++) s_ring[i] = 100u;
    set_snap_seq(12080u, (12080u + 16360u) & (ADC_RING_SAMPLES - 1u), 90032u, 90100u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
    CHECK(batch.overrun && !cur.synced && batch.count == 0u);

    // 9. Generation mismatch fails closed with overrun + !synced!
    CHECK(adc_armed_cursor_sync(&cur));
    s_ring_gen++;
    set_snap_seq(12096u, 12096u, 90132u, 90132u);
    CHECK(!adc_armed_read_ch5_since(&cur, buf, 256u, &batch));
    CHECK(batch.overrun && batch.hw_err && !cur.synced && batch.count == 0u);
    return true;
}

// 1.74 (Scope C): MIC_ONLY ch5_dst == NULL reads & snapshots ch7 cleanly even
// when optical ch5 carries bit-15 poison (zero optical coupling), while rejecting
// ch5_dst == NULL && ch7_dst == NULL.
static bool v174_ch5_null_mic_only_read_and_snapshot(void) {
    reset_fixture(true, 10000u);
    mock_adc.cs |= ADC_CS_START_MANY_BITS;
    mock_dma.ch[s_ring_dma].ctrl_trig |= DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS;
    ring_cad_seed(80000u, 80000u, 10000u, 10000u);
    s_ring_last_poll_us = 80000u;
    for (size_t g = 0u; g < ADC_RING_SAMPLES / 4u; g++) {
        s_ring[g * 4u + 0u] = 3200u;
        s_ring[g * 4u + 1u] = 100u;
        s_ring[g * 4u + 2u] = 0x8000u | 4095u; // poisoned optical ch5!
        s_ring[g * 4u + 3u] = (uint16_t)(2000u + (g & 63u));
    }

    adc_armed_cursor_t cur;
    set_snap_seq(10000u, 10000u, 80000u, 80000u);
    CHECK(adc_armed_cursor_sync(&cur));

    uint16_t ch7[256];
    adc_armed_ch5_batch_t batch;
    // Both NULL must fail cleanly.
    CHECK(!adc_armed_read_ch5_ch7_since(&cur, NULL, NULL, 256u, &batch));
    // ch5_dst == NULL, ch7_dst != NULL succeeds despite poisoned ch5!
    set_snap_seq(10064u, 10064u, 80128u, 80128u);
    CHECK(adc_armed_read_ch5_ch7_since(&cur, NULL, ch7, 256u, &batch));
    CHECK(batch.count > 0u && !batch.conv_err && !batch.mic_conv_err);
    for (size_t i = 0u; i < batch.count; i++) {
        CHECK((ch7[i] & 0x8000u) == 0u && ch7[i] >= 2000u && ch7[i] <= 2063u);
    }

    // adc_armed_snapshot with ch5_dst == NULL, ch7_dst != NULL also succeeds despite poisoned ch5!
    adc_armed_snap_meta_t meta;
    CHECK(!adc_armed_snapshot(64u, NULL, NULL, 256u, &meta));
    sc.w_idx = 0u; sc.t_idx = 0u;
    sc.w_seq[0] = 10064u; sc.w_seq[1] = 10064u; sc.w_seq[2] = 10072u; sc.w_len = 3u;
    sc.t_seq[0] = 80128u; sc.t_seq[1] = 80128u; sc.t_seq[2] = 80144u; sc.t_len = 3u;
    CHECK(adc_armed_snapshot(64u, NULL, ch7, 256u, &meta));
    CHECK(meta.valid_samples == 64u && !meta.conv_err && !meta.hw_err);
    return true;
}

// 1.79 Task 2: RP2354B CHAN_ABORT zeroes CHx_TRANS_COUNT inside dma_stop_safely().
// Verify:
//   1. adc_capture_triggered() succeeds across 31.25/125/250/500 ksps using
//      pre-abort st.remaining even when post-abort transfer_count == 0, stops
//      ADC before dma_stop_safely(), AND still trips FAULT_ADC_OVERRUN when
//      trig_extra_on_stop pushes (written_final - (trig - pre)) > CAP.
//   2. adc_capture() stops ADC before dma_stop_safely(), succeeds when
//      pre-abort st.remaining == 0, and catches nonzero pre-abort st.remaining
//      (W1-15: 1 and 17) even though post-abort transfer_count == 0.
static bool v179_dma_abort_zeroes_trans_count(void) {
    reset_fixture(true, 100u);
    adc_engine_set_mode(ADC_MODE_IDLE);
    sc.ring_auto_advance = true;
    sc.ring_auto_step    = 64u;
    sc.ring_auto_w       = 100u;
    power_fsm_init();
    sc.direct_adc_code   = 1234u;

    // 1. Triggered capture across the 4 bench sample rates with CHAN_ABORT zeroing
    //    mock_dma.ch[s_dma_chan].transfer_count inside dma_stop_safely().
    const uint32_t rates[4] = { 31250u, 125000u, 250000u, 500000u };
    uint16_t base = 0u;
    size_t   trig = 0u;
    for (size_t ri = 0u; ri < 4u; ri++) {
        pf_fault = FAULT_NONE;
        g_v177_err_idx = UINT32_MAX;
        g_v177_poison_headroom = false;
        sc.trig_extra_on_stop = 8u;
        sc.capture_adc_running_on_stop = true;
        CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_TRIG_MAX_SAMPLES, rates[ri],
                                    100u, 0.25f, 2000u, v177_fw1_trig_poll, &base, &trig)
              == ADC_TRIG_OK);
        CHECK(!sc.capture_adc_running_on_stop);
        CHECK(mock_dma.ch[s_dma_chan].transfer_count == 0u);
        CHECK(!s_overran && pf_fault == FAULT_NONE);
        CHECK(base == 1234u && trig == 3840u && s_buf_count == ADC_CAPTURE_TRIG_MAX_SAMPLES);
    }

    // Wrap overrun past CAP via trig_extra_on_stop MUST still fail with FAULT_ADC_OVERRUN.
    pf_fault = FAULT_NONE;
    sc.trig_extra_on_stop = ADC_CAPTURE_TRIG_HEADROOM + 1u;
    sc.capture_adc_running_on_stop = true;
    CHECK(adc_capture_triggered(ADC_CH_MIC, ADC_CAPTURE_TRIG_MAX_SAMPLES, 500000u,
                                100u, 0.25f, 2000u, v177_fw1_trig_poll, &base, &trig)
          == ADC_TRIG_ERROR);
    CHECK(!sc.capture_adc_running_on_stop);
    CHECK(mock_dma.ch[s_dma_chan].transfer_count == 0u);
    CHECK(s_overran && pf_fault == FAULT_ADC_OVERRUN);
    sc.trig_extra_on_stop = 0u;

    // 2. Plain adc_capture(): clean completion passes; nonzero pre-abort st.remaining
    //    (1 and 17) is caught by W1-15 even though post-abort transfer_count == 0.
    pf_fault = FAULT_NONE;
    sc.finite_leave_rem = 0u;
    sc.capture_adc_running_on_stop = true;
    CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 256u);
    CHECK(!sc.capture_adc_running_on_stop);
    CHECK(mock_dma.ch[s_dma_chan].transfer_count == 0u);
    CHECK(!s_overran && pf_fault == FAULT_NONE);

    const uint32_t bad_rems[2] = { 1u, 17u };
    for (size_t bi = 0u; bi < 2u; bi++) {
        pf_fault = FAULT_NONE;
        sc.finite_leave_rem = bad_rems[bi];
        sc.capture_adc_running_on_stop = true;
        CHECK(adc_capture(1u << ADC_CH_DETECT, 256u, 500000u) == 0u);
        CHECK(!sc.capture_adc_running_on_stop);
        CHECK(mock_dma.ch[s_dma_chan].transfer_count == 0u);
        CHECK(s_overran && pf_fault == FAULT_ADC_OVERRUN);
    }
    sc.finite_leave_rem = 0u;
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
        TEST(v130_f2_armed_5vin_monitor_with_real_power_fsm),
        TEST(v130_f3_zero_dma_overlap_and_shot_exclusivity),
        TEST(v131_f2_plain_capture_dma_en_nonoverlap_and_stop_fail),
        TEST(v131_f3_stationary_ring_rejected_and_ch5_slot_lag),
        TEST(v132_f3_fifo_backlog_and_pause_resume_cadence),
        TEST(v133_f3_deficit_propagation_repeated_pauses_and_fifo_drain),
        TEST(v134_f2_reanchor_bracket_stalls_both_sides),
        TEST(v134_f3_exact_phase_odd_even_and_strict_16_budget),
        TEST(v135_f2_bucketed_phase_envelope_and_boundary_expiry),
        TEST(v157_n2_adc_capture_proves_ready_before_rephase),
        TEST(v158_f2_triggered_baseline_bounded_ready),
        TEST(v165_cadence_o1_cache_parity_and_eviction),
        TEST(v165_r2_f1_latched_captures_bounded_and_anti_starve),
        TEST(v165_r3_capture_deadlines_and_off_mode),
        TEST(w1_2_usb_only_refusal_vs_adc5vcal_scale),
        TEST(w1_15_capture_integrity_and_count0_wrap),
        TEST(v177_fw1_trig_headroom_and_window_scan),
        TEST(f2_usb_2851_and_alternating_boundary_veto),
        TEST(option_b_ch5_cursor_read_integrity_and_overrun),
        TEST(v174_ch5_null_mic_only_read_and_snapshot),
        TEST(v179_dma_abort_zeroes_trans_count),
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
