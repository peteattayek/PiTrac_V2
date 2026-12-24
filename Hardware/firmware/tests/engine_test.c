// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// engine_test.c -- the UNCHANGED strobe.c, camera.c and shot.c, and the `gpio`
// command copied verbatim from cli.c, run against a small model of the registers
// they use (sdk_standin/sdk_standin.h). Added 2026-11-10 for the independent
// review's findings:
//   H7-F2  a camera-gated burst stopped by a power abort, a fault or a timeout was
//          reported "never opened -- nothing fired" after GPIO25 had pulsed;
//   H7-F3  `gpio 10 1` drove the camera trigger with the +5 V rail down.
//
// The model does not run the PIO programs (tests/cam_pio_test.c does that, cycle by
// cycle). The test puts the state machines where the hardware would have them --
// a PC in the burst's high loop with GPIO25 driven, IRQ0 raised, a word in the
// camera's RX FIFO -- and checks what the firmware concludes.

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdk_standin.h"
#include "board.h"
#include "config_store.h"
#include "strobe.h"
#include "camera.h"
#include "cam_plan.h"
#include "shot.h"
#include "safe_state.h"
#include "power_fsm.h"
#include "service.h"
#include "beam.h"
#include "detect.h"
#include "adc_engine.h"
#include "dma_safe.h"
#include "pio_alloc.h"

#include "strobe_burst.pio.h"     // PICO_NO_HARDWARE: the instruction arrays only
#include "strobe_gate.pio.h"
#include "strobe_tail.pio.h"
#include "cam_handshake.pio.h"

static const char *test_name;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #c); \
    return false; } } while (0)

// ===========================================================================
// The register model
// ===========================================================================
#define NPINS 48
static struct { gpio_function_t fn; bool out, dir_out, in; } g_pin[NPINS];

typedef struct {
    bool     enabled;
    unsigned pc;
    unsigned tx;                 // TX FIFO level
    uint32_t rx[8];
    unsigned rx_head, rx_n;
    // Diagnostics: the state at the most recent PC read (the gate witness).
    bool     pc_read_enabled;
} sm_model_t;

pio_hw_t standin_pio[3];
static sm_model_t g_sm[3][4];
static bool     g_irq[3][8];
static bool     g_pio_drive[3][32];      // what each block's SMs drive on a pin
static pwm_hw_t g_pwm;
pwm_hw_t *pwm_hw = &g_pwm;
static uint64_t g_now_us = 1000000u;
static bool     g_pad25_sio_low_at_pc_read;   // GPIO25 SIO, driven low, at the last PIO0 SM0 PC read

static unsigned blk(PIO p) { return (unsigned)(p - standin_pio); }

void standin_hard_assert(int ok, const char *what, const char *file, int line) {
    if (ok) return;
    fprintf(stderr, "hard_assert(%s) failed at %s:%d\n", what, file, line);
    exit(3);
}

uint32_t        clock_get_hz(int clk) { (void)clk; return 150000000u; }
uint64_t        time_us_64(void) { return g_now_us; }
absolute_time_t get_absolute_time(void) { return g_now_us; }
uint32_t        to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
void            busy_wait_us(uint64_t us) { g_now_us += us; }
uint32_t        save_and_disable_interrupts(void) { return 0u; }
void            restore_interrupts(uint32_t s) { (void)s; }

bool gpio_get(uint p) {
    switch (g_pin[p].fn) {
        case GPIO_FUNC_SIO:  return g_pin[p].dir_out ? g_pin[p].out : g_pin[p].in;
        case GPIO_FUNC_PIO0: return g_pio_drive[0][p & 31u];
        case GPIO_FUNC_PIO1: return g_pio_drive[1][p & 31u];
        case GPIO_FUNC_PIO2: return g_pio_drive[2][p & 31u];
        default:             return g_pin[p].in;
    }
}
bool            gpio_get_out_level(uint p) { return g_pin[p].out; }
bool            gpio_is_dir_out(uint p) { return g_pin[p].dir_out; }
gpio_function_t gpio_get_function(uint p) { return g_pin[p].fn; }
void            gpio_put(uint p, bool v) { g_pin[p].out = v; }
void            gpio_set_dir(uint p, bool out) { g_pin[p].dir_out = out; }
void            gpio_set_function(uint p, gpio_function_t fn) { g_pin[p].fn = fn; }

uint pio_get_index(PIO p) { return blk(p); }
uint pio_get_funcsel(PIO p) { return (uint)GPIO_FUNC_PIO0 + blk(p); }
uint pio_get_gpio_base(PIO p) { return p == pio2 ? 16u : 0u; }
void pio_sm_claim(PIO p, uint sm) { (void)p; (void)sm; }
int  pio_add_program(PIO p, const pio_program_t *prog) { (void)p; return 32 - (int)prog->length; }
int  pio_add_program_at_offset(PIO p, const pio_program_t *prog, uint off) { (void)p; (void)prog; return (int)off; }
static uint32_t g_cam_setup_delay_us;
static uint32_t g_cam_launch_stall_us;
static uint64_t g_trig_rise_us;
static bool     g_fault_on_snap;

void pio_sm_set_enabled(PIO p, uint sm, bool en) {
    g_sm[blk(p)][sm].enabled = en;
    if (en) p->ctrl |= 1u << sm; else p->ctrl &= ~(1u << sm);
    if (en && p == PIO_BLK_CAMERA && sm == PIO_SM_CAMERA) {
        if (g_cam_launch_stall_us) g_now_us += g_cam_launch_stall_us;
        g_trig_rise_us = g_now_us;
    }
}
void pio_sm_clear_fifos(PIO p, uint sm) { g_sm[blk(p)][sm].tx = 0; g_sm[blk(p)][sm].rx_n = 0; }
void pio_sm_restart(PIO p, uint sm) { (void)p; (void)sm; }   // the PC is NOT reset (datasheet)
void pio_sm_clkdiv_restart(PIO p, uint sm) { (void)p; (void)sm; }
uint pio_encode_jmp(uint addr) { return addr & 31u; }        // JMP always: opcode 000, cond 000
void pio_sm_exec(PIO p, uint sm, uint instr) {
    if ((instr >> 13) == 0u) g_sm[blk(p)][sm].pc = instr & 31u;     // only jmps are exec'd
}
void pio_sm_set_pins_with_mask(PIO p, uint sm, uint32_t v, uint32_t m) {
    (void)sm;
    for (unsigned i = 0; i < 32; i++) if (m & (1u << i)) g_pio_drive[blk(p)][i] = (v >> i) & 1u;
}
void pio_sm_set_pindirs_with_mask(PIO p, uint sm, uint32_t d, uint32_t m) { (void)p; (void)sm; (void)d; (void)m; }
void pio_gpio_init(PIO p, uint pin) {
    g_pin[pin].fn = (gpio_function_t)(GPIO_FUNC_PIO0 + blk(p));
    if (p == PIO_BLK_CAMERA && pin == PIN_CAM_TRIGGER && g_cam_setup_delay_us) {
        g_now_us += g_cam_setup_delay_us;
    }
}
uint pio_get_dreq(PIO p, uint sm, bool tx) { (void)p; (void)sm; (void)tx; return 0u; }
uint pio_sm_get_pc(PIO p, uint sm) {
    sm_model_t *s = &g_sm[blk(p)][sm];
    s->pc_read_enabled = s->enabled;
    if (p == pio0 && sm == 0u)
        g_pad25_sio_low_at_pc_read = g_pin[PIN_STROBE_PULSE].fn == GPIO_FUNC_SIO &&
                                     g_pin[PIN_STROBE_PULSE].dir_out && !g_pin[PIN_STROBE_PULSE].out;
    return s->pc;
}
uint pio_sm_get_tx_fifo_level(PIO p, uint sm) { return g_sm[blk(p)][sm].tx; }
uint pio_sm_get_rx_fifo_level(PIO p, uint sm) { return g_sm[blk(p)][sm].rx_n; }
bool pio_sm_is_rx_fifo_empty(PIO p, uint sm) { return g_sm[blk(p)][sm].rx_n == 0u; }
void pio_sm_put(PIO p, uint sm, uint32_t d) { (void)d; if (g_sm[blk(p)][sm].tx < 4u) g_sm[blk(p)][sm].tx++; }
uint32_t pio_sm_get(PIO p, uint sm) {
    sm_model_t *s = &g_sm[blk(p)][sm];
    if (!s->rx_n) return 0u;
    uint32_t v = s->rx[s->rx_head];
    s->rx_head = (s->rx_head + 1u) % 8u;
    s->rx_n--;
    return v;
}
bool pio_interrupt_get(PIO p, uint n) { return g_irq[blk(p)][n & 7u]; }
void pio_interrupt_clear(PIO p, uint n) { g_irq[blk(p)][n & 7u] = false; }
void pio_set_irq0_source_enabled(PIO p, uint s, bool en) { (void)p; (void)s; (void)en; }
void irq_set_exclusive_handler(uint num, irq_handler_t h) { (void)num; (void)h; }
void irq_set_enabled(uint num, bool en) { (void)num; (void)en; }

void strobe_burst_program_init(PIO p, uint sm, uint off, uint pin) { (void)pin; g_sm[blk(p)][sm].pc = off; }
void strobe_tail_configure_sm(PIO p, uint sm, uint out_pin, uint cam_trig_pin) { (void)p; (void)sm; (void)out_pin; (void)cam_trig_pin; }
void cam_handshake_program_init(PIO p, uint sm, uint off, uint a, uint b, uint c) {
    (void)a; (void)b; (void)c; g_sm[blk(p)][sm].pc = off;
}

static unsigned g_dma_last_count;
static uint32_t g_strobe_arm_delay_us;
int                dma_claim_unused_channel(bool req) { (void)req; return 3; }
dma_channel_config dma_channel_get_default_config(uint ch) { (void)ch; dma_channel_config c = {0}; return c; }
void channel_config_set_transfer_data_size(dma_channel_config *c, enum dma_channel_transfer_size s) { (void)c; (void)s; }
void channel_config_set_read_increment(dma_channel_config *c, bool i) { (void)c; (void)i; }
void channel_config_set_write_increment(dma_channel_config *c, bool i) { (void)c; (void)i; }
void channel_config_set_dreq(dma_channel_config *c, uint d) { (void)c; (void)d; }
void dma_channel_configure(uint ch, const dma_channel_config *c, volatile void *w,
                           const volatile void *r, uint n, bool trig) {
    (void)ch; (void)c; (void)w; (void)r;
    g_dma_last_count = n;
    if (g_strobe_arm_delay_us) g_now_us += g_strobe_arm_delay_us;
    if (trig) g_sm[0][0].tx = n < 8u ? n : 8u;        // the feed's initial fill (TX joined, 8)
}
dma_stop_t dma_stop_safely(unsigned ch) { (void)ch; dma_stop_t s = { true, false, false, 0u }; return s; }

uint       pwm_gpio_to_slice_num(uint p) { return (p >> 1) & 7u; }
uint       pwm_gpio_to_channel(uint p) { return p & 1u; }
pwm_config pwm_get_default_config(void) { pwm_config c = {0, 0, 0}; return c; }
void       pwm_config_set_wrap(pwm_config *c, uint16_t w) { c->top = w; }
void       pwm_config_set_clkdiv_int(pwm_config *c, uint d) { c->div = d; }
void       pwm_init(uint s, const pwm_config *c, bool start) { (void)s; (void)c; (void)start; }
void       pwm_set_chan_level(uint s, uint ch, uint16_t lvl) {
    uint32_t cc = g_pwm.slice[s].cc;
    g_pwm.slice[s].cc = ch ? ((cc & 0xFFFFu) | ((uint32_t)lvl << 16)) : ((cc & 0xFFFF0000u) | lvl);
}
void       pwm_set_enabled(uint s, bool e) { (void)s; (void)e; }

const pio_program_t strobe_burst_program  = { strobe_burst_program_instructions,
                                              (uint8_t)count_of(strobe_burst_program_instructions), -1 };
const pio_program_t strobe_gate_program   = { strobe_gate_program_instructions,
                                              (uint8_t)count_of(strobe_gate_program_instructions), -1 };
const pio_program_t strobe_tail_program   = { strobe_tail_program_instructions,
                                              (uint8_t)count_of(strobe_tail_program_instructions), -1 };
const pio_program_t cam_handshake_program = { cam_handshake_program_instructions,
                                              (uint8_t)count_of(cam_handshake_program_instructions), -1 };

// ===========================================================================
// The rest of the firmware, as stubs
// ===========================================================================
static bool    g_rails = true;
static fault_t g_fault = FAULT_NONE;
static bool    g_wdog;

bool    power_rails_ready(void) { return g_rails; }
static bool    g_pi, g_sensed;    // the FSM's classification; the 3V3 sensed now
bool    power_pi_present(void) { return g_pi; }
bool    power_pi_3v3_sensed(void) { return g_sensed; }
fault_t fault_current(void) { return g_fault; }
void    fault_raise(fault_t f) { if (g_fault == FAULT_NONE) g_fault = f; }
void    pitrac_watchdog_enable(bool on) { g_wdog = on; }
bool    pitrac_watchdog_enabled(void) { return g_wdog; }
yield_t pitrac_service(void) { return YIELD_OK; }
yield_t pitrac_yield_ms(uint32_t ms) { g_now_us += (uint64_t)ms * 1000u; return YIELD_OK; }
bool    pitrac_abort_pending(void) { return false; }
void    pitrac_abort_taken(void) { }
static bool       g_beam_on;
static bool       g_detect_armed;
static bool       g_detect_shot_mode;
static hpf_mode_t g_hpf_mode;
static float      g_path_mm;
static adc_mode_t g_adc_mode = ADC_MODE_IDLE;
static bool       g_adc_ring_running = true;
static bool       g_shot_adc_owned;
static bool       g_bench_capture;
static bool       g_det_ev_pending;
static detect_shot_event_t g_det_ev_next;
static uint16_t   g_idle_base_mean = 100u;
static uint16_t   g_idle_base_p2p  = 0u;
static bool       g_idle_base_fail = false;
static bool       g_custom_ch5_stream = false;
static uint16_t   g_custom_ch5_val = 100u;
static size_t     g_custom_ch5_rem = 0u;
static uint64_t   g_custom_ch5_group = 0u;
static size_t     g_synth_off = 0u;
static size_t     g_synth_len = 0u;
static uint64_t   g_synth_t0_min = 0u;
static uint64_t   g_synth_t0_max = 0u;
static uint16_t   g_synth_buf[1024];
static bool       g_snap_provide_bump;
static bool       g_snap_provide_decoy;
static bool       g_snap_mic_spike;
static bool       g_snap_mic_poison_all;
static bool       g_snap_fail;
static char       g_a9_log[64];
static unsigned   g_a9_n;
static void a9_rec(char c) {
    if (g_a9_n + 1u < sizeof g_a9_log) { g_a9_log[g_a9_n++] = c; g_a9_log[g_a9_n] = '\0'; }
}

bool     beam_enabled(void) { return g_beam_on; }
uint32_t beam_level(void)   { return g_beam_on ? 100u : 0u; }
uint32_t beam_top(void)     { return 1439u; }
float    beam_duty(void)    { return g_beam_on ? 0.05f : 0.0f; }
bool     beam_enable(bool on) { g_beam_on = on; if (!on) a9_rec('B'); return true; }
bool     safe_state_pi_uart_connected(void) { return g_pi && g_sensed; }
bool    detect_armed(void) { return g_detect_armed; }
bool    detect_arm(bool on) {
    if (g_detect_shot_mode || (on && g_shot_adc_owned)) return false;
    g_detect_armed = on;
    return true;
}
bool    detect_arm_shot(bool on, struct detect_shot_fsm *fsm) {
    (void)fsm;
    if (on) {
        if (g_detect_armed) return false;
        g_detect_shot_mode = true;
        g_detect_armed = true;
        return true;
    }
    if (!g_detect_shot_mode) return true;
    g_detect_shot_mode = false;
    g_detect_armed = false;
    a9_rec('D');
    return true;
}
bool    detect_shot_mode_active(void) { return g_detect_shot_mode; }
bool    detect_shot_step(struct detect_shot_fsm *fsm, struct detect_shot_event *ev) {
    (void)fsm;
    if (!g_detect_shot_mode || !g_det_ev_pending) return false;
    g_det_ev_pending = false;
    if (ev) *ev = g_det_ev_next;
    return true;
}
float   detect_path_mm(void) { return g_path_mm; }
bool    detect_hpf_set(hpf_mode_t m) {
    if (!g_rails) return false;
    g_hpf_mode = m;
    gpio_put(PIN_HPF_TOGGLE, (m == HPF_TRACK) ? HPF_SEL_TRACK : HPF_SEL_HOLD);
    return true;
}
void    detect_hpf_safe_off(void) {
    g_hpf_mode = HPF_TRACK;
    gpio_put(PIN_HPF_TOGGLE, 0);
}
pstate_t power_fsm_state(void) { return g_rails ? PS_BENCH_RUNNING : PS_STANDBY; }
const char *power_state_name(pstate_t s) { return s == PS_STANDBY ? "STANDBY" : "BENCH_RUNNING"; }
void panel_notify_shot_triggered(void) { }
void panel_note_test_or_probe(void) { }
void panel_clear_shot_trigger(void) { }
static pitrac_cfg_t g_cfg_ram;
const pitrac_cfg_t *cfg(void) { return &g_cfg_ram; }
pitrac_cfg_t       *cfg_mut(void) { return &g_cfg_ram; }
hpf_mode_t detect_hpf_mode(void) { return g_hpf_mode; }
bool    detect_last_pass(detect_pass_t *out) { (void)out; return false; }
adc_mode_t adc_engine_mode(void) { return g_adc_mode; }
void    adc_engine_set_mode(adc_mode_t m) {
    g_adc_mode = m;
    if (m == ADC_MODE_IDLE) a9_rec('I');
    else if (m == ADC_MODE_ARMED) a9_rec('A');
}
void    adc_engine_set_shot_owned(bool owned) { g_shot_adc_owned = owned; }
bool    adc_engine_shot_owned(void)           { return g_shot_adc_owned; }
bool    adc_engine_bench_capture_active(void) { return g_bench_capture; }
bool    adc_armed_snapshot(size_t need, uint16_t *ch5, uint16_t *ch7,
                           size_t cap, adc_armed_snap_meta_t *meta) {
    a9_rec('S');
    if (g_fault_on_snap) g_fault = FAULT_SUPPLY_LOST;
    if (meta) memset(meta, 0, sizeof *meta);
    if (g_snap_fail || g_adc_mode != ADC_MODE_ARMED || !ch5 || cap == 0u) {
        if (meta) meta->hw_err = true;
        return false;
    }
    size_t n = (need <= cap) ? need : cap;
    if (n < 512u) n = (cap >= 512u) ? 512u : cap;
    for (size_t i = 0u; i < n; i++) {
        ch5[i] = 100u;
        if (ch7) ch7[i] = 2048u;
    }
    if (ch7 && g_snap_mic_poison_all) {
        // Real adc_armed_snapshot rejects the entire copy on either requested channel's ERR.
        if (meta) meta->conv_err = true;
        return false;
    }
    if (ch7 && g_snap_mic_spike && n > 250u) {
        ch7[250] = 2048u + 412u;
        for (size_t k = 220u; k < 250u; k++) ch7[k] = (k & 1u) ? (2048u + 180u) : (2048u - 180u);
    }
    if (g_snap_provide_bump) {
        // Synthetic 42.0 m/s square bump (path_mm = 42.0 -> 1000 us = 125 samples @ 125 ksps)
        // placed newest-first at k = 10..134 inclusive (age ~80 us).
        for (size_t k = 10u; k <= 134u && k < n; k++) ch5[k] = 2100u;
    }
    if (g_snap_provide_decoy) {
        // Small later decoy bump at age ~40 us (k = 5..30) while real pass was long ago.
        for (size_t k = 5u; k <= 30u && k < n; k++) ch5[k] = 400u;
    }
    if (meta) {
        meta->valid_samples = n;
        meta->rate_hz       = ADC_RATE_MAX_HZ / 4u;
        meta->decim         = 1u;
        meta->t_snap_us     = g_now_us;
        if (g_snap_mic_spike) {
            meta->t_newest_min_us = g_now_us - 102u; // guarded ch5[0]; ch7 is one 2-us slot later
            meta->t_newest_max_us = g_now_us - 86u;
        }
    }
    return true;
}
bool    adc_idle_ch5_baseline(uint16_t *scratch, size_t n,
                              uint16_t *mean_out, uint16_t *p2p_out) {
    (void)scratch; (void)n;
    if (g_idle_base_fail || g_adc_mode != ADC_MODE_IDLE) return false;
    if (mean_out) *mean_out = g_idle_base_mean;
    if (p2p_out)  *p2p_out  = g_idle_base_p2p;
    return true;
}
bool    adc_armed_cursor_sync(adc_armed_cursor_t *cur) {
    if (!cur || g_adc_mode != ADC_MODE_ARMED || !g_adc_ring_running) return false;
    memset(cur, 0, sizeof *cur);
    cur->gen          = 1u;
    cur->next_group   = 0u;
    cur->last_read_us = g_now_us;
    cur->synced       = true;
    g_synth_off       = 0u;
    g_synth_len       = 0u;
    g_custom_ch5_group = 0u;
    return true;
}
bool    adc_armed_read_ch5_since(adc_armed_cursor_t *cur, uint16_t *dst,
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

    if (g_custom_ch5_stream) {
        if (g_custom_ch5_rem == 0u) return true;
        size_t n = (g_custom_ch5_rem > max_samples) ? max_samples : g_custom_ch5_rem;
        for (size_t i = 0u; i < n; i++) dst[i] = g_custom_ch5_val;
        batch->count          = n;
        batch->first_group    = cur->next_group;
        batch->t_first_min_us = g_now_us;
        batch->t_first_max_us = g_now_us;
        batch->more_pending   = (g_custom_ch5_rem > n);
        cur->next_group      += (uint64_t)n;
        g_custom_ch5_rem     -= n;
        g_now_us             += (uint64_t)n * 8u;
        return true;
    }

    if (g_det_ev_pending && g_synth_len == 0u) {
        // Synthesize an exact chronological 125 ksps ch5 pulse matching g_det_ev_next
        // so real detect_adc_feed_batch() inside shot.c emits the requested event!
        const shot_cfg_t *sc = shot_cfg();
        const uint16_t base = g_idle_base_mean;
        const uint16_t thr_lo = (uint16_t)(base + sc->thr_low_delta);
        const uint16_t thr_hi = (uint16_t)(base + sc->thr_high_delta);
        const uint16_t delta  = (thr_lo >= 100u) ? 100u : (uint16_t)(thr_lo > 0u ? thr_lo : 1u);
        size_t n_high = (size_t)((g_det_ev_next.cmp_transit_us + 4u) / 8u);
        if (n_high < 1u) n_high = 1u;
        const size_t q_n = (size_t)((sc->quiet_us + 7u) / 8u) + 1u;
        if (n_high + q_n + 4u > sizeof(g_synth_buf) / sizeof(g_synth_buf[0])) {
            n_high = (sizeof(g_synth_buf) / sizeof(g_synth_buf[0])) - q_n - 4u;
        }
        g_synth_buf[0] = base;
        g_synth_buf[1] = (uint16_t)(base + 2u * sc->thr_high_delta);
        for (size_t i = 2u; i < n_high; i++) g_synth_buf[i] = 2100u;
        if (g_det_ev_next.fragments > 1u && n_high >= 6u) {
            g_synth_buf[n_high / 2u]      = (uint16_t)(thr_lo - delta);
            g_synth_buf[n_high / 2u + 1u] = (uint16_t)(thr_hi + 100u);
        }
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
        return true;
    }
    return true;
}
bool    adc_armed_read_ch5_ch7_since(adc_armed_cursor_t *cur, uint16_t *ch5_dst,
                                     uint16_t *ch7_dst, size_t max_samples,
                                     adc_armed_ch5_batch_t *batch) {
    bool ok = adc_armed_read_ch5_since(cur, ch5_dst, max_samples, batch);
    if (ok && ch7_dst && batch) {
        for (size_t i = 0u; i < batch->count; i++) ch7_dst[i] = 2048u;
    }
    return ok;
}
bool    adc_ring_view(unsigned chan, adc_ring_view_t *v) { (void)chan; (void)v; return false; }
bool    adc_ring_view_valid(const adc_ring_view_t *v, size_t oldest_k) { (void)v; (void)oldest_k; return false; }
bool    adc_ring_running(void) { return g_adc_ring_running; }
size_t  adc_ring_written(void) { return 0u; }
bool    adc_ring_snapshot(adc_ring_snap_t *s) { (void)s; return false; }
bool    adc_ring_arm_burst_stop(uint64_t stop_at_us) { (void)stop_at_us; return false; }
bool    adc_ring_arm_pre_burst_stop(uint64_t stop_at_us) { (void)stop_at_us; return false; }
bool    adc_ring_bind_burst_stop_gen(void) { return false; }
void    adc_ring_cancel_burst_stop(void) {}
void    adc_ring_release_frozen_burst(void) {}
adc_supply_health_t adc_ring_supply_health(void) { return ADC_SUPPLY_HEALTHY; }
bool    adc_ring_supply_healthy(void) { return true; }
bool    adc_ring_dma_is_unsafe(void) { return false; }
bool    adc_ring_on_idle_handoff(void) { return false; }
bool    adc_ring_burst_stopped(adc_ring_snap_t *s) { (void)s; return false; }
adc_retarget_t adc_ring_retarget_burst_stop(uint32_t g, uint64_t t) { (void)g; (void)t; return ADC_RETARGET_ARMED; }
bool    adc_ring_burst_stop_armed_for(uint32_t g) { (void)g; return true; }
bool    adc_engine_start_burst_nb(void) { return true; }
bool    adc_ring_request_en_snap(void) { return true; }
bool    adc_ring_en_snap_ready(adc_ring_snap_t *s) { (void)s; return true; }
uint32_t adc_ring_generation(void) { return 1u; }
void    adc_ring_nb_stop_begin(void) {}
adc_nb_stop_t adc_ring_nb_stop_poll(void) { return ADC_NB_STOP_DONE; }
bool    adc_ring_nb_stop_pending(void) { return false; }
adc_supply_health_t adc_5vin_reentry_poll(adc_ring_snap_t *w) { (void)w; return ADC_SUPPLY_UNHEALTHY; }
void    adc_engine_ensure_idle_nb(void) { adc_engine_set_mode(ADC_MODE_IDLE); }
void    adc_engine_service(void) {}
void    dma_stop_nb_begin(unsigned ch) { (void)ch; }
bool    dma_stop_nb_poll(unsigned ch, dma_stop_t *o) { (void)ch; if (o) { o->completed = true; o->read_error = false; o->write_error = false; o->remaining = 0u; } return true; }
size_t  adc_ring_nb_copy(unsigned c, uint64_t t, uint16_t *d, size_t n, bool *o, uint64_t *s, size_t *w) {
    (void)c; (void)t; (void)d; (void)n; if (o) *o = false; if (s) *s = 0u; if (w) *w = 0u; return 0u;
}
uint64_t adc_ring_total_samples(void) { return 0u; }
size_t  adc_ring_freeze_copy(unsigned c, uint64_t since, uint16_t *dst, size_t cap,
                             bool *over, uint64_t *stop, size_t *w) {
    (void)c; (void)since; (void)dst; (void)cap;
    if (over) *over = true;
    if (stop) *stop = 0u;
    if (w) *w = 0u;
    return 0u;
}
uint32_t adc_ring_freeze_flags(void) { return 0u; }
uint32_t adc_cycles_per_sample(void) { return 300u; }

// The `gpio` command, copied verbatim from cli.c by extract_cli_gpio.py.
#include "cli_gpio_extract.c"

// ===========================================================================
// Fixtures
// ===========================================================================
#define GATE   19u      // strobe_gate.pio, just below the burst
#define BURST  20u      // strobe_burst.pio's first word (`pull`)
#define HI     24u      // the burst's high loop (`jmp x--` with GPIO25 high)
#define LO     28u      // its low loop (`jmp y--` with GPIO25 low)

static void boot(void) {
    for (unsigned p = 0; p < NPINS; p++) { g_pin[p].fn = GPIO_FUNC_SIO; g_pin[p].dir_out = false; g_pin[p].out = false; }
    // As safe_state_init() leaves them.
    g_pin[PIN_PULSE_LIMIT_DIS].dir_out = true;  g_pin[PIN_PULSE_LIMIT_DIS].out = false;
    g_pin[PIN_STROBE_PULSE].dir_out = true;     g_pin[PIN_STROBE_PULSE].out = false;
    g_pin[PIN_CAM_TRIGGER].dir_out = true;      g_pin[PIN_CAM_TRIGGER].out = false;
    g_pin[PIN_SYSTEM_READY].dir_out = true;     g_pin[PIN_SYSTEM_READY].out = false;
    g_pin[PIN_IRQ_OUT].dir_out = true;          g_pin[PIN_IRQ_OUT].out = false;
    g_pin[PIN_HPF_TOGGLE].dir_out = true;       g_pin[PIN_HPF_TOGGLE].out = (HPF_SEL_TRACK != 0);
    g_rails = true;
    g_fault = FAULT_NONE;
    g_pi = g_sensed = false;
    g_beam_on = false;
    g_detect_armed = g_detect_shot_mode = false;
    g_hpf_mode = HPF_TRACK;
    g_path_mm = 0.0f;
    g_adc_mode = ADC_MODE_IDLE;
    g_adc_ring_running = true;
    g_shot_adc_owned = false;
    g_bench_capture = false;
    g_det_ev_pending = false;
    g_idle_base_mean = 100u;
    g_idle_base_p2p  = 0u;
    g_idle_base_fail = false;
    g_custom_ch5_stream = false;
    g_custom_ch5_val = 100u;
    g_custom_ch5_rem = 0u;
    g_synth_off = 0u;
    g_synth_len = 0u;
    g_snap_provide_bump = false;
    g_snap_provide_decoy = false;
    g_snap_mic_spike = false;
    g_snap_mic_poison_all = false;
    g_snap_fail = false;
    g_strobe_arm_delay_us = 0u;
    g_cam_setup_delay_us  = 0u;
    g_cam_launch_stall_us = 0u;
    g_trig_rise_us        = 0u;
    g_fault_on_snap       = false;
    g_a9_n = 0u;
    g_a9_log[0] = '\0';
    strobe_init();
    camera_init();
    shot_init();
    g_now_us += 100000u;                        // past any gate-decay window
}

static const strobe_burst_t k_burst = { 14u, 596u, 3u };

// A camera-gated dry burst, armed and holding at its gate.
static bool arm(void) {
    strobe_result_t r;
    CHECK(strobe_gated_arm(&k_burst, 10000u, &r));
    CHECK(g_sm[0][0].enabled && g_sm[0][0].pc == GATE);
    CHECK(g_pin[PIN_STROBE_PULSE].fn == GPIO_FUNC_PIO0);
    return true;
}

// Where the hardware would be: FIRE taken by the gate, the burst in its first
// pulse (GPIO25 driven high), between pulses, or complete (IRQ0).
static void at_first_pulse(void) { g_sm[0][0].pc = HI; g_pio_drive[0][PIN_STROBE_PULSE] = true; }
static void between_pulses(void) { g_sm[0][0].pc = LO; g_pio_drive[0][PIN_STROBE_PULSE] = false; }
static void completed(void)      { g_sm[0][0].pc = BURST; g_pio_drive[0][PIN_STROBE_PULSE] = false; g_irq[0][0] = true; }

// The gate was read with the engine stopped and GPIO25 already SIO low.
static bool witnessed_stopped(void) {
    CHECK(!g_sm[0][0].pc_read_enabled);
    CHECK(g_pad25_sio_low_at_pc_read);
    return true;
}

// ===========================================================================
// H7-F2: the gate, as the stopped engine shows it
// ===========================================================================

// Stopped before FIRE: the gate never opened. Safe-off, then cancel, twice.
static bool gate_abort_before_fire(void) {
    boot();
    if (!arm()) return false;
    strobe_safe_off();
    if (!witnessed_stopped()) return false;
    strobe_result_t r;
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_CLOSED);
    CHECK(r.outcome == STROBE_RUN_ABORT_POWER);
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_CLOSED);       // repeated: the same
    CHECK(!gpio_get(PIN_STROBE_PULSE) && g_pin[PIN_STROBE_PULSE].fn == GPIO_FUNC_SIO);
    return true;
}

// The review's reproduction: the power FSM's safe-off lands during the first
// pulse. Image 1.4 then reported "never opened".
static bool gate_abort_first_pulse(void) {
    boot();
    if (!arm()) return false;
    at_first_pulse();
    CHECK(gpio_get(PIN_STROBE_PULSE));                          // GPIO25 is high
    strobe_safe_off();
    if (!witnessed_stopped()) return false;
    CHECK(!gpio_get(PIN_STROBE_PULSE));                         // and dropped
    strobe_result_t r;
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
    CHECK(r.outcome == STROBE_RUN_ABORT_POWER);
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);       // repeated: the same
    return true;
}

static bool gate_abort_between_pulses(void) {
    boot();
    if (!arm()) return false;
    between_pulses();
    strobe_safe_off();
    if (!witnessed_stopped()) return false;
    strobe_result_t r;
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
    return true;
}

static bool gate_after_completion(void) {
    boot();
    if (!arm()) return false;
    completed();
    strobe_result_t r;
    CHECK(strobe_gated_poll(&r) == STROBE_GATED_FINISHED);
    CHECK(r.outcome == STROBE_RUN_OK && r.gate == STROBE_GATE_OPENED);
    if (!witnessed_stopped()) return false;
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
    CHECK(r.outcome == STROBE_RUN_OK);                          // a late cancel changes nothing
    return true;
}

// A poll ends it first (rail down, the deadline, a fault), mid-pulse; the cancel
// that follows must report what the poll's stop saw, not infer from the outcome.
static bool gate_cancel_after_poll(void) {
    for (int how = 0; how < 3; how++) {
        boot();
        g_rails = true;
        g_fault = FAULT_NONE;
        if (!arm()) return false;
        at_first_pulse();
        if (how == 0) g_rails = false;
        if (how == 1) g_now_us += 10u * 1000u * 1000u;          // past the CPU deadline
        if (how == 2) g_fault = FAULT_INTERNAL;
        strobe_result_t r;
        CHECK(strobe_gated_poll(&r) == STROBE_GATED_FINISHED);
        if (!witnessed_stopped()) return false;
        CHECK(r.gate == STROBE_GATE_OPENED);
        CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
        CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
        CHECK(how != 0 || r.outcome == STROBE_RUN_ABORT_POWER);
        CHECK(how != 1 || r.outcome == STROBE_RUN_TIMEOUT);
        CHECK(how != 2 || r.outcome == STROBE_RUN_ABORT_FAULT);
    }
    // The control: a fault before FIRE, gate still shut.
    boot();
    g_rails = true;
    g_fault = FAULT_NONE;
    if (!arm()) return false;
    g_fault = FAULT_INTERNAL;
    strobe_result_t r;
    CHECK(strobe_gated_poll(&r) == STROBE_GATED_FINISHED);
    CHECK(r.gate == STROBE_GATE_CLOSED && r.outcome == STROBE_RUN_GATE_HELD);
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_CLOSED);
    return true;
}

// Cancelled while still running: held, cut, or done-but-not-polled.
static bool gate_cancel_active(void) {
    strobe_result_t r;
    boot();
    if (!arm()) return false;
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_CLOSED);
    CHECK(r.outcome == STROBE_RUN_GATE_HELD);
    if (!witnessed_stopped()) return false;

    boot();
    if (!arm()) return false;
    at_first_pulse();
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
    CHECK(r.outcome == STROBE_RUN_GATE_CUT);
    if (!witnessed_stopped()) return false;

    boot();
    if (!arm()) return false;
    completed();
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
    CHECK(r.outcome == STROBE_RUN_OK && r.irq_seen);
    return true;
}

// Any sign the burst ran counts as OPENED. IRQ0 up with the PC still on the gate
// should not happen (the burst raises IRQ0 only after running, and the arm clears
// it), so the read-back must not certify CLOSED from the PC alone if it ever does.
static bool gate_irq0_counts_as_opened(void) {
    boot();
    if (!arm()) return false;
    g_irq[0][0] = true;                                         // PC still on the gate
    strobe_safe_off();
    strobe_result_t r;
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_OPENED);
    return true;
}

static bool gate_unknown_when_never_armed(void) {
    boot();
    strobe_result_t r;
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_UNKNOWN);
    // A refused arm (the rail down) takes no read-back either.
    g_rails = false;
    CHECK(!strobe_gated_arm(&k_burst, 10000u, &r));
    CHECK(r.outcome == STROBE_RUN_REFUSED && r.gate == STROBE_GATE_UNKNOWN);
    CHECK(strobe_gated_cancel(&r) == STROBE_GATE_UNKNOWN);
    return true;
}

// ===========================================================================
// H7-F2 in shot.c: CAM_TIMEOUT is certified only by a gate seen CLOSED
// ===========================================================================

static shot_test_req_t shot_req(void) {
    shot_test_req_t q;
    memset(&q, 0, sizeof q);
    q.first_delay_us = 200u;
    q.timeout_us     = 1000u;
    q.strobe         = true;
    q.burst          = k_burst;
    return q;
}

// The camera engine reports a word (what cam_handshake.pio would push).
static void cam_word(uint32_t w) {
    sm_model_t *s = &g_sm[1][0];
    s->rx[(s->rx_head + s->rx_n) % 8u] = w;
    s->rx_n++;
}

static void run_shot_steps(void) { for (int i = 0; i < 6 && shot_busy(); i++) shot_step(); }

static bool shot_timeout_certified(void) {
    boot();
    shot_test_req_t q = shot_req();
    shot_result_t r;
    CHECK(shot_test_start(&q, &r));
    CHECK(g_sm[1][0].enabled && g_sm[0][0].pc == GATE);
    cam_word(CAM_WORD_TIMEOUT);
    run_shot_steps();
    CHECK(!shot_busy());
    CHECK(shot_last(&r));
    CHECK(r.end == SHOT_END_CAM_TIMEOUT);
    CHECK(r.gate == STROBE_GATE_CLOSED);
    CHECK(r.strobe.outcome == STROBE_RUN_GATE_HELD);
    CHECK(g_fault == FAULT_CAM_TIMEOUT);
    if (!witnessed_stopped()) return false;
    return true;
}

// The camera says TIMEOUT, but the strobe engine had run past its gate: not a
// clean timeout, and never "nothing fired".
static bool shot_timeout_contradicted(void) {
    boot();
    shot_test_req_t q = shot_req();
    shot_result_t r;
    CHECK(shot_test_start(&q, &r));
    at_first_pulse();
    cam_word(CAM_WORD_TIMEOUT);
    run_shot_steps();
    CHECK(shot_last(&r));
    CHECK(r.end == SHOT_END_ENGINE);
    CHECK(r.gate == STROBE_GATE_OPENED);
    CHECK(g_fault == FAULT_INTERNAL);
    CHECK(!gpio_get(PIN_STROBE_PULSE) && !gpio_get(PIN_CAM_TRIGGER));
    return true;
}

// The review's reachable scenario: a physical shutdown press is serviced during the
// burst. The power FSM runs strobe_safe_off() then camera_safe_off(); the next
// shot_step() logs the abort -- and must say the gate OPENED.
static bool shot_power_abort_mid_burst(void) {
    boot();
    shot_test_req_t q = shot_req();
    shot_result_t r;
    CHECK(shot_test_start(&q, &r));
    cam_word(5997u - 3u);                                       // both strobes seen, early
    shot_step();
    CHECK(shot_state() == SHOT_FIRING);
    at_first_pulse();
    strobe_safe_off();                                          // power_fsm.c, in this order
    camera_safe_off();
    run_shot_steps();
    CHECK(shot_last(&r));
    CHECK(r.end == SHOT_END_ABORTED);
    CHECK(r.gate == STROBE_GATE_OPENED);
    CHECK(r.strobe.outcome == STROBE_RUN_ABORT_POWER);
    CHECK(!gpio_get(PIN_STROBE_PULSE) && !gpio_get(PIN_CAM_TRIGGER));
    return true;
}

// And before FIRE, the same abort is proven CLOSED.
static bool shot_power_abort_before_fire(void) {
    boot();
    shot_test_req_t q = shot_req();
    shot_result_t r;
    CHECK(shot_test_start(&q, &r));
    strobe_safe_off();
    camera_safe_off();
    run_shot_steps();
    CHECK(shot_last(&r));
    CHECK(r.end == SHOT_END_ABORTED);
    CHECK(r.gate == STROBE_GATE_CLOSED);
    return true;
}

static bool shot_fired(void) {
    boot();
    shot_test_req_t q = shot_req();
    shot_result_t r;
    CHECK(shot_test_start(&q, &r));
    cam_word(5997u - 3u);
    shot_step();
    completed();
    shot_step();
    cam_word(CAM_WORD_END);
    run_shot_steps();
    CHECK(shot_last(&r));
    CHECK(r.end == SHOT_END_FIRED);
    CHECK(r.pulses_fired == 3u);
    CHECK(r.strobe.outcome == STROBE_RUN_OK && r.gate == STROBE_GATE_OPENED);
    CHECK(g_fault == FAULT_NONE);
    return true;
}

// ===========================================================================
// H7-F3: the camera trigger by hand
// ===========================================================================

static bool gpio_cmd(const char *pin, const char *level) {
    char a0[] = "gpio", a1[8], a2[8];
    snprintf(a1, sizeof a1, "%s", pin);
    snprintf(a2, sizeof a2, "%s", level);
    char *argv[] = { a0, a1, a2 };
    cmd_gpio(3, argv);
    return true;
}

static bool trigger_high(void) {
    return g_pin[PIN_CAM_TRIGGER].fn == GPIO_FUNC_SIO && g_pin[PIN_CAM_TRIGGER].dir_out &&
           g_pin[PIN_CAM_TRIGGER].out;
}

// The review's reproduction: STANDBY (rail down), `gpio 10 1`.
static bool manual_trigger_rail_down(void) {
    boot();
    g_rails = false;
    CHECK(camera_manual_trigger(true) == CAM_START_RAIL);
    CHECK(!trigger_high());
    gpio_cmd("10", "1");
    CHECK(!trigger_high() && !gpio_get(PIN_CAM_TRIGGER));
    return true;
}

static bool manual_trigger_fault(void) {
    boot();
    g_fault = FAULT_CAM_TIMEOUT;
    CHECK(camera_manual_trigger(true) == CAM_START_FAULT);
    gpio_cmd("10", "1");
    CHECK(!trigger_high());
    return true;
}

static bool manual_trigger_busy(void) {
    boot();
    shot_test_req_t q = shot_req();
    q.strobe = false;
    q.hold_us = 100u;
    shot_result_t r;
    CHECK(shot_test_start(&q, &r));                             // a handshake running
    CHECK(camera_manual_trigger(true) == CAM_START_BUSY);
    gpio_cmd("10", "1");
    CHECK(g_pin[PIN_CAM_TRIGGER].fn == GPIO_FUNC_PIO1);         // still the engine's
    return true;
}

// The 7a static check, rail up: high, the strobes follow (the loopback), low; and a
// manual high is dropped by the next rail-down.
static bool manual_trigger_rail_up(void) {
    boot();
    gpio_cmd("10", "1");
    CHECK(trigger_high() && gpio_get(PIN_CAM_TRIGGER));
    gpio_cmd("10", "0");
    CHECK(!gpio_get(PIN_CAM_TRIGGER));
    gpio_cmd("10", "1");
    CHECK(trigger_high());
    camera_safe_off();                                          // what every rail-down runs
    CHECK(!gpio_get(PIN_CAM_TRIGGER));
    // Low is always admitted, rail down or not.
    g_rails = false;
    CHECK(camera_manual_trigger(false) == CAM_START_OK);
    CHECK(!gpio_get(PIN_CAM_TRIGGER));
    // Another writable pin is unaffected: still a plain write.
    gpio_cmd("18", "1");
    CHECK(g_pin[PIN_LED_RED].out);
    return true;
}

// ===========================================================================
// Live mode and a Pi (image 1.8, owner 2026-11-12): the real strobe_live_arm()
// and strobe_live_service() in strobe.c, not just the policy.
// ===========================================================================

static void set_pi(bool fsm_present, bool sensed) { g_pi = fsm_present; g_sensed = sensed; }

static strobe_refusal_t exit_refusal(void) {
    strobe_info_t i;
    strobe_info(&i);
    return i.live_exit == STROBE_LIVE_EXIT_CONDITION ? i.live_exit_refusal : STROBE_OK;
}

// No Pi: live mode arms the watchdog, needs it, and gives it back on exit.
static bool live_no_pi_arms_watchdog(void) {
    boot();
    set_pi(false, false); g_wdog = false;
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(strobe_live_armed());
    CHECK(g_wdog);
    CHECK(strobe_live_watchdog_required());
    strobe_live_service();
    CHECK(strobe_live_armed());
    strobe_live_disarm();
    CHECK(!strobe_live_armed());
    CHECK(!g_wdog);
    CHECK(!strobe_live_watchdog_required());
    return true;
}

// A Pi powered: live mode arms, leaves the watchdog off, and holds without it.
static bool live_with_pi_no_watchdog(void) {
    boot();
    set_pi(true, true); g_wdog = false;
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(strobe_live_armed());
    CHECK(!g_wdog);
    CHECK(!strobe_live_watchdog_required());
    strobe_live_service();
    CHECK(strobe_live_armed());
    CHECK(!g_wdog);
    strobe_live_disarm();
    CHECK(!strobe_live_armed());
    return true;
}

// A Pi that goes away (both observations agree) ends the session, gate at 0.
static bool live_pi_goes_away(void) {
    boot();
    set_pi(true, true); g_wdog = false;
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(strobe_gate_set(1u) == STROBE_OK);
    set_pi(false, false);
    strobe_live_service();
    CHECK(!strobe_live_armed());
    CHECK(exit_refusal() == STROBE_REFUSE_PI_CHANGED);
    CHECK(strobe_gate_level() == 0u);
    CHECK(!g_wdog);
    return true;
}

// V18-F1, A: the 3V3 sensed now is gone while the FSM still classifies a Pi.
// UNSETTLED ends the session at once, gate at 0, and live mode will not re-arm.
static bool live_pi_sense_lost(void) {
    boot();
    set_pi(true, true); g_wdog = false;
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(strobe_gate_set(1u) == STROBE_OK);
    set_pi(true, false);
    strobe_live_service();
    CHECK(!strobe_live_armed());
    CHECK(exit_refusal() == STROBE_REFUSE_PI_UNSETTLED);
    CHECK(strobe_gate_level() == 0u);
    CHECK(!g_wdog);
    CHECK(strobe_live_arm() == STROBE_REFUSE_PI_UNSETTLED);
    CHECK(!g_wdog);
    return true;
}

// A Pi that appears (both agree) in a session armed without one ends it, and the
// watchdog live mode armed is given back.
static bool live_pi_appears(void) {
    boot();
    set_pi(false, false); g_wdog = false;
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(g_wdog);
    set_pi(true, true);
    strobe_live_service();
    CHECK(!strobe_live_armed());
    CHECK(exit_refusal() == STROBE_REFUSE_PI_CHANGED);
    CHECK(!g_wdog);
    return true;
}

// V18-F1, B: a late Pi's 3V3 is sensed before the FSM's debounce promotes it.
// A no-Pi session ends at once and hands its watchdog back: never a powered Pi
// under live mode's watchdog.
static bool live_pi_sense_rises(void) {
    boot();
    set_pi(false, false); g_wdog = false;
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(g_wdog);
    CHECK(strobe_gate_set(1u) == STROBE_OK);
    set_pi(false, true);
    strobe_live_service();
    CHECK(!strobe_live_armed());
    CHECK(exit_refusal() == STROBE_REFUSE_PI_UNSETTLED);
    CHECK(strobe_gate_level() == 0u);
    CHECK(!g_wdog);
    return true;
}

// Never arm on a guess: either disagreement refuses, and nothing arms the watchdog.
static bool live_arm_refused_unsettled(void) {
    boot();
    g_wdog = false;
    set_pi(false, true);
    CHECK(strobe_live_arm() == STROBE_REFUSE_PI_UNSETTLED);
    CHECK(!strobe_live_armed());
    CHECK(!g_wdog);
    set_pi(true, false);
    CHECK(strobe_live_arm() == STROBE_REFUSE_PI_UNSETTLED);
    CHECK(!strobe_live_armed());
    CHECK(!g_wdog);
    return true;
}

// The operator's own `wdog on` before arming with a Pi stays theirs: live mode
// neither claims it nor turns it off.
static bool live_with_pi_keeps_operator_watchdog(void) {
    boot();
    set_pi(true, true); g_wdog = true;
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(g_wdog);
    strobe_live_disarm();
    CHECK(g_wdog);
    return true;
}

// WP3 (image 1.30/1.31): End-to-end DRY detected shot: arm preconditions -> A9 order
// (beam quench + detect disarm + ARMED snapshot BEFORE ADC_MODE_IDLE) -> ADC5
// 42 m/s refinement -> LUT bin 42 -> strobe_gated_arm_profile -> camera handshake
// -> FIRED -> SHOT_IDLE + HPF_TRACK + non-blocking PIN_IRQ_OUT pulse.
static bool wp3_detected_shot_dry_e2e(void) {
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f; // 42.0 mm / 1.000 ms = 42.0 m/s -> strict present LUT bin 42
    g_snap_provide_bump = true;

    // Precondition: refuses while beam is off.
    CHECK(!shot_arm(true) && shot_state() == SHOT_IDLE);

    // Arm with beam on, rails up, live Pi present (Option B: NO PIO2 SM0 / U15 armed;
    // Upgrade A: default armed_hpf_mode is HPF_TRACK!).
    g_beam_on = true;
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(!g_detect_shot_mode && !g_detect_armed && g_adc_mode == ADC_MODE_ARMED);
    CHECK(!detect_arm(true)); // concurrent bench detect arm refused while shot owns ADC
    CHECK(g_shot_adc_owned);
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(!gpio_get_out_level(PIN_IRQ_OUT));

    // Feed a triggering ch5 pulse through real detect_adc_feed_batch();
    // verify A9 order "ABSI" (Armed -> Beam off -> Snapshot -> ADC Idle; no PIO2 disarm).
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq                 = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 80u;
    g_det_ev_next.cmp_transit_us      = 980u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step();

    CHECK(shot_state() == SHOT_CAM_WAIT);
    CHECK(!g_beam_on && !g_detect_shot_mode && !g_detect_armed && g_adc_mode == ADC_MODE_IDLE);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(strcmp(g_a9_log, "ABSI") == 0);
    CHECK(g_sm[1][0].enabled && g_sm[0][0].pc == GATE); // camera armed, strobe held at gate

    // Camera strobes arrive, FIRE opens gate, burst completes (IRQ0).
    cam_word(0u);
    shot_step();
    CHECK(shot_state() == SHOT_FIRING);
    completed();
    shot_step();
    cam_word(CAM_WORD_END);
    run_shot_steps();

    CHECK(shot_state() == SHOT_IDLE && !shot_busy() && !g_shot_adc_owned);
    CHECK(g_hpf_mode == HPF_TRACK);
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && !r->test && r->end == SHOT_END_FIRED);
    CHECK(r->refined.speed_valid && r->refined.speed_mps > 41.0f && r->refined.speed_mps < 43.0f);
    CHECK(!r->used_fallback && r->lut_bin == 42u && r->profile.count >= 4u);
    CHECK(r->pulses_fired == (uint8_t)r->profile.count && !r->strobe.live);

    // WP6: non-blocking PIN_IRQ_OUT pulse stays high for SHOT_IRQ_PULSE_US, then clears!
    CHECK(gpio_get_out_level(PIN_IRQ_OUT));
    g_now_us += SHOT_IRQ_PULSE_US - 1u;
    shot_step();
    CHECK(gpio_get_out_level(PIN_IRQ_OUT));
    g_now_us += 1u;
    shot_step();
    CHECK(!gpio_get_out_level(PIN_IRQ_OUT));
    return true;
}

// WP3 guards: invalid speed falls back to D4 upstream driver; STROBE_REFUSE_GATED_LIVE
// blocks live gated arming; CAM_TIMEOUT certifies STROBE_GATE_CLOSED; !power_pi_present
// suppresses PIN_SYSTEM_READY and PIN_IRQ_OUT; rail/fault aborts SHOT_ARMED cleanly.
static bool wp3_detected_shot_fallback_and_guards(void) {
    // 1. Invalid speed (path_mm == 0) + no Pi -> D4 driver fallback (8 pulses in legacy
    //    piv_mode=0, 5 pulses multi-frame in piv_mode=1), PIN_SYSTEM_READY and PIN_IRQ_OUT
    //    remain strictly 0 (never drive unpowered Pi).
    boot();
    CHECK(shot_param_set_u32(shot_param_find("piv_mode"), 0u) == SHOT_PARAM_OK);
    set_pi(false, false);
    g_path_mm = 0.0f;
    g_snap_fail = true;
    g_beam_on = true;
    CHECK(shot_arm(true) && !gpio_get_out_level(PIN_SYSTEM_READY));
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us = g_now_us - 60u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 52u;
    g_det_ev_next.fall_uncertainty_us = 8u;
    g_det_ev_next.t_ref_us = g_now_us;
    g_det_ev_next.cmp_transit_us = 200u; g_det_ev_next.age_us = 52u; g_det_ev_next.fragments = 1u;
    g_det_ev_pending = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    cam_word(0u);
    shot_step();
    completed();
    shot_step();
    cam_word(CAM_WORD_END);
    run_shot_steps();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->refined.speed_valid);
    CHECK(r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN && r->profile.count == 8u && r->first_delay_us == 0u);
    CHECK(r->pulses_fired == 8u && !r->strobe.live);
    CHECK(!gpio_get_out_level(PIN_IRQ_OUT) && !gpio_get_out_level(PIN_SYSTEM_READY));

    // 2. Dry-only enforcement: strobe_gated_arm_profile() refuses with STROBE_REFUSE_GATED_LIVE
    //    when live mode is armed, and shot_arm(true) refuses while live is armed.
    boot();
    CHECK(strobe_live_arm() == STROBE_OK);
    g_beam_on = true;
    CHECK(!shot_arm(true));
    g_beam_on = false;
    strobe_profile_t prof;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &prof) == STROBE_BURST_OK);
    strobe_result_t sr;
    CHECK(!strobe_gated_arm_profile(&prof, 10000u, &sr));
    CHECK(sr.outcome == STROBE_RUN_REFUSED && sr.refusal == STROBE_REFUSE_GATED_LIVE);
    strobe_live_disarm();

    // 3. CAM_TIMEOUT on detected shot certifies STROBE_GATE_CLOSED and latches FAULT_CAM_TIMEOUT.
    boot();
    set_pi(true, true);
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_det_ev_pending = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    cam_word(CAM_WORD_TIMEOUT);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_CAM_TIMEOUT && r->gate == STROBE_GATE_CLOSED);
    CHECK(g_fault == FAULT_CAM_TIMEOUT && witnessed_stopped());

    // 4. Rail drop while SHOT_ARMED disarms cleanly back to SHOT_IDLE & PIN_SYSTEM_READY low.
    boot();
    set_pi(true, true);
    g_beam_on = true;
    CHECK(shot_arm(true) && gpio_get_out_level(PIN_SYSTEM_READY));
    g_rails = false;
    shot_step();
    CHECK(shot_state() == SHOT_IDLE && !g_detect_shot_mode && !g_shot_adc_owned &&
          !gpio_get_out_level(PIN_SYSTEM_READY));
    return true;
}

// V130-F1: Pi-facing pins (PIN_SYSTEM_READY, PIN_IRQ_OUT) require live
// PIN_PI_3V3_SENSE (power_pi_3v3_sensed()) AND refuse raw CLI gpio writes.
static bool v130_f1_pi_pin_guards(void) {
    boot();
    // (a) CLI raw write refusal on PIN_SYSTEM_READY (GPIO2) and PIN_IRQ_OUT (GPIO3),
    //     even when Pi is powered and rails are ready.
    set_pi(true, true);
    gpio_cmd("2", "1");
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    gpio_cmd("3", "1");
    CHECK(!gpio_get_out_level(PIN_IRQ_OUT));

    // (b) Sensed Pi power loss (g_sensed = false while g_pi = true, i.e., power_fsm
    //     still in PS_RUNNING during watch_pi_down()) forces PIN_SYSTEM_READY low
    //     immediately on shot_step(), and refuses driving it high on shot_arm(true).
    g_beam_on = true;
    CHECK(shot_arm(true) && gpio_get_out_level(PIN_SYSTEM_READY)); // positive control
    set_pi(true, false); // live 3V3 sense drops while FSM still classifies Pi present!
    shot_step();
    CHECK(shot_state() == SHOT_ARMED && !gpio_get_out_level(PIN_SYSTEM_READY));
    set_pi(false, true); // FSM does not classify Pi present even if sense is high -> still low!
    shot_step();
    CHECK(shot_state() == SHOT_ARMED && !gpio_get_out_level(PIN_SYSTEM_READY));

    // (c) Positive control: live sense returns -> PIN_SYSTEM_READY drives high,
    //     detected shot completes -> PIN_IRQ_OUT drives high, then live sense drops
    //     mid-pulse -> PIN_IRQ_OUT drops immediately before SHOT_IRQ_PULSE_US expires!
    set_pi(true, true);
    shot_step();
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY));
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us = g_now_us;
    g_det_ev_next.age_us = 80u;
    g_det_ev_next.cmp_transit_us = 980u;
    g_det_ev_next.fragments = 1u;
    g_det_ev_pending = true;
    shot_step();
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    CHECK(gpio_get_out_level(PIN_IRQ_OUT)); // positive control: live Pi gets IRQ pulse
    set_pi(true, false);                    // live 3V3 drops mid-pulse!
    shot_step();
    CHECK(!gpio_get_out_level(PIN_IRQ_OUT)); // immediately dropped!
    return true;
}

// V130-F3 & V130-F4: Rollback on failed ADC_MODE_ARMED ring start, refusal during
// bench capture, and shot_arm(false) from SHOT_IDLE preserving bench-owned detect.
static bool v130_f3_shot_arm_rollback_and_ownership(void) {
    // 1. Failed ADC ring start (e.g. s_ring_dma_unsafe -> adc_ring_running() == false):
    //    shot_arm(true) must refuse and roll back HPF, detect, ADC mode, ownership, READY.
    boot();
    set_pi(true, true);
    g_beam_on = true;
    g_adc_ring_running = false;
    CHECK(!shot_arm(true));
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(g_hpf_mode == HPF_TRACK);
    CHECK(!g_detect_shot_mode && !g_detect_armed);
    CHECK(g_adc_mode == ADC_MODE_IDLE && !g_shot_adc_owned);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));

    // 2. Active bench capture blocks shot_arm(true).
    boot();
    set_pi(true, true);
    g_beam_on = true;
    g_bench_capture = true;
    CHECK(!shot_arm(true) && shot_state() == SHOT_IDLE && !g_shot_adc_owned);

    // 3. V130-F4: shot_arm(false) from SHOT_IDLE does NOT tear down bench-owned detect!
    boot();
    CHECK(detect_arm(true) && g_detect_armed && !g_detect_shot_mode);
    CHECK(shot_arm(false));
    CHECK(g_detect_armed && !g_detect_shot_mode);
    return true;
}

// V130-F6 & V130-N2: Delayed-drain decoy rejection -> D4 fallback; invalid/empty
// CUSTOM mode reports STROBE_LUT_F_CUSTOM_INVALID (not MISSING); non-LUT SHORT
// reports lut_bin == STROBE_LUT_NO_BIN (0xFF, not 0).
static bool v130_f6_decoy_rejection_and_n2_custom_and_sentinel(void) {
    // 1. V130-F6: Delayed drain (fall_uncertainty_us = 4000 us >> cmp_transit_us/2)
    //    with a decoy bump present at k=5..30 -> MUST reject speed and use D4 fallback.
    boot();
    CHECK(shot_param_set_u32(shot_param_find("piv_mode"), 0u) == SHOT_PARAM_OK);
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_decoy = true;
    g_beam_on = true;
    CHECK(shot_arm(true));
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 4050u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 50u;
    g_det_ev_next.fall_uncertainty_us = 4000u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 50u;
    g_det_ev_next.cmp_transit_us      = 500u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step();
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED);
    CHECK(!r->refined.speed_valid && (r->refined.quality & DQ_NO_CROSSING));
    CHECK(r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN && r->profile.count == 8u);

    // 2. 1.74 (Rev 07, supersedes old V130-N2 empty-CUSTOM fallback): Empty optical
    //    CUSTOM MUST be refused at public API selection AND at flash-restore + arm
    //    (zero silent substitution to D4 driver!).
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_cfg_t c = *shot_cfg();
    c.pattern_mode = STROBE_PAT_CUSTOM;
    memset(&c.custom, 0, sizeof c.custom); // empty/invalid custom
    CHECK(!shot_set_cfg_checked(&c));
    CHECK(shot_cfg()->pattern_mode == STROBE_PAT_LUT);
    // Simulated flash restore of CUSTOM with empty RAM vector blocks dry arming cleanly:
    shot_restore_cfg(&c);
    CHECK(shot_custom_restore_blocked() && shot_cfg()->pattern_mode == STROBE_PAT_CUSTOM);
    g_beam_on = true;
    CHECK(!shot_arm(true) && shot_state() == SHOT_IDLE);
    // Selecting a valid non-CUSTOM mode clears restore block:
    c.pattern_mode = STROBE_PAT_LUT;
    CHECK(shot_set_cfg_checked(&c) && !shot_custom_restore_blocked());

    // 3. V130-N2: Non-LUT STROBE_PAT_SHORT -> lut_bin == STROBE_LUT_NO_BIN (0xFF, NOT 0).
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    c = *shot_cfg();
    c.pattern_mode = STROBE_PAT_SHORT;
    shot_set_cfg(&c);
    g_beam_on = true;
    CHECK(shot_arm(true));
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq                 = 1u;
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_next.age_us              = 80u;
    g_det_ev_next.cmp_transit_us      = 980u;
    g_det_ev_next.fragments           = 1u;
    g_det_ev_pending = true;
    shot_step();
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && r->refined.speed_valid && !r->used_fallback);
    CHECK(r->lut_bin == STROBE_LUT_NO_BIN);
    return true;
}

// V131-F5: Optical bench controls while SHOT_ARMED and refused shot_arm HPF preservation.
static bool v131_f5_optical_controls_and_refused_arm_hpf(void) {
    // 1. beam_enable(false) while SHOT_ARMED immediately disarms on shot_step(),
    //    drops PIN_SYSTEM_READY, disarms detect SM, releases ADC, restores HPF_TRACK,
    //    and produces NO false trigger!
    boot();
    set_pi(true, true);
    g_beam_on = true;
    CHECK(shot_arm(true));
    CHECK(shot_state() == SHOT_ARMED);
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));

    // Raw GPIO33 (PIN_HPF_TOGGLE) CLI write MUST be refused while SHOT_ARMED (in TRACK)!
    char a0[] = "gpio", a1[] = "33", a2[] = "1";
    char *av[] = { a0, a1, a2 };
    cmd_gpio(3, av);
    CHECK(gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(shot_state() == SHOT_ARMED);

    // Beam safety off while ARMED disarms cleanly and drops READY.
    beam_enable(false);
    g_det_ev_pending = true; // even if an edge was pending, beam off cancels ARMED!
    shot_step();
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(!g_detect_shot_mode && !g_detect_armed);
    CHECK(!g_shot_adc_owned && g_adc_mode == ADC_MODE_IDLE);
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(shot_last_ref() == NULL); // no false trigger!

    // Positive re-arm after beam is re-enabled!
    g_det_ev_pending = false;
    beam_enable(true);
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);

    // 2. Refused shot_arm(true) when bench SM owns detect and bench HPF is HOLD
    //    MUST preserve bench HPF HOLD untouched!
    boot();
    set_pi(true, true);
    g_beam_on = true;
    CHECK(detect_hpf_set(HPF_HOLD));
    CHECK(detect_arm(true));
    CHECK(!shot_arm(true));
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(g_detect_armed && !g_detect_shot_mode);
    CHECK(g_hpf_mode == HPF_HOLD && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_HOLD != 0));
    return true;
}

// V131-F6: first_delay_us subtracts variable setup latency (including strobe DMA
// prefill/gate arming) right up to camera_start(), reporting late=true honestly.
static bool v131_f6_first_delay_subtracts_setup_and_reports_late(void) {
    // RH bin 42, v = 42.0 m/s, x_ref = 27.9 mm ->
    // target_off = (36.3 - 27.9) * 1000 / 42 + STROBE_LUT_READINESS_US (200 + 250 = 450 us).
    const uint32_t target_off = 200u + (uint32_t)STROBE_LUT_READINESS_US;
    // (a) Delayed setup (target_off + 25 us during strobe_gated_arm_profile) exhausts budget ->
    //     first_delay_us == 0 and late == true!
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_cfg_t c = *shot_cfg();
    c.x_ref_mm = 27.9f;
    shot_set_cfg(&c);
    g_beam_on = true;
    g_strobe_arm_delay_us = target_off + 25u;
    CHECK(shot_arm(true));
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
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(r->analysis_us >= target_off + 25u);
    CHECK(r->first_delay_us == 0u && r->late);
    CHECK(r->cam_req.first_delay_us == 0u);

    // (b) Moderate setup delay ((target_off - 125 us) strobe arm + 85 us physical fall lag =
    //     target_off - 40 us) reduces remaining first_delay_us accurately (~40 us, late=false).
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_set_cfg(&c);
    g_beam_on = true;
    g_strobe_arm_delay_us = target_off - 125u;
    CHECK(shot_arm(true));
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.t_ref_us           = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(!r->late && r->first_delay_us >= 35u && r->first_delay_us <= 45u);
    CHECK(r->cam_req.first_delay_us == r->first_delay_us);

    // (c) On-time positive control (0 us strobe arm + 85 us physical fall lag -> target_off - 85 us).
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_set_cfg(&c);
    g_beam_on = true;
    g_strobe_arm_delay_us = 0u;
    CHECK(shot_arm(true));
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.t_ref_us           = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(!r->late && r->first_delay_us >= target_off - 90u && r->first_delay_us <= target_off - 80u);
    return true;
}

// V132-F4: Absolute launch deadline carried all the way to PIO trigger rise in
// camera_start_for_deadline(). Exercises:
//  (1) Preemption/delay injected AFTER strobe_gated_arm_profile() during camera
//      setup (+100 us strobe arm + (target_off - 95 us) camera setup = target_off + 5 us
//      -> budget exhausted -> first_delay_us == 0 AND late == true!).
//  (2) Unexpected 2 us stall inside the IRQ-masked launch bracket with 1 us
//      residual -> post-launch re-evaluation reports late == true!
//  (3) On-time positive control: g_trig_rise_us + first_delay_us == target_fire_us!
static bool v132_f4_camera_deadline_preemption_and_bracket_stall(void) {
    // RH bin 42, v = 42.0 m/s, x_ref = 27.9 mm -> target offset = 200 + STROBE_LUT_READINESS_US.
    const uint32_t target_off = 200u + (uint32_t)STROBE_LUT_READINESS_US;
    shot_cfg_t c = *shot_cfg();
    c.x_ref_mm = 27.9f;

    // 1. +100 us strobe arm + +(target_off - 95) us camera setup = target_off + 5 us > target_off -> expired!
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_set_cfg(&c);
    g_beam_on = true;
    g_strobe_arm_delay_us = 100u;
    g_cam_setup_delay_us  = target_off - 95u;
    CHECK(shot_arm(true));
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
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(r->first_delay_us == 0u && r->late);
    CHECK(r->cam_req.first_delay_us == 0u);

    // 2. 1 us residual + 2 us tail stall inside launch bracket -> late == true!
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_set_cfg(&c);
    g_beam_on = true;
    // Physical fall lag = 85 us; strobe arm = 100 us; cam setup = target_off - 186 us ->
    // elapsed = target_off - 1 us (1 us residual). Then 2 us stall inside launch bracket
    // -> trigger rises at +(target_off + 1 us) -> late == true!
    g_strobe_arm_delay_us = 100u;
    g_cam_setup_delay_us  = target_off - 186u;
    g_cam_launch_stall_us = 2u;
    CHECK(shot_arm(true));
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.t_ref_us           = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(r->late);

    // 3. On-time positive control: 85 us fall lag + 50 us strobe + 30 us cam setup = 165 us
    //    -> (target_off - 165) us remaining, late == false, g_trig_rise_us + first_delay_us == target_fire_us!
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_set_cfg(&c);
    g_beam_on = true;
    g_strobe_arm_delay_us = 50u;
    g_cam_setup_delay_us  = 30u;
    CHECK(shot_arm(true));
    const uint64_t fall_ref = g_now_us - 85u;
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.t_ref_us           = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(!r->late && r->first_delay_us == target_off - 165u);
    CHECK(g_trig_rise_us + (uint64_t)r->first_delay_us == fall_ref + (uint64_t)target_off);
    return true;
}

// V131-N1 & V131-N4: Early abort in step_analysing reports lut_bin == NO_BIN,
// and shot_set_cfg() caps cam_timeout_us at CAM_TIMEOUT_MAX_US (50000 us).
static bool v131_n1_n4_early_abort_sentinel_and_timeout_cap(void) {
    boot();
    shot_cfg_t c = *shot_cfg();
    c.cam_timeout_us = CAM_TIMEOUT_MAX_US + 1u; // 50001 > 50000 -> rejected (default 4000)
    shot_set_cfg(&c);
    CHECK(shot_cfg()->cam_timeout_us == SHOT_CAM_TIMEOUT_DEFAULT);

    c.cam_timeout_us = CAM_TIMEOUT_MAX_US; // 50000 -> accepted
    shot_set_cfg(&c);
    CHECK(shot_cfg()->cam_timeout_us == CAM_TIMEOUT_MAX_US);

    // V132-N2: Real early detected-shot abort in step_analysing() (fault raised
    // during adc_armed_snapshot() in step_triggered()) -> end == SHOT_END_ABORTED,
    // ended_in == SHOT_ANALYSING, test == false, lut_bin == STROBE_LUT_NO_BIN!
    boot();
    set_pi(true, true);
    g_beam_on = true;
    g_fault_on_snap = true;
    CHECK(shot_arm(true));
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
    shot_step(); // TRIGGERED -> snapshot raises fault -> ANALYSING aborts early -> LOGGING
    run_shot_steps();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && !r->test && r->end == SHOT_END_ABORTED &&
          r->ended_in == SHOT_ANALYSING && r->lut_bin == STROBE_LUT_NO_BIN);
    return true;
}

// V133-F1: Camera manual trigger high and nonzero/unsettled dry strobe gate
// must be refused on shot_arm(true), must immediately disarm + drop READY in
// shot_step() if invalidated while armed, and must allow clean re-arm once
// returned to safe low/zero & settled.
static bool v133_f1_camera_trigger_and_dry_gate_ownership(void) {
    // 1. Camera trigger already held high -> shot_arm(true) REFUSED, READY stays 0!
    boot();
    set_pi(true, true);
    g_beam_on = true;
    CHECK(camera_manual_trigger(true) == CAM_START_OK);
    CHECK(camera_trigger_is_high());
    CHECK(!shot_arm(true));
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    // Lowering trigger (safe-off) allows clean subsequent arm!
    CHECK(camera_manual_trigger(false) == CAM_START_OK);
    CHECK(!camera_trigger_is_high());
    CHECK(shot_arm(true));
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));

    // 2. If trigger becomes high externally while SHOT_ARMED, shot_step()
    //    immediately disarms and drops PIN_SYSTEM_READY!
    CHECK(camera_manual_trigger(true) == CAM_START_OK);
    shot_step();
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(camera_manual_trigger(false) == CAM_START_OK);

    // 3. Nonzero dry strobe gate -> shot_arm(true) REFUSED, READY stays 0!
    CHECK(strobe_gate_set(100u) == STROBE_OK);
    CHECK(!strobe_dry_gate_ready());
    CHECK(!shot_arm(true));
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    // Returning gate to 0 and settling allows clean subsequent arm!
    CHECK(strobe_gate_set(0u) == STROBE_OK);
    g_now_us += (uint64_t)DAC_SETTLE_MS * 1000u + 1000u;
    CHECK(strobe_dry_gate_ready());
    CHECK(shot_arm(true));
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));

    // 4. If gate becomes nonzero while SHOT_ARMED, shot_step() disarms & drops READY!
    CHECK(strobe_gate_set(50u) == STROBE_OK);
    shot_step();
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    // Safe zero + settle -> re-arm succeeds!
    CHECK(strobe_gate_set(0u) == STROBE_OK);
    g_now_us += (uint64_t)DAC_SETTLE_MS * 1000u + 1000u;
    CHECK(shot_arm(true));
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(shot_arm(false));
    return true;
}

// V133-F4: Sub-tick launch phase + PIO enable-to-set pipeline tolerance, AND
// explicit refusal when requested first_delay_us exceeds cam_timeout_us (never
// silently clamping to timeout_us and reporting FIRED, late=0).
static bool v133_f4_subtick_pipeline_tolerance_and_timeout_clip(void) {
    shot_cfg_t c = *shot_cfg();
    c.x_ref_mm = 27.9f;

    // 1. Exact V133-F4 sub-tick counterexample: target = t_before + 60 us,
    //    t_after - t_before == 1 tick (real trigger rise could be at +1.5..+1.99 us,
    //    pushing early FIRE past target + CAM_DEADLINE_TOL_NS) -> MUST mark late == true!
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    shot_set_cfg(&c);
    g_beam_on = true;
    g_strobe_arm_delay_us = 50u;
    g_cam_setup_delay_us  = 30u;
    g_cam_launch_stall_us = 1u; // t_after == t_before + 1 -> upper bound > target + 1200 ns
    CHECK(shot_arm(true));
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
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(r->late); // Honest! Sub-tick phase could exceed CAM_DEADLINE_TOL_NS!

    // 2. Exact V133-F4 timeout-clip counterexample: cam_timeout_us = 100 us on
    //    a 42 m/s, x_ref=27.9 mm shot targeting fall+225 launched at fall+85
    //    (remaining delay = 140 us > 100 us). MUST refuse cleanly with
    //    SHOT_END_REFUSED / CAM_START_DELAY_EXCEEDS_TIMEOUT (NEVER silently fire
    //    early at fall+185 with late=0!).
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    c.cam_timeout_us = 100u;
    shot_set_cfg(&c);
    CHECK(shot_cfg()->cam_timeout_us == 100u);
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_det_ev_next.t_last_fall_min_us  = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us  = g_now_us - 80u;
    g_det_ev_next.t_ref_us            = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_REFUSED);
    CHECK(r->cam_start == CAM_START_DELAY_EXCEEDS_TIMEOUT);
    CHECK(r->plan_err == CAM_PLAN_TIMEOUT);
    CHECK(!camera_busy());
    return true;
}

// Option B (1.67): Software Schmitt integration in shot.c:
//   1. Dry shot_arm(true) refuses mid-ball (p2p > 64) or blinded baseline (base+thr_high >= SAT)
//      without touching HPF_HOLD or ADC_MODE_ARMED.
//   2. Blocked beam (> 28 ms) discards and stays SHOT_ARMED, recovering cleanly after quiet clear.
//   3. Sustained HPF_HOLD idle drift cleanly disarms to SHOT_IDLE (HPF -> TRACK, ADC -> IDLE, READY -> 0).
static bool option_b_schmitt_dry_arm_drift_blocked_and_no_pio2(void) {
    // 1a. Mid-ball refusal (p2p = 200 > 64) leaves HPF_TRACK and ADC_MODE_IDLE untouched!
    boot();
    set_pi(true, true);
    g_beam_on = true;
    g_idle_base_mean = 100u;
    g_idle_base_p2p  = 200u;
    CHECK(!shot_arm(true) && shot_state() == SHOT_IDLE);
    CHECK(g_hpf_mode == HPF_TRACK && g_adc_mode == ADC_MODE_IDLE && !g_shot_adc_owned);

    // 1b. Blinded baseline refusal (base 3950 + thr_high 180 >= 4080) leaves state untouched!
    g_idle_base_mean = 3950u;
    g_idle_base_p2p  = 4u;
    CHECK(!shot_arm(true) && shot_state() == SHOT_IDLE);
    CHECK(g_hpf_mode == HPF_TRACK && g_adc_mode == ADC_MODE_IDLE);

    // 2. Blocked beam (> DETECT_ADC_BLOCKED_MAX_US = 80 ms = 10,000 samples @ 125 ksps)
    //    discards and STAYS ARMED!
    boot();
    set_pi(true, true);
    g_beam_on = true;
    g_path_mm = 42.0f;
    g_snap_provide_bump = true;
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    CHECK(!g_detect_shot_mode && !g_detect_armed);

    // First sync quiet (16 samples @ 100), then hold blocked (2000) for 10,500 samples (84.0 ms > 80 ms):
    g_custom_ch5_stream = true;
    g_custom_ch5_val = 100u; g_custom_ch5_rem = 16u;
    shot_step();
    CHECK(shot_state() == SHOT_ARMED);
    g_custom_ch5_val = 2000u; g_custom_ch5_rem = 10500u;
    for (int i = 0; i < 16 && g_custom_ch5_rem > 0u; i++) shot_step();
    CHECK(g_custom_ch5_rem == 0u && shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    // Clear blocked object with quiet (16 samples @ 100 -> 128 us >= 50 us): still ARMED!
    g_custom_ch5_val = 100u; g_custom_ch5_rem = 16u;
    shot_step();
    CHECK(shot_state() == SHOT_ARMED && shot_last_ref() == NULL);

    // 2b. v1.70: Default HPF_TRACK ignores idle drift fault across sustained > 200 ms
    //     sub-threshold reflections (+75 codes >= 67, < thr_high 280): STAYS ARMED!
    CHECK(g_hpf_mode == HPF_TRACK);
    g_custom_ch5_val = 175u; g_custom_ch5_rem = 26000u; // 208 ms > 200 ms
    for (int i = 0; i < 30 && g_custom_ch5_rem > 0u; i++) shot_step();
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_NONE);
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);

    // 3. Explicit HPF_HOLD: sustained idle baseline drift (base=100, thr_low=190 ->
    //    drift limit = +67 -> 175) for 25 * 256 = 6400 samples (~51.2 ms) cleanly
    //    disarms to SHOT_IDLE with SHOT_DISARM_ARMED_DRIFT_FAULT!
    {
        shot_cfg_t c = *shot_cfg();
        c.armed_hpf_mode = HPF_HOLD;
        shot_set_cfg(&c);
    }
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED && g_hpf_mode == HPF_HOLD);
    g_custom_ch5_val = 100u; g_custom_ch5_rem = 16u;
    shot_step();
    CHECK(shot_state() == SHOT_ARMED);
    g_custom_ch5_val = 175u; g_custom_ch5_rem = 6656u;
    for (int i = 0; i < 12 && shot_state() == SHOT_ARMED; i++) shot_step();
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_ARMED_DRIFT_FAULT);
    CHECK(g_hpf_mode == HPF_TRACK && g_adc_mode == ADC_MODE_IDLE && !g_shot_adc_owned);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    return true;
}

static bool v168_upgrade_a_dry_armed_hpf_track_and_hold_integrity(void) {
    // 1. Default armed_hpf_mode == HPF_TRACK: arms in TRACK, external flip to HOLD disarms!
    boot();
    set_pi(true, true);
    g_beam_on = true;
    CHECK(shot_cfg()->armed_hpf_mode == HPF_TRACK);
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    // Runtime config mutation refused while armed so s_armed_hpf stays immutable.
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.armed_hpf_mode = HPF_HOLD;
        shot_set_runtime_cfg(&rt);
        CHECK(shot_cfg()->armed_hpf_mode == HPF_TRACK);
    }
    // Tampering PIN_HPF_TOGGLE high (HOLD) while armed in TRACK immediately disarms!
    gpio_put(PIN_HPF_TOGGLE, HPF_SEL_HOLD != 0);
    shot_step();
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(g_adc_mode == ADC_MODE_IDLE && !g_shot_adc_owned);

    // 2. Operator-selected HPF_HOLD: arms in HOLD, raw gpio 33 0 refused,
    //    external flip to TRACK disarms cleanly back to SHOT_IDLE + HPF_TRACK!
    {
        shot_cfg_t c = *shot_cfg();
        c.armed_hpf_mode = HPF_HOLD;
        shot_set_cfg(&c);
    }
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    CHECK(g_hpf_mode == HPF_HOLD && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_HOLD != 0));
    {
        char a0[] = "gpio", a1[] = "33", a2[] = "0";
        char *av[] = { a0, a1, a2 };
        cmd_gpio(3, av);
        CHECK(gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_HOLD != 0) && shot_state() == SHOT_ARMED);
    }
    CHECK(detect_hpf_set(HPF_TRACK));
    shot_step();
    CHECK(shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(g_adc_mode == ADC_MODE_IDLE && !g_shot_adc_owned);
    return true;
}

static bool v168_upgrade_c_dry_mic_diag_toggle_and_non_veto(void) {
    // 1. Default mic_diag == true (log): captures mic onset metrics on ch7 during dry shot.
    boot();
    set_pi(true, true);
    g_path_mm = 42.0f;
    g_beam_on = true;
    g_snap_provide_bump = true;
    g_snap_mic_spike = true;
    CHECK(shot_cfg()->mic_diag);
    CHECK(shot_arm(true));
    memset(&g_det_ev_next, 0, sizeof g_det_ev_next);
    g_det_ev_next.seq = 1u;
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.t_last_fall_est_us = g_now_us - 85u;
    g_det_ev_next.fall_uncertainty_us = 10u;
    g_det_ev_next.t_ref_us = g_now_us;
    g_det_ev_next.age_us = 80u;
    g_det_ev_next.cmp_transit_us = 980u;
    g_det_ev_next.fragments = 1u;
    g_det_ev_pending = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && r->refined.speed_valid);
    CHECK(r->mic.valid && r->mic.onset_valid && !r->mic.conv_err);
    CHECK(r->mic.baseline == 2048u && r->mic.peak_dev == 412u && r->mic.rms_x16 > 0u);
    const uint64_t mic0 = r->snap_meta.t_newest_min_us +
                          (r->snap_meta.t_newest_max_us - r->snap_meta.t_newest_min_us) / 2u + 2u;
    CHECK(mic0 < r->det_ev.t_last_fall_est_us); // signed age; do not clamp to zero
    CHECK(r->mic.onset_lead_us == (int32_t)(2000 + (int64_t)r->det_ev.t_last_fall_est_us - (int64_t)mic0));

    // 2. mic_diag == false (off): skips mic scoring cleanly (mic.valid == false).
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_diag = false;
        shot_set_runtime_cfg(&rt);
    }
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_det_ev_next.seq = 2u;
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.t_last_fall_est_us = g_now_us - 85u;
    g_det_ev_next.t_ref_us = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->mic.valid);

    // 3. Diagnostic-only non-veto: all-poisoned ch7 with mic_diag == true NEVER vetoes optical shot!
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_diag = true;
        shot_set_runtime_cfg(&rt);
    }
    g_snap_mic_poison_all = true;
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_det_ev_next.seq = 3u;
    g_det_ev_next.t_last_fall_min_us = g_now_us - 90u;
    g_det_ev_next.t_last_fall_max_us = g_now_us - 80u;
    g_det_ev_next.t_last_fall_est_us = g_now_us - 85u;
    g_det_ev_next.t_ref_us = g_now_us;
    g_det_ev_pending = true;
    shot_step();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    cam_word(0u); shot_step(); completed(); shot_step(); cam_word(CAM_WORD_END);
    run_shot_steps();
    r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->refined.speed_valid);
    CHECK(r->used_fallback && (r->refined.quality & DQ_NO_ADC) && r->snap_meta.conv_err);
    CHECK(!r->mic.valid && r->mic.conv_err);
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(gate_abort_before_fire), TEST(gate_abort_first_pulse),
        TEST(gate_abort_between_pulses), TEST(gate_after_completion),
        TEST(gate_cancel_after_poll), TEST(gate_cancel_active),
        TEST(gate_irq0_counts_as_opened), TEST(gate_unknown_when_never_armed),
        TEST(shot_timeout_certified), TEST(shot_timeout_contradicted),
        TEST(shot_power_abort_mid_burst), TEST(shot_power_abort_before_fire),
        TEST(shot_fired),
        TEST(manual_trigger_rail_down), TEST(manual_trigger_fault),
        TEST(manual_trigger_busy), TEST(manual_trigger_rail_up),
        TEST(live_no_pi_arms_watchdog), TEST(live_with_pi_no_watchdog),
        TEST(live_pi_goes_away), TEST(live_pi_appears),
        TEST(live_pi_sense_lost), TEST(live_pi_sense_rises),
        TEST(live_arm_refused_unsettled),
        TEST(live_with_pi_keeps_operator_watchdog),
        TEST(wp3_detected_shot_dry_e2e),
        TEST(wp3_detected_shot_fallback_and_guards),
        TEST(v130_f1_pi_pin_guards),
        TEST(v130_f3_shot_arm_rollback_and_ownership),
        TEST(v130_f6_decoy_rejection_and_n2_custom_and_sentinel),
        TEST(v131_f5_optical_controls_and_refused_arm_hpf),
        TEST(v131_f6_first_delay_subtracts_setup_and_reports_late),
        TEST(v131_n1_n4_early_abort_sentinel_and_timeout_cap),
        TEST(v132_f4_camera_deadline_preemption_and_bracket_stall),
        TEST(v133_f1_camera_trigger_and_dry_gate_ownership),
        TEST(v133_f4_subtick_pipeline_tolerance_and_timeout_clip),
        TEST(option_b_schmitt_dry_arm_drift_blocked_and_no_pio2),
        TEST(v168_upgrade_a_dry_armed_hpf_track_and_hold_integrity),
        TEST(v168_upgrade_c_dry_mic_diag_toggle_and_non_veto),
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
