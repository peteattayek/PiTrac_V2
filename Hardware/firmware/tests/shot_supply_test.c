// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Integrated host test (V131-F8 & V131-F3) linking ALL THREE real production
// modules together in one binary:
//   - src/shot.c (real)
//   - src/adc_engine.c (verbatim extracted ring/mode/snapshot/5vin_read/ownership)
//   - src/power_fsm.c (real UNCHANGED)
// plus src/detect_shot.c, src/strobe_profile.c, src/strobe_lut.c,
// src/strobe_plan.c, src/cam_plan.c, and src/telemetry.c.

#include "adc_engine.h"
#include "adc_ring_math.h"
#include "beam.h"
#include "board.h"
#include "cam_plan.h"
#include "camera.h"
#include "detect.h"
#include "detect_shot.h"
#include "power_fsm.h"
#include "safe_state.h"
#include "shot.h"
#include "strobe.h"
#include "strobe_lut.h"
#include "lut_test_shim.h"
#include "strobe_plan.h"
#include "strobe_profile.h"
#include "telemetry.h"
#include "hardware/clocks.h"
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

// ---------------------------------------------------------------------------
// Minimal hardware & peripheral stand-ins shared by shot.c, adc_engine.c,
// and unchanged power_fsm.c
// ---------------------------------------------------------------------------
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
#define DREQ_ADC                           48u

typedef struct { uint32_t cs; uint32_t result; uint32_t fcs; uint32_t fifo; } mock_adc_hw_t;
typedef struct { uint32_t ctrl_trig; uint32_t transfer_count; } mock_dma_ch_t;
typedef struct { mock_dma_ch_t ch[12]; } mock_dma_hw_t;
typedef struct { bool completed; bool read_error; bool write_error; uint32_t remaining; } dma_stop_t;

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
static volatile bool       s_ring_on  = false;
static volatile uint       s_ring_mask = 0u;
static volatile uint       s_ring_nch  = 0u;
static volatile adc_mode_t s_mode      = ADC_MODE_OFF;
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
void                       tight_loop_contents(void) {}
static bool                s_nb_want_idle = false;
static bool                adc_fifo_is_empty(void) { return true; }
static uint16_t            adc_fifo_get(void) { return 0u; }
static size_t              ring_write_index_idle(void) { return 0u; }
void adc_engine_ensure_idle_nb(void) { adc_engine_set_mode(ADC_MODE_IDLE); }
void adc_engine_service(void) {}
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

static uint64_t g_now_us = 1000000u;
static bool     g_pin_in[48];
static bool     g_pin_out[48];
static bool     g_pin_dir[48];
static fault_t  g_fault = FAULT_NONE;
static bool     g_beam_on = false;
static bool     g_detect_armed = false;
static bool     g_detect_shot_mode = false;
static hpf_mode_t g_hpf_mode = HPF_TRACK;
static float    g_path_mm = 40.0f;
static bool     g_det_ev_pending = false;
static detect_shot_event_t g_det_ev_next;

static bool     g_ring_moving = true;
static size_t   g_ring_w = 8192u;
static size_t   g_ring_step = 4u;

uint32_t        clock_get_hz(int clk) { (void)clk; return 150000000u; }
uint64_t        time_us_64(void) { return g_now_us; }
absolute_time_t get_absolute_time(void) { return g_now_us; }
uint32_t        to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
uint32_t        save_and_disable_interrupts(void) { return 0u; }
void            restore_interrupts(uint32_t irq) { (void)irq; }

void gpio_init(uint p) { (void)p; }
void gpio_set_dir(uint p, bool out) { if (p < 48u) g_pin_dir[p] = out; }
void gpio_put(uint p, bool v) { if (p < 48u) g_pin_out[p] = v; }
bool gpio_get(uint p) { return (p < 48u) ? (g_pin_dir[p] ? g_pin_out[p] : g_pin_in[p]) : false; }
bool gpio_get_out_level(uint p) { return (p < 48u) ? g_pin_out[p] : false; }
void gpio_pull_up(uint p) { (void)p; }
void gpio_pull_down(uint p) { (void)p; }
void gpio_disable_pulls(uint p) { (void)p; }
void gpio_set_function(uint p, gpio_function_t fn) { (void)p; (void)fn; }

fault_t fault_current(void) { return g_fault; }
void    fault_raise(fault_t f) { if (g_fault == FAULT_NONE) g_fault = f; }
void    fault_clear(void) { g_fault = FAULT_NONE; }
void    safe_state_pi_shutdown_line(pi_line_t mode) { (void)mode; }
static bool g_uart_conn = false;
void    safe_state_pi_uart_lines(bool on) { g_uart_conn = on; }
bool    safe_state_pi_uart_connected(void) { return g_uart_conn; }
bool    pitrac_watchdog_enabled(void) { return false; }
void    safe_state_all_off(void) {
    g_beam_on = false;
    g_pin_out[PIN_LATCH_CONTROL] = false;
    g_pin_out[PIN_SYSTEM_READY]  = false;
    g_pin_out[PIN_IRQ_OUT]       = false;
}

bool     beam_enabled(void) { return g_beam_on; }
uint32_t beam_level(void)   { return g_beam_on ? 100u : 0u; }
uint32_t beam_top(void)     { return 1439u; }
float    beam_duty(void)    { return g_beam_on ? 0.05f : 0.0f; }
bool     beam_enable(bool on) { g_beam_on = on; return true; }
void beam_safe_off(void) { g_beam_on = false; }

bool detect_armed(void) { return g_detect_armed; }
bool detect_arm_shot(bool on, struct detect_shot_fsm *fsm) {
    (void)fsm;
    if (on) {
        if (g_detect_armed) return false;
        g_detect_armed = true;
        g_detect_shot_mode = true;
        return true;
    }
    if (!g_detect_shot_mode) return true;
    g_detect_armed = false;
    g_detect_shot_mode = false;
    return true;
}
bool detect_shot_step(struct detect_shot_fsm *fsm, struct detect_shot_event *ev) {
    (void)fsm;
    if (!g_detect_shot_mode || !g_det_ev_pending) return false;
    g_det_ev_pending = false;
    if (ev) *ev = g_det_ev_next;
    return true;
}
float      detect_path_mm(void) { return g_path_mm; }
bool       detect_hpf_set(hpf_mode_t m) {
    if (!power_rails_ready()) return false;
    g_hpf_mode = m;
    gpio_put(PIN_HPF_TOGGLE, (m == HPF_TRACK) ? HPF_SEL_TRACK : HPF_SEL_HOLD);
    return true;
}
void       detect_hpf_safe_off(void) { g_hpf_mode = HPF_TRACK; gpio_put(PIN_HPF_TOGGLE, HPF_SEL_TRACK); }
hpf_mode_t detect_hpf_mode(void) { return g_hpf_mode; }

void pi_link_uart_enable(bool on) { (void)on; }
void strobe_safe_off(void) {}
uint16_t strobe_gate_level(void) { return 0u; }
void strobe_live_disarm(void) {}
const strobe_live_shot_t *strobe_live_last(void) { static const strobe_live_shot_t z = {0}; return &z; }
uint32_t strobe_live_wave_gen(void) { return 0u; }
uint16_t strobe_live_session_cap(void) { return 0u; }
const strobe_cal_t *strobe_cal_last(void) { static const strobe_cal_t z = {0}; return &z; }
void strobe_info(strobe_info_t *out) { if (out) memset(out, 0, sizeof *out); }
size_t adc_ring_written(void) { return 0u; }
bool adc_ring_nb_stop_pending(void) { return false; }
adc_supply_health_t adc_5vin_reentry_poll(adc_ring_snap_t *w) { (void)w; return ADC_SUPPLY_UNHEALTHY; }
bool strobe_live_armed(void) { return false; }
bool strobe_dry_gate_ready(void) { return true; }
strobe_refusal_t strobe_live_shot_may_arm(void) { return STROBE_REFUSE_NOT_LIVE; }
bool strobe_live_shot_hold_ok(void) { return false; }
void strobe_live_set_shot_armed(bool on) { (void)on; }
bool strobe_live_burst_begin(strobe_result_t *fail_out) { (void)fail_out; return false; }
strobe_ring_wait_t strobe_live_ring_poll(strobe_result_t *fail_out) { (void)fail_out; return STROBE_RING_FAIL; }
void strobe_live_burst_abort(void) {}
bool strobe_gated_arm_profile_live(const strobe_profile_t *p, uint32_t t, strobe_result_t *out) {
    (void)p; (void)t; (void)out; return false;
}
bool strobe_gated_note_fire(uint64_t t_fire_us) { (void)t_fire_us; return true; }
void strobe_gated_note_cam_done(void) {}
uint32_t strobe_live_burst_remaining_us(void) { return 30000u; }
bool strobe_gated_budget_ok_at_launch(uint32_t t) { (void)t; return true; }
bool strobe_gated_budget_ok_after_launch(uint32_t t, uint64_t u) { (void)t; (void)u; return true; }
void strobe_gated_copy_peak_ma(uint16_t out_ma[STROBE_PROFILE_MAX_PULSES]) {
    if (out_ma) memset(out_ma, 0, sizeof(uint16_t) * STROBE_PROFILE_MAX_PULSES);
}

// Minimal camera & strobe gated stubs for E2E shot completion in V131-F3 test.
static bool g_cam_running = false;
static bool g_strobe_armed = false;
static uint8_t g_strobe_pulses = 0u;
void camera_safe_off(void) { g_cam_running = false; }
void camera_service_tx(void) {}
void panel_notify_shot_triggered(void) {}
void panel_note_test_or_probe(void) {}
void panel_clear_shot_trigger(void) {}
bool camera_busy(void) { return g_cam_running; }
bool camera_trigger_is_high(void) { return false; }
cam_start_t camera_start(const cam_plan_t *plan) { (void)plan; g_cam_running = true; return CAM_START_OK; }
cam_start_t camera_start_multi_for_deadline(uint32_t timeout_us, uint32_t hold_us,
                                            const cam_multi_t *multi,
                                            uint32_t sys_hz,
                                            bool has_deadline, uint64_t target_fire_us,
                                            cam_pre_enable_fn_t pre_enable_ok,
                                            void *pre_enable_ctx,
                                            cam_plan_err_t *out_plan_err,
                                            uint32_t *out_actual_delay_us,
                                            bool *out_late,
                                            uint64_t *out_trig_us) {
    (void)multi;
    return camera_start_for_deadline(timeout_us, hold_us, sys_hz, has_deadline, target_fire_us,
                                     pre_enable_ok, pre_enable_ctx, out_plan_err,
                                     out_actual_delay_us, out_late, out_trig_us);
}
cam_start_t camera_start_for_deadline(uint32_t timeout_us, uint32_t hold_us,
                                      uint32_t sys_hz,
                                      bool has_deadline, uint64_t target_fire_us,
                                      cam_pre_enable_fn_t pre_enable_ok,
                                      void *pre_enable_ctx,
                                      cam_plan_err_t *out_plan_err,
                                      uint32_t *out_actual_delay_us,
                                      bool *out_late,
                                      uint64_t *out_trig_us) {
    (void)pre_enable_ok; (void)pre_enable_ctx;
    (void)timeout_us; (void)hold_us; (void)sys_hz;
    if (out_plan_err) *out_plan_err = CAM_PLAN_OK;
    if (out_trig_us)  *out_trig_us  = g_now_us;
    if (has_deadline) {
        if (g_now_us >= target_fire_us) {
            if (out_actual_delay_us) *out_actual_delay_us = 0u;
            if (out_late)            *out_late            = true;
        } else {
            if (out_actual_delay_us) *out_actual_delay_us = (uint32_t)(target_fire_us - g_now_us);
            if (out_late)            *out_late            = false;
        }
    } else {
        if (out_actual_delay_us) *out_actual_delay_us = 0u;
        if (out_late)            *out_late            = false;
    }
    g_cam_running = true;
    return CAM_START_OK;
}
cam_run_state_t camera_poll(cam_run_t *out) {
    if (out) out->state = g_cam_running ? CAM_RUN_DONE : CAM_RUN_NONE;
    g_cam_running = false;
    return CAM_RUN_DONE;
}
bool strobe_gated_arm(const strobe_burst_t *b, uint32_t t, strobe_result_t *out) {
    (void)b; (void)t; (void)out; return false;
}
bool strobe_gated_arm_profile(const strobe_profile_t *p, uint32_t t, strobe_result_t *out) {
    (void)t;
    g_strobe_armed = true;
    g_strobe_pulses = p ? (uint8_t)p->count : 0u;
    if (out) {
        memset(out, 0, sizeof *out);
        out->burst.count = g_strobe_pulses;
        out->outcome = STROBE_RUN_OK;
        out->gate = STROBE_GATE_OPENED;
    }
    return true;
}
strobe_gated_t strobe_gated_poll(strobe_result_t *out) {
    if (out) {
        out->outcome = STROBE_RUN_OK;
        out->gate = STROBE_GATE_OPENED;
        out->burst.count = g_strobe_pulses;
    }
    g_strobe_armed = false;
    return STROBE_GATED_FINISHED;
}
strobe_gate_seen_t strobe_gated_cancel(strobe_result_t *out) {
    g_strobe_armed = false;
    if (out) out->gate = STROBE_GATE_CLOSED;
    return STROBE_GATE_CLOSED;
}

// ADC/DMA stand-ins for verbatim adc_engine.c functions.
static size_t ring_write_index(void) {
    const size_t ret = g_ring_w & (ADC_RING_SAMPLES - 1u);
    if (g_ring_moving) {
        g_ring_w = (g_ring_w + g_ring_step) & (ADC_RING_SAMPLES - 1u);
    }
    return ret;
}
static dma_stop_t dma_stop_safely(uint ch) { (void)ch; dma_stop_t st = { true, false, false, 0u }; return st; }
static void dma_clear_errors(uint ch) { (void)ch; }
dma_channel_config dma_channel_get_default_config(uint ch) { (void)ch; dma_channel_config c = { DMA_CH0_CTRL_TRIG_EN_BITS }; return c; }
void channel_config_set_transfer_data_size(dma_channel_config *c, enum dma_channel_transfer_size sz) { (void)c; (void)sz; }
void channel_config_set_read_increment(dma_channel_config *c, bool inc) { (void)c; (void)inc; }
void channel_config_set_write_increment(dma_channel_config *c, bool inc) { (void)c; (void)inc; }
static void channel_config_set_ring(dma_channel_config *c, bool wr, uint bits) { (void)c; (void)wr; (void)bits; }
void channel_config_set_dreq(dma_channel_config *c, uint dreq) { (void)c; (void)dreq; }
static void dma_channel_set_config(int ch, const dma_channel_config *c, bool trig) { (void)ch; (void)c; (void)trig; }
static void dma_channel_set_read_addr(int ch, const volatile void *a, bool trig) { (void)ch; (void)a; (void)trig; }
static void dma_channel_set_write_addr(int ch, volatile void *a, bool trig) { (void)ch; (void)a; (void)trig; }
static uint32_t dma_encode_endless_transfer_count(void) { return 0xF0000000u; }
static void dma_channel_set_trans_count(int ch, uint32_t cnt, bool trig) {
    (void)cnt;
    if (trig) mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS;
}
static mock_dma_ch_t *dma_channel_hw_addr(int ch) { return &mock_dma.ch[ch]; }
void dma_channel_configure(uint ch, const dma_channel_config *c, volatile void *dst,
                           const volatile void *src, uint count, bool trig) {
    (void)ch; (void)c; (void)dst; (void)src; (void)count; (void)trig;
}
static bool dma_channel_is_busy(int ch) { (void)ch; return false; }
static void adc_fifo_drain(void) {}
static void adc_select_input(uint ch) { (void)ch; }
static void adc_set_round_robin(uint mask) { (void)mask; }
static bool set_rate(uint32_t rate, uint32_t *actual) { if (actual) *actual = rate; return true; }
static void adc_fifo_setup(bool en, bool dreq, uint thresh, bool err, bool shift) { (void)en; (void)dreq; (void)thresh; (void)err; (void)shift; }
static void fifo_clear_sticky(void) { mock_adc.fcs &= ~(ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS); }
static void adc_run(bool on) {
    if (on) mock_adc.cs |= (ADC_CS_START_MANY_BITS | ADC_CS_READY_BITS);
    else    mock_adc.cs = (mock_adc.cs & ~ADC_CS_START_MANY_BITS) | ADC_CS_READY_BITS;
}

// V132-F6: ALL production ADC ownership/observer/mode/ring/capture functions
// (adc_engine_set_shot_owned, adc_engine_shot_owned,
//  adc_engine_bench_capture_active, adc_engine_mode, adc_ring_running,
//  adc_capture, adc_read_avg, adc_5vin_read, adc_armed_snapshot,
//  adc_idle_ch5_baseline, adc_armed_cursor_sync, adc_armed_read_ch5_since)
// are extracted VERBATIM from src/adc_engine.c below!
#define adc_armed_read_ch5_ch7_since prod_adc_armed_read_ch5_ch7_since
#define adc_armed_read_ch5_since prod_adc_armed_read_ch5_since
#include "adc_snap_extract.c"
#undef adc_armed_read_ch5_since
#undef adc_armed_read_ch5_ch7_since

static size_t   g_synth_off = 0u;
static size_t   g_synth_len = 0u;
static uint64_t g_synth_t0_min = 0u;
static uint64_t g_synth_t0_max = 0u;
static uint16_t g_synth_buf[1024];

bool adc_armed_read_ch5_ch7_since(adc_armed_cursor_t *cur, uint16_t *dst,
                                  uint16_t *ch7_dst, size_t max_samples,
                                  adc_armed_ch5_batch_t *batch) {
    if (!g_det_ev_pending) {
        return prod_adc_armed_read_ch5_ch7_since(cur, dst, ch7_dst, max_samples, batch);
    }
    if (!batch) return false;
    memset(batch, 0, sizeof *batch);
    if (!cur || !dst || max_samples == 0u || !cur->synced) {
        batch->hw_err = true;
        return false;
    }
    batch->rate_hz     = 125000u;
    batch->t_before_us = g_now_us;
    batch->t_after_us  = g_now_us;
    if (g_synth_len == 0u) {
        const shot_cfg_t *sc = shot_cfg();
        const uint16_t base   = 100u;
        const uint16_t thr_lo = (uint16_t)(base + sc->thr_low_delta);
        const uint16_t delta  = (thr_lo >= 100u) ? 100u : thr_lo;
        size_t n_high = (size_t)((g_det_ev_next.cmp_transit_us + 4u) / 8u);
        if (n_high < 1u) n_high = 1u;
        const size_t q_n = (size_t)((sc->quiet_us + 7u) / 8u) + 1u;
        if (n_high + q_n + 4u > sizeof(g_synth_buf) / sizeof(g_synth_buf[0])) {
            n_high = (sizeof(g_synth_buf) / sizeof(g_synth_buf[0])) - q_n - 4u;
        }
        g_synth_buf[0] = base;
        g_synth_buf[1] = (uint16_t)(base + 2u * sc->thr_high_delta);
        for (size_t i = 2u; i < n_high; i++) g_synth_buf[i] = 2000u;
        if (n_high >= 2u) g_synth_buf[n_high] = (uint16_t)(thr_lo + delta);
        g_synth_buf[n_high + 1u] = (uint16_t)(thr_lo - delta);
        for (size_t i = 0u; i < q_n; i++) g_synth_buf[n_high + 2u + i] = base;
        g_synth_len = n_high + 2u + q_n;
        g_synth_off = 0u;
        const uint64_t want_min = g_det_ev_next.t_last_fall_min_us;
        const uint64_t want_max = g_det_ev_next.t_last_fall_max_us;
        const uint64_t span_us  = (uint64_t)n_high * 8u;
        g_synth_t0_min = (want_min >= span_us + 3u) ? (want_min - span_us - 3u) : 0u;
        g_synth_t0_max = (want_max >= want_min + 2u && want_max >= span_us + 5u)
                       ? (want_max - span_us - 5u) : g_synth_t0_min;
    }
    const size_t rem = g_synth_len - g_synth_off;
    const size_t n   = (rem > max_samples) ? max_samples : rem;
    memcpy(dst, &g_synth_buf[g_synth_off], n * sizeof(uint16_t));
    batch->count          = n;
    batch->first_group    = cur->next_group;
    batch->t_first_min_us = g_synth_t0_min + (uint64_t)g_synth_off * 8u;
    batch->t_first_max_us = g_synth_t0_max + (uint64_t)g_synth_off * 8u;
    batch->more_pending   = (rem > n);
    cur->next_group      += (uint64_t)n;
    g_synth_off          += n;
    if (ch7_dst) {
        for (size_t i = 0u; i < n; i++) ch7_dst[i] = 2048u;
    }
    if (g_synth_off >= g_synth_len) {
        g_det_ev_pending = false;
        g_synth_off      = 0u;
        g_synth_len      = 0u;
    }
    return true;
}

bool adc_armed_read_ch5_since(adc_armed_cursor_t *cur, uint16_t *dst,
                              size_t max_samples, adc_armed_ch5_batch_t *batch) {
    return adc_armed_read_ch5_ch7_since(cur, dst, NULL, max_samples, batch);
}

static void fill_ring_5vin(uint16_t code_ch1) {
    for (size_t i = 0; i < ADC_RING_SAMPLES; i += 4u) {
        s_ring[i + 0u] = code_ch1; // ch1 (+5V_IN)
        s_ring[i + 1u] = 100u;     // ch2 (TIA)
        s_ring[i + 2u] = 100u;     // ch5 (DETECT)
        s_ring[i + 3u] = 100u;     // ch7 (MIC)
    }
}

static void reset_all(void) {
    memset(&mock_adc, 0, sizeof mock_adc);
    mock_adc.cs = ADC_CS_READY_BITS;
    memset(&mock_dma, 0, sizeof mock_dma);
    memset(g_pin_in, 0, sizeof g_pin_in);
    memset(g_pin_out, 0, sizeof g_pin_out);
    memset(g_pin_dir, 0, sizeof g_pin_dir);
    g_pin_in[PIN_PWR_TOGGLE] = true; // active-low button released
    g_pin_in[PIN_PI_3V3_SENSE] = true;
    g_pin_in[PIN_RPI5_ON] = true;
    g_pin_dir[PIN_HPF_TOGGLE] = true;
    g_pin_dir[PIN_SYSTEM_READY] = true;
    g_pin_dir[PIN_IRQ_OUT] = true;
    g_now_us = 1000000u;
    g_fault = FAULT_NONE;
    g_beam_on = false;
    g_detect_armed = false;
    g_detect_shot_mode = false;
    g_hpf_mode = HPF_TRACK;
    g_path_mm = 40.0f;
    g_det_ev_pending = false;
    g_synth_off = 0u;
    g_synth_len = 0u;
    g_ring_moving = true;
    g_ring_w = 8192u;
    g_ring_step = 4u;
    s_mode = ADC_MODE_OFF;
    s_mode_busy = false;
    s_ring_on = false;
    s_ring_dma_unsafe = false;
    s_capture_dma_unsafe = false;
    s_bench_capture = false;
    s_shot_adc_owned = false;
    s_5vin_scale = 1.0f;
    s_5vin_valid = false;
    fill_ring_5vin(3250u); // ~5.24 V healthy
    adc_engine_set_mode(ADC_MODE_IDLE);
    power_fsm_init();
    shot_init();
    // Pre-1.80 supply & interval-rounding suite checks legacy 1-frame 8-pulse D4 fallback.
    (void)shot_param_set_u32(shot_param_find("piv_mode"), 0u);
}

static bool bring_up_running_with_pi(void) {
    (void)power_request_on();
    for (int i = 0; i < 60 && power_fsm_state() != PS_RUNNING; i++) {
        g_now_us += 100000u; // 100 ms
        power_fsm_step();
    }
    return power_fsm_state() == PS_RUNNING && power_rails_ready() && power_pi_present();
}

// V131-F8: Single integrated supply test linking REAL shot.c + REAL adc_engine.c +
// REAL UNCHANGED power_fsm.c!
static bool v131_f8_armed_supply_loss_real_shot_adc_fsm(void) {
    reset_all();
    CHECK(bring_up_running_with_pi());

    // Enter via real shot_arm(true)!
    g_beam_on = true;
    CHECK(shot_arm(true));
    // Re-populate ring after ARMED 0x8000 poison fill (simulating live DMA fill).
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;

    CHECK(shot_state() == SHOT_ARMED);
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(adc_engine_mode() == ADC_MODE_ARMED);
    CHECK(adc_ring_running());
    CHECK(adc_engine_shot_owned());
    // V132-F6: Real disruptive ADC entry point (adc_capture) MUST be refused
    // while real production s_shot_adc_owned is true!
    CHECK(adc_capture(1u << ADC_CH_DETECT, 64u, 500000u) == 0u);
    CHECK(adc_engine_mode() == ADC_MODE_ARMED && adc_ring_running());

    float v = 0.0f;
    CHECK(adc_5vin_read(&v) == ADC_5VIN_FRESH && v > 5.0f);
    CHECK(fault_current() == FAULT_NONE);

    // Drop ONLY modeled +5V_IN in ring ch1 slots (2790 -> ~4.50 V < V5_SUPPLY_LOST_V).
    fill_ring_5vin(2790u);

    // First 5 low polls (100 ms apart -> 0..400 ms since first bad sample): still PS_RUNNING.
    for (int i = 0; i < 5; i++) {
        g_now_us += 100000u;
        power_fsm_step();
        shot_step();
        CHECK(power_fsm_state() == PS_RUNNING);
        CHECK(fault_current() == FAULT_NONE);
        CHECK(shot_state() == SHOT_ARMED);
        CHECK(gpio_get_out_level(PIN_SYSTEM_READY));
    }

    // 6th low poll hits 500 ms debounce boundary -> FAULT_SUPPLY_LOST latches!
    g_now_us += 100000u;
    power_fsm_step();
    CHECK(fault_current() == FAULT_SUPPLY_LOST);

    // shot_step() immediately disarms back to SHOT_IDLE and cleans up READY, SM, HPF, ADC!
    shot_step();
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(!g_detect_shot_mode && !g_detect_armed);
    CHECK(g_hpf_mode == HPF_TRACK);
    CHECK(!adc_engine_shot_owned());
    // V132-F6: Real disruptive ADC entry point is AVAILABLE AGAIN after cleanup!
    CHECK(adc_capture(1u << ADC_CH_DETECT, 64u, 500000u) == 64u);
    return true;
}

// V131-F3 E2E: Actual adc_armed_snapshot() -> detect_shot_refine_event() -> shot.c path.
static bool v131_f3_e2e_moving_vs_stationary_and_decoy(void) {
    // 1. Negative control: stationary DMA ring (stopped 5 ms ago with stale bump).
    reset_all();
    CHECK(bring_up_running_with_pi());
    g_beam_on = true;
    g_path_mm = 42.0f;
    CHECK(shot_arm(true));
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;
    // Plant a stale bump at k=13..137 (newest-first behind group_base = 8184).
    for (size_t k = 13u; k <= 137u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = 1500u;
    }
    g_ring_moving = false; // stationary DMA ring!

    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 104u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 96u;
    g_det_ev_next.fall_uncertainty_us = 8u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 100u;
    g_det_ev_next.cmp_transit_us      = 1000u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;

    shot_step(); // TRIGGERED -> snapshot (fails closed!) -> ANALYSING (D4 fallback!) -> CAM_WAIT
    shot_step(); // CAM_WAIT -> FIRING
    shot_step(); // FIRING -> LOGGING
    shot_step(); // LOGGING -> IDLE
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED);
    CHECK(r->snap_meta.hw_err && r->snap_meta.valid_samples == 0u);
    CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);

    // 2. Moving ring + exact reviewer louder-later-bump counterexample:
    //    real 20 m/s pass ch5[376..625]=1000 + louder later bump ch5[260..327]=2100.
    reset_all();
    CHECK(bring_up_running_with_pi());
    g_beam_on = true;
    g_path_mm = 40.0f;
    CHECK(shot_arm(true));
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;
    s_ring_prev_w = 8180u;
    ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u); // 12 samples in 24 us @ 500 ksps
    s_ring_last_poll_us = g_now_us - 24u;
    g_ring_moving = true;
    for (size_t k = 376u; k <= 619u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = 1000u;
    }
    for (size_t k = 260u; k <= 327u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = 2100u;
    }
    // At w=8192, ch5[0] is 10..14 us behind t_snap (g_now_us).
    // Real pass fall is at k=375.5 -> 3004 us before ch5[0] -> ~3016 us before g_now_us.
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 3020u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
    g_det_ev_next.fall_uncertainty_us = 8u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 3012u;
    g_det_ev_next.cmp_transit_us      = 2000u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;

    shot_step(); shot_step(); shot_step(); shot_step();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED);
    CHECK(!r->snap_meta.hw_err && r->snap_meta.valid_samples > 0u);
    CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 20.49f) < 0.2f);
    CHECK(r->lut_bin == 20u && !r->used_fallback); // NEVER 73!
    return true;
}

// V132-F2: Paired counterexample AND single-wave positive control end-to-end
// through real adc_armed_snapshot() -> detect_shot_refine_event() -> shot.c!
static bool v132_f2_paired_counterexample_through_planner(void) {
    // 1. Single-wave positive control: ch5[450..693] = 1000 alone -> RH bin 20 (20.49 m/s)!
    reset_all();
    CHECK(bring_up_running_with_pi());
    g_beam_on = true;
    g_path_mm = 40.0f;
    CHECK(shot_arm(true));
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;
    s_ring_prev_w = 8180u;
    ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
    s_ring_last_poll_us = g_now_us - 24u;
    g_ring_moving = true;
    for (size_t k = 450u; k <= 693u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = 1000u;
    }
    // At w=8192, t_open=g_now_us -> t_newest = [g_now_us - 14, g_now_us - 9] (nominal g_now_us - 12).
    // Matching reviewer's fall [9400, 10000] relative to newest=13000 -> [g_now_us - 3612, g_now_us - 3012].
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
    g_det_ev_next.fall_uncertainty_us = 600u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 3012u;
    g_det_ev_next.cmp_transit_us      = 2000u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;

    shot_step(); shot_step(); shot_step(); shot_step();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED);
    CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 20.49f) < 0.2f);
    CHECK(r->lut_bin == 20u && !r->used_fallback);

    // 2. Exact reviewer paired counterexample: same 450..699=1000 PLUS 376..443=2100.
    //    MUST reject speed and take D4 fallback (NEVER bin 73)!
    reset_all();
    CHECK(bring_up_running_with_pi());
    g_beam_on = true;
    g_path_mm = 40.0f;
    CHECK(shot_arm(true));
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;
    s_ring_prev_w = 8180u;
    ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
    s_ring_last_poll_us = g_now_us - 24u;
    g_ring_moving = true;
    for (size_t k = 450u; k <= 699u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = 1000u;
    }
    for (size_t k = 376u; k <= 443u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = 2100u;
    }
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
    g_det_ev_next.fall_uncertainty_us = 600u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 3012u;
    g_det_ev_next.cmp_transit_us      = 2000u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;

    shot_step(); shot_step(); shot_step(); shot_step();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED);
    CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
    return true;
}

// V133-F2: Exact reviewer valley-lift counterexample through REAL production
// adc_armed_snapshot() -> detect_shot_refine_event() -> shot.c planner.
static bool v133_f2_valley_lift_and_shallow_hump_through_planner(void) {
    const uint16_t valleys[3] = { 109u, 600u, 100u };
    for (size_t vi = 0; vi < 3u; vi++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        // Fill baseline 100 on all ch5 slots first.
        for (size_t k = 0u; k < 2048u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 100u;
        }
        for (size_t k = 376u; k <= 443u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 1000u;
        }
        for (size_t k = 444u; k <= 449u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = valleys[vi];
        }
        for (size_t k = 450u; k <= 517u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 2100u;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
    }
    return true;
}

// V134-F1: End-to-end planner verification across the exact reviewer valley
// sweep (775 vs 776 vs 800 vs 983 vs 984 vs 1000 shelf vs 1200), reversed peak
// order (taller newer 2100, shorter older 1000), and clean single-wave controls.
static bool v134_f1_valley_sweep_both_orders_and_clean_controls(void) {
    // 1. Exact V134-F1 sweep (376..443=1000, 444..449=V, 450..517=2100):
    //    EVERY valley value MUST reject speed and take D4 fallback (NEVER bin 73)!
    const uint16_t valleys[] = { 100u, 109u, 600u, 775u, 776u, 800u, 983u, 984u, 1000u, 1200u };
    for (size_t vi = 0; vi < sizeof(valleys) / sizeof(valleys[0]); vi++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 100u;
        }
        for (size_t k = 376u; k <= 443u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 1000u;
        }
        for (size_t k = 444u; k <= 449u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = valleys[vi];
        }
        for (size_t k = 450u; k <= 517u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 2100u;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
    }

    // 2. Reversed peak order (376..443=2100, 444..449=V, 450..517=1000) with
    //    shifted fall window -> EVERY value MUST reject speed and take D4!
    const uint16_t rev_valleys[] = { 100u, 550u, 776u, 800u, 983u, 1000u };
    for (size_t vi = 0; vi < sizeof(rev_valleys) / sizeof(rev_valleys[0]); vi++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 100u;
        }
        for (size_t k = 376u; k <= 443u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 2100u;
        }
        for (size_t k = 444u; k <= 449u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = rev_valleys[vi];
        }
        for (size_t k = 450u; k <= 517u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 1000u;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3412u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 2812u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 2812u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
    }

    // 3. Clean single-wave control with +/-5-code ADC noise on a 20 m/s
    //    Gaussian (fwhm=250 samples) -> certifies bin 20 cleanly!
    reset_all();
    CHECK(bring_up_running_with_pi());
    g_beam_on = true;
    g_path_mm = 40.0f;
    CHECK(shot_arm(true));
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;
    s_ring_prev_w = 8180u;
    ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
    s_ring_last_poll_us = g_now_us - 24u;
    g_ring_moving = true;
    const double sigma = 244.0 / (2.0 * sqrt(2.0 * log(2.0)));
    for (size_t k = 0u; k < 2048u; k++) {
        double d = ((double)k - 575.0) / sigma;
        double v = 100.0 + 1800.0 * exp(-0.5 * d * d) + (double)(((int)((k * 37u) % 11u)) - 5);
        if (v < 0.0) v = 0.0;
        if (v > 4095.0) v = 4095.0;
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = (uint16_t)llround(v);
    }
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
    g_det_ev_next.fall_uncertainty_us = 600u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 3012u;
    g_det_ev_next.cmp_transit_us      = 2000u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;

    shot_step(); shot_step(); shot_step(); shot_step();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED);
    CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 20.49f) < 0.3f);
    CHECK(!r->used_fallback && r->lut_bin == 20u);
    return true;
}

// V135-F1: End-to-end planner verification across the exact reviewer flat
// shoulder sweep (S = 1599, 1600, 1601 up to near-peak 2075) in BOTH peak
// orders -> MUST refuse speed and take D4 fallback (NEVER bin 35!), while
// single-rectangle S=100 (bin 73), S=2100 (bin 35), clean Gaussian, saturated
// Gaussian, and triangular single-wave controls certify cleanly without fallback!
static bool v135_f1_high_shoulder_through_planner(void) {
    const uint16_t shoulders[] = { 1599u, 1600u, 1601u, 1750u, 1900u, 2000u, 2050u, 2075u };
    for (size_t si = 0; si < sizeof(shoulders) / sizeof(shoulders[0]); si++) {
        for (int order = 0; order < 2; order++) {
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = 40.0f;
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = 100u;
            }
            if (order == 0) {
                for (size_t k = 376u; k <= 449u; k++) {
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = shoulders[si];
                }
                for (size_t k = 450u; k <= 517u; k++) {
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = 2100u;
                }
            } else {
                for (size_t k = 376u; k <= 443u; k++) {
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = 2100u;
                }
                for (size_t k = 444u; k <= 517u; k++) {
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = shoulders[si];
                }
            }
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_step(); shot_step(); shot_step(); shot_step();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED);
            CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
            CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
        }
    }

    // Positive controls through planner: S=100 single rectangle (bin 73),
    // S=2100 single rectangle (bin 35), clean triangular (bin 20), and saturated Gaussian!
    const struct { int kind; uint8_t expect_bin; } pos[] = {
        { 0, 73u }, // S=100 single rectangle 450..517=2100 -> 73.5 m/s -> bin 73
        { 1, 35u }, // S=2100 single rectangle 376..517=2100 -> 35.2 m/s -> bin 35
        { 2, 20u }, // clean triangular FWHM=244 -> 20.49 m/s -> bin 20
        { 3, STROBE_LUT_NO_BIN }, // clipped Gaussian: 25.51 m/s nominal only; fixed fallback
    };
    for (size_t pi = 0; pi < sizeof(pos) / sizeof(pos[0]); pi++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        const double sigma = 196.0 / (2.0 * sqrt(2.0 * log(2.0)));
        for (size_t k = 0u; k < 2048u; k++) {
            uint16_t val = 100u;
            if (pos[pi].kind == 0) {
                if (k >= 450u && k <= 517u) val = 2100u;
            } else if (pos[pi].kind == 1) {
                if (k >= 376u && k <= 517u) val = 2100u;
            } else if (pos[pi].kind == 2) {
                double d = fabs((double)k - 575.0) / 244.0;
                double v = 100.0 + ((d < 1.0) ? (1800.0 * (1.0 - d)) : 0.0);
                val = (uint16_t)llround(v);
            } else {
                double d = ((double)k - 575.0) / sigma;
                double v = 100.0 + 6000.0 * exp(-0.5 * d * d);
                if (v > 4095.0) v = 4095.0;
                val = (uint16_t)llround(v);
            }
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && r->lut_bin == pos[pi].expect_bin);
        if (pos[pi].kind == 3) {
            CHECK((r->refined.quality & DQ_SATURATED) && r->used_fallback && r->interval_rejected);
            CHECK(fabsf(r->refined.speed_mps - 25.51f) < 0.3f && r->first_delay_us == 0u);
        } else {
            CHECK(!(r->refined.quality & DQ_SATURATED) && !r->used_fallback && !r->interval_rejected);
            if (pos[pi].kind == 2) CHECK(fabsf(r->refined.speed_mps - 20.49f) < 0.3f);
        }
    }
    return true;
}

// V136-F1: Exact reviewer one-code leader pair (1949 vs 1950, plus 1951/2000)
// preceding a 61-sample 21-code shoulder (1849/1870) in BOTH orders through
// the real production snapshot -> refiner -> shot.c dry planner. BOTH leaders
// MUST refuse speed and select D4 fallback (NEVER clean bin 35!), while clean
// single-wave positive controls continue to certify cleanly without fallback.
static bool v136_f1_overlapping_dwell_leader_pair_through_planner(void) {
    const uint16_t leaders[] = { 1949u, 1950u, 1951u, 2000u };
    for (size_t li = 0; li < sizeof(leaders) / sizeof(leaders[0]); li++) {
        for (int order = 0; order < 2; order++) {
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = 40.0f;
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = 100u;
            }
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = 100u;
                if (k <= 406u)      val = 1849u;
                else if (k <= 436u) val = 1870u;
                else if (k == 437u) val = leaders[li];
                else                val = 2100u;
                size_t kk = (order == 0) ? k : (893u - k);
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = val;
            }
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_step(); shot_step(); shot_step(); shot_step();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED);
            CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
            CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
        }
    }

    // Positive control: clean single rectangle 376..517=2100 still certifies bin 35
    // and clean +/-5 noisy Gaussian (FWHM=250) still certifies bin 20 without fallback.
    for (int kind = 0; kind < 2; kind++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        const double sigma = 244.0 / (2.0 * sqrt(2.0 * log(2.0)));
        for (size_t k = 0u; k < 2048u; k++) {
            uint16_t val = 100u;
            if (kind == 0) {
                if (k >= 376u && k <= 517u) val = 2100u;
            } else {
                double d = ((double)k - 575.0) / sigma;
                double v = 100.0 + 1800.0 * exp(-0.5 * d * d) + (double)(((int)((k * 37u) % 11u)) - 5);
                if (v < 0.0) v = 0.0;
                if (v > 4095.0) v = 4095.0;
                val = (uint16_t)llround(v);
            }
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && !r->used_fallback);
        if (kind == 0) CHECK(r->lut_bin == 35u);
        else           CHECK(fabsf(r->refined.speed_mps - 20.49f) < 0.3f && r->lut_bin == 20u);
    }
    return true;
}

// V137-F1: Cutoff-boundary discontinuity regression tests through the REAL
// production snapshot -> refiner -> shot.c dry planner:
//   1. Quiet baseline 100, 61-sample shelf at 2075, middle sample k=406 in {2075, 2076}
//   2. Alternating 84/116 baseline, 61-sample shelf at 2003, k=406 in {2003, 2004}
//   3. Low-cutoff (thr_625) symmetry: baseline 100, shelf at 225, k=406 in {225, 224}
// ALL six waveforms in BOTH orders MUST refuse speed and take D4 fallback (NEVER bin 35),
// while clean square & Gaussian controls on both quiet and noisy baselines certify cleanly!
static bool v137_f1_cutoff_boundary_perturbation_through_planner(void) {
    const struct {
        bool     noisy_base;
        uint16_t shelf;
        uint16_t mid_vals[2];
    } pairs[] = {
        { false, 2075u, { 2075u, 2076u } },
        { true,  2003u, { 2003u, 2004u } },
        { false,  225u, {  225u,  224u } },
    };
    for (size_t pi = 0; pi < sizeof(pairs) / sizeof(pairs[0]); pi++) {
        for (size_t mi = 0; mi < 2u; mi++) {
            for (int order = 0; order < 2; order++) {
                reset_all();
                CHECK(bring_up_running_with_pi());
                g_beam_on = true;
                g_path_mm = 40.0f;
                CHECK(shot_arm(true));
                fill_ring_5vin(3250u);
                s_ring_wrapped = true;
                g_ring_w = 8192u;
                s_ring_prev_w = 8180u;
                ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
                s_ring_last_poll_us = g_now_us - 24u;
                g_ring_moving = true;
                for (size_t k = 0u; k < 2048u; k++) {
                    uint16_t base = pairs[pi].noisy_base
                                  ? ((k & 1u) ? 116u : 84u) : 100u;
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = base;
                }
                for (size_t k = 376u; k <= 517u; k++) {
                    uint16_t val = 2100u;
                    if (k <= 436u) {
                        val = (k == 406u) ? pairs[pi].mid_vals[mi] : pairs[pi].shelf;
                    }
                    size_t kk = (order == 0) ? k : (893u - k);
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = val;
                }
                memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
                g_det_ev_next.seq = 1u;
                g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
                g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
                g_det_ev_next.fall_uncertainty_us = 600u;
                g_det_ev_next.t_ref_us            = g_now_us;
                g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
                g_det_ev_next.cmp_transit_us      = 2000u;
                g_det_ev_next.fragments           = 1u;
                g_det_ev_pending = true;

                shot_step(); shot_step(); shot_step(); shot_step();
                const shot_result_t *r = shot_last_ref();
                CHECK(r != NULL && r->end == SHOT_END_FIRED);
                CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
                CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
            }
        }
    }

    // Positive controls on alternating 84/116 noisy baseline:
    // clean single rectangle (bin 35) and clean Gaussian FWHM=250 (bin 20) still certify!
    for (int kind = 0; kind < 2; kind++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        const double sigma = 240.0 / (2.0 * sqrt(2.0 * log(2.0)));
        for (size_t k = 0u; k < 2048u; k++) {
            uint16_t val = (k & 1u) ? 116u : 84u;
            if (kind == 0) {
                if (k >= 376u && k <= 517u) val = 2100u;
            } else {
                double d = ((double)k - 575.0) / sigma;
                double v = (double)val + 1800.0 * exp(-0.5 * d * d);
                if (v > 4095.0) v = 4095.0;
                val = (uint16_t)llround(v);
            }
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && !r->used_fallback);
        if (kind == 0) CHECK(r->lut_bin == 35u);
        else           CHECK(fabsf(r->refined.speed_mps - 20.83f) < 0.6f && (r->lut_bin == 20u || r->lut_bin == 21u));
    }
    return true;
}

// V138-F1: Both exact reviewer counterexamples through the REAL production
// snapshot -> refiner -> shot.c dry planner in BOTH waveform orders:
//   1. Fixed-threshold stepped shelf: baseline=100, peak=2100 (437..517),
//      376..405=1850, 407..436=1950, k=406 in {1850, 1849} (plus wider 1283/1450
//      and straddling 1449/1650 stepped shelves) -> ALL MUST refuse speed (D4)!
//   2. Peak-noise flat shelf: alternating 84/116 baseline with shelf=2004 AND
//      quiet 100 baseline with shelf=2076, changing ONLY k=480 from 2100 to 2101
//      -> BOTH peak=2100 and peak=2101 MUST refuse speed (D4, NEVER bin 35)!
//   3. Clean positive controls (quiet & noisy square, Gaussian, raised cosine)
//      continue to certify cleanly without fallback!
static bool v138_f1_stepped_shelf_and_peak_noise_through_planner(void) {
    // 1. Fixed-threshold stepped shelf pair (k=406 = 1850 vs 1849) in BOTH orders
    const uint16_t mid_vals[2] = { 1850u, 1849u };
    for (size_t mi = 0; mi < 2u; mi++) {
        for (int order = 0; order < 2; order++) {
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = 40.0f;
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = 100u;
            }
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = 2100u;
                if (k <= 405u)      val = 1850u;
                else if (k == 406u) val = mid_vals[mi];
                else if (k <= 436u) val = 1950u;
                size_t kk = (order == 0) ? k : (893u - k);
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = val;
            }
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_step(); shot_step(); shot_step(); shot_step();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED);
            CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
            CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
        }
    }

    // 2. Peak-noise flat-shelf pairs:
    //    (a) alternating 84/116 baseline, shelf=2004, peak k=480 in {2100, 2101}
    //    (b) quiet 100 baseline, shelf=2076, peak k=480 in {2100, 2101}
    const struct { bool noisy; uint16_t shelf; } pk_cases[2] = {
        { true,  2004u },
        { false, 2076u },
    };
    const uint16_t pk_vals[2] = { 2100u, 2101u };
    for (size_t ci = 0; ci < 2u; ci++) {
        for (size_t pi = 0; pi < 2u; pi++) {
            for (int order = 0; order < 2; order++) {
                reset_all();
                CHECK(bring_up_running_with_pi());
                g_beam_on = true;
                g_path_mm = 40.0f;
                CHECK(shot_arm(true));
                fill_ring_5vin(3250u);
                s_ring_wrapped = true;
                g_ring_w = 8192u;
                s_ring_prev_w = 8180u;
                ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
                s_ring_last_poll_us = g_now_us - 24u;
                g_ring_moving = true;
                for (size_t k = 0u; k < 2048u; k++) {
                    uint16_t base = pk_cases[ci].noisy ? ((k & 1u) ? 116u : 84u) : 100u;
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = base;
                }
                for (size_t k = 376u; k <= 517u; k++) {
                    uint16_t val = (k <= 436u) ? pk_cases[ci].shelf : ((k == 480u) ? pk_vals[pi] : 2100u);
                    size_t kk = (order == 0) ? k : (893u - k);
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = val;
                }
                memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
                g_det_ev_next.seq = 1u;
                g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
                g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
                g_det_ev_next.fall_uncertainty_us = 600u;
                g_det_ev_next.t_ref_us            = g_now_us;
                g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
                g_det_ev_next.cmp_transit_us      = 2000u;
                g_det_ev_next.fragments           = 1u;
                g_det_ev_pending = true;

                shot_step(); shot_step(); shot_step(); shot_step();
                const shot_result_t *r = shot_last_ref();
                CHECK(r != NULL && r->end == SHOT_END_FIRED);
                CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
                CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
            }
        }
    }

    // 3. Clean positive controls: noisy +-16 flat-top rectangle (bin 35) and
    //    raised-cosine FWHM=250 (bin 20) certify cleanly without fallback!
    for (int kind = 0; kind < 2; kind++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            uint16_t val = 100u;
            if (kind == 0) {
                val = (k & 1u) ? 116u : 84u;
                if (k >= 376u && k <= 517u) val = (k & 1u) ? 2116u : 2084u;
            } else {
                double t = fabs((double)k - 575.0) / 244.0;
                double v = 100.0 + ((t < 1.0) ? (900.0 * (1.0 + cos(3.14159265358979323846 * t))) : 0.0);
                val = (uint16_t)llround(v);
            }
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && !r->used_fallback);
        CHECK(r->lut_bin == ((kind == 0) ? 35u : 20u));
    }
    return true;
}

// V139-F1: Crossing-time uncertainty propagation through the REAL production
// snapshot -> refiner -> shot.c dry planner in BOTH waveform orders:
//   1. Peak change k=480 in {2100, 2101, 2102} with 24-sample half-height shelf
//      376..399=1100, 400..517=2100 -> MUST refuse to D4 (NEVER bin 35 or 42)!
//   2. Shelf change k=399 in {1100, 1099} with fixed peak 2100 -> MUST refuse to D4!
//   3. Clean positive controls (quiet/noisy square & Gaussian) continue to certify cleanly!
static bool v139_f1_crossing_ambiguity_through_planner(void) {
    // 1. Peak-change pair (2100 / 2101 / 2102 at k=480) in BOTH orders
    const uint16_t pk_vals[3] = { 2100u, 2101u, 2102u };
    for (size_t pi = 0; pi < 3u; pi++) {
        for (int order = 0; order < 2; order++) {
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = 40.0f;
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = 100u;
            }
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = (k <= 399u) ? 1100u : ((k == 480u) ? pk_vals[pi] : 2100u);
                size_t kk = (order == 0) ? k : (893u - k);
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = val;
            }
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_step(); shot_step(); shot_step(); shot_step();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED);
            CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
            CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
        }
    }

    // 2. Shelf-change pair (k=399 = 1100 vs 1099, fixed peak 2100) in BOTH orders
    const uint16_t k399_vals[2] = { 1100u, 1099u };
    for (size_t si = 0; si < 2u; si++) {
        for (int order = 0; order < 2; order++) {
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = 40.0f;
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = 100u;
            }
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = (k < 399u) ? 1100u : ((k == 399u) ? k399_vals[si] : 2100u);
                size_t kk = (order == 0) ? k : (893u - k);
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = val;
            }
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_step(); shot_step(); shot_step(); shot_step();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED);
            CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
            CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
        }
    }

    // 3. Clean positive controls (quiet square bin 35 & noisy Gaussian ~20 m/s) still pass!
    for (int kind = 0; kind < 2; kind++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        const double sigma = 240.0 / (2.0 * sqrt(2.0 * log(2.0)));
        for (size_t k = 0u; k < 2048u; k++) {
            uint16_t val = 100u;
            if (kind == 0) {
                if (k >= 376u && k <= 517u) val = 2100u;
            } else {
                double d = ((double)k - 575.0) / sigma;
                double v = 100.0 + 1800.0 * exp(-0.5 * d * d) + (double)((k & 1u) ? 16 : -16);
                val = (uint16_t)llround(v < 0.0 ? 0.0 : (v > 4095.0 ? 4095.0 : v));
            }
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && !r->used_fallback);
        if (kind == 0) CHECK(r->lut_bin == 35u);
        else           CHECK(fabsf(r->refined.speed_mps - 20.83f) < 0.6f && (r->lut_bin == 20u || r->lut_bin == 21u));
    }
    return true;
}

// V140-F1: Crossing-width / speed uncertainty interval carried into shot.c plan
// selection. Verifies:
//   1. Exact V140-F1 11-, 12-, and 13-sample half-height shelves (1100 vs 1099)
//      in BOTH orders -> ALL refuse to D4 fallback (NEVER 3-pulse bin 35 vs
//   1. Shelf lengths 11, 12, 13 (last shelf sample = 1100 vs 1099) in BOTH orders
//      at path_mm = 25.0 mm -> speed interval spans [22.0..24.2] m/s across
//      discontinuous 12-deg LUT bins 22 ([10,10,26,37,50]), 23 ([10,10,48,56,56],
//      diff 22 us > 10 us), and 24 ([10,10,25,32,40], diff 24 us > 10 us) ->
//      MUST conservatively fall back to D4!
//   2. Clean bin transition with MATERIALLY EQUIVALENT plans (21.0 m/s straddling
//      bins 20 & 21: both 5 pulses, slots 0..4, slot-0 active, max width diff 5 us;
//      and 73.5 m/s noisy straddling bins 73 & 74: both 5 pulses, max width diff 5 us) ->
//      PASS cleanly without fallback!
//   3. Clean pulse straddling a DISCONTINUOUS transition (22.0 m/s straddling
//      bin 21 vs bin 22 with 24 us width jump; and 96.0 m/s straddling valid bin 95
//      vs missing bin 96) -> speed_valid remains true, shot.c conservatively falls
//      back to D4!
static bool v140_f1_plan_interval_equivalence_and_shelf_sweep(void) {
    CHECK(!lut_test_override_active());
    // 1. Shelf lengths 11, 12, 13 (last shelf sample = 1100 vs 1099) in BOTH orders
    const size_t lens[3] = { 11u, 12u, 13u };
    const uint16_t edge_vals[2] = { 1100u, 1099u };
    unsigned interval_caught_cnt = 0u;
    for (size_t li = 0; li < 3u; li++) {
        for (size_t ei = 0; ei < 2u; ei++) {
            for (int order = 0; order < 2; order++) {
                reset_all();
                CHECK(bring_up_running_with_pi());
                g_beam_on = true;
                g_path_mm = 25.0f;
                CHECK(shot_arm(true));
                fill_ring_5vin(3250u);
                s_ring_wrapped = true;
                g_ring_w = 8192u;
                s_ring_prev_w = 8180u;
                ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
                s_ring_last_poll_us = g_now_us - 24u;
                g_ring_moving = true;
                for (size_t k = 0u; k < 2048u; k++) {
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = 100u;
                }
                const size_t shelf_end = 376u + lens[li] - 1u;
                for (size_t k = 376u; k <= 517u; k++) {
                    uint16_t val = 2100u;
                    if (k < shelf_end)       val = 1100u;
                    else if (k == shelf_end) val = edge_vals[ei];
                    size_t kk = (order == 0) ? k : (893u - k);
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = val;
                }
                memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
                g_det_ev_next.seq = 1u;
                g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
                g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
                g_det_ev_next.fall_uncertainty_us = 600u;
                g_det_ev_next.t_ref_us            = g_now_us;
                g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
                g_det_ev_next.cmp_transit_us      = 2000u;
                g_det_ev_next.fragments           = 1u;
                g_det_ev_pending = true;

                shot_step(); shot_step(); shot_step(); shot_step();
                const shot_result_t *r = shot_last_ref();
                CHECK(r != NULL && r->end == SHOT_END_FIRED);
                if (r->refined.speed_valid) {
                    CHECK(r->interval_rejected && r->refined.speed_lo_mps < 23.0f && r->refined.speed_hi_mps >= 23.0f);
                    interval_caught_cnt++;
                }
                CHECK(r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
                CHECK(r->profile.count == 8u); // D4 upstream driver across discontinuous bins 22/23/24
            }
        }
    }
    CHECK(interval_caught_cnt > 0u);

    // 2. Clean bin transition with MATERIALLY EQUIVALENT plans:
    //    (a) 21.000 m/s clean Gaussian (fwhm=238.1 -> straddles RH bins 20 & 21,
    //        both 5 pulses, slots 0..4, slot-0 active, max width diff 5 us) -> PASS!
    //    (b) 73.5 m/s noisy Gaussian (fwhm=68.0 -> straddles bins 73 & 74,
    //        both 5 pulses, max width diff 5 us) -> PASS!
    const struct { double fwhm; bool noisy; uint32_t cmp_us; uint32_t expect_cnt; } equiv[2] = {
        { 238.095, false, 2000u, 5u },
        {  68.0,   true,  1000u, 5u },
    };
    for (size_t ci = 0; ci < 2u; ci++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        const double sigma = equiv[ci].fwhm / (2.0 * sqrt(2.0 * log(2.0)));
        const double center = 450.0 + equiv[ci].fwhm * 0.5;
        for (size_t k = 0u; k < 2048u; k++) {
            double d = ((double)k - center) / sigma;
            double v = 100.0 + 1800.0 * exp(-0.5 * d * d);
            if (equiv[ci].noisy) v += (k & 1u) ? 16.0 : -16.0;
            if (v < 0.0) v = 0.0;
            if (v > 4095.0) v = 4095.0;
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = (uint16_t)llround(v);
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3412u;
        g_det_ev_next.fall_uncertainty_us = 200u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3412u;
        g_det_ev_next.cmp_transit_us      = equiv[ci].cmp_us;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && !r->used_fallback && r->lut_bin != STROBE_LUT_NO_BIN);
        CHECK(r->profile.count == equiv[ci].expect_cnt);
    }

    // 3. Clean pulse straddling a DISCONTINUOUS transition (24 us width cliff at
    //    22.0 m/s between bins 21/22, and valid bin 95 vs missing bin 96 at 96.0 m/s)
    //    -> speed_valid true, conservative D4 fallback!
    const struct { double fwhm; float path_mm; uint32_t cmp_us; bool expect_missing; } disc[2] = {
        { 227.273, 40.0f, 2000u, false }, // 40 / 1.818 ms = 22.00 m/s (straddles 21/22, diff 24 us > 10)
        { 125.000, 96.0f, 1000u, true  }, // 96 / 1.000 ms = 96.00 m/s (straddles 95/96-missing)
    };
    for (size_t di = 0; di < 2u; di++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = disc[di].path_mm;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        const double sigma = disc[di].fwhm / (2.0 * sqrt(2.0 * log(2.0)));
        const double center = 450.0 + disc[di].fwhm * 0.5;
        for (size_t k = 0u; k < 2048u; k++) {
            double d = ((double)k - center) / sigma;
            double v = 100.0 + 1800.0 * exp(-0.5 * d * d);
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = (uint16_t)llround(v);
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3412u;
        g_det_ev_next.fall_uncertainty_us = 200u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3412u;
        g_det_ev_next.cmp_transit_us      = disc[di].cmp_us;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK(r->profile.count == 8u);
        if (disc[di].expect_missing) CHECK((r->lut_flags & STROBE_LUT_F_MISSING) != 0u);
        else                         CHECK((r->lut_flags & STROBE_LUT_F_MISSING) == 0u && r->interval_rejected);
    }
    return true;
}

// V140-F2: End-to-end planner verification of unobserved newest-sample edge
// (no symmetric reflection at j == 0) plus both +25-sample continuations:
//   0: early snapshot (ch5[0..1]=1099, 2..141=2100) -> D4 fallback (unobserved thr_lo)
//   1: +25 baseline continuation (0..24=100, 25..26=1099, 27..166=2100) -> clean bin 35 (3p)
//   2: +25 shelf continuation (0=100, 1..26=1099, 27..166=2100) -> D4 fallback (8p)
static bool v140_f2_unobserved_newest_edge_through_planner(void) {
    for (int mode = 0; mode < 3; mode++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            uint16_t val = 100u;
            if (mode == 0) {
                if (k <= 1u) val = 1099u;
                else if (k <= 141u) val = 2100u;
            } else if (mode == 1) {
                if (k == 25u || k == 26u) val = 1099u;
                else if (k >= 27u && k <= 166u) val = 2100u;
            } else {
                if (k >= 1u && k <= 26u) val = 1099u;
                else if (k >= 27u && k <= 166u) val = 2100u;
            }
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        const uint64_t shift_us = (mode == 0) ? 0u : 200u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - (62u + shift_us);
        g_det_ev_next.t_last_fall_max_us  = g_now_us - (12u + shift_us);
        g_det_ev_next.fall_uncertainty_us = 50u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 12u + shift_us;
        g_det_ev_next.cmp_transit_us      = 1200u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        if (mode == 1) {
            CHECK(r->refined.speed_valid && !r->used_fallback && r->lut_bin == 35u);
            CHECK(r->profile.count == 5u);
        } else {
            CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
            CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u);
            CHECK(r->profile.count == 8u);
        }
    }
    return true;
}

// V141-F1 + V141-N1: Fixed-profile UPSTREAM and CUSTOM modes MUST enforce
// endpoint launch-time uncertainty (<= 200 us) just like LUT/SHORT/MIXED, and
// timing/shape uncertainty refusals on valid LUT bins MUST NOT set STROBE_LUT_F_MISSING!
static bool v141_f1_fixed_mode_timing_and_n1_flags(void) {
    // 1. Exact V141-F1 fixture: path 8.00 mm, x_ref_mm=1.0, 12-sample shelf (376..387)
    //    with k=387 in {1100, 1099} in BOTH orders -> speed [7.067..7.664] m/s (both RH bin 7),
    //    launch-time spread 389 us > 200 us -> ALL of LUT, UPSTREAM, and CUSTOM MUST fall back
    //    to timing-independent D4 (used_fallback=true, first_delay_us=0) AND LUT MUST keep
    //    lut_flags == STROBE_LUT_F_OK (NEVER STROBE_LUT_F_MISSING)!
    const strobe_pattern_mode_t modes[3] = { STROBE_PAT_LUT, STROBE_PAT_UPSTREAM, STROBE_PAT_CUSTOM };
    const uint16_t edge_vals[2] = { 1100u, 1099u };
    for (size_t mi = 0; mi < 3u; mi++) {
        for (size_t ei = 0; ei < 2u; ei++) {
            for (int order = 0; order < 2; order++) {
                reset_all();
                CHECK(bring_up_running_with_pi());
                g_beam_on = true;
                g_path_mm = 8.0f;
                shot_cfg_t scfg;
                shot_cfg_default(&scfg);
                scfg.x_ref_mm     = 1.0f;
                scfg.pattern_mode = modes[mi];
                if (modes[mi] == STROBE_PAT_CUSTOM) {
                    scfg.custom.count = 1u;
                    scfg.custom.width_us[0] = 9u;
                    scfg.custom.gap_us[0] = 0u;
                }
                shot_set_cfg(&scfg);
                CHECK(shot_arm(true));
                fill_ring_5vin(3250u);
                s_ring_wrapped = true;
                g_ring_w = 8192u;
                s_ring_prev_w = 8180u;
                ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
                s_ring_last_poll_us = g_now_us - 24u;
                g_ring_moving = true;
                for (size_t k = 0u; k < 2048u; k++) {
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = 100u;
                }
                for (size_t k = 376u; k <= 517u; k++) {
                    uint16_t val = 2100u;
                    if (k < 387u)       val = 1100u;
                    else if (k == 387u) val = edge_vals[ei];
                    size_t kk = (order == 0) ? k : (893u - k);
                    size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                    s_ring[idx] = val;
                }
                memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
                g_det_ev_next.seq = 1u;
                g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
                g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
                g_det_ev_next.fall_uncertainty_us = 600u;
                g_det_ev_next.t_ref_us            = g_now_us;
                g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
                g_det_ev_next.cmp_transit_us      = 2000u;
                g_det_ev_next.fragments           = 1u;
                g_det_ev_pending = true;

                shot_step(); shot_step(); shot_step(); shot_step();
                const shot_result_t *r = shot_last_ref();
                CHECK(r != NULL && r->end == SHOT_END_FIRED);
                CHECK(r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
                CHECK(r->profile.count == 8u && r->first_delay_us == 0u);
                // V141-N1: Valid RH bin 7 timing refusal MUST NOT set STROBE_LUT_F_MISSING!
                CHECK((r->lut_flags & STROBE_LUT_F_MISSING) == 0u && r->interval_rejected);
            }
        }
    }

    // 2. Target on negative side of zero (x_ref_mm=71.6 > x_exit=36.3, |dx|=35.3 mm,
    //    same 389 us spread on negative target times) -> CUSTOM MUST still refuse to D4!
    reset_all();
    CHECK(bring_up_running_with_pi());
    g_beam_on = true;
    g_path_mm = 8.0f;
    shot_cfg_t scfg;
    shot_cfg_default(&scfg);
    scfg.x_ref_mm     = 71.6f;
    scfg.pattern_mode = STROBE_PAT_CUSTOM;
    scfg.custom.count = 1u;
    scfg.custom.width_us[0] = 9u;
    shot_set_cfg(&scfg);
    CHECK(shot_arm(true));
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;
    s_ring_prev_w = 8180u;
    ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
    s_ring_last_poll_us = g_now_us - 24u;
    g_ring_moving = true;
    for (size_t k = 0u; k < 2048u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = 100u;
    }
    for (size_t k = 376u; k <= 517u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = (k <= 387u) ? 1100u : 2100u;
    }
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
    g_det_ev_next.fall_uncertainty_us = 600u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 3012u;
    g_det_ev_next.cmp_transit_us      = 2000u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step(); shot_step(); shot_step(); shot_step();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && r->used_fallback && r->profile.count == 8u);

    // 3. Clean positive controls for UPSTREAM and CUSTOM with default geometry
    //    (x_ref = 36.3 = x_exit -> 0 us spread) AND non-default x_ref = 1.0 (tight rectangle
    //    -> ~1 us spread <= 200 us) -> MUST certify cleanly without fallback!
    for (int m = 0; m < 2; m++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 8.0f;
        shot_cfg_default(&scfg);
        scfg.x_ref_mm     = (m == 0) ? STROBE_EXIT_CENTER_MM : 1.0f;
        scfg.pattern_mode = (m == 0) ? STROBE_PAT_UPSTREAM : STROBE_PAT_CUSTOM;
        scfg.custom.count = 1u;
        scfg.custom.width_us[0] = 9u;
        shot_set_cfg(&scfg);
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = (k >= 376u && k <= 517u) ? 2100u : 100u;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;
        shot_step(); shot_step(); shot_step(); shot_step();
        r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED && r->refined.speed_valid && !r->used_fallback);
        CHECK(r->profile.count == ((m == 0) ? 8u : 1u));
    }

    // 4. Exact 200 us vs 201 us launch-time boundary on CUSTOM:
    //    For 12-sample shelf (v_lo ~ 7.0666, v_hi ~ 7.6635 -> d(1/v) = 0.011023 s/m):
    //    travel spread = |36.3 - x_ref| * 1000 * 0.011023 us.
    //    x_ref = 18.20 mm -> |dx| = 18.10 mm -> spread = 200 us (<= 200 -> CLEAN CUSTOM 1p)!
    //    x_ref = 18.00 mm -> |dx| = 18.30 mm -> spread = 202 us (> 200 -> D4 FALLBACK 8p)!
    const struct { float x_ref; bool expect_fb; } bnd[2] = {
        { 18.20f, false },
        { 18.00f, true  },
    };
    for (size_t bi = 0; bi < 2u; bi++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 8.0f;
        shot_cfg_default(&scfg);
        scfg.x_ref_mm     = bnd[bi].x_ref;
        scfg.pattern_mode = STROBE_PAT_CUSTOM;
        scfg.custom.count = 1u;
        scfg.custom.width_us[0] = 9u;
        shot_set_cfg(&scfg);
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = 100u;
        }
        for (size_t k = 376u; k <= 517u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = (k <= 387u) ? 1100u : 2100u;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;
        shot_step(); shot_step(); shot_step(); shot_step();
        r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED && r->refined.speed_valid);
        CHECK(r->used_fallback == bnd[bi].expect_fb);
        CHECK(r->interval_rejected == bnd[bi].expect_fb);
        CHECK(r->profile.count == (bnd[bi].expect_fb ? 8u : 1u));
    }

    // 5. Genuine missing bin (96.73 m/s -> RH bin 96 absent in 12-deg LUT) MUST set
    //    STROBE_LUT_F_MISSING and NOT set interval_rejected!
    reset_all();
    CHECK(bring_up_running_with_pi());
    g_beam_on = true;
    g_path_mm = 97.5f;
    CHECK(shot_arm(true));
    fill_ring_5vin(3250u);
    s_ring_wrapped = true;
    g_ring_w = 8192u;
    s_ring_prev_w = 8180u;
    ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
    s_ring_last_poll_us = g_now_us - 24u;
    g_ring_moving = true;
    for (size_t k = 0u; k < 2048u; k++) {
        size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
        s_ring[idx] = (k >= 376u && k <= 501u) ? 2100u : 100u; // 126 samples = 96.73 m/s (bin 96 missing)
    }
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
    g_det_ev_next.fall_uncertainty_us = 600u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 3012u;
    g_det_ev_next.cmp_transit_us      = 2000u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step(); shot_step(); shot_step(); shot_step();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && r->refined.speed_valid);
    CHECK(r->refined.speed_mps >= 96.0f && r->refined.speed_mps < 97.0f);
    CHECK(r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
    CHECK((r->lut_flags & STROBE_LUT_F_MISSING) != 0u && !r->interval_rejected);
    return true;
}

// V141-F2: Outward rounding of [adc_transit_lo_ns, adc_transit_hi_ns] and
// [speed_lo_mps, speed_hi_mps] through the REAL production planner:
//   1. 142 samples @ 747, path 40.90 mm -> lower endpoint 35.999994 m/s reaches
//      bin 35 vs bin 36 (width diff 11 us > 10 us) -> MUST fall back to D4 (and NOT set MISSING)!
//   2. 126 samples @ 1503, path 96.7631 mm -> nominal 95.9946 m/s (bin 95 OK),
//      outward upper endpoint 96.000023 m/s reaches missing bin 96 (while nearest-rounded
//      ns stays at 95.999992 m/s inside bin 95!) -> MUST fall back to D4 (and SET MISSING)!
static bool v141_f2_outward_endpoint_rounding_through_planner(void) {
    CHECK(!lut_test_override_active());
    const struct { size_t n; uint16_t amp; float path_mm; bool expect_missing_flag; } cases[2] = {
        { 142u,  747u, 40.90f,   false },
        { 126u, 1503u, 96.7631f, true  },
    };
    for (size_t ci = 0; ci < 2u; ci++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = cases[ci].path_mm;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = (k >= 376u && k < 376u + cases[ci].n) ? cases[ci].amp : 100u;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        CHECK(r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK(r->profile.count == 8u);
        if (cases[ci].expect_missing_flag) {
            CHECK(r->refined.speed_mps < 96.0f && r->refined.speed_hi_mps >= 96.0f);
            CHECK((r->lut_flags & STROBE_LUT_F_MISSING) != 0u);
        } else {
            CHECK(r->refined.speed_mps >= 36.0f && r->refined.speed_lo_mps < 36.0f);
            CHECK((r->lut_flags & STROBE_LUT_F_MISSING) == 0u);
        }
    }
    return true;
}

// V141-F3: Terminal reentry at newest sample j == 0 through the REAL planner:
//   0: early dip+reentry (k=0:1099, k=1:1092, 2..141:2100) -> D4 fallback!
//   1: +25 baseline continuation (0..24:100, 25:1099, 26:1092, 27..166:2100) -> clean bin 35 (3p)!
//   2: +25 shelf continuation (0:100, 1..25:1099, 26:1092, 27..166:2100) -> D4 fallback!
static bool v141_f3_terminal_reentry_through_planner(void) {
    for (int mode = 0; mode < 3; mode++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 40.0f;
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            uint16_t val = 100u;
            if (mode == 0) {
                if (k == 0u) val = 1099u;
                else if (k == 1u) val = 1092u;
                else if (k <= 141u) val = 2100u;
            } else if (mode == 1) {
                if (k == 25u) val = 1099u;
                else if (k == 26u) val = 1092u;
                else if (k >= 27u && k <= 166u) val = 2100u;
            } else {
                if (k >= 1u && k <= 25u) val = 1099u;
                else if (k == 26u) val = 1092u;
                else if (k >= 27u && k <= 166u) val = 2100u;
            }
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        const uint64_t shift_us = (mode == 0) ? 0u : 200u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - (62u + shift_us);
        g_det_ev_next.t_last_fall_max_us  = g_now_us - (12u + shift_us);
        g_det_ev_next.fall_uncertainty_us = 50u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 12u + shift_us;
        g_det_ev_next.cmp_transit_us      = 1200u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_step(); shot_step(); shot_step(); shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED);
        if (mode == 1) {
            CHECK(r->refined.speed_valid && !r->used_fallback && r->lut_bin == 35u && r->profile.count == 5u);
        } else {
            CHECK(!r->refined.speed_valid && r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
            CHECK((r->refined.quality & DQ_NO_CROSSING) != 0u && r->profile.count == 8u);
        }
    }
    return true;
}

// V142-F1: Translating a 141-sample rectangle across float precision boundaries
// (start = 376, 525, 1050) through the REAL production snapshot -> refiner ->
// shot.c planner MUST NEVER drop missing bin 96 (1505 / 108.2831 mm, nominal
// 95.9952 m/s, exact upper 96.000015 m/s) or discontinuous bin 35/36
// (1250 / 40.61 mm, width diff 11 us > 10 us)!
static bool v142_f1_translation_invariance_through_planner(void) {
    CHECK(!lut_test_override_active());
    const size_t starts[3] = { 376u, 525u, 1050u };
    const struct { uint16_t peak; float path_mm; bool expect_missing; } cases[2] = {
        { 1505u, 108.2831f, true  },
        { 1250u,  40.61f,   false },
    };
    for (size_t ci = 0; ci < 2u; ci++) {
        for (size_t si = 0; si < 3u; si++) {
            const size_t st = starts[si];
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = cases[ci].path_mm;
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = (k >= st && k < st + 141u) ? cases[ci].peak : 100u;
            }
            const uint64_t age_us = (uint64_t)st * 8u + 12u;
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - (age_us + 600u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - age_us;
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = age_us;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_step(); shot_step(); shot_step(); shot_step();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED);
            CHECK(r->refined.speed_valid && r->used_fallback && r->interval_rejected);
            CHECK(r->lut_bin == STROBE_LUT_NO_BIN && r->profile.count == 8u);
            if (cases[ci].expect_missing) {
                CHECK(r->refined.speed_mps < 96.0f && r->refined.speed_hi_mps >= 96.0f);
                CHECK((r->lut_flags & STROBE_LUT_F_MISSING) != 0u);
            } else {
                CHECK(r->refined.speed_mps >= 36.0f && r->refined.speed_lo_mps < 36.0f);
                CHECK((r->lut_flags & STROBE_LUT_F_MISSING) == 0u);
            }
        }
    }
    return true;
}

static int64_t shot_supply_target_us(float speed_mps, float x_ref_mm, uint32_t first_slot_offset_us) {
    strobe_first_delay_t fd = strobe_compute_first_delay(
        speed_mps, STROBE_EXIT_CENTER_MM, x_ref_mm,
        STROBE_LUT_READINESS_US, STROBE_LUT_DELAY_US,
        first_slot_offset_us, 0u);
    return fd.late ? -(int64_t)fd.late_us : (int64_t)fd.first_delay_us;
}

static void shot_supply_step_to_idle(void) {
    for (int i = 0; i < 200 && shot_state() != SHOT_IDLE; i++) {
        if (shot_state() == SHOT_ANALYSING) g_now_us += 200u;
        shot_step();
    }
}

// V142-F2: Non-monotonic separately-rounded launch targets for nonzero first slot
// (synthetic NO_SLOT0 RH bin 9 via lut_test_shim.c, s0 = 2, positive shipping
// aperiodic slot offset strobe_lut_slot_pos_um(2) = 114,000 um + negative travel time):
//   1. Below-200 endpoint control (10.20 mm / x_ref=99.555: endpoints 199 us apart
//      < 200 us, while representable interior speeds 9.010075569 / 9.340818405 m/s hit
//      201 us apart!) AND 200-endpoint control (10.22 mm / x_ref=99.210: endpoints
//      200 us apart, interior bound 202 us) in BOTH orders -> MUST fall back to D4
//      (used_fallback=true, interval_rejected=true, lut_flags=0x00)!
//      Numerical endpoint-diff premise is explicitly asserted so coordinate drift cannot turn
//      the below-200 control into an endpoint-only refusal.
//   2. Clean tight RH bin 9 positive control (x_ref=80.15, no shelf -> spread ~2 us)
//      AND same-signed RH bin 9 positive control (x_ref=36.3, 1-sample shelf) -> clean bin 9!
static const strobe_lut_bin_t k_syn_noslot0_bin9 = {
    { 0u, 0u, 31u, 38u, 51u, 100u, 0u, 0u, 0u, 0u }, STROBE_LUT_F_NO_SLOT0
};

static bool v142_f2_interior_nonmonotonic_launch_timing_body(void) {
    const struct { float path_mm; float x_ref; int64_t expect_ep_diff; } neg[2] = {
        { 10.20f, 99.555f, 199 },
        { 10.22f, 99.210f, 200 },
    };
    for (size_t ni = 0; ni < 2u; ni++) {
        for (int order = 0; order < 2; order++) {
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = neg[ni].path_mm;
            shot_cfg_t scfg;
            shot_cfg_default(&scfg);
            scfg.x_ref_mm     = neg[ni].x_ref;
            scfg.pattern_mode = STROBE_PAT_LUT;
            shot_set_cfg(&scfg);
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = 100u;
            }
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = (k < 382u) ? 1100u : 2100u; // 6-sample half-height shelf
                size_t kk = (order == 0) ? k : (893u - k);
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = val;
            }
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_supply_step_to_idle();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED);
            CHECK(r->refined.speed_valid && r->used_fallback && r->interval_rejected);
            CHECK(r->lut_bin == STROBE_LUT_NO_BIN && r->profile.count == 8u);
            CHECK((r->lut_flags & STROBE_LUT_F_MISSING) == 0u);

            // Assert the exact endpoint-diff premise so the interior guard is proved necessary.
            strobe_pattern_cfg_t pcfg;
            strobe_pattern_result_t plo, phi;
            strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
            CHECK(strobe_build_pattern(&pcfg, r->refined.speed_lo_mps, &plo) == STROBE_PLAN_OK && !plo.used_fallback);
            CHECK(strobe_build_pattern(&pcfg, r->refined.speed_hi_mps, &phi) == STROBE_PLAN_OK && !phi.used_fallback);
            const int64_t t_lo = shot_supply_target_us(r->refined.speed_lo_mps, neg[ni].x_ref, plo.first_slot_offset_us);
            const int64_t t_hi = shot_supply_target_us(r->refined.speed_hi_mps, neg[ni].x_ref, phi.first_slot_offset_us);
            const int64_t ep_diff = (t_lo >= t_hi) ? (t_lo - t_hi) : (t_hi - t_lo);
            CHECK(ep_diff == neg[ni].expect_ep_diff);
            if (ni == 0u) {
                CHECK(ep_diff < 200);
                // Verify two concrete representable interior float speeds inside [v_lo, v_hi]
                // exceed 200 us spread (5,658 - 5,457 = 201 us > 200 us).
                const float v_in_lo = 9.010075569f;
                const float v_in_hi = 9.340818405f;
                CHECK(v_in_lo >= r->refined.speed_lo_mps && v_in_hi <= r->refined.speed_hi_mps);
                strobe_pattern_result_t pin_lo, pin_hi;
                CHECK(strobe_build_pattern(&pcfg, v_in_lo, &pin_lo) == STROBE_PLAN_OK);
                CHECK(strobe_build_pattern(&pcfg, v_in_hi, &pin_hi) == STROBE_PLAN_OK);
                const int64_t ti_lo = shot_supply_target_us(v_in_lo, neg[ni].x_ref, pin_lo.first_slot_offset_us);
                const int64_t ti_hi = shot_supply_target_us(v_in_hi, neg[ni].x_ref, pin_hi.first_slot_offset_us);
                CHECK((ti_lo - ti_hi) > 200);
            }
        }
    }

    // Positive controls in RH bin 9 (s0 = 2, 4 pulses):
    //   (a) clean tight rectangle with opposite-signed x_ref=80.15 (spread ~2 us <= 200 us)
    //   (b) same-signed x_ref=36.3 with 1-sample shelf (spread ~86 us <= 200 us)
    const struct { float x_ref; size_t shelf; } pos[2] = {
        { 80.15f, 0u },
        { 36.30f, 1u },
    };
    for (size_t pi = 0; pi < 2u; pi++) {
        reset_all();
        CHECK(bring_up_running_with_pi());
        g_beam_on = true;
        g_path_mm = 10.50f; // 10.50 / 1.136 = 9.24 m/s (cleanly inside RH bin 9)
        shot_cfg_t scfg;
        shot_cfg_default(&scfg);
        scfg.x_ref_mm     = pos[pi].x_ref;
        scfg.pattern_mode = STROBE_PAT_LUT;
        shot_set_cfg(&scfg);
        CHECK(shot_arm(true));
        fill_ring_5vin(3250u);
        s_ring_wrapped = true;
        g_ring_w = 8192u;
        s_ring_prev_w = 8180u;
        ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
        s_ring_last_poll_us = g_now_us - 24u;
        g_ring_moving = true;
        for (size_t k = 0u; k < 2048u; k++) {
            size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
            uint16_t val = 100u;
            if (k >= 376u && k <= 517u) val = (k < 376u + pos[pi].shelf) ? 1100u : 2100u;
            s_ring[idx] = val;
        }
        memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
        g_det_ev_next.seq = 1u;
        g_det_ev_next.t_last_fall_min_us  = g_now_us - 3612u;
        g_det_ev_next.t_last_fall_max_us  = g_now_us - 3012u;
        g_det_ev_next.fall_uncertainty_us = 600u;
        g_det_ev_next.t_ref_us            = g_now_us;
        g_det_ev_next.age_us              = 3012u;
        g_det_ev_next.cmp_transit_us      = 2000u;
        g_det_ev_next.fragments           = 1u;
        g_det_ev_pending = true;

        shot_supply_step_to_idle();
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->end == SHOT_END_FIRED && r->refined.speed_valid);
        CHECK(!r->used_fallback && !r->interval_rejected && r->lut_bin == 9u && r->profile.count == 4u);
    }
    return true;
}

static bool v142_f2_interior_nonmonotonic_launch_timing(void) {
    lut_test_override_set(STROBE_HAND_RH, 9u, &k_syn_noslot0_bin9);
    const bool ok = v142_f2_interior_nonmonotonic_launch_timing_body();
    lut_test_override_clear();
    return ok;
}

// v1.69 Item 4: Exact non-monotonic interior launch-timing boundary for
// aperiodic synthetic NO_SLOT0 RH bin 9 (s0 = 2 -> real shipping strobe_lut_slot_pos_um(2) = 114,000 um):
//   - shelf=6, path=10.20 mm, x_ref=99.555 mm -> endpoints 199 us < 200 us,
//     interior spread 201 us > 200 us (old uniform 2*47331=94,662 um gives ~122 us <= 200 us!).
//   - MUST fall back to D4 (used_fallback=true, interval_rejected=true, lut_flags=0x00).
//   - Tight positive control (path=10.50 mm, x_ref=99.555 mm, shelf=0) certifies clean RH bin 9!
static bool v169_item4_nonuniform_lut_slot_coeff_plan_interval_body(void) {
    CHECK(strobe_lut_slot_pos_um(2u) == 114000u);
    for (int is_neg = 0; is_neg < 2; is_neg++) {
        for (int order = 0; order < 2; order++) {
            reset_all();
            CHECK(bring_up_running_with_pi());
            g_beam_on = true;
            g_path_mm = is_neg ? 10.20f : 10.50f;
            shot_cfg_t scfg;
            shot_cfg_default(&scfg);
            scfg.x_ref_mm     = 99.555f;
            scfg.pattern_mode = STROBE_PAT_LUT;
            shot_set_cfg(&scfg);
            CHECK(shot_arm(true));
            fill_ring_5vin(3250u);
            s_ring_wrapped = true;
            g_ring_w = 8192u;
            s_ring_prev_w = 8180u;
            ring_cad_seed(g_now_us - 24u, g_now_us - 24u, 0u, 0u);
            s_ring_last_poll_us = g_now_us - 24u;
            g_ring_moving = true;
            for (size_t k = 0u; k < 2048u; k++) {
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - k * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = 100u;
            }
            const size_t shelf = is_neg ? 6u : 0u;
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = (k < 376u + shelf) ? 1100u : 2100u;
                size_t kk = (order == 0) ? k : (893u - k);
                size_t idx = (8184u + 2u + ADC_RING_SAMPLES - kk * 4u) & (ADC_RING_SAMPLES - 1u);
                s_ring[idx] = val;
            }
            memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
            g_det_ev_next.seq = 1u;
            g_det_ev_next.t_last_fall_min_us  = g_now_us - ((order == 0) ? 3612u : 3412u);
            g_det_ev_next.t_last_fall_max_us  = g_now_us - ((order == 0) ? 3012u : 2812u);
            g_det_ev_next.fall_uncertainty_us = 600u;
            g_det_ev_next.t_ref_us            = g_now_us;
            g_det_ev_next.age_us              = (order == 0) ? 3012u : 2812u;
            g_det_ev_next.cmp_transit_us      = 2000u;
            g_det_ev_next.fragments           = 1u;
            g_det_ev_pending = true;

            shot_supply_step_to_idle();
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_FIRED && r->refined.speed_valid);
            if (is_neg) {
                CHECK(r->used_fallback && r->interval_rejected);
                CHECK(r->lut_bin == STROBE_LUT_NO_BIN && r->profile.count == 8u);
                CHECK((r->lut_flags & STROBE_LUT_F_MISSING) == 0u);
                strobe_pattern_cfg_t pcfg;
                strobe_pattern_result_t plo, phi;
                strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
                CHECK(strobe_build_pattern(&pcfg, r->refined.speed_lo_mps, &plo) == STROBE_PLAN_OK);
                CHECK(strobe_build_pattern(&pcfg, r->refined.speed_hi_mps, &phi) == STROBE_PLAN_OK);
                const int64_t t_lo = shot_supply_target_us(r->refined.speed_lo_mps, 99.555f, plo.first_slot_offset_us);
                const int64_t t_hi = shot_supply_target_us(r->refined.speed_hi_mps, 99.555f, phi.first_slot_offset_us);
                const int64_t ep_diff = (t_lo >= t_hi) ? (t_lo - t_hi) : (t_hi - t_lo);
                CHECK(ep_diff == 199);
            } else {
                CHECK(!r->used_fallback && !r->interval_rejected);
                CHECK(r->lut_bin == 9u && r->profile.count == 4u);
                CHECK(r->profile.width_us[0] >= 10u);
            }
        }
    }
    return true;
}

static bool v169_item4_nonuniform_lut_slot_coeff_plan_interval(void) {
    lut_test_override_set(STROBE_HAND_RH, 9u, &k_syn_noslot0_bin9);
    const bool ok = v169_item4_nonuniform_lut_slot_coeff_plan_interval_body();
    lut_test_override_clear();
    return ok;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(v131_f8_armed_supply_loss_real_shot_adc_fsm),
        TEST(v131_f3_e2e_moving_vs_stationary_and_decoy),
        TEST(v132_f2_paired_counterexample_through_planner),
        TEST(v133_f2_valley_lift_and_shallow_hump_through_planner),
        TEST(v134_f1_valley_sweep_both_orders_and_clean_controls),
        TEST(v135_f1_high_shoulder_through_planner),
        TEST(v136_f1_overlapping_dwell_leader_pair_through_planner),
        TEST(v137_f1_cutoff_boundary_perturbation_through_planner),
        TEST(v138_f1_stepped_shelf_and_peak_noise_through_planner),
        TEST(v139_f1_crossing_ambiguity_through_planner),
        TEST(v140_f1_plan_interval_equivalence_and_shelf_sweep),
        TEST(v140_f2_unobserved_newest_edge_through_planner),
        TEST(v141_f1_fixed_mode_timing_and_n1_flags),
        TEST(v141_f2_outward_endpoint_rounding_through_planner),
        TEST(v141_f3_terminal_reentry_through_planner),
        TEST(v142_f1_translation_invariance_through_planner),
        TEST(v142_f2_interior_nonmonotonic_launch_timing),
        TEST(v169_item4_nonuniform_lut_slot_coeff_plan_interval),
#undef TEST
    };
    if (argc == 2) {
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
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
