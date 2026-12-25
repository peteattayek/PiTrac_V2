// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Host tests for V132-F1, V132-N1, V132-N2, V132-N4 through the common USB/Pi
// CLI command handlers copied VERBATIM from src/cli.c (`cmd_beam`,
// `cmd_threshold`, `cmd_shot`, `print_shot`, `cmd_strobe_prof`), linked against
// REAL UNCHANGED src/beam.c, REAL src/shot.c, REAL src/camera.c, REAL
// src/strobe.c, REAL src/service.c, and REAL src/detect_shot.c.

#include "adc_engine.h"
#include "beam.h"
#include "board.h"
#include "cam_plan.h"
#include "camera.h"
#include "detect.h"
#include "detect_shot.h"
#include "dma_safe.h"
#include "pio_alloc.h"
#include "power_fsm.h"
#include "safe_state.h"
#include "service.h"
#include "shot.h"
#include "strobe.h"
#include "strobe_live.h"
#include "strobe_lut.h"
#include "strobe_plan.h"
#include "strobe_profile.h"

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/pwm.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "cam_handshake.pio.h"
#include "strobe_burst.pio.h"
#include "strobe_gate.pio.h"
#include "strobe_tail.pio.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t io[48]; } mock_pads_hw_t;
static mock_pads_hw_t g_pads_hw;
static mock_pads_hw_t *const pads_bank0_hw = &g_pads_hw;
#define PADS_BANK0_GPIO0_ISO_BITS (1u << 8)

static const char *test_name;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #cond); \
        return false; \
    } \
} while (0)

// ---------------------------------------------------------------------------
// Captured CLI output buffer
// ---------------------------------------------------------------------------
static char   g_out[8192];
static size_t g_out_n;

static void out_clear(void) { g_out_n = 0u; g_out[0] = '\0'; }

static unsigned blocking_after_arm;
static unsigned arm_ack_count;
void pi_link_arm_ack(const char *msg, bool live) {
    (void)live;
    arm_ack_count++;
    snprintf(g_out, sizeof g_out, "%s", msg);
    g_out_n = strlen(g_out);
}
void pi_link_probe_ack(void) { pi_link_arm_ack("shot probe accepted.\n", true); }
static int cli_cap_printf(const char *fmt, ...) {
    if (shot_state() != SHOT_IDLE) blocking_after_arm++;
    va_list ap;
    va_start(ap, fmt);
    int n = 0;
    if (g_out_n + 1u < sizeof g_out) {
        n = vsnprintf(g_out + g_out_n, sizeof g_out - g_out_n, fmt, ap);
        if (n > 0) {
            size_t avail = sizeof g_out - 1u - g_out_n;
            g_out_n += ((size_t)n < avail) ? (size_t)n : avail;
            g_out[g_out_n] = '\0';
        }
    }
    va_end(ap);
    return n;
}

// ---------------------------------------------------------------------------
// Hardware & peripheral stand-ins (GPIO, PWM, PIO, DMA, clock, power, detect)
// ---------------------------------------------------------------------------
static uint64_t g_now_us = 1000000u;

uint32_t clock_get_hz(int c) { (void)c; return SYSCLK_HZ; }
uint64_t time_us_64(void) { return g_now_us; }
absolute_time_t get_absolute_time(void) { return g_now_us; }
uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
void sleep_ms(uint32_t ms) { g_now_us += (uint64_t)ms * 1000u; }
void sleep_us(uint64_t us) { g_now_us += us; }
void busy_wait_us(uint64_t us) { g_now_us += us; }
void tight_loop_contents(void) { g_now_us++; }
int getchar_timeout_us(uint32_t us) { (void)us; return -1; }
void watchdog_update(void) {}
void watchdog_enable(uint32_t ms, bool pause) { (void)ms; (void)pause; }
void watchdog_disable(void) {}
uint32_t save_and_disable_interrupts(void) { return 0u; }
void restore_interrupts(uint32_t s) { (void)s; }
void standin_hard_assert(int ok, const char *what, const char *file, int line) {
    if (!ok) {
        fprintf(stderr, "hard_assert(%s) failed at %s:%d\n", what, file, line);
        abort();
    }
}

// GPIO model
typedef struct { gpio_function_t fn; bool out, dir, pad; } pin_model_t;
static pin_model_t g_pin[48];
void gpio_init(uint p) { if (p < 48u) g_pin[p].fn = GPIO_FUNC_SIO; }
void gpio_put(uint p, bool v) { if (p < 48u) { g_pin[p].out = v; if (g_pin[p].dir) g_pin[p].pad = v; } }
void gpio_set_dir(uint p, bool out) { if (p < 48u) { g_pin[p].dir = out; if (out) g_pin[p].pad = g_pin[p].out; } }
void gpio_set_function(uint p, gpio_function_t fn) { if (p < 48u) g_pin[p].fn = fn; }
gpio_function_t gpio_get_function(uint p) { return p < 48u ? g_pin[p].fn : GPIO_FUNC_NULL; }
bool gpio_is_dir_out(uint p) { return p < 48u ? g_pin[p].dir : false; }
bool gpio_get_out_level(uint p) { return p < 48u ? g_pin[p].out : false; }
bool gpio_get(uint p) { return p < 48u ? g_pin[p].pad : false; }
void gpio_pull_up(uint p) { (void)p; }
void gpio_pull_down(uint p) { (void)p; }
void gpio_disable_pulls(uint p) { (void)p; }

// PWM stand-in (used by REAL unchanged src/beam.c)
static pwm_hw_t g_pwm;
pwm_hw_t *pwm_hw = &g_pwm;
uint16_t pwm_get_counter(uint s) { return s < 12u ? (uint16_t)g_pwm.slice[s].ctr : 0u; }
uint pwm_gpio_to_slice_num(uint p) {
    if (p >= 32u) return 8u + (((p - 32u) >> 1) & 3u);
    return (p >> 1) & 7u;
}
uint pwm_gpio_to_channel(uint p) { return p & 1u; }
pwm_config pwm_get_default_config(void) { pwm_config c = {0}; return c; }
void pwm_config_set_clkdiv_int(pwm_config *c, uint d) { c->div = d << 4; }
void pwm_config_set_wrap(pwm_config *c, uint16_t w) { c->top = w; }
void pwm_init(uint s, const pwm_config *c, bool start) {
    if (s < 12u) {
        g_pwm.slice[s].div = c->div;
        g_pwm.slice[s].top = c->top;
        g_pwm.slice[s].csr = start ? 1u : 0u;
        if (start) g_pwm.en |= (1u << s); else g_pwm.en &= ~(1u << s);
    }
}
void pwm_set_chan_level(uint s, uint ch, uint16_t lvl) {
    if (s >= 12u) return;
    if (ch == 0u) g_pwm.slice[s].cc = (g_pwm.slice[s].cc & 0xFFFF0000u) | lvl;
    else          g_pwm.slice[s].cc = (g_pwm.slice[s].cc & 0x0000FFFFu) | ((uint32_t)lvl << 16);
}
void pwm_set_counter(uint s, uint16_t v) { if (s < 12u) g_pwm.slice[s].ctr = v; }
void pwm_set_enabled(uint s, bool en) {
    if (s >= 12u) return;
    if (en) { g_pwm.en |= (1u << s); g_pwm.slice[s].csr |= 1u; }
    else    { g_pwm.en &= ~(1u << s); g_pwm.slice[s].csr &= ~1u; }
}

// PIO stand-in (used by REAL strobe.c and REAL camera.c)
pio_hw_t standin_pio[3];
static uint blk(PIO p) { return (uint)(p - standin_pio); }
static bool g_pio_sm_en[3][4];
static uint g_pio_pc[3][4];
static uint g_pio_tx[3][4];
static uint32_t g_pio_irq[3];
static uint32_t g_pio_rx[3][4][8];
static uint g_pio_rx_n[3][4];

const pio_program_t strobe_burst_program = {
    strobe_burst_program_instructions, (uint8_t)count_of(strobe_burst_program_instructions), -1
};
const pio_program_t strobe_gate_program = {
    strobe_gate_program_instructions, (uint8_t)count_of(strobe_gate_program_instructions), -1
};
const pio_program_t strobe_tail_program = {
    strobe_tail_program_instructions, (uint8_t)count_of(strobe_tail_program_instructions), -1
};
const pio_program_t cam_handshake_program = {
    cam_handshake_program_instructions, (uint8_t)count_of(cam_handshake_program_instructions), -1
};
void strobe_burst_program_init(PIO p, uint sm, uint off, uint pin) { (void)p; (void)sm; (void)off; (void)pin; }
void strobe_tail_configure_sm(PIO p, uint sm, uint out_pin, uint cam_trig_pin) { (void)p; (void)sm; (void)out_pin; (void)cam_trig_pin; }
void cam_handshake_program_init(PIO p, uint sm, uint off, uint t, uint s0, uint s1) {
    (void)p; (void)sm; (void)off; (void)t; (void)s0; (void)s1;
}

uint pio_get_index(PIO p) { return blk(p); }
uint pio_get_funcsel(PIO p) { return (uint)(GPIO_FUNC_PIO0 + blk(p)); }
uint pio_get_gpio_base(PIO p) { (void)p; return 0u; }
void pio_sm_claim(PIO p, uint sm) { (void)p; (void)sm; }
int  pio_add_program(PIO p, const pio_program_t *prog) { (void)p; return 32 - (int)prog->length; }
int  pio_add_program_at_offset(PIO p, const pio_program_t *prog, uint off) { (void)p; (void)prog; return (int)off; }
void pio_sm_set_enabled(PIO p, uint sm, bool en) {
    g_pio_sm_en[blk(p)][sm] = en;
    if (en) p->ctrl |= (1u << sm); else p->ctrl &= ~(1u << sm);
}
void pio_sm_clear_fifos(PIO p, uint sm) { g_pio_tx[blk(p)][sm] = 0u; g_pio_rx_n[blk(p)][sm] = 0u; }
void pio_sm_restart(PIO p, uint sm) { (void)p; (void)sm; }
void pio_sm_clkdiv_restart(PIO p, uint sm) { (void)p; (void)sm; }
uint pio_encode_jmp(uint addr) { return addr & 31u; }
void pio_sm_exec(PIO p, uint sm, uint instr) { g_pio_pc[blk(p)][sm] = instr & 31u; }
void pio_sm_set_pins_with_mask(PIO p, uint sm, uint32_t v, uint32_t m) { (void)p; (void)sm; (void)v; (void)m; }
void pio_sm_set_pindirs_with_mask(PIO p, uint sm, uint32_t d, uint32_t m) { (void)p; (void)sm; (void)d; (void)m; }
void pio_gpio_init(PIO p, uint pin) { if (pin < 48u) g_pin[pin].fn = (gpio_function_t)(GPIO_FUNC_PIO0 + blk(p)); }
uint pio_get_dreq(PIO p, uint sm, bool tx) { (void)p; (void)sm; (void)tx; return 0u; }
uint pio_sm_get_pc(PIO p, uint sm) { return g_pio_pc[blk(p)][sm]; }
uint pio_sm_get_tx_fifo_level(PIO p, uint sm) { return g_pio_tx[blk(p)][sm]; }
uint pio_sm_get_rx_fifo_level(PIO p, uint sm) { return g_pio_rx_n[blk(p)][sm]; }
bool pio_sm_is_rx_fifo_empty(PIO p, uint sm) { return g_pio_rx_n[blk(p)][sm] == 0u; }
uint32_t pio_sm_get(PIO p, uint sm) {
    uint b = blk(p);
    if (g_pio_rx_n[b][sm] == 0u) return 0u;
    uint32_t w = g_pio_rx[b][sm][0];
    for (uint i = 1u; i < g_pio_rx_n[b][sm]; i++) g_pio_rx[b][sm][i - 1u] = g_pio_rx[b][sm][i];
    g_pio_rx_n[b][sm]--;
    return w;
}
void pio_sm_put(PIO p, uint sm, uint32_t v) { (void)p; (void)sm; (void)v; }
bool pio_interrupt_get(PIO p, uint i) { return (g_pio_irq[blk(p)] & (1u << i)) != 0u; }
void pio_interrupt_clear(PIO p, uint i) { g_pio_irq[blk(p)] &= ~(1u << i); }
void pio_set_irq0_source_enabled(PIO p, uint s, bool en) { (void)p; (void)s; (void)en; }
void irq_set_exclusive_handler(uint num, irq_handler_t h) { (void)num; (void)h; }
void irq_set_enabled(uint num, bool en) { (void)num; (void)en; }

// DMA stand-in
int dma_claim_unused_channel(bool req) { (void)req; return 3; }
dma_channel_config dma_channel_get_default_config(uint ch) { (void)ch; dma_channel_config c = {0}; return c; }
void channel_config_set_transfer_data_size(dma_channel_config *c, enum dma_channel_transfer_size s) { (void)c; (void)s; }
void channel_config_set_read_increment(dma_channel_config *c, bool i) { (void)c; (void)i; }
void channel_config_set_write_increment(dma_channel_config *c, bool i) { (void)c; (void)i; }
void channel_config_set_dreq(dma_channel_config *c, uint d) { (void)c; (void)d; }
void dma_channel_configure(uint ch, const dma_channel_config *c, volatile void *w,
                           const volatile void *r, uint n, bool trig) {
    (void)ch; (void)c; (void)w; (void)r;
    if (trig) g_pio_tx[0][0] = n < 8u ? n : 8u;
}
dma_stop_t dma_stop_safely(unsigned ch) { (void)ch; dma_stop_t s = { true, false, false, 0u }; return s; }

// Power, fault, ADC, detect stand-ins
static bool         g_rails = true;
static bool         g_pi_present = true;
static bool         g_pi_3v3 = true;
static fault_t      g_fault = FAULT_NONE;
static adc_mode_t   g_adc_mode = ADC_MODE_IDLE;
static bool         g_adc_shot_owned = false;
static hpf_mode_t   g_hpf_mode = HPF_TRACK;
static bool         g_det_armed = false;
static bool         g_det_shot_mode = false;
static float        g_thresh_duty = 0.50f;
static float        g_thresh_vref = 3.30f;
static unsigned     g_thresh_writes = 0u;
static unsigned     g_thresh_sweeps = 0u;
static bool         g_det_ev_pending = false;
static detect_shot_event_t g_det_ev_next;

bool power_rails_ready(void) { return g_rails; }
bool power_pi_present(void) { return g_pi_present; }
bool power_pi_3v3_sensed(void) { return g_pi_3v3; }
bool safe_state_pi_uart_connected(void) { return g_pi_present && g_pi_3v3 && g_rails; }
pstate_t power_fsm_state(void) { return g_rails ? PS_RUNNING : PS_STANDBY; }
const char *power_state_name(pstate_t s) { return s == PS_RUNNING ? "RUNNING" : "STANDBY"; }
void panel_update(void) {}
void panel_onboard_update(void) {}
void panel_notify_shot_triggered(void) {}
void panel_note_test_or_probe(void) {}
void panel_clear_shot_trigger(void) {}
absolute_time_t make_timeout_time_ms(uint32_t ms) { return g_now_us + (uint64_t)ms * 1000u; }
int64_t absolute_time_diff_us(absolute_time_t from, absolute_time_t to) { return (int64_t)to - (int64_t)from; }
typedef struct { uint32_t ctrl; } mock_wd_t;
static mock_wd_t g_wd;
mock_wd_t *mock_watchdog_hw = &g_wd;
size_t adc_ring_written(void) { return 200u; }
bool adc_ring_snapshot(adc_ring_snap_t *s) {
    if (!s) return false;
    memset(s, 0, sizeof(*s));
    s->w = 200u; s->total_samples = 200u; s->t_us = g_now_us; s->gen = 1u;
    return true;
}
bool adc_ring_arm_burst_stop(uint64_t stop_at_us) { (void)stop_at_us; return true; }
bool adc_ring_arm_pre_burst_stop(uint64_t stop_at_us) { (void)stop_at_us; return true; }
bool adc_ring_bind_burst_stop_gen(void) { return true; }
void adc_ring_cancel_burst_stop(void) {}
void adc_ring_release_frozen_burst(void) {}
adc_supply_health_t adc_ring_supply_health(void) { return ADC_SUPPLY_HEALTHY; }
adc_supply_health_t adc_5vin_reentry_poll(adc_ring_snap_t *w) { (void)w; return ADC_SUPPLY_UNHEALTHY; }
bool adc_ring_supply_healthy(void) { return true; }
bool adc_ring_dma_is_unsafe(void) { return false; }
bool adc_ring_on_idle_handoff(void) { return false; }
bool adc_ring_burst_stopped(adc_ring_snap_t *s) { (void)s; return false; }
adc_retarget_t adc_ring_retarget_burst_stop(uint32_t g, uint64_t t) { (void)g; (void)t; return ADC_RETARGET_ARMED; }
bool adc_ring_burst_stop_armed_for(uint32_t g) { (void)g; return true; }
bool adc_engine_start_burst_nb(void) { return true; }
bool adc_ring_request_en_snap(void) { return true; }
bool adc_ring_en_snap_ready(adc_ring_snap_t *s) { (void)s; return true; }
uint32_t adc_ring_generation(void) { return 1u; }
void adc_ring_nb_stop_begin(void) {}
adc_nb_stop_t adc_ring_nb_stop_poll(void) { return ADC_NB_STOP_DONE; }
bool adc_ring_nb_stop_pending(void) { return false; }
void adc_engine_ensure_idle_nb(void) { adc_engine_set_mode(ADC_MODE_IDLE); }
void adc_engine_service(void) {}
void dma_stop_nb_begin(unsigned ch) { (void)ch; }
bool dma_stop_nb_poll(unsigned ch, dma_stop_t *o) { (void)ch; if (o) { o->completed = true; o->read_error = false; o->write_error = false; o->remaining = 0u; } return true; }
size_t adc_ring_nb_copy(unsigned c, uint64_t t, uint16_t *d, size_t n, bool *o, uint64_t *s, size_t *w) {
    (void)c; (void)t; (void)d; (void)n; if (o) *o = false; if (s) *s = 0u; if (w) *w = 0u; return 0u;
}
uint64_t adc_ring_total_samples(void) { return 200u; }
uint32_t adc_cycles_per_sample(void) { return 300u; }
uint16_t detect_threshold_level(void) { return (uint16_t)(g_thresh_duty * 1024.0f); }
bool detect_comparator(void) { return false; }
void power_fsm_step(void) {}
void panel_step(void) {}
void detect_service(void) {}
void pi_link_service(void) {}
fault_t fault_current(void) { return g_fault; }
void fault_raise(fault_t f) { if (g_fault == FAULT_NONE) g_fault = f; }
uint32_t fault_generation(void) { return 0u; }
const char *fault_name(fault_t f) { return f == FAULT_NONE ? "NONE" : "FAULT"; }

void adc_engine_set_mode(adc_mode_t m) { g_adc_mode = m; }
adc_mode_t adc_engine_mode(void) { return g_adc_mode; }
bool adc_ring_running(void) { return g_adc_mode != ADC_MODE_OFF; }
void adc_engine_set_shot_owned(bool owned) { g_adc_shot_owned = owned; }
bool adc_engine_shot_owned(void) { return g_adc_shot_owned; }
bool adc_engine_bench_capture_active(void) { return false; }
uint16_t adc_read_avg(uint ch, uint n) { (void)ch; (void)n; return 500u; }
float adc_read_volts(uint ch, uint n) { (void)ch; (void)n; return 0.40f; }
size_t adc_ring_freeze_copy(uint c, uint64_t s, uint16_t *d, size_t n,
                            bool *o, uint64_t *t, size_t *w) {
    (void)c; (void)s; (void)d; (void)n;
    if (o) *o = false; if (t) *t = g_now_us; if (w) *w = 0u;
    return 0u;
}
uint32_t adc_ring_freeze_flags(void) { return 0u; }
bool adc_armed_snapshot(size_t need, uint16_t *ch5, uint16_t *ch7,
                        size_t cap, adc_armed_snap_meta_t *meta) {
    if (meta) memset(meta, 0, sizeof *meta);
    if (!ch5 || cap == 0u) return false;
    size_t n = (need <= cap) ? need : cap;
    if (n < 600u) n = (cap >= 600u) ? 600u : cap;
    for (size_t i = 0u; i < n; i++) {
        ch5[i] = 100u;
        if (ch7) ch7[i] = 2048u;
    }
    // 42.0 m/s pass: width = 125 samples @ 125 ksps = 1000 us, path = 42 mm.
    for (size_t k = 11u; k <= 135u && k < n; k++) ch5[k] = 2000u;
    // Acoustic spike at k = 250 (~2000 us before ch7[0]) for `shot last` mic printout test.
    if (ch7 && n > 250u) ch7[250] = 2048u + 412u;
    if (meta) {
        meta->valid_samples   = n;
        meta->decim           = 1u;
        meta->rate_hz         = 125000u;
        meta->t_snap_us       = g_now_us;
        meta->t_newest_min_us = g_now_us - 4u;
        meta->t_newest_max_us = g_now_us;
    }
    return true;
}
static size_t   g_synth_off = 0u;
static size_t   g_synth_len = 0u;
static uint64_t g_synth_t0_min = 0u;
static uint64_t g_synth_t0_max = 0u;
static uint16_t g_synth_buf[512];
bool adc_idle_ch5_baseline(uint16_t *scratch, size_t n,
                           uint16_t *mean_out, uint16_t *p2p_out) {
    (void)scratch; (void)n;
    if (g_adc_mode != ADC_MODE_IDLE) return false;
    if (mean_out) *mean_out = 100u;
    if (p2p_out)  *p2p_out  = 0u;
    return true;
}
bool adc_armed_cursor_sync(adc_armed_cursor_t *cur) {
    if (!cur || g_adc_mode != ADC_MODE_ARMED) return false;
    memset(cur, 0, sizeof *cur);
    cur->gen = 1u; cur->synced = true; cur->last_read_us = g_now_us;
    g_synth_off = g_synth_len = 0u;
    return true;
}
bool adc_armed_read_ch5_since(adc_armed_cursor_t *cur, uint16_t *dst,
                              size_t max_samples, adc_armed_ch5_batch_t *batch) {
    if (!batch) return false;
    memset(batch, 0, sizeof *batch);
    if (!cur || !dst || max_samples == 0u || !cur->synced) {
        batch->hw_err = true;
        return false;
    }
    batch->rate_hz     = 125000u;
    batch->t_before_us = g_now_us;
    batch->t_after_us  = g_now_us;
    if (g_det_ev_pending && g_synth_len == 0u) {
        const shot_cfg_t *sc = shot_cfg();
        const uint16_t base = 100u;
        const uint16_t thr_lo = (uint16_t)(base + sc->thr_low_delta);
        const uint16_t delta  = (thr_lo >= 100u) ? 100u : thr_lo;
        size_t n_high = (size_t)((g_det_ev_next.cmp_transit_us + 4u) / 8u);
        if (n_high < 1u) n_high = 1u;
        const size_t q_n = (size_t)((sc->quiet_us + 7u) / 8u) + 1u;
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
    if (g_det_ev_pending && g_synth_off < g_synth_len) {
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
        if (g_synth_off >= g_synth_len) {
            g_det_ev_pending = false;
            g_synth_off      = 0u;
            g_synth_len      = 0u;
        }
    }
    return true;
}
bool adc_armed_read_ch5_ch7_since(adc_armed_cursor_t *cur, uint16_t *ch5_dst,
                                  uint16_t *ch7_dst, size_t max_samples,
                                  adc_armed_ch5_batch_t *batch) {
    bool ok = adc_armed_read_ch5_since(cur, ch5_dst, max_samples, batch);
    if (ok && ch7_dst && batch) {
        for (size_t i = 0u; i < batch->count; i++) ch7_dst[i] = 2048u;
    }
    return ok;
}
bool adc_ring_view(unsigned chan, adc_ring_view_t *v) { (void)chan; (void)v; return false; }
bool adc_ring_view_valid(const adc_ring_view_t *v, size_t oldest_k) { (void)v; (void)oldest_k; return false; }

bool detect_armed(void) { return g_det_armed; }
bool detect_arm_shot(bool on, struct detect_shot_fsm *fsm) {
    (void)fsm;
    if (on) {
        if (g_det_armed) return false;
        g_det_armed = true;
        g_det_shot_mode = true;
        return true;
    }
    if (!g_det_shot_mode) return true;
    g_det_armed = false;
    g_det_shot_mode = false;
    return true;
}
bool detect_shot_step(struct detect_shot_fsm *fsm, struct detect_shot_event *ev) {
    (void)fsm;
    if (!g_det_shot_mode || !g_det_ev_pending) return false;
    g_det_ev_pending = false;
    if (ev) *ev = g_det_ev_next;
    return true;
}
float detect_path_mm(void) { return 42.0f; }
bool detect_hpf_set(hpf_mode_t m) {
    if (!g_rails) return false;
    g_hpf_mode = m;
    gpio_put(PIN_HPF_TOGGLE, m == HPF_TRACK ? HPF_SEL_TRACK : HPF_SEL_HOLD);
    return true;
}
void detect_hpf_safe_off(void) {
    g_hpf_mode = HPF_TRACK;
    gpio_put(PIN_HPF_TOGGLE, 0);
}
hpf_mode_t detect_hpf_mode(void) { return g_hpf_mode; }
bool detect_comparator_high(void) { return false; }
void detect_threshold_set_duty(float d) { g_thresh_duty = d; g_thresh_writes++; }
void detect_threshold_set_volts(float v) { g_thresh_duty = v / g_thresh_vref; g_thresh_writes++; }
void detect_threshold_set_vref(float v) { g_thresh_vref = v; g_thresh_writes++; }
float detect_threshold_duty(void) { return g_thresh_duty; }
float detect_threshold_volts(void) { return g_thresh_duty * g_thresh_vref; }
float detect_threshold_vref(void) { return g_thresh_vref; }
bool detect_threshold_sweep(threshold_sweep_t *out, float lo, float hi, uint16_t steps) {
    (void)lo; (void)hi; (void)steps;
    g_thresh_sweeps++;
    if (out) memset(out, 0, sizeof *out);
    return true;
}

static double cyc_us(uint32_t cyc, uint32_t sys_hz) {
    return sys_hz ? (double)cyc * 1e6 / (double)sys_hz : 0.0;
}

#include "cal.h"
#include "config_store.h"

static const char k_help[] = "MOCK_HELP\n";
static void help_check_undocumented(void) {}
static cal_phase_model_t s_phase_model;

static float g_5vin_scale = 1.063f;
static float g_5vin_raw_v = 4.566f;
static uint32_t g_coalesce_us = DETECT_COALESCE_US;
static float g_path_mm_cfg = 42.0f;
static pitrac_cfg_t g_cfg_ram;
static pitrac_cfg_t g_cfg_flash;
static const char *g_cfg_block_reason = NULL;
static bool g_cfg_saved_flag = false;

bool adc_set_5vin_scale(float s) {
    if (!adc_5vin_scale_valid(s)) return false;
    g_5vin_scale = s;
    return true;
}
float adc_get_5vin_scale(void) { return g_5vin_scale; }
float adc_default_5vin_scale(void) { return 1.063f; }
adc_5vin_status_t adc_5vin_read(float *volts) {
    if (volts) *volts = g_5vin_raw_v * g_5vin_scale;
    return ADC_5VIN_FRESH;
}
uint32_t detect_coalesce_us(void) { return g_coalesce_us; }
void detect_set_coalesce_us(uint32_t us) {
    g_coalesce_us = (us > DETECT_COALESCE_MAX_US) ? DETECT_COALESCE_MAX_US : us;
}
void detect_set_path_mm(float mm) { g_path_mm_cfg = mm > 0.0f ? mm : 0.0f; }
void cfg_defaults(pitrac_cfg_t *c) {
    memset(c, 0, sizeof *c);
    c->magic = CFG_MAGIC; c->version = CFG_VERSION; c->size = sizeof(pitrac_cfg_t);
    c->carrier_hz = SYSCLK_HZ / (CARRIER_TOP_DEFAULT + 1u);
    c->detect_coalesce_us = DETECT_COALESCE_US;
    c->adc5v_scale = 1.063f;
    c->u12b_gain = 14.5f;
    c->hpf_sel_track = 0xffu;
}
const pitrac_cfg_t *cfg(void) { return &g_cfg_ram; }
pitrac_cfg_t *cfg_mut(void) { return &g_cfg_ram; }
const char *cfg_source(void) { return g_cfg_saved_flag ? "slot A" : "defaults"; }
const char *cfg_save_blocked_reason(void) { return g_cfg_block_reason; }
const char *cfg_save_unblock_hint(void) { return g_cfg_block_reason ? "off first" : NULL; }
bool cfg_save(void) {
    if (g_cfg_block_reason) return false;
    g_cfg_ram.seq++;
    g_cfg_flash = g_cfg_ram;
    g_cfg_saved_flag = true;
    return true;
}
void cfg_apply_beam(void) {
    if (beam_freq_allowed(g_cfg_ram.carrier_hz))
        beam_configure(g_cfg_ram.carrier_hz, beam_duty(), g_cfg_ram.demod_phase_ticks);
}
void cfg_apply_threshold(void) { g_thresh_duty = (float)g_cfg_ram.threshold_level / (float)(DAC_TOP + 1u); }
void cfg_apply_shot(void) {
    shot_cfg_t sc; shot_cfg_default(&sc);
    shot_set_cfg(&sc);
}

// Redirect printf inside extracted CLI handlers into g_out[].
#define printf cli_cap_printf
#include "cli_optical_extract.c"
#undef printf

// Test tokenizer/table invoking extracted production CLI handlers (not full
// USB/Pi transport-to-dispatch; production USB and Pi paths share these handlers).
static void run_cli(const char *line) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", line);
    char *argv[40];
    int argc = 0;
    char *p = buf;
    while (*p && argc < 40) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = '\0';
    }
    if (argc == 0) return;
    out_clear();
    if (!strcmp(argv[0], "beam"))      cmd_beam(argc, argv);
    else if (!strcmp(argv[0], "threshold")) cmd_threshold(argc, argv);
    else if (!strcmp(argv[0], "shot")) cmd_shot(argc, argv);
    else if (!strcmp(argv[0], "cam")) cmd_cam(argc, argv);
    else if (!strcmp(argv[0], "gpio")) cmd_gpio(argc, argv);
    else if (!strcmp(argv[0], "help")) cmd_help(argc, argv);
    else if (!strcmp(argv[0], "adc5vcal")) cmd_adc5vcal(argc, argv);
    else if (!strcmp(argv[0], "cfg")) cmd_cfg(argc, argv);
    else if (!strcmp(argv[0], "strobe") && argc >= 2 && !strcmp(argv[1], "prof"))
        cmd_strobe_prof(argc, argv);
}

static void boot_all(void) {
    memset(g_pin, 0, sizeof g_pin);
    for (unsigned p = 0u; p < 48u; p++) g_pin[p].fn = GPIO_FUNC_SIO;
    memset(&g_pwm, 0, sizeof g_pwm);
    memset(standin_pio, 0, sizeof standin_pio);
    memset(g_pio_sm_en, 0, sizeof g_pio_sm_en);
    memset(g_pio_pc, 0, sizeof g_pio_pc);
    memset(g_pio_tx, 0, sizeof g_pio_tx);
    memset(g_pio_irq, 0, sizeof g_pio_irq);
    memset(g_pio_rx_n, 0, sizeof g_pio_rx_n);
    memset(&g_pads_hw, 0, sizeof g_pads_hw);
    g_now_us = 1000000u;
    g_rails = true;
    g_pi_present = true;
    g_pi_3v3 = true;
    g_fault = FAULT_NONE;
    g_adc_mode = ADC_MODE_IDLE;
    g_adc_shot_owned = false;
    g_hpf_mode = HPF_TRACK;
    g_det_armed = false;
    g_det_shot_mode = false;
    g_thresh_duty = 0.50f;
    g_thresh_vref = 3.30f;
    g_thresh_writes = 0u;
    g_thresh_sweeps = 0u;
    g_det_ev_pending = false;

    gpio_set_dir(PIN_HPF_TOGGLE, true);
    gpio_set_dir(PIN_SYSTEM_READY, true);
    gpio_set_dir(PIN_IRQ_OUT, true);
    gpio_set_function(PIN_PULSE_LIMIT_DIS, GPIO_FUNC_SIO);
    gpio_set_dir(PIN_PULSE_LIMIT_DIS, true);
    gpio_put(PIN_PULSE_LIMIT_DIS, 0);
    gpio_set_dir(PIN_STROBE_PULSE, true);
    gpio_put(PIN_STROBE_PULSE, 0);
    gpio_set_dir(PIN_CAM_TRIGGER, true);
    gpio_put(PIN_CAM_TRIGGER, 0);

    beam_init();
    strobe_init();
    g_now_us += 1000000u; // let strobe gate settle
    camera_init();
    shot_init();
}

// V132-F1: Through the common USB/Pi CLI command boundary + REAL beam.c + REAL shot.c:
//  1. `beam duty 0` before arm -> `shot arm` REFUSED, READY stays 0!
//  2. Restore `beam duty 5` -> `shot arm` succeeds, READY == 1!
//  3. `threshold duty/volts/sweep` and `beam duty 10 / freq / phase` while armed ->
//     ALL REFUSED (no threshold write, no sweep, no fabricated trigger edge)!
//  4. Read-only `threshold` status while armed -> ALLOWED!
//  5. `beam duty 0` while armed -> NEVER refused (safety stop!), immediately disarms
//     to SHOT_IDLE and drops READY to 0!
//  6. Positive re-arm after `beam duty 5` succeeds cleanly!
static bool v132_f1_zero_duty_and_threshold_guards(void) {
    boot_all();

    // Turn beam on at 5%, then set duty 0 before arm -> shot arm MUST refuse!
    run_cli("beam on");
    run_cli("beam duty 0");
    CHECK(beam_enabled() && beam_level() == 0u);
    run_cli("shot arm");
    CHECK(strstr(g_out, "REFUSED") != NULL);
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));

    // Restore beam duty to 5% -> shot arm succeeds!
    run_cli("beam duty 5");
    CHECK(beam_enabled() && beam_level() > 0u);
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY));

    // Disruptive threshold setters & sweep while armed -> ALL REFUSED!
    const unsigned w0 = g_thresh_writes, s0 = g_thresh_sweeps;
    run_cli("threshold duty 20");
    CHECK(strstr(g_out, "REFUSED") != NULL && g_thresh_writes == w0);
    run_cli("threshold volts 1.0");
    CHECK(strstr(g_out, "REFUSED") != NULL && g_thresh_writes == w0);
    run_cli("threshold sweep 10 90 4");
    CHECK(strstr(g_out, "REFUSED") != NULL && g_thresh_sweeps == s0);

    // Disruptive nonzero beam setters while armed -> ALL REFUSED!
    const uint32_t lvl_before = beam_level();
    const uint32_t freq_before = beam_actual_freq_hz();
    run_cli("beam duty 10");
    CHECK(strstr(g_out, "REFUSED") != NULL && beam_level() == lvl_before);
    run_cli("beam freq 100000");
    CHECK(strstr(g_out, "REFUSED") != NULL && beam_actual_freq_hz() == freq_before);
    run_cli("beam phase 10");
    CHECK(strstr(g_out, "REFUSED") != NULL);

    // Read-only `threshold` status while armed -> ALLOWED!
    run_cli("threshold");
    CHECK(strstr(g_out, "REFUSED") == NULL && strstr(g_out, "threshold:") != NULL);
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));

    // `beam duty 0` while armed -> safety stop NEVER refused; immediately disarms!
    run_cli("beam duty 0");
    CHECK(strstr(g_out, "REFUSED") == NULL);
    CHECK(beam_level() == 0u);
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));

    // Also verify shot_step() catches direct beam_set_duty(0) while armed!
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    beam_set_duty(0.0f);
    shot_step();
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));

    // Normal re-arm after restoring duty > 0 succeeds!
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    return true;
}

// V132-N1: `shot cfg` mutations refused while armed, read-only allowed, accepted in IDLE.
static bool v132_n1_shot_cfg_refused_while_armed(void) {
    boot_all();
    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);

    const uint32_t q_before = shot_cfg()->quiet_us;
    run_cli("shot cfg quiet 1500");
    CHECK(strstr(g_out, "REFUSED") != NULL);
    CHECK(shot_cfg()->quiet_us == q_before);

    // Direct API guard as well:
    shot_cfg_t c = *shot_cfg();
    c.quiet_us = 1500u;
    shot_set_cfg(&c);
    CHECK(shot_cfg()->quiet_us == q_before);

    // Read-only `shot cfg` while armed succeeds:
    run_cli("shot cfg");
    CHECK(strstr(g_out, "shot cfg :") != NULL);

    // Disarm -> accepted in SHOT_IDLE:
    run_cli("shot disarm");
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("shot cfg quiet 1500");
    CHECK(strstr(g_out, "updated") != NULL);
    CHECK(shot_cfg()->quiet_us == 1500u);
    return true;
}

// V132-N2 & V132-N4:
//  - `print_shot()` for a detected shot prints actual profile pulse count/widths
//    (NOT "DRY burst 0 x 0 us").
//  - `strobe prof lut 5.0` (missing bin 5 -> fallback) prints "applied=none" and
//    "attempted=5" (NOT raw "bin=255").
static bool v132_n2_n4_cam_profile_text_and_strobe_prof_lut(void) {
    boot_all();
    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);

    // Trigger a real detected shot (42.0 m/s -> RH bin 42).
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 80u;
    g_det_ev_next.cmp_transit_us      = 980u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step();
    // Push camera ready + end words and strobe completion.
    g_pio_rx[1][0][0] = 0u; g_pio_rx_n[1][0] = 1u;
    shot_step();
    g_pio_pc[0][0] = 32u - strobe_burst_program.length;
    g_pio_irq[0] |= 1u;
    shot_step();
    g_pio_rx[1][0][0] = CAM_WORD_END; g_pio_rx_n[1][0] = 1u;
    for (int i = 0; i < 6 && shot_state() != SHOT_IDLE; i++) shot_step();

    const shot_result_t *s = shot_last_ref();
    CHECK(s != NULL && !s->test && s->end == SHOT_END_FIRED && s->profile.count > 0u);

    // V132-N2 + V133-N2: Check actual operator-facing `print_shot()` DRY profile
    // line itself (exact prefix, pulse count, p0 width, and mode -- never satisfied
    // by generic "pulses" on the FIRED line!).
    out_clear();
    print_shot(s);
    CHECK(strstr(g_out, "DRY burst 0 x 0 us") == NULL);
    {
        char want_prof[128];
        snprintf(want_prof, sizeof want_prof, "strobe   : DRY profile %lu pulses (p0=%lu us,",
                 (unsigned long)s->profile.count,
                 (unsigned long)(s->profile.count ? s->profile.width_us[0] : 0u));
        CHECK(strstr(g_out, want_prof) != NULL);
        CHECK(strstr(g_out, strobe_pattern_mode_name(s->pattern_mode)) != NULL);
    }

    // The camera status command uses this same printer after live mode exits.
    // Select the label from the historical firing, not the current mode.
    shot_result_t live_result = *s;
    live_result.strobe.live = true;
    live_result.strobe.live_fired = true;
    out_clear();
    print_shot(&live_result);
    CHECK(strstr(g_out, "strobe   : LIVE profile ") != NULL);
    CHECK(strstr(g_out, "DRY profile") == NULL);

    live_result.end = SHOT_END_ABORTED;
    live_result.strobe.tail_cut_reason = STROBE_TAIL_CUT_IRQ_END;
    out_clear();
    print_shot(&live_result);
    CHECK(strstr(g_out, "tail_cut=6") != NULL);

    // V132-N4: Missing bins (`3.0` below 4 m/s and `96.0` above 95 m/s in the 12 deg LUT)
    // print applied=none attempted=<bin>, NOT 255!
    run_cli("strobe prof lut 3.0");
    CHECK(strstr(g_out, "applied=none") != NULL);
    CHECK(strstr(g_out, "attempted=3") != NULL);
    CHECK(strstr(g_out, "255") == NULL);

    run_cli("strobe prof lut 96.0");
    CHECK(strstr(g_out, "applied=none") != NULL);
    CHECK(strstr(g_out, "attempted=96") != NULL);
    CHECK(strstr(g_out, "255") == NULL);

    // Positive controls: `strobe prof lut 5.0` and `42.0` print applied=5 / applied=42!
    run_cli("strobe prof lut 5.0");
    CHECK(strstr(g_out, "applied=5") != NULL);
    run_cli("strobe prof lut 42.0");
    CHECK(strstr(g_out, "applied=42") != NULL);
    return true;
}

// V133-F1: Real extracted `cmd_gpio` refuses `gpio 10 1` while SHOT_ARMED,
// keeping READY valid; `gpio 10 0` is always permitted; arming while trigger
// is high is refused.
static bool v133_f1_cli_gpio10_excluded_while_armed(void) {
    boot_all();
    run_cli("beam on");
    run_cli("beam duty 10");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));

    // Manual camera trigger high MUST be refused while SHOT_ARMED!
    run_cli("gpio 10 1");
    CHECK(strstr(g_out, "REFUSED") != NULL);
    CHECK(!camera_trigger_is_high());
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));

    // Safe low (`gpio 10 0`) is always admitted!
    run_cli("gpio 10 0");
    CHECK(strstr(g_out, "REFUSED") == NULL);
    CHECK(!camera_trigger_is_high());

    // Disarm -> `gpio 10 1` succeeds -> `shot arm` refused while trigger high!
    run_cli("shot disarm");
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("gpio 10 1");
    CHECK(camera_trigger_is_high());
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));

    // Lower trigger -> re-arm succeeds!
    run_cli("gpio 10 0");
    CHECK(!camera_trigger_is_high());
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    run_cli("shot disarm");
    return true;
}

// WP5: Real production CLI live dispatch allowlist (`allowed_while_live` +
// `allowed_while_shot_busy` copied verbatim from src/cli.c) + `cmd_shot` (F1/F3):
//   - With live ON and proven gate: `shot arm live` is admitted by production
//     live dispatch and enters SHOT_SETTLING!
//   - Plain dry `shot arm`, `shot cfg <mut>`, `beam on`, `detect arm`, `cam shot`
//     are REFUSED by production live dispatch while live is active!
//   - Safe read-only/disarm forms (`shot`, `shot disarm`, `shot last`, `shot cfg`)
//     are admitted while live!
//   - While `shot_busy()`, `help` is blocked (`allowed_while_shot_busy == false`)
//     so 11 KB UART output cannot stall live readback, while emergency stops stay open!
static bool wp5_cli_shot_arm_dry_vs_live(void) {
    boot_all();
    run_cli("beam on");
    run_cli("beam duty 10");

    // `shot arm live` refused when strobe live is OFF!
    run_cli("shot arm live");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_state() == SHOT_IDLE && !shot_armed_live());

    // Bogus arg arms nothing!
    run_cli("shot arm bogus");
    CHECK(strstr(g_out, "NOTHING ARMED") != NULL && shot_state() == SHOT_IDLE);

    blocking_after_arm = arm_ack_count = 0u;
    // `shot arm` (dry) succeeds and reports dry; `shot` shows dry.
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED && !shot_armed_live());
    CHECK(blocking_after_arm == 0u && arm_ack_count == 1u && strstr(g_out, "shot ARMED"));
    run_cli("shot");
    CHECK(strstr(g_out, "(dry)") != NULL);
    run_cli("shot disarm");
    CHECK(shot_state() == SHOT_IDLE);

    // Arm strobe live (beam off first) and check production `allowed_while_live()`!
    run_cli("beam off");
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(strobe_live_armed());

    // F1: Production dispatch allowlist admits ONLY safe `shot` forms!
    {
        char *a_live[]   = { "shot", "arm", "live" };
        char *a_dry[]    = { "shot", "arm" };
        char *a_bogus[]  = { "shot", "arm", "bogus" };
        char *a_stat[]   = { "shot" };
        char *a_disarm[] = { "shot", "disarm" };
        char *a_last[]   = { "shot", "last" };
        char *a_cfg_ro[] = { "shot", "cfg" };
        char *a_cfg_wr[] = { "shot", "cfg", "hand", "lh" };
        char *a_beam[]   = { "beam", "on" };
        char *a_det[]    = { "detect", "arm" };
        char *a_cam[]    = { "cam", "shot" };
        CHECK(allowed_while_live(3, a_live));
        CHECK(!allowed_while_live(2, a_dry));
        CHECK(!allowed_while_live(3, a_bogus));
        CHECK(allowed_while_live(1, a_stat));
        CHECK(allowed_while_live(2, a_disarm));
        CHECK(allowed_while_live(2, a_last));
        CHECK(allowed_while_live(2, a_cfg_ro));
        CHECK(!allowed_while_live(4, a_cfg_wr));
        CHECK(!allowed_while_live(2, a_beam));
        CHECK(!allowed_while_live(2, a_det));
        CHECK(!allowed_while_live(2, a_cam));
    }

    // F3: While shot_busy(), `help` is blocked while emergency stops stay open!
    {
        char *a_help[]  = { "help" };
        char *a_stat[]  = { "stat" };
        char *a_off[]   = { "off" };
        char *a_foff[]  = { "forceoff" };
        char *a_soff[]  = { "strobe", "off" };
        char *a_sloff[] = { "strobe", "live", "off" };
        CHECK(!allowed_while_shot_busy(1, a_help));
        CHECK(!allowed_while_shot_busy(1, a_stat));
        CHECK(allowed_while_shot_busy(1, a_off));
        CHECK(allowed_while_shot_busy(1, a_foff));
        CHECK(allowed_while_shot_busy(2, a_soff));
        CHECK(allowed_while_shot_busy(3, a_sloff));
    }

    // Dry `shot arm` MUST refuse while live; unproven gate 0 refuses `shot arm live`!
    run_cli("shot arm");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_state() == SHOT_IDLE);
    run_cli("shot arm live");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_state() == SHOT_IDLE);
    strobe_live_disarm();
    return true;
}

// W1-4 & W1-7: Raw `gpio 33 1` refused when rails are down (never back-feeds U14);
// `allowed_while_shot_busy()` enforces exact argc for all 4 stop forms so malformed
// variants like `strobe live off extra` cannot bypass the busy-shot guard.
static bool w1_4_gpio33_rail_safe_and_w1_7_busy_parser(void) {
    boot_all();

    // W1-4: With rails down, `gpio 33 1` MUST be refused and GPIO33 stays 0!
    g_rails = false;
    gpio_put(PIN_HPF_TOGGLE, false);
    run_cli("gpio 33 1");
    CHECK(strstr(g_out, "REFUSED") != NULL);
    CHECK(!gpio_get_out_level(PIN_HPF_TOGGLE));

    // `gpio 33 0` stays safe even when rails are down.
    run_cli("gpio 33 0");
    CHECK(strstr(g_out, "gpio33 <- 0") != NULL && !gpio_get_out_level(PIN_HPF_TOGGLE));

    // With rails up and shot IDLE, `gpio 33 1` routes through detect_hpf_set() and works.
    g_rails = true;
    run_cli("gpio 33 1");
    CHECK(strstr(g_out, "gpio33 <- 1") != NULL && gpio_get_out_level(PIN_HPF_TOGGLE));
    CHECK(detect_hpf_mode() == HPF_HOLD);
    run_cli("gpio 33 0");
    CHECK(!gpio_get_out_level(PIN_HPF_TOGGLE) && detect_hpf_mode() == HPF_TRACK);

    // W1-7: Exact argc enforcement in allowed_while_shot_busy()
    {
        char *ok_off[]      = { "off" };
        char *ok_foff[]     = { "forceoff" };
        char *ok_soff[]     = { "strobe", "off" };
        char *ok_sloff[]    = { "strobe", "live", "off" };
        char *bad_off[]     = { "off", "extra" };
        char *bad_foff[]    = { "forceoff", "confirm" };
        char *bad_soff[]    = { "strobe", "off", "extra" };
        char *bad_sloff[]   = { "strobe", "live", "off", "extra" };
        char *bad_slon[]    = { "strobe", "live", "on" };
        CHECK(allowed_while_shot_busy(1, ok_off));
        CHECK(allowed_while_shot_busy(1, ok_foff));
        CHECK(allowed_while_shot_busy(2, ok_soff));
        CHECK(allowed_while_shot_busy(3, ok_sloff));
        CHECK(!allowed_while_shot_busy(2, bad_off));
        CHECK(!allowed_while_shot_busy(2, bad_foff));
        CHECK(!allowed_while_shot_busy(3, bad_soff));
        CHECK(!allowed_while_shot_busy(4, bad_sloff));
        CHECK(!allowed_while_shot_busy(3, bad_slon));
    }
    return true;
}

// W1-2, W1-6, W1-12, W1-13 CLI tests against verbatim extracted src/cli.c handlers.
static bool w1_2_w1_6_w1_12_w1_13_cli_guards_and_cfg_default(void) {
    boot_all();

    // W1-2: CLI `adc5vcal` rejects out-of-envelope trim (USB-only raw 4.566 V
    // told it is "5.20 V" -> implied scale 1.139 > 1.095 -> REFUSED!) while
    // accepting Board 5's real trim (raw 4.865 V, DMM 5.200 V -> 1.0688).
    g_adc_mode = ADC_MODE_IDLE;
    g_5vin_scale = 1.063f;
    g_5vin_raw_v = 2833.0f * (ADC_VREF_V / ADC_FULL_SCALE) * V5IN_DIVIDER; // 4.566 V
    run_cli("adc5vcal 5.20");
    CHECK(strstr(g_out, "REFUSED") != NULL);
    CHECK(fabsf(g_5vin_scale - 1.063f) < 1e-5f);

    g_5vin_raw_v = 5.200f / 1.0688f; // true 5.20 V supply on Board 5
    run_cli("adc5vcal 5.200");
    CHECK(strstr(g_out, "scale <- 1.0688") != NULL);
    CHECK(fabsf(g_5vin_scale - 1.0688f) < 1e-4f);

    // W1-6: print_strobe_result() NEVER prints "NOT FIRED" / "Nothing fired" on
    // STROBE_RUN_READBACK_LOST or when live_fired == true!
    {
        strobe_result_t r;
        memset(&r, 0, sizeof r);
        r.valid = true; r.live = true; r.live_fired = true;
        r.gate = STROBE_GATE_OPENED;
        r.outcome = STROBE_RUN_READBACK_LOST;
        r.burst.count = 2u; r.burst.width_us = 20u; r.burst.gap_us = 1000u;
        r.booked = true; r.booked_mc = 0.36f; r.pin_low_after = true;
        out_clear();
        print_strobe_result(&r);
        CHECK(strstr(g_out, "FIRED") != NULL && strstr(g_out, "readback unusable") != NULL);
        CHECK(strstr(g_out, "NOT FIRED") == NULL && strstr(g_out, "Nothing fired") == NULL);

        // Defense in depth: even if NO_ADC were passed with live_fired=true, never "Nothing fired"
        r.outcome = STROBE_RUN_NO_ADC;
        out_clear();
        print_strobe_result(&r);
        CHECK(strstr(g_out, "NOT FIRED") == NULL && strstr(g_out, "Nothing fired") == NULL);
        CHECK(strstr(g_out, "readback unusable") != NULL);

        // Truly unfired pre-enable NO_ADC still says "NOT FIRED" / "Nothing fired"
        r.live_fired = false; r.gate = STROBE_GATE_CLOSED; r.booked = false;
        out_clear();
        print_strobe_result(&r);
        CHECK(strstr(g_out, "NOT FIRED") != NULL && strstr(g_out, "Nothing fired") != NULL);
    }

    // W1-12: `help` works in SHOT_IDLE, REFUSED in SHOT_ARMED!
    run_cli("help");
    CHECK(strstr(g_out, "MOCK_HELP") != NULL);
    run_cli("beam on");
    run_cli("beam duty 10");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);
    run_cli("help");
    CHECK(strstr(g_out, "REFUSED") != NULL && strstr(g_out, "MOCK_HELP") == NULL);
    // `strobe` and `strobe live` both append the previous shot's full ADC report.
    strobe_live_shot_t prior = {0};
    prior.valid = true;
    prior.meas.detected = true;
    prior.meas.n_pulses = STROBE_BURST_MAX_PULSES;
    prior.meas.verdict = STROBE_VERDICT_OK;
    out_clear();
    print_live_meas(&prior);
    CHECK(g_out_n < 160u && strstr(g_out, "within limits") != NULL);
    run_cli("shot disarm");
    out_clear();
    print_live_meas(&prior);
    CHECK(strstr(g_out, "pulse 16:") != NULL);
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("beam off");

    // W1-13: `cfg default` + `cfg save`:
    //   (a) While a Pi is powered (cfg_save blocked): `cfg default` MUST NOT
    //       mutate live g_5vin_scale (Board 5's 1.0688 stays active!), and
    //       `cfg save` is refused cleanly!
    cfg_defaults(&g_cfg_ram);
    g_cfg_saved_flag = false;
    g_5vin_scale = 1.0688f;
    g_coalesce_us = 1234u;
    g_cfg_block_reason = "a Pi is present";
    run_cli("cfg default");
    CHECK(fabsf(g_5vin_scale - 1.0688f) < 1e-4f); // live scale NOT disturbed under Pi!
    run_cli("cfg save");
    CHECK(strstr(g_out, "REFUSED") != NULL && !g_cfg_saved_flag);
    CHECK(fabsf(g_5vin_scale - 1.0688f) < 1e-4f);

    //   (b) Once quiet (no Pi): `cfg save` after `cfg default` ACTUALLY persists
    //       defaults (1.063f, coalesce 2000) AND applies them to live RAM!
    g_cfg_block_reason = NULL;
    run_cli("cfg save");
    CHECK(strstr(g_out, "saved:") != NULL && g_cfg_saved_flag);
    CHECK(fabsf(g_cfg_flash.adc5v_scale - 1.063f) < 1e-4f);
    CHECK(g_cfg_flash.detect_coalesce_us == DETECT_COALESCE_US);
    CHECK(fabsf(g_5vin_scale - 1.063f) < 1e-4f);
    CHECK(g_coalesce_us == DETECT_COALESCE_US);
    return true;
}

// F4: Accepted calibration/config edits AFTER `cfg default` (e.g. `adc5vcal`,
// `threshold duty`, `shot cfg hand`) MUST survive `cfg save` and reload while
// unedited fields still reset to defaults (preserving direct `cfg default` ->
// `cfg save` and powered-Pi guard).
static bool f4_post_default_calibration_survives_cfg_save(void) {
    boot_all();
    g_adc_mode = ADC_MODE_IDLE;
    g_cfg_block_reason = NULL;
    g_cfg_saved_flag = false;
    cfg_defaults(&g_cfg_ram);

    // Pre-existing non-default live state
    g_5vin_scale = 1.0750f;
    g_coalesce_us = 4321u;
    g_thresh_duty = 0.50f;
    {
        shot_cfg_t sc; shot_cfg_default(&sc);
        sc.hand = STROBE_HAND_LH;
        sc.quiet_us = 900u;
        shot_set_cfg(&sc);
    }

    // 1. `cfg default` -> accepted `adc5vcal 5.200` (scale <- 1.0688) -> `cfg save`
    run_cli("cfg default");
    CHECK(fabsf(g_5vin_scale - 1.0750f) < 1e-4f); // live scale not disturbed before save
    g_5vin_raw_v = 5.200f / 1.0688f;
    run_cli("adc5vcal 5.200");
    CHECK(strstr(g_out, "scale <- 1.0688") != NULL);
    CHECK(fabsf(g_5vin_scale - 1.0688f) < 1e-4f);

    run_cli("cfg save");
    CHECK(strstr(g_out, "saved:") != NULL && g_cfg_saved_flag);
    // BOTH flash AND live RAM MUST keep 1.0688 (NOT silently discarded to 1.0630!),
    // while unedited coalesce / threshold / shot cfg reset cleanly to defaults!
    CHECK(fabsf(g_cfg_flash.adc5v_scale - 1.0688f) < 1e-4f);
    CHECK(fabsf(g_5vin_scale - 1.0688f) < 1e-4f);
    CHECK(g_cfg_flash.detect_coalesce_us == DETECT_COALESCE_US);
    CHECK(g_coalesce_us == DETECT_COALESCE_US);
    CHECK(g_cfg_flash.threshold_level == 0u);
    CHECK(g_cfg_flash.shot_hand == STROBE_HAND_RH);
    CHECK(shot_cfg()->hand == STROBE_HAND_RH && shot_cfg()->quiet_us == DETECT_SHOT_QUIET_US_DEFAULT);

    // Simulated reload from flash keeps 1.0688
    g_cfg_ram = g_cfg_flash;
    CHECK(adc_set_5vin_scale(g_cfg_ram.adc5v_scale));
    CHECK(fabsf(adc_get_5vin_scale() - 1.0688f) < 1e-4f);

    // 2. `cfg default` -> `threshold duty 25` + `shot cfg hand lh` -> `cfg save`:
    //    edited threshold and shot hand survive while unedited adc5v_scale resets
    //    to 1.0630 and unedited shot quiet_us uses default!
    g_cfg_saved_flag = false;
    run_cli("cfg default");
    run_cli("threshold duty 25");
    run_cli("shot cfg hand lh");
    run_cli("cfg save");
    CHECK(strstr(g_out, "saved:") != NULL && g_cfg_saved_flag);
    CHECK(fabsf(g_cfg_flash.adc5v_scale - 1.063f) < 1e-4f);
    CHECK(fabsf(g_5vin_scale - 1.063f) < 1e-4f);
    CHECK(g_cfg_flash.threshold_level > 0u);
    CHECK(g_cfg_flash.shot_hand == STROBE_HAND_LH);
    CHECK(g_cfg_flash.detect_shot_quiet_us == DETECT_SHOT_QUIET_US_DEFAULT);
    // A completed frequency sweep leaves its last carrier set. Saving after
    // beam off must preserve it just as an explicit beam freq edit does.
    run_cli("cfg default");
    run_cli("beam sweep 10000 20000 2 0");
    CHECK(beam_actual_freq_hz() == 20000u);
    run_cli("beam off");
    run_cli("cfg save");
    CHECK(g_cfg_flash.carrier_hz == 20000u && beam_actual_freq_hz() == 20000u);
    // A phase is measured in ticks of the live carrier. It must not be
    // acknowledged against the old period then wrapped on the staged carrier.
    run_cli("beam freq 1000");
    run_cli("cfg default");
    run_cli("beam phase 5000");
    CHECK(strstr(g_out, "REFUSED") != NULL);
    run_cli("cfg save");
    CHECK(beam_phase_ticks() == 0 && g_cfg_flash.demod_phase_ticks == 0);
    run_cli("cfg default");
    run_cli("beam freq 1000");
    run_cli("beam phase 5000");
    run_cli("cfg save");
    CHECK(g_cfg_flash.carrier_hz == 1000u && beam_phase_ticks() == 5000 &&
          g_cfg_flash.demod_phase_ticks == 5000);

    return true;
}

// Option B (1.67): `shot cfg thr_high` / `thr_low` / `tmo` strict parsing,
// hysteresis invariants, runtime-only (no flash schema change), and armed refusal.
static bool option_b_shot_cfg_thresholds_and_guards(void) {
    boot_all();

    // Defaults: thr_high=180, thr_low=90, printed by `shot cfg` and `shot`.
    CHECK(shot_cfg()->thr_high_delta == 180u && shot_cfg()->thr_low_delta == 90u);
    run_cli("shot cfg");
    CHECK(strstr(g_out, "thr_high=180") != NULL && strstr(g_out, "thr_low=90") != NULL);
    run_cli("shot");
    CHECK(strstr(g_out, "thr_high=180") != NULL && strstr(g_out, "thr_low=90") != NULL);

    // Valid runtime updates via strict parse_u32_in:
    run_cli("shot cfg thr_high 240");
    CHECK(strstr(g_out, "updated") != NULL && strstr(g_out, "runtime-only") != NULL);
    CHECK(shot_cfg()->thr_high_delta == 240u && shot_cfg()->thr_low_delta == 90u);
    run_cli("shot cfg thr_low 120");
    CHECK(strstr(g_out, "updated") != NULL && shot_cfg()->thr_low_delta == 120u);
    run_cli("shot cfg tmo 25000");
    CHECK(strstr(g_out, "updated") != NULL && shot_cfg()->cam_timeout_us == 25000u);

    // Invariant enforcement: thr_low >= 32, thr_high >= thr_low + 32, thr_high <= 3900.
    run_cli("shot cfg thr_low 31");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->thr_low_delta == 120u);
    run_cli("shot cfg thr_high 151"); // 120 + 32 = 152 required
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->thr_high_delta == 240u);
    run_cli("shot cfg thr_high 152"); // exact boundary succeeds!
    CHECK(strstr(g_out, "updated") != NULL && shot_cfg()->thr_high_delta == 152u);
    run_cli("shot cfg thr_low 121");  // 152 - 32 = 120 max -> refused!
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->thr_low_delta == 120u);
    run_cli("shot cfg thr_high 3901"); // > DETECT_ADC_THR_HIGH_MAX -> refused!
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->thr_high_delta == 152u);
    // Reject non-numeric & trailing garbage tokens:
    run_cli("shot cfg thr_high 200abc");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->thr_high_delta == 152u);
    run_cli("shot cfg thr_high 200 extra");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->thr_high_delta == 152u);

    // Runtime-only edits must neither apply pending flash defaults early nor
    // disappear when an unrelated staged-default save eventually succeeds.
    run_cli("shot cfg hand lh");
    run_cli("cfg default");
    run_cli("shot cfg thr_low 111");
    CHECK(shot_cfg()->hand == STROBE_HAND_LH && shot_cfg()->thr_low_delta == 111u);
    run_cli("cfg save");
    CHECK(strstr(g_out, "saved:") != NULL && shot_cfg()->hand == STROBE_HAND_RH);
    CHECK(shot_cfg()->thr_high_delta == 152u && shot_cfg()->thr_low_delta == 111u &&
          shot_cfg()->cam_timeout_us == 25000u);
    run_cli("shot cfg thr_low 120");

    // Refused while SHOT_ARMED:
    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);
    run_cli("shot cfg thr_high 300");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->thr_high_delta == 152u);
    run_cli("shot cfg thr_low 60");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->thr_low_delta == 120u);
    run_cli("shot disarm");
    CHECK(shot_state() == SHOT_IDLE);
    return true;
}

// 1.68 Upgrades A/B/C: CLI parsing, validation, runtime-only persistence across
// `cfg default -> cfg save`, armed refusal, and `shot` / `shot cfg` / `shot last` printouts.
static bool v168_cli_hpf_clip_mic_cfg_and_last(void) {
    boot_all();

    // 1. Defaults printed in both `shot cfg` and `shot`:
    CHECK(shot_cfg()->armed_hpf_mode == HPF_TRACK);
    CHECK(shot_cfg()->clip_mode == SHOT_CLIP_FALLBACK);
    CHECK(shot_cfg()->clip_max_pct == 100u && shot_cfg()->clip_derate_pct == 8u);
    CHECK(shot_cfg()->mic_diag);
    run_cli("shot cfg");
    CHECK(strstr(g_out, "hpf=track") != NULL && strstr(g_out, "clip=fallback") != NULL &&
          strstr(g_out, "clip_max=100%") != NULL && strstr(g_out, "clip_derate=8%") != NULL &&
          strstr(g_out, "mic=log") != NULL);
    run_cli("shot");
    CHECK(strstr(g_out, "hpf=track") != NULL && strstr(g_out, "clip=fallback") != NULL &&
          strstr(g_out, "clip_max=100%") != NULL && strstr(g_out, "clip_derate=8%") != NULL &&
          strstr(g_out, "mic=log") != NULL);

    // 2. Valid runtime mutations (all via parse_u32_in / strict token match):
    run_cli("shot cfg hpf hold");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->armed_hpf_mode == HPF_HOLD);
    run_cli("shot cfg clip hybrid");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_mode == SHOT_CLIP_HYBRID);
    run_cli("shot cfg clip estimate");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_mode == SHOT_CLIP_ESTIMATE);
    run_cli("shot cfg clip_max 0");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_max_pct == 0u);
    run_cli("shot cfg clip_max 200");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_max_pct == 200u);
    run_cli("shot cfg clip_max 135");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_max_pct == 135u);
    run_cli("shot cfg clip_derate 0");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_derate_pct == 0u);
    run_cli("shot cfg clip_derate 30");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_derate_pct == 30u);
    run_cli("shot cfg clip_derate 12");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->clip_derate_pct == 12u);
    run_cli("shot cfg mic off");
    CHECK(strstr(g_out, "runtime-only") != NULL && !shot_cfg()->mic_diag);

    // 3. Invalid / out-of-range / trailing-garbage tokens MUST be rejected with state unchanged:
    run_cli("shot cfg hpf bogus");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->armed_hpf_mode == HPF_HOLD);
    run_cli("shot cfg clip bogus");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->clip_mode == SHOT_CLIP_ESTIMATE);
    run_cli("shot cfg clip_max 201");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->clip_max_pct == 135u);
    run_cli("shot cfg clip_max -1");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->clip_max_pct == 135u);
    run_cli("shot cfg clip_max 100abc");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->clip_max_pct == 135u);
    run_cli("shot cfg clip_derate 31");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->clip_derate_pct == 12u);
    run_cli("shot cfg clip_derate 8xyz");
    CHECK(strstr(g_out, "updated") == NULL && shot_cfg()->clip_derate_pct == 12u);
    run_cli("shot cfg mic on");
    CHECK(strstr(g_out, "updated") == NULL && !shot_cfg()->mic_diag);
    run_cli("shot cfg mic log extra");
    CHECK(strstr(g_out, "updated") == NULL && !shot_cfg()->mic_diag);

    // 4. All 5 new runtime-only fields survive `cfg default -> cfg save` (never cleared
    //    by cfg_apply_shot()) and never trigger premature apply of pending flash defaults!
    run_cli("shot cfg hand lh");
    run_cli("cfg default");
    run_cli("shot cfg clip_derate 14");
    CHECK(shot_cfg()->hand == STROBE_HAND_LH && shot_cfg()->clip_derate_pct == 14u);
    run_cli("cfg save");
    CHECK(strstr(g_out, "saved:") != NULL && shot_cfg()->hand == STROBE_HAND_RH);
    CHECK(shot_cfg()->armed_hpf_mode == HPF_HOLD && shot_cfg()->clip_mode == SHOT_CLIP_ESTIMATE);
    CHECK(shot_cfg()->clip_max_pct == 135u && shot_cfg()->clip_derate_pct == 14u && !shot_cfg()->mic_diag);

    // 5. All 5 fields REFUSED while SHOT_ARMED:
    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED && detect_hpf_mode() == HPF_HOLD);
    run_cli("shot cfg hpf track");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->armed_hpf_mode == HPF_HOLD);
    run_cli("shot cfg clip fallback");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->clip_mode == SHOT_CLIP_ESTIMATE);
    run_cli("shot cfg clip_max 50");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->clip_max_pct == 135u);
    run_cli("shot cfg clip_derate 5");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->clip_derate_pct == 14u);
    run_cli("shot cfg mic log");
    CHECK(strstr(g_out, "REFUSED") != NULL && !shot_cfg()->mic_diag);
    run_cli("shot disarm");
    CHECK(shot_state() == SHOT_IDLE);

    // 6. `shot last` prints clip_q8, clip policy, and `mic    : base=...` (when mic=log) vs `mic    : n/a` (when mic=off)!
    run_cli("shot cfg hpf track");
    run_cli("shot cfg clip hybrid");
    run_cli("shot cfg clip_max 95");
    run_cli("shot cfg clip_derate 10");
    run_cli("shot cfg mic log");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED && detect_hpf_mode() == HPF_TRACK);
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.t_last_fall_est_us  = g_now_us - 85u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 80u;
    g_det_ev_next.cmp_transit_us      = 980u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    g_pio_rx[1][0][0] = 0u; g_pio_rx_n[1][0] = 1u;
    shot_step();
    g_pio_pc[0][0] = 32u - strobe_burst_program.length;
    g_pio_irq[0] |= 1u;
    shot_step();
    g_pio_rx[1][0][0] = CAM_WORD_END; g_pio_rx_n[1][0] = 1u;
    for (int i = 0; i < 8 && shot_state() != SHOT_IDLE; i++) shot_step();
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("shot last");
    CHECK(strstr(g_out, "clip_q8=0 (0%)") != NULL);
    CHECK(strstr(g_out, "clip=hybrid(max=95%,derate=10%)") != NULL);
    CHECK(strstr(g_out, "mic    : base=2048 peak_dev=412 rms=") != NULL);
    CHECK(strstr(g_out, "lead=") != NULL);

    // Repeat with mic off -> `mic    : n/a`
    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot cfg mic off");
    run_cli("shot arm");
    g_det_ev_next.seq = 2u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.t_last_fall_est_us  = g_now_us - 85u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    g_pio_rx[1][0][0] = 0u; g_pio_rx_n[1][0] = 1u;
    shot_step();
    g_pio_pc[0][0] = 32u - strobe_burst_program.length;
    g_pio_irq[0] |= 1u;
    shot_step();
    g_pio_rx[1][0][0] = CAM_WORD_END; g_pio_rx_n[1][0] = 1u;
    for (int i = 0; i < 8 && shot_state() != SHOT_IDLE; i++) shot_step();
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("shot last");
    CHECK(strstr(g_out, "mic    : n/a") != NULL);
    return true;
}

// v1.69 CLI coverage: `shot` prints `shot disarm:` diagnostic snapshot across
// none -> USER -> ARMED_HOLD_LOST, `shot cfg` prints `tmo=4000 us` default,
// `strobe prof mixed 30` prints 5 aperiodic pulses (10/10/35/35/35 us, 1.125 mC),
// and `shot last` prints `sched  :` rise times and widths.
static bool v169_cli_disarm_reason_tmo_default_and_aperiodic_prof(void) {
    boot_all();
    run_cli("shot");
    CHECK(strstr(g_out, "shot disarm: none") != NULL);
    CHECK(strstr(g_out, "tmo=4000 us") != NULL);

    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);
    g_now_us += 250000u;
    run_cli("shot disarm");
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("shot");
    CHECK(strstr(g_out, "shot disarm: USER") != NULL);
    CHECK(strstr(g_out, "elapsed=250 ms") != NULL);

    // Auto-disarm on beam off while armed -> ARMED_HOLD_LOST preserved across `shot disarm` in IDLE!
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);
    g_now_us += 120000u;
    beam_enable(false);
    shot_step();
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("shot disarm");
    run_cli("shot");
    CHECK(strstr(g_out, "shot disarm: ARMED_HOLD_LOST") != NULL);
    CHECK(strstr(g_out, "elapsed=120 ms") != NULL);

    // `strobe prof mixed 30`: 5 aperiodic pulses, 1.125 mC, 10/10/35/35/35 us, rise 0/1800/3800/7000/8933.
    run_cli("strobe prof mixed 30");
    CHECK(strstr(g_out, "pulses=5") != NULL);
    CHECK(strstr(g_out, "charge=1.125 mC") != NULL);
    CHECK(strstr(g_out, "live(<=150ms)=OK") != NULL);
    CHECK(strstr(g_out, "t=  1800 us  w= 10 us") != NULL);
    CHECK(strstr(g_out, "t=  8933 us  w= 35 us") != NULL);

    // `shot last` prints `sched  :` with rise(width) pairs.
    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot cfg mode mixed");
    run_cli("shot arm");
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.t_last_fall_est_us  = g_now_us - 85u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 80u;
    g_det_ev_next.cmp_transit_us      = 980u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    g_pio_rx[1][0][0] = 0u; g_pio_rx_n[1][0] = 1u;
    shot_step();
    g_pio_pc[0][0] = 32u - strobe_burst_program.length;
    g_pio_irq[0] |= 1u;
    shot_step();
    g_pio_rx[1][0][0] = CAM_WORD_END; g_pio_rx_n[1][0] = 1u;
    for (int i = 0; i < 8 && shot_state() != SHOT_IDLE; i++) shot_step();
    CHECK(shot_state() == SHOT_IDLE);
    run_cli("shot last");
    CHECK(strstr(g_out, "sched  : 0(10)") != NULL);
    return true;
}

// v1.70 Item 3 (1.69 r3 N2): `shot cfg tmo` error message prints the actual
// enforced board.h range (`10..50000 us`), rejecting out-of-range and malformed
// values while accepting exact boundary endpoints `10` and `50000`.
static bool v170_cli_shot_cfg_tmo_range_error(void) {
    boot_all();
    CHECK(shot_cfg()->cam_timeout_us == SHOT_CAM_TIMEOUT_DEFAULT);

    // Below CAM_TIMEOUT_MIN_US (10): rejected with exact "10..50000 us" range.
    run_cli("shot cfg tmo 9");
    CHECK(shot_cfg()->cam_timeout_us == SHOT_CAM_TIMEOUT_DEFAULT);
    CHECK(strstr(g_out, "ERR: tmo '9' -- want 10..50000 us. Nothing was changed.") != NULL);
    CHECK(strstr(g_out, "100..500000") == NULL && strstr(g_out, "10u") == NULL);

    // Above CAM_TIMEOUT_MAX_US (50000): rejected with exact "10..50000 us" range.
    run_cli("shot cfg tmo 50001");
    CHECK(shot_cfg()->cam_timeout_us == SHOT_CAM_TIMEOUT_DEFAULT);
    CHECK(strstr(g_out, "ERR: tmo '50001' -- want 10..50000 us. Nothing was changed.") != NULL);

    // Non-numeric & trailing garbage rejected cleanly:
    run_cli("shot cfg tmo 1000x");
    CHECK(shot_cfg()->cam_timeout_us == SHOT_CAM_TIMEOUT_DEFAULT);
    CHECK(strstr(g_out, "10..50000 us") != NULL);
    run_cli("shot cfg tmo 1000 extra");
    CHECK(shot_cfg()->cam_timeout_us == SHOT_CAM_TIMEOUT_DEFAULT);
    CHECK(strstr(g_out, "updated") == NULL);

    // Exact boundary values CAM_TIMEOUT_MIN_US (10) and CAM_TIMEOUT_MAX_US (50000) succeed!
    run_cli("shot cfg tmo 10");
    CHECK(strstr(g_out, "updated") != NULL && shot_cfg()->cam_timeout_us == CAM_TIMEOUT_MIN_US);
    run_cli("shot cfg tmo 50000");
    CHECK(strstr(g_out, "updated") != NULL && shot_cfg()->cam_timeout_us == CAM_TIMEOUT_MAX_US);
    return true;
}

// 1.72-B/C/D CLI tests: `shot mic` (status, off/log/backup/preset/thresh, armed
// refusal, strict bounds), `shot cfg mic backup`, `strobe prof lut 1.5/3.55`,
// `shot probe` bounds & dry refusal, and `allowed_while_live` admitting `shot probe`
// & `shot mic` while keeping `shot cfg <mut>` and dry `shot arm` refused!
static bool v172_cli_mic_backup_probe_and_live_allowlist(void) {
    boot_all();

    // 1. `shot mic` read-only status & presets (1.73 updated defaults).
    run_cli("shot mic");
    CHECK(strstr(g_out, "mic mode   : log") != NULL);
    CHECK(strstr(g_out, "mic thresh : min_dev=120 codes  snr=8x  rise_max=1500 us") != NULL);
    CHECK(strstr(g_out, "mic tap    : seq=0") != NULL);

    run_cli("shot mic preset driver");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP && shot_cfg()->mic_diag);
    CHECK(shot_cfg()->mic_grace_us == 4500u && shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_DRIVER);
    run_cli("shot cfg");
    CHECK(strstr(g_out, "mic=backup(4500us,driver)") != NULL);

    run_cli("shot mic preset iron");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP && shot_cfg()->mic_grace_us == 6500u &&
          shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_IRON);
    run_cli("shot mic preset wedge");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP && shot_cfg()->mic_grace_us == 8500u &&
          shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_WEDGE);
    run_cli("shot mic preset putter");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_LOG && shot_cfg()->mic_diag);

    run_cli("shot mic backup 2500 mixed");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP && shot_cfg()->mic_grace_us == 2500u &&
          shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_MIXED);
    run_cli("shot cfg mic backup 4200 short");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP && shot_cfg()->mic_grace_us == 4200u &&
          shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_SHORT);

    // Threshold tuning knobs & strict 1.73 range checks (min_dev 12..2000, snr 3..32, rise 100..20000).
    run_cli("shot mic thresh 12 3 20000");
    CHECK(shot_cfg()->mic_min_dev == 12u && shot_cfg()->mic_snr_mult == 3u &&
          shot_cfg()->mic_rise_max_us == 20000u);
    run_cli("shot mic thresh 400 10 600");
    CHECK(shot_cfg()->mic_min_dev == 400u && shot_cfg()->mic_snr_mult == 10u &&
          shot_cfg()->mic_rise_max_us == 600u);
    run_cli("shot mic thresh 11");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_min_dev == 400u);
    run_cli("shot mic thresh 400 2");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_snr_mult == 10u);
    run_cli("shot mic thresh 400 33");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_snr_mult == 10u);
    run_cli("shot mic thresh 400 10 99");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_rise_max_us == 600u);
    run_cli("shot mic thresh 400 10 20001");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_rise_max_us == 600u);
    run_cli("shot mic backup 199 driver");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_grace_us == 4200u);
    run_cli("shot mic backup 25001 driver");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_grace_us == 4200u);
    run_cli("shot mic backup 1800 bogus");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_SHORT);
    run_cli("shot mic preset bogus");
    CHECK(strstr(g_out, "ERR:") != NULL);

    // Armed refusal for `shot mic <mut>`, read-only `shot mic` still allowed!
    run_cli("beam duty 10");
    run_cli("beam on");
    CHECK(shot_arm(true));
    run_cli("shot mic off");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->mic_mode == SHOT_MIC_BACKUP);
    run_cli("shot mic");
    CHECK(strstr(g_out, "mic armed  :") != NULL);
    CHECK(strstr(g_out, "slow_rej=0 max_dev=0\n") != NULL);
    CHECK(shot_arm(false));

    // 2. 1.72-C: `strobe prof lut 1.5 rh` and `3.55 rh` preview 6-pulse 35 us putter!
    run_cli("strobe prof lut 1.5 rh");
    CHECK(strstr(g_out, "pulses=6") != NULL && strstr(g_out, "upstream putter") != NULL);
    run_cli("strobe prof lut 3.55 rh");
    CHECK(strstr(g_out, "pulses=6") != NULL && strstr(g_out, "upstream putter") != NULL);
    run_cli("strobe prof lut 0.9 rh");
    CHECK(strstr(g_out, "usage:") != NULL);

    // 3. 1.72-D: `shot probe` width bounds & dry refusal + `allowed_while_live()` checks.
    run_cli("shot probe 4");
    CHECK(strstr(g_out, "usage:") != NULL);
    run_cli("shot probe 16");
    CHECK(strstr(g_out, "usage:") != NULL);
    run_cli("shot probe 10"); // dry mode -> refused cleanly!
    CHECK(strstr(g_out, "REFUSED:") != NULL && strstr(g_out, "strobe live") != NULL);

    char *a_probe0[] = { "shot", "probe" };
    char *a_probe1[] = { "shot", "probe", "10" };
    char *a_probe2[] = { "shot", "probe", "10", "extra" };
    char *a_mic_ro[] = { "shot", "mic" };
    char *a_mic_pr[] = { "shot", "mic", "preset", "driver" };
    char *a_cfg_wr[] = { "shot", "cfg", "hand", "lh" };
    CHECK(allowed_while_live(2, a_probe0));
    CHECK(allowed_while_live(3, a_probe1));
    CHECK(!allowed_while_live(4, a_probe2));
    CHECK(allowed_while_live(2, a_mic_ro));
    CHECK(allowed_while_live(4, a_mic_pr));
    CHECK(!allowed_while_live(4, a_cfg_wr));
    return true;
}

// 1.73: Comprehensive CLI test for ALL 36 `shot param` / `shot pat` parameters:
//   - valid bounds accepted; out-of-range / NaN / Inf / -Inf / malformed rejected without mutation
//   - paired guards (putter_vmin < putter_vmax, settle_min + consec*100 < settle_max, mix_n_short+long <= 16)
//   - `shot pat custom` (1..16 pulses, `add`, `clear`, strobe_validate_live_profile limits)
//   - `SHOT_MIC_PAT_CUSTOM` refused when empty, accepted when populated, prevents `custom clear`
//   - `shot pat gaps` (4..9 gaps, 30..200 mm, `default`)
//   - armed refusal (`shot_state() != SHOT_IDLE`), `cfg default -> cfg save` preservation, `default` reset,
//     and `allowed_while_live()` admitting `shot pat` and `shot param`
static bool v173_cli_params_patterns_custom_and_guards(void) {
    boot_all();

    // 1. `shot param` & `shot param list` print all 50 key=val entries (36 + 8 piv_* + 3 outdoor + 3 mic_*).
    run_cli("shot param");
    CHECK(strstr(g_out, "x_exit_mm=36.30") != NULL);
    CHECK(strstr(g_out, "blocked_max_us=80000") != NULL);
    CHECK(strstr(g_out, "tap_min_dev=80") != NULL);
    CHECK(strstr(g_out, "putter_vmax=4.00") != NULL);
    CHECK(strstr(g_out, "piv_mode=1") != NULL);
    CHECK(strstr(g_out, "piv_period_us=11500") != NULL);
    CHECK(strstr(g_out, "piv_pair2_us=0") != NULL);
    CHECK(strstr(g_out, "piv_exposure_mode=indoor") != NULL);
    CHECK(strstr(g_out, "piv_outdoor_hold_us=120") != NULL);
    CHECK(strstr(g_out, "piv_outdoor_max_hold0_us=1500") != NULL);
    CHECK(shot_param_count() == 50u);

    // 1b. `shot pat piv [on|off]` friendly toggle and status!
    run_cli("shot pat piv");
    CHECK(strstr(g_out, "piv      : on") != NULL);
    run_cli("shot pat piv off");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_mode == 0u);
    run_cli("shot pat piv on");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_mode == 1u);
    run_cli("shot pat piv maybe");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_mode == 1u);

    // 2. Sweep EVERY descriptor in the table: valid min/max accepted (respecting paired guards),
    //    out-of-range, NaN, Inf, -Inf, negative, and malformed strings rejected WITHOUT mutation!
    for (size_t i = 0u; i < shot_param_count(); i++) {
        const shot_param_desc_t *d = shot_param_desc(i);
        CHECK(d != NULL);
        // Reset before each param so paired guards start from wide defaults.
        run_cli("shot param default");
        char cmd[128];

        // Bad tokens must NEVER mutate state:
        const shot_proto_t snap_before = *shot_proto();
        const char *bad_vals[] = { "nan", "NaN", "inf", "-inf", "12abc", "-1", "bogus" };
        for (size_t bi = 0u; bi < sizeof(bad_vals) / sizeof(bad_vals[0]); bi++) {
            snprintf(cmd, sizeof cmd, "shot param %s %s", d->name, bad_vals[bi]);
            run_cli(cmd);
            CHECK(strstr(g_out, "ERR:") != NULL);
            CHECK(memcmp(&snap_before, shot_proto(), sizeof snap_before) == 0);
        }

        if (d->type == SHOT_PT_UPSTREAM) {
            snprintf(cmd, sizeof cmd, "shot param %s putter", d->name);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL && shot_proto()->upstream_kind == STROBE_UPSTREAM_PUTTER);
            snprintf(cmd, sizeof cmd, "shot param %s driver", d->name);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL && shot_proto()->upstream_kind == STROBE_UPSTREAM_DRIVER);
            snprintf(cmd, sizeof cmd, "shot param %s 0", d->name);
            run_cli(cmd);
            CHECK(strstr(g_out, "ERR:") != NULL);
        } else if (d->type == SHOT_PT_PIV_EXP) {
            snprintf(cmd, sizeof cmd, "shot param %s outdoor", d->name);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_exposure_mode == STROBE_PIV_EXP_OUTDOOR);
            snprintf(cmd, sizeof cmd, "shot param %s indoor", d->name);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_exposure_mode == STROBE_PIV_EXP_INDOOR);
            snprintf(cmd, sizeof cmd, "shot param %s 0", d->name);
            run_cli(cmd);
            CHECK(strstr(g_out, "ERR:") != NULL);
        } else if (d->type == SHOT_PT_F32 || d->type == SHOT_PT_F32_ZERO_OR) {
            // Below min & above max rejected without mutation:
            if (d->type == SHOT_PT_F32_ZERO_OR) {
                snprintf(cmd, sizeof cmd, "shot param %s 10.0", d->name); // inside (0, 25) -> invalid!
                run_cli(cmd);
                CHECK(strstr(g_out, "ERR:") != NULL && memcmp(&snap_before, shot_proto(), sizeof snap_before) == 0);
                snprintf(cmd, sizeof cmd, "shot param %s 0", d->name);
                run_cli(cmd);
                CHECK(strstr(g_out, "updated") != NULL);
            } else if (d->lo > 0.0f) {
                snprintf(cmd, sizeof cmd, "shot param %s %.2f", d->name, (double)(d->lo - 0.1f));
                run_cli(cmd);
                CHECK(strstr(g_out, "ERR:") != NULL && memcmp(&snap_before, shot_proto(), sizeof snap_before) == 0);
            }
            const shot_proto_t snap_hi = *shot_proto();
            snprintf(cmd, sizeof cmd, "shot param %s %.2f", d->name, (double)(d->hi + 0.1f));
            run_cli(cmd);
            CHECK(strstr(g_out, "ERR:") != NULL && memcmp(&snap_hi, shot_proto(), sizeof snap_hi) == 0);

            // Valid lo and hi accepted!
            snprintf(cmd, sizeof cmd, "shot param %s %.2f", d->name, (double)d->lo);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL);
            snprintf(cmd, sizeof cmd, "shot param %s %.2f", d->name, (double)d->hi);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL);
        } else {
            // Integer types: float literal rejected!
            snprintf(cmd, sizeof cmd, "shot param %s 10.5", d->name);
            run_cli(cmd);
            CHECK(strstr(g_out, "ERR:") != NULL && memcmp(&snap_before, shot_proto(), sizeof snap_before) == 0);

            if (d->type == SHOT_PT_U16_ZERO_OR) {
                snprintf(cmd, sizeof cmd, "shot param %s 4", d->name); // 1..4 rejected!
                run_cli(cmd);
                CHECK(strstr(g_out, "ERR:") != NULL && memcmp(&snap_before, shot_proto(), sizeof snap_before) == 0);
                snprintf(cmd, sizeof cmd, "shot param %s 0", d->name);
                run_cli(cmd);
                CHECK(strstr(g_out, "updated") != NULL);
            } else if ((uint32_t)d->lo > 0u) {
                snprintf(cmd, sizeof cmd, "shot param %s %lu", d->name, (unsigned long)((uint32_t)d->lo - 1u));
                run_cli(cmd);
                CHECK(strstr(g_out, "ERR:") != NULL && memcmp(&snap_before, shot_proto(), sizeof snap_before) == 0);
            }
            const shot_proto_t snap_hi = *shot_proto();
            snprintf(cmd, sizeof cmd, "shot param %s %lu", d->name, (unsigned long)((uint32_t)d->hi + 1u));
            run_cli(cmd);
            CHECK(strstr(g_out, "ERR:") != NULL && memcmp(&snap_hi, shot_proto(), sizeof snap_hi) == 0);

            if (strcmp(d->name, "piv_outdoor_max_hold0_us") == 0) {
                run_cli("shot param piv_outdoor_hold_us 110");
                CHECK(strstr(g_out, "updated") != NULL);
            }
            snprintf(cmd, sizeof cmd, "shot param %s %lu", d->name, (unsigned long)(uint32_t)d->lo);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL);
            snprintf(cmd, sizeof cmd, "shot param %s %lu", d->name, (unsigned long)(uint32_t)d->hi);
            run_cli(cmd);
            CHECK(strstr(g_out, "updated") != NULL);
        }
    }
    run_cli("shot param default");

    // 3. Paired-guard invariants: reject invalid pairs WITHOUT mutating state!
    // (a) putter_vmin < putter_vmax
    run_cli("shot param putter_vmin 2.5");
    CHECK(fabsf(shot_proto()->putter_vmin - 2.5f) < 1e-4f);
    run_cli("shot param putter_vmax 2.5");
    CHECK(strstr(g_out, "ERR:") != NULL && fabsf(shot_proto()->putter_vmax - 4.0f) < 1e-4f);
    run_cli("shot param putter_vmax 2.0");
    CHECK(strstr(g_out, "ERR:") != NULL && fabsf(shot_proto()->putter_vmax - 4.0f) < 1e-4f);
    run_cli("shot param putter_vmin 1.0");
    run_cli("shot param putter_vmax 2.0");
    CHECK(fabsf(shot_proto()->putter_vmax - 2.0f) < 1e-4f);
    run_cli("shot param putter_vmin 2.0");
    CHECK(strstr(g_out, "ERR:") != NULL && fabsf(shot_proto()->putter_vmin - 1.0f) < 1e-4f);
    run_cli("shot param putter_vmin 2.5");
    CHECK(strstr(g_out, "ERR:") != NULL && fabsf(shot_proto()->putter_vmin - 1.0f) < 1e-4f);

    // (b) settle_min_ms + settle_consec * 100 < settle_max_ms (strictly implies settle_min <= settle_max)
    run_cli("shot param default");
    run_cli("shot param settle_max_ms 1000");
    CHECK(shot_proto()->settle_max_ms == 1000u);
    run_cli("shot param settle_min_ms 1500"); // > settle_max_ms
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->settle_min_ms == 250u);
    run_cli("shot param settle_min_ms 700");  // 700 + 3*100 = 1000 >= 1000 (empty window!)
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->settle_min_ms == 250u);
    run_cli("shot param settle_min_ms 600");  // 600 + 3*100 = 900 < 1000 (valid boundary!)
    CHECK(shot_proto()->settle_min_ms == 600u);
    run_cli("shot param settle_consec 4");    // 600 + 4*100 = 1000 >= 1000 -> rejected!
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->settle_consec == 3u);

    // (c) mix_n_short + mix_n_long <= 16
    run_cli("shot param default");
    run_cli("shot pat mix_n_short 8");
    run_cli("shot pat mix_n_long 8");
    CHECK(shot_proto()->mix_n_short == 8u && shot_proto()->mix_n_long == 8u);
    run_cli("shot pat mix_n_long 9");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->mix_n_long == 8u);

    // 4. `shot pat custom` strict live validation + `SHOT_MIC_PAT_CUSTOM` guards!
    run_cli("shot param default");
    // Refuses custom acoustic backup when custom.count == 0:
    run_cli("shot mic backup 4500 custom");
    CHECK(strstr(g_out, "REFUSED:") != NULL && shot_cfg()->mic_mode == SHOT_MIC_LOG);
    run_cli("shot cfg mic backup 4500 custom");
    CHECK(strstr(g_out, "REFUSED:") != NULL && shot_cfg()->mic_mode == SHOT_MIC_LOG);

    // Rejects every strobe_validate_live_profile violation without mutating custom:
    run_cli("shot pat custom 4"); // < 5 us
    CHECK(strstr(g_out, "ERR:") != NULL && !shot_custom_valid());
    run_cli("shot pat custom 101"); // > 100 us
    CHECK(strstr(g_out, "ERR:") != NULL && !shot_custom_valid());
    run_cli("shot pat custom 10 149 10"); // gap < 150 us
    CHECK(strstr(g_out, "ERR:") != NULL && !shot_custom_valid());
    run_cli("shot pat custom 10 500"); // missing trailing width
    CHECK(strstr(g_out, "ERR:") != NULL && !shot_custom_valid());
    run_cli("shot pat custom 100 200 100 200 100 200 100 200 100 200 100 200 100"); // 7*100us = 6.3 mC > 6.0 mC!
    CHECK(strstr(g_out, "ERR:") != NULL && !shot_custom_valid());
    run_cli("shot pat custom 10 150000 10"); // span > 150 ms!
    CHECK(strstr(g_out, "ERR:") != NULL && !shot_custom_valid());

    // Valid multi-pulse custom accepted and prints count, span, charge, t_rise:
    run_cli("shot pat custom 10 500 20 800 35");
    CHECK(shot_custom_valid() && shot_cfg()->custom.count == 3u);
    CHECK(shot_cfg()->custom.t_rise_us[0] == 0u &&
          shot_cfg()->custom.t_rise_us[1] == 510u &&
          shot_cfg()->custom.t_rise_us[2] == 1330u);
    CHECK(shot_cfg()->custom.span_us == 1365u);
    CHECK(strstr(g_out, "count=3") != NULL && strstr(g_out, "span=1365 us") != NULL &&
          strstr(g_out, "charge=0.585 mC") != NULL && strstr(g_out, "t_rise=0(10),510(20),1330(35)") != NULL);

    // Invalid subsequent edit preserves prior valid custom profile atomically!
    run_cli("shot pat custom 10 100 10");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->custom.count == 3u && shot_cfg()->custom.span_us == 1365u);

    // `shot pat custom add` builds up to 16 pulses across <= 95-char lines and refuses pulse 17!
    run_cli("shot pat custom 10 200 10 200 10 200 10 200 10 200 10 200 10 200 10"); // 8 pulses
    CHECK(shot_cfg()->custom.count == 8u);
    run_cli("shot pat custom add 200 10 200 10 200 10 200 10 200 10 200 10 200 10 200 10"); // +8 = 16 pulses
    CHECK(shot_cfg()->custom.count == 16u);
    run_cli("shot pat custom add 200 10"); // 17th pulse -> rejected cleanly, stays 16!
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->custom.count == 16u);

    // Now `shot mic backup 4500 custom` succeeds, and `shot pat custom clear` refuses while active!
    run_cli("shot mic backup 4500 custom");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP && shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_CUSTOM);
    run_cli("shot pat custom clear");
    CHECK(strstr(g_out, "REFUSED:") != NULL && shot_cfg()->custom.count == 16u);

    // 5. `shot pat gaps` validation & persistence!
    run_cli("shot pat gaps 50 60 70"); // < 4 gaps -> rejected!
    CHECK(strstr(g_out, "ERR:") != NULL && strobe_nonuniform_gap_count() == 9u);
    run_cli("shot pat gaps 29 60 70 80"); // < 30 mm -> rejected!
    CHECK(strstr(g_out, "ERR:") != NULL && strobe_nonuniform_gap_count() == 9u);
    run_cli("shot pat gaps 40 60 70 201"); // > 200 mm -> rejected!
    CHECK(strstr(g_out, "ERR:") != NULL && strobe_nonuniform_gap_count() == 9u);
    run_cli("shot pat gaps 45 55 75 95 115");
    CHECK(strobe_nonuniform_gap_count() == 5u && strobe_nonuniform_gap_um(0u) == 45000u &&
          strobe_nonuniform_gap_um(4u) == 115000u);

    // 6. Armed refusal: ALL mutations refused while SHOT_ARMED, read-only queries allowed!
    run_cli("shot param x_exit_mm 72.5");
    run_cli("shot param lut_delay_us 850");
    run_cli("shot param tap_min_dev 42");
    run_cli("beam duty 10");
    run_cli("beam on");
    CHECK(shot_arm(true));
    run_cli("shot param x_exit_mm 10.0");
    CHECK(strstr(g_out, "REFUSED:") != NULL && fabsf(shot_proto()->x_exit_mm - 72.5f) < 1e-4f);
    run_cli("shot param default");
    CHECK(strstr(g_out, "REFUSED:") != NULL && shot_proto()->lut_delay_us == 850u);
    run_cli("shot param tap_reset");
    CHECK(strstr(g_out, "REFUSED:") != NULL);
    run_cli("shot pat custom 15 300 15");
    CHECK(strstr(g_out, "REFUSED:") != NULL && shot_cfg()->custom.count == 16u);
    run_cli("shot pat gaps default");
    CHECK(strstr(g_out, "REFUSED:") != NULL && strobe_nonuniform_gap_count() == 5u);
    run_cli("shot pat default");
    CHECK(strstr(g_out, "REFUSED:") != NULL);
    run_cli("shot param");
    CHECK(strstr(g_out, "x_exit_mm=72.50") != NULL);
    run_cli("shot pat");
    CHECK(strstr(g_out, "gaps(5)") != NULL && strstr(g_out, "count=16") != NULL);
    CHECK(shot_arm(false));
    run_cli("beam off");

    // 7. `cfg default -> cfg save` preserves ALL runtime params, custom profile, custom gaps, and mic backup custom!
    g_cfg_block_reason = NULL;
    run_cli("cfg default");
    run_cli("cfg save");
    CHECK(strstr(g_out, "saved:") != NULL);
    CHECK(fabsf(shot_proto()->x_exit_mm - 72.5f) < 1e-4f && shot_proto()->lut_delay_us == 850u);
    CHECK(shot_proto()->tap_min_dev == 42u);
    CHECK(strobe_nonuniform_gap_count() == 5u && strobe_nonuniform_gap_um(0u) == 45000u);
    CHECK(shot_cfg()->custom.count == 16u);
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP && shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_CUSTOM);

    // 8. `shot pat default` resets ONLY pattern params + gaps (keeps geometry/tap); `shot param default` resets ALL!
    run_cli("shot pat putter_vmax 6.0");
    run_cli("shot pat default");
    CHECK(fabsf(shot_proto()->putter_vmax - 4.0f) < 1e-4f && strobe_nonuniform_gap_count() == 9u);
    CHECK(fabsf(shot_proto()->x_exit_mm - 72.5f) < 1e-4f && shot_proto()->tap_min_dev == 42u);
    run_cli("shot param default");
    CHECK(fabsf(shot_proto()->x_exit_mm - STROBE_EXIT_CENTER_MM) < 1e-4f &&
          shot_proto()->lut_delay_us == 0u && shot_proto()->tap_min_dev == SHOT_MIC_TAP_MIN_DEV_DEFAULT);

    // Switch mic off custom -> now `shot pat custom clear` succeeds cleanly!
    run_cli("shot mic log");
    run_cli("shot pat custom clear");
    CHECK(strstr(g_out, "cleared") != NULL && !shot_custom_valid());

    // 9. `allowed_while_live()` admits `shot pat` and `shot param` while keeping `shot cfg <mut>` refused!
    char *a_pat[]   = { "shot", "pat", "custom", "10", "500", "20" };
    char *a_param[] = { "shot", "param", "lut_delay_us", "500" };
    char *a_cfg[]   = { "shot", "cfg", "hand", "lh" };
    CHECK(allowed_while_live(6, a_pat));
    CHECK(allowed_while_live(4, a_param));
    CHECK(!allowed_while_live(4, a_cfg));
    return true;
}

static bool v173_optical_transit_window(void) {
    boot_all();
    run_cli("shot cfg min 5000");
    run_cli("shot param blocked_max_us 2000");
    CHECK(strstr(g_out, "ERR:") && shot_proto()->blocked_max_us == 80000u);

    run_cli("shot cfg min 1992");
    run_cli("shot param blocked_max_us 2000"); // one complete 8 us ch5 group of headroom
    CHECK(shot_cfg()->min_transit_us == 1992u && shot_proto()->blocked_max_us == 2000u);
    run_cli("shot cfg min 1993");
    CHECK(strstr(g_out, "ERR:") && shot_cfg()->min_transit_us == 1992u);
    CHECK(cfg()->detect_shot_min_us == 1992u);
    shot_cfg_t bad = *shot_cfg();
    bad.min_transit_us = 5000u;
    shot_set_cfg(&bad);
    CHECK(shot_cfg()->min_transit_us == 1992u);

    detect_adc_cfg_t dc; detect_adc_cfg_default(&dc);
    detect_adc_fsm_t fsm;
    dc.blocked_max_us = 2000u; dc.min_transit_us = 5000u;
    CHECK(!detect_adc_init(&fsm, &dc, 100u));
    dc.min_transit_us = 1992u;
    CHECK(detect_adc_init(&fsm, &dc, 100u));
    uint16_t wave[275] = {0};
    for (size_t i = 12u; i < 262u; ++i) wave[i] = 1000u;
    detect_shot_event_t ev;
    CHECK(detect_adc_feed_batch(&fsm, wave, 275u, 0u, 10000u, 10000u, 125000u,
                                &ev, NULL) == DSHOT_ADC_EMITTED);
    return true;
}

static bool v180_cli_dry_frame_args(void) {
    boot_all();
    const char *bad[] = { "shot test 0", "shot test 17", "shot test 3 2499",
        "shot test 3 11500 60x", "shot test 3 11500 100 extra",
        "cam trig 0 4000 -1", "cam trig 0 4000 2 25001",
        "cam trig 0 4000 2 11500 501", "cam trig 0 4000 2 11500 60 extra" };
    for (size_t i = 0u; i < count_of(bad); ++i) {
        run_cli(bad[i]);
        CHECK(strstr(g_out, "usage:") && !shot_last_ref() && !camera_busy());
    }
    // 1.82 / 1.87: ROI-ready piv_period_us floor 2500..25000 us via `shot pat piv_period_us`.
    run_cli("shot pat piv_period_us 2499");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_period_us == STROBE_PIV_PERIOD_DEFAULT_US);
    run_cli("shot pat piv_period_us 8350");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 8350u);
    run_cli("shot pat piv_period_us 7550");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 7550u);
    run_cli("shot pat piv_period_us 4500");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 4500u);
    run_cli("shot pat piv_period_us 3300");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 3300u);
    run_cli("shot pat piv_period_us 2500");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 2500u);
    run_cli("shot pat piv_period_us 11500");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 11500u);
    char *test[] = { "shot", "test", "3" };
    char *trig[] = { "cam", "trig" };
    CHECK(!allowed_while_live(3, test) && !allowed_while_live(2, trig));
    run_cli("shot test 16 25000 500");
    CHECK(shot_last_ref() && shot_last_ref()->plan_err == CAM_PLAN_HOLD && !camera_busy());
    // Keep the rail down: reach camera admission without a simulated response.
    g_rails = false;
    run_cli("shot test");
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->cam_start == CAM_START_RAIL && !r->req.strobe && r->frame_plan.frame_count == 3u);
    run_cli("cam trig 0 4000 16 11200 60");
    r = shot_last_ref();
    CHECK(r && r->cam_start == CAM_START_RAIL && !r->req.strobe && r->frame_plan.frame_count == 16u);
    CHECK(r->frame_plan.frame_period_us == 11200u && r->frame_plan.hold_rest_us == 11140u &&
          r->cam_req.hold_us == CAM_TRIG_HOLD_US + 15u * 11200u);
    return true;
}

static bool v173_inspector_uses_selected_train(void) {
    boot_all();
    run_cli("shot pat mix_n_short 1");
    run_cli("shot pat mix_n_long 0");
    run_cli("shot pat mix_short_w 75");
    run_cli("strobe prof mixed 30");
    CHECK(strstr(g_out, "pulses=1") && strstr(g_out, "charge=0.675 mC"));
    run_cli("shot pat short_count 4");
    run_cli("shot pat short_w 15");
    run_cli("shot pat short_spacing_mm 60");
    run_cli("strobe prof short 30");
    CHECK(strstr(g_out, "not the PIV schedule"));
    CHECK(strstr(g_out, "pulses=4") && strstr(g_out, "t=  6000 us  w= 15 us"));
    run_cli("strobe prof short 30 20 54 3");
    CHECK(strstr(g_out, "pulses=3") && strstr(g_out, "t=  3600 us  w= 20 us"));
    run_cli("shot pat putter_w 83");
    run_cli("shot pat driver_w 60");
    run_cli("strobe prof putter");
    CHECK(strstr(g_out, "pulses=6") && strstr(g_out, "charge=4.482 mC"));
    run_cli("strobe prof driver");
    CHECK(strstr(g_out, "pulses=8") && strstr(g_out, "charge=4.320 mC"));
    run_cli("strobe prof putter 10");
    CHECK(strstr(g_out, "charge=0.540 mC") && shot_proto()->putter_w == 83u);
    return true;
}

static bool v173_custom_tail_admission(void) {
    boot_all();
    // At 28 ms the watch freezes; with STROBE_LIVE_TAIL_MIN_SLACK_US = 6,000 us
    // the first tail rise (including 4 us startup) must be >= 34 ms (t_rise >= 33,996).
    // Exactly one microsecond earlier can never fire live.
    run_cli("shot pat custom 10 33985 10");
    CHECK(strstr(g_out, "ERR:") && !shot_custom_valid());
    run_cli("shot mic backup 500 custom");
    CHECK(strstr(g_out, "REFUSED:") && shot_cfg()->mic_mode != SHOT_MIC_BACKUP);
    run_cli("shot pat custom 10 33986 10");
    CHECK(shot_custom_valid() && shot_cfg()->custom.t_rise_us[1] == 33996u);
    run_cli("shot mic backup 500 custom");
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_BACKUP);
    run_cli("shot pat custom 10 28100 10");
    CHECK(strstr(g_out, "ERR:") && shot_cfg()->custom.t_rise_us[1] == 33996u);
    return true;
}

static bool v173_unrepresentable_numeric_tokens(void) {
    boot_all();
    run_cli("shot pat short_spacing_mm 76");
    const char *bad[] = {"-1e-900","1e-900","1e+900"};
    for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; ++i) {
        char line[64]; snprintf(line, sizeof line, "shot pat short_spacing_mm %s", bad[i]);
        run_cli(line);
        CHECK(strstr(g_out, "ERR:") && shot_proto()->short_spacing_mm == 76.0f);
    }
    run_cli("shot pat short_spacing_mm 0");
    CHECK(shot_proto()->short_spacing_mm == 0.0f);
    run_cli("shot param lut_delay_us 4294967296");
    CHECK(strstr(g_out, "ERR:") && shot_proto()->lut_delay_us == 0u);
    return true;
}

// 1.74 (Rev 07 + Scope C T1-A CLI): optical CUSTOM CLI validation, clear guard,
// atomic replacement, T1-A 13-pulse low-gap -> rise-to-rise reconstruction
// (last rise 34860 us, NOT 34980 us), and explicit `shot mic only <pat>`.
static bool v174_rev07_custom_cli_and_mic_only_t1a(void) {
    boot_all();

    // 1. Optical CUSTOM selection refused when empty; flash mirror untouched.
    run_cli("shot cfg mode custom");
    CHECK(strstr(g_out, "REFUSED") != NULL);
    CHECK(shot_cfg()->pattern_mode == STROBE_PAT_LUT);
    CHECK(cfg()->shot_pattern_mode == (uint8_t)STROBE_PAT_LUT);

    // 2. `shot mic only custom` refused when empty!
    run_cli("shot mic only custom");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_cfg()->mic_mode != SHOT_MIC_ONLY);

    // 3. Load exact T1-A 13-pulse 10 us CUSTOM fixture via 3 <=95-char CLI lines
    //    (low gaps = rise_interval - 10 us).
    run_cli("shot pat custom 10 810 10 800 10 1050 10 1190 10 2000 10");
    CHECK(strstr(g_out, "ERR:") == NULL && shot_custom_valid() && shot_cfg()->custom.count == 6u);
    run_cli("shot pat custom add 2520 10 1810 10 2340 10 4630 10");
    CHECK(strstr(g_out, "ERR:") == NULL && shot_cfg()->custom.count == 10u);
    run_cli("shot pat custom add 3410 10 6950 10 7230 10");
    CHECK(strstr(g_out, "ERR:") == NULL && shot_custom_valid() && shot_cfg()->custom.count == 13u);

    // Verify all 13 reconstructed rises, widths, midpoints, charge, and D3 watch plan!
    static const uint32_t k_t1a_rises[13] = {
        0u, 820u, 1630u, 2690u, 3890u, 5900u, 8430u,
        10250u, 12600u, 17240u, 20660u, 27620u, 34860u
    };
    const strobe_profile_t *cp = &shot_cfg()->custom;
    CHECK(cp->count == 13u);
    for (uint32_t i = 0u; i < 13u; i++) {
        CHECK(cp->width_us[i] == 10u);
        CHECK(cp->t_rise_us[i] == k_t1a_rises[i]);
        CHECK(cp->t_rise_us[i] * 2u + cp->width_us[i] == k_t1a_rises[i] * 2u + 10u); // exact midpoint
    }
    CHECK(cp->t_rise_us[12] == 34860u && cp->t_rise_us[12] != 34980u);
    CHECK(cp->span_us == 34870u && fabsf(cp->charge_mc - 1.17f) < 1e-3f);
    strobe_watch_plan_t wp;
    CHECK(strobe_live_watch_plan(cp->t_rise_us, cp->width_us, cp->gap_us, cp->count,
                                 strobe_profile_duration_us(cp), STROBE_LIVE_WATCH_MAX_US, &wp));
    CHECK(!wp.full_burst && wp.n_watched == 12u && wp.next_unwatched_rise_us == 34864u);
    CHECK(wp.next_unwatched_rise_us - wp.freeze_rel_us == 6864u);

    // 4. Select optical CUSTOM -> `shot pat custom clear` MUST refuse!
    run_cli("shot cfg mode custom");
    CHECK(strstr(g_out, "updated") != NULL && shot_cfg()->pattern_mode == STROBE_PAT_CUSTOM);
    run_cli("shot pat custom clear");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_custom_valid() && shot_cfg()->custom.count == 13u);

    // 5. Corrupted / illegal replacement leaves valid 13-pulse T1-A intact!
    run_cli("shot pat custom 10 50 10"); // gap 50 < 150 us
    CHECK(strstr(g_out, "ERR:") != NULL && shot_cfg()->custom.count == 13u &&
          shot_cfg()->custom.t_rise_us[12] == 34860u);

    // 6. Switch optical off custom, select `shot mic only custom` -> clear STILL refused!
    run_cli("shot cfg mode lut");
    run_cli("shot mic only custom");
    CHECK(strstr(g_out, "only(custom,beam=off)") != NULL &&
          shot_cfg()->mic_mode == SHOT_MIC_ONLY &&
          shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_CUSTOM);
    run_cli("shot pat custom clear");
    CHECK(strstr(g_out, "REFUSED") != NULL && shot_custom_valid());

    // 7. `allowed_while_live()` admits `shot mic only custom`; `shot` shows supervised status!
    char *a_only[] = { "shot", "mic", "only", "custom" };
    CHECK(allowed_while_live(4, a_only));
    run_cli("shot");
    CHECK(strstr(g_out, "only(custom,beam=off)") != NULL && strstr(g_out, "shot sup") != NULL);
    (void)beam_enable(false);
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_SETTLING && strstr(g_out, "shot SETTLING (dry only, mic warmup"));
    CHECK(shot_arm(false));

    // 8. Switch mic off custom -> clear now succeeds!
    run_cli("shot mic log");
    run_cli("shot pat custom clear");
    CHECK(strstr(g_out, "cleared") != NULL && !shot_custom_valid());
    return true;
}

// 1.78 Task 3: Verify per-stage trigger-to-launch timing line in `shot last`,
// `shot`, and `shot stat`, plus `allowed_while_live()` admitting `shot stat`.
static bool v178_cli_stage_timing_and_shot_stat(void) {
    boot_all();
    run_cli("shot");
    CHECK(strstr(g_out, "shot stage : none") != NULL);

    char *a_stat[] = { "shot", "stat" };
    CHECK(allowed_while_live(2, a_stat));

    run_cli("beam on");
    run_cli("beam duty 5");
    run_cli("shot arm");
    CHECK(shot_state() == SHOT_ARMED);

    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq                 = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.t_last_fall_est_us  = g_now_us - 85u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 80u;
    g_det_ev_next.cmp_transit_us      = 980u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending                  = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);

    g_pio_rx[1][0][0] = 0u; g_pio_rx_n[1][0] = 1u;
    shot_step();
    g_pio_pc[0][0] = 32u - strobe_burst_program.length;
    g_pio_irq[0] |= 1u;
    shot_step();
    g_pio_rx[1][0][0] = CAM_WORD_END; g_pio_rx_n[1][0] = 1u;
    for (int i = 0; i < 8 && shot_state() != SHOT_IDLE; i++) shot_step();
    CHECK(shot_state() == SHOT_IDLE);

    run_cli("shot last");
    CHECK(strstr(g_out, "  stage  : snap=") != NULL &&
          strstr(g_out, " burst=") != NULL &&
          strstr(g_out, " refine=") != NULL &&
          strstr(g_out, " plan=") != NULL &&
          strstr(g_out, " arm_cam=") != NULL &&
          strstr(g_out, " gap=") != NULL &&
          strstr(g_out, " total=") != NULL);

    run_cli("shot stat");
    CHECK(strstr(g_out, "shot stage : #1 snap=") != NULL &&
          strstr(g_out, " arm_cam=") != NULL &&
          strstr(g_out, " total=") != NULL);
    run_cli("shot");
    CHECK(strstr(g_out, "shot stage : #1 snap=") != NULL);

    // A bench-only camera handshake never ran the detection/analysis stages.
    // It must neither inherit #1 nor report a new, all-zero measurement.
    shot_test_req_t req = { .timeout_us = 4000u, .hold_us = 1500u };
    CHECK(shot_test_start(&req, NULL));
    g_pio_rx[1][0][0] = 0u; g_pio_rx_n[1][0] = 1u;
    shot_step();
    g_pio_rx[1][0][0] = CAM_WORD_END; g_pio_rx_n[1][0] = 1u;
    for (int i = 0; i < 8 && shot_state() != SHOT_IDLE; i++) shot_step();
    CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->test && shot_last_ref()->seq == 2u);
    run_cli("shot stat");
    CHECK(strstr(g_out, "shot stage : none") != NULL);
    return true;
}

static bool v185_cli_ready_pin_stays_low(void) {
    boot_all();
    gpio_set_dir(PIN_READY_LED, true);
    run_cli("gpio 12 1");
    CHECK(!gpio_get_out_level(PIN_READY_LED) && !gpio_get(PIN_READY_LED));
    CHECK(gpio_get_function(PIN_READY_LED) == GPIO_FUNC_SIO);
    CHECK(strstr(g_out, "not CLI-writable") != NULL);
    return true;
}

static bool v185_cli_mic_stalta_and_piv_pair2(void) {
    boot_all();
    // 1. Default mic det is auto (tracker for driver, stalta for putter).
    run_cli("shot mic");
    CHECK(strstr(g_out, "mic det    : auto->tracker  stalta=768 (3.00x)  min_dev=20 codes") != NULL);
    run_cli("shot mic only putter");
    CHECK(strstr(g_out, "only(putter,beam=off)") != NULL &&
          shot_mic_det_effective() == SHOT_MIC_DET_STALTA);
    run_cli("shot mic");
    CHECK(strstr(g_out, "mic det    : auto->stalta") != NULL);

    // 2. Explicit `shot mic det <auto|stalta|tracker>` + invalid rejected.
    run_cli("shot mic det tracker");
    CHECK(strstr(g_out, "tracker->tracker") != NULL &&
          shot_mic_det_effective() == SHOT_MIC_DET_TRACKER);
    run_cli("shot mic det stalta");
    CHECK(strstr(g_out, "stalta->stalta") != NULL &&
          shot_mic_det_effective() == SHOT_MIC_DET_STALTA);
    run_cli("shot mic det bogus");
    CHECK(strstr(g_out, "ERR:") != NULL &&
          shot_mic_det_effective() == SHOT_MIC_DET_STALTA);
    run_cli("shot mic det auto");
    CHECK(strstr(g_out, "auto->stalta") != NULL);

    // 3. `shot mic stalta <ratio|q8> [min_dev]` accepts float ratio or Q8 integer.
    run_cli("shot mic stalta 2.5 25");
    CHECK(strstr(g_out, "q8=640 (2.50x) min_dev=25 codes") != NULL &&
          shot_proto()->mic_stalta_q8 == 640u && shot_proto()->mic_stalta_min_dev == 25u);
    run_cli("shot mic stalta 1024");
    CHECK(strstr(g_out, "q8=1024 (4.00x) min_dev=25 codes") != NULL &&
          shot_proto()->mic_stalta_q8 == 1024u);
    run_cli("shot mic stalta 0.5 20");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->mic_stalta_q8 == 1024u);
    run_cli("shot mic stalta 3.0 5");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->mic_stalta_min_dev == 25u);

    // 4. `shot pat piv_pair2_us` bounds (0 or 1000..6000) and `shot pat piv` readout.
    run_cli("shot pat piv");
    CHECK(strstr(g_out, "pair2=0") != NULL);
    run_cli("shot pat piv_pair2_us 999");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_pair2_us == 0u);
    run_cli("shot pat piv_pair2_us 6001");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_pair2_us == 0u);
    run_cli("shot pat piv_pair2_us 3000");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_pair2_us == 3000u);
    run_cli("shot pat piv");
    CHECK(strstr(g_out, "pair2=3000") != NULL);
    run_cli("shot pat piv_pair2_us 0");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_pair2_us == 0u);
    return true;
}

// 1.86: Outdoor Shutter Mode CLI contract (`shot pat piv_exposure_mode`,
// `piv_outdoor_hold_us`, `piv_outdoor_max_hold0_us`, exact `shot pat piv`
// readback, paired invariant, `probe_hold_us` 100 us floor, live allowlist,
// and armed refusal).
static bool v186_cli_outdoor_shutter_params_and_guards(void) {
    boot_all();

    // 1. Default `shot pat piv` readback includes exp=indoor out_hold=120 out_h0=1500.
    run_cli("shot pat piv");
    CHECK(strstr(g_out, "piv      : on (gap=100 period=11500 bg=1 fov=340 max=12 w=10 pair2=0 exp=indoor out_hold=120 out_h0=1500)") != NULL);

    // 2. `shot pat piv_exposure_mode indoor|outdoor` exact readback + invalid token rejection.
    run_cli("shot pat piv_exposure_mode outdoor");
    CHECK(strstr(g_out, "shot param updated (runtime-only): piv_exposure_mode=outdoor") != NULL);
    CHECK(shot_proto()->piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR);

    run_cli("shot pat piv_exposure_mode sunlight");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR);

    // 3. `piv_outdoor_hold_us` [110..500] and `piv_outdoor_max_hold0_us` [110..2500] + paired invariant.
    run_cli("shot pat piv_outdoor_hold_us 109");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_outdoor_hold_us == 120u);
    run_cli("shot pat piv_outdoor_hold_us 501");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_outdoor_hold_us == 120u);
    run_cli("shot pat piv_outdoor_hold_us 150");
    CHECK(strstr(g_out, "shot param updated (runtime-only): piv_outdoor_hold_us=150") != NULL);
    CHECK(shot_proto()->piv_outdoor_hold_us == 150u);

    // Paired invariant: piv_outdoor_max_hold0_us < piv_outdoor_hold_us refused cleanly.
    run_cli("shot pat piv_outdoor_max_hold0_us 149");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_outdoor_max_hold0_us == 1500u);
    run_cli("shot pat piv_outdoor_max_hold0_us 150");
    CHECK(strstr(g_out, "shot param updated (runtime-only): piv_outdoor_max_hold0_us=150") != NULL);
    // Raising piv_outdoor_hold_us above piv_outdoor_max_hold0_us also violates paired invariant.
    run_cli("shot pat piv_outdoor_hold_us 151");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->piv_outdoor_hold_us == 150u);

    run_cli("shot pat piv_outdoor_max_hold0_us 1800");
    CHECK(strstr(g_out, "shot param updated (runtime-only): piv_outdoor_max_hold0_us=1800") != NULL);
    run_cli("shot pat piv");
    CHECK(strstr(g_out, "exp=outdoor out_hold=150 out_h0=1800)") != NULL);

    // 4. `probe_hold_us` floor lowered to 100 us (99 refused, 100 accepted).
    run_cli("shot param probe_hold_us 99");
    CHECK(strstr(g_out, "ERR:") != NULL && shot_proto()->probe_hold_us == 1500u);
    run_cli("shot param probe_hold_us 100");
    CHECK(strstr(g_out, "shot param updated (runtime-only): probe_hold_us=100") != NULL &&
          shot_proto()->probe_hold_us == 100u);

    // 5. All new commands allowed while live strobe mode is armed (when SHOT_IDLE).
    char *av_exp[] = { "shot", "pat", "piv_exposure_mode", "outdoor" };
    char *av_h[]   = { "shot", "pat", "piv_outdoor_hold_us", "120" };
    char *av_h0[]  = { "shot", "pat", "piv_outdoor_max_hold0_us", "1500" };
    char *av_piv[] = { "shot", "pat", "piv" };
    CHECK(allowed_while_live(4, av_exp));
    CHECK(allowed_while_live(4, av_h));
    CHECK(allowed_while_live(4, av_h0));
    CHECK(allowed_while_live(3, av_piv));

    // 6. Refused when shot_state() != SHOT_IDLE.
    run_cli("beam duty 10");
    run_cli("beam on");
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    run_cli("shot pat piv_exposure_mode indoor");
    CHECK(strstr(g_out, "REFUSED:") != NULL &&
          shot_proto()->piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR);
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);
    run_cli("beam off");

    run_cli("shot pat piv_exposure_mode indoor");
    CHECK(strstr(g_out, "shot param updated (runtime-only): piv_exposure_mode=indoor") != NULL &&
          shot_proto()->piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_INDOOR);
    return true;
}

// 1.87 (FW-4): `shot cfg fast on|off` runtime toggle, defaults, persistence across
// `cfg default -> cfg save`, armed refusal, invalid tokens, and `2500` us PIV floor.
static bool v187_cli_fast_cfg_and_piv_2500(void) {
    boot_all();

    // 1. Default fast_trigger is ON and printed in both `shot cfg` and `shot`.
    CHECK(shot_cfg()->fast_trigger);
    run_cli("shot cfg");
    CHECK(strstr(g_out, "fast=on") != NULL);
    // boardd's optical configuration verifies an anchored "mic=log path=... mm"
    // suffix, with or without an explicit pattern_mode.
    run_cli("shot cfg clip hybrid");
    run_cli("shot mic log");
    run_cli("shot cfg");
    CHECK(strstr(g_out, "clip=hybrid") && strstr(g_out, " mic=log path=42.00 mm\n"));
    run_cli("shot");
    CHECK(strstr(g_out, "fast=on") != NULL);

    // 2. Toggle off / on + reject invalid tokens without modifying state.
    run_cli("shot cfg fast off");
    CHECK(strstr(g_out, "runtime-only") != NULL && !shot_cfg()->fast_trigger);
    run_cli("shot cfg");
    CHECK(strstr(g_out, "fast=off") != NULL);
    run_cli("shot cfg fast bogus");
    CHECK(strstr(g_out, "updated") == NULL && !shot_cfg()->fast_trigger);
    run_cli("shot cfg fast 1");
    CHECK(strstr(g_out, "updated") == NULL && !shot_cfg()->fast_trigger);
    run_cli("shot cfg fast on extra");
    CHECK(strstr(g_out, "updated") == NULL && !shot_cfg()->fast_trigger);

    // 3. Survives `cfg default -> cfg save` (runtime-only).
    run_cli("cfg default");
    run_cli("cfg save");
    CHECK(strstr(g_out, "saved:") != NULL && !shot_cfg()->fast_trigger);

    // 4. Refused while SHOT_ARMED.
    run_cli("beam duty 10");
    run_cli("beam on");
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    run_cli("shot cfg fast on");
    CHECK(strstr(g_out, "REFUSED") != NULL && !shot_cfg()->fast_trigger);
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);
    run_cli("beam off");

    run_cli("shot cfg fast on");
    CHECK(strstr(g_out, "runtime-only") != NULL && shot_cfg()->fast_trigger);

    // 5. High-FPS Driver Outdoor ROI `piv_period_us` = 2500 / 3300 accepted, 2499 rejected.
    run_cli("shot pat piv_period_us 2499");
    CHECK(strstr(g_out, "ERR:") != NULL);
    run_cli("shot pat piv_period_us 2500");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 2500u);
    run_cli("shot pat piv_period_us 3300");
    CHECK(strstr(g_out, "updated") != NULL && shot_proto()->piv_period_us == 3300u);
    g_rails = false;
    run_cli("shot test 3 2500 100");
    CHECK(shot_last_ref() && shot_last_ref()->cam_start == CAM_START_RAIL &&
          shot_last_ref()->frame_plan.frame_period_us == 2500u);
    run_cli("cam trig 0 4000 3 3300 100");
    CHECK(shot_last_ref() && shot_last_ref()->cam_start == CAM_START_RAIL &&
          shot_last_ref()->frame_plan.frame_period_us == 3300u);
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(v132_f1_zero_duty_and_threshold_guards),
        TEST(v132_n1_shot_cfg_refused_while_armed),
        TEST(v132_n2_n4_cam_profile_text_and_strobe_prof_lut),
        TEST(v133_f1_cli_gpio10_excluded_while_armed),
        TEST(wp5_cli_shot_arm_dry_vs_live),
        TEST(w1_4_gpio33_rail_safe_and_w1_7_busy_parser),
        TEST(w1_2_w1_6_w1_12_w1_13_cli_guards_and_cfg_default),
        TEST(f4_post_default_calibration_survives_cfg_save),
        TEST(option_b_shot_cfg_thresholds_and_guards),
        TEST(v168_cli_hpf_clip_mic_cfg_and_last),
        TEST(v169_cli_disarm_reason_tmo_default_and_aperiodic_prof),
        TEST(v170_cli_shot_cfg_tmo_range_error),
        TEST(v172_cli_mic_backup_probe_and_live_allowlist),
        TEST(v173_cli_params_patterns_custom_and_guards),
        TEST(v173_optical_transit_window),
        TEST(v173_inspector_uses_selected_train),
        TEST(v173_custom_tail_admission),
        TEST(v173_unrepresentable_numeric_tokens),
        TEST(v174_rev07_custom_cli_and_mic_only_t1a),
        TEST(v178_cli_stage_timing_and_shot_stat),
        TEST(v180_cli_dry_frame_args),
        TEST(v185_cli_mic_stalta_and_piv_pair2),
        TEST(v185_cli_ready_pin_stays_low),
        TEST(v186_cli_outdoor_shutter_params_and_guards),
        TEST(v187_cli_fast_cfg_and_piv_2500),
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
