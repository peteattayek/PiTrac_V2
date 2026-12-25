// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Integrated WP5 (Checkpoint 3, 1.47) live detected-shot host test linking ALL
// real production modules together in one binary:
//   - src/shot.c (real)
//   - src/strobe.c (real)
//   - src/camera.c (real)
//   - src/power_fsm.c (real UNCHANGED)
//   - src/service.c, src/panel.c (real, with panel hook counters below)
//   - src/strobe_live.c, src/strobe_plan.c, src/strobe_profile.c, src/strobe_lut.c
//   - src/cam_plan.c, src/detect_shot.c, src/telemetry.c
//   - src/link_proto.c, src/link_frame.c
//   - VERBATIM extracted adc_engine.c (ring_stop, ring_start, adc_engine_set_mode,
//     adc_armed_snapshot, adc_ring_freeze_copy, adc_5vin_read, adc_ring_written,
//     adc_ring_freeze_flags, adc_ring_generation, ownership)
//
// Proves every Checkpoint 3 WP5 invariant from CHECKPOINT3_HANDOFF.md §4.3.

#include "sdk_standin.h"
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "adc_engine.h"
#include "adc_ring_math.h"
#include "beam.h"
#include "board.h"
#include "config_store.h"
#include "cam_plan.h"
#include "camera.h"
#include "cli.h"
#include "detect.h"
#include "detect_shot.h"
#include "dma_safe.h"
#include "fw_update.h"
#include "link_frame.h"
#include "link_proto.h"
#include "link_cli.h"
#include "panel.h"
#include "pio_alloc.h"
#include "pi_link.h"
#include "power_fsm.h"
#include "safe_state.h"
#include "service.h"
#include "shot.h"
#include "strobe.h"
#include "strobe_live.h"
#include "strobe_lut.h"
#include "lut_test_shim.h"
#include "strobe_plan.h"
#include "strobe_profile.h"
#include "telemetry.h"

#include "strobe_burst.pio.h"
#include "strobe_gate.pio.h"
#include "strobe_tail.pio.h"
#include "cam_handshake.pio.h"
#include "pio_sim.h"

#include <math.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *test_name;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #c); \
    return false; } } while (0)

// ===========================================================================
// Hardware / SDK / peripheral stand-ins for real strobe.c, camera.c, shot.c,
// unchanged power_fsm.c, and verbatim adc_engine.c
// ===========================================================================

#define ADC_CS_EN_BITS                     (1u << 0)
#define ADC_CS_START_ONCE_BITS             (1u << 2)
#define ADC_CS_START_MANY_BITS             (1u << 3)
#define ADC_CS_READY_BITS                  (1u << 8)
#define ADC_CS_ERR_STICKY_BITS             (1u << 10)
#define ADC_FCS_OVER_BITS                  (1u << 11)
#define ADC_FCS_UNDER_BITS                 (1u << 10)
#define ADC_FCS_LEVEL_BITS                 (0xFu << 16)
#define ADC_FCS_LEVEL_LSB                  16u
#define DMA_CH0_CTRL_TRIG_EN_BITS          (1u << 0)
#define DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS    (0xFu << 11)
#define DMA_CH0_CTRL_TRIG_CHAIN_TO_LSB     11u
#define DMA_CH0_CTRL_TRIG_BUSY_BITS        (1u << 24)
#define DMA_CH0_CTRL_TRIG_READ_ERROR_BITS  (1u << 30)
#define DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS (1u << 29)
#define DMA_CH0_CTRL_TRIG_AHB_ERROR_BITS   (1u << 31)
#define ADC_MAX_RATE_HZ                    ADC_RATE_MAX_HZ
#define DREQ_ADC                           48u

typedef struct { uint32_t cs; uint32_t result; uint32_t fcs; uint32_t fifo; } mock_adc_hw_t;
typedef struct {
    uint32_t  ctrl_trig;
    uint32_t  al1_ctrl;
    uint32_t  transfer_count;
    uintptr_t write_addr;
} dma_channel_hw_t;
typedef struct { dma_channel_hw_t ch[12]; uint32_t abort; } mock_dma_hw_t;

static mock_adc_hw_t   mock_adc;
static mock_dma_hw_t   mock_dma;
static mock_adc_hw_t  *const adc_hw = &mock_adc;
static mock_dma_hw_t  *const dma_hw = &mock_dma;
watchdog_hw_t          mock_watchdog_hw;

void watchdog_enable(uint32_t delay_ms, bool pause) {
    (void)delay_ms; (void)pause;
    mock_watchdog_hw.ctrl |= WATCHDOG_CTRL_ENABLE_BITS;
}
void watchdog_update(void) {}
int  getchar_timeout_us(uint32_t us) { (void)us; return -1; }
void sleep_ms(uint32_t ms);

// Extracted adc_engine.c statics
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
static volatile bool       s_ring_wrapped = false;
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
static uint32_t            s_freeze_flags = 0u;
static volatile bool       s_nb_stop_active  = false;
static volatile uint32_t   s_nb_stop_gen     = 0u;
static bool                s_nb_want_idle    = false;
static bool                s_nb_dma_aborted  = false;
static volatile bool       s_nb_stop_ready   = false;
static uint32_t            s_nb_flags        = 0u;
static uint64_t            s_nb_stop_us      = 0u;
static uint64_t            s_nb_poll_t0_us   = 0u;
static uint64_t            s_nb_dma_t0_us    = 0u;
static size_t              s_nb_written      = 0u;
static uint                s_nb_saved_mask   = 0u;
static uint                s_nb_saved_nch    = 0u;
static uint64_t            s_nb_saved_t0_us  = 0u;
static bool                s_nb_saved_wrap   = false;
static uint16_t            s_idle_ring[ADC_IDLE_RING_SAMPLES];
static volatile bool       s_idle_handoff_active = false;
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
static size_t              g_idle_ring_w = 0u;
static uint32_t            g_blocking_wait_calls = 0u;
static uint32_t            g_dma_stop_safely_calls = 0u;
static uint32_t            g_pio0_tx_puts = 0u;
static bool                g_adc_ready_stuck_low = false;
static uint32_t            g_delay_dma_stop_polls = 0u;
static bool                g_fire_alarm_during_cancel = false;
static bool                g_fail_alarm_alloc = false;
static uint64_t            g_pause_on_clk_hz_us = 0u;
static uint64_t            g_pause_after_cam_enable_us = 0u;
static bool                g_probe_refine = false;
static uint64_t            g_refine_delay_us = 0u;
static unsigned            g_refine_calls = 0u;
static adc_mode_t          g_refine_mode;
static size_t              g_refine_written;
static uint32_t            g_cam_sm_enable_count = 0u;
static uint16_t            g_idle_ch5_code = 100u;
static uint16_t            g_idle_mic_code = 2048u;
static bool                g_inject_late_fifo_on_select = false;
static bool                g_mock_pending_fifo_valid = false;
static uint16_t            g_mock_pending_fifo_word = 0u;
static bool                g_fire_alarm_after_nb_poll_ack = false;
static uint32_t            g_dma_clear_errors_calls = 0u;
static uint32_t            g_dma_reconfig_calls = 0u;
static bool                g_inject_end_on_pio0_put = false;
static bool                g_defer_pio1_irq0 = false;
static uint                g_strobe_jmp_pin = 0u;
static uint                g_strobe_out_pin = 0u;
static uint16_t            s_thr_level = 0u;
static uint                s_slice_thr = 0u;
static uint                s_chan_thr  = 0u;
static float               s_vref      = 3.3f;
static uint16_t            g_mock_cmp_flip_level = 512u;
static bool                g_irq_masked = false;
static bool                g_pio1_rx_irq_src_en = false;
static bool                g_pio1_irq0_en = false;
static bool                g_pio1_irq0_pending = false;
static irq_handler_t       g_pio1_irq0_handler = NULL;
static bool                g_f7_pio_hook_active = false;
static pio_sim_t          *g_f7_pio_sm = NULL;
static uint32_t            g_f7_pad_rises = 0u;
static uint16_t          (*g_armed_ch5_fn)(uint64_t t_us) = NULL;
static uint16_t          (*g_armed_ch7_fn)(uint64_t t_us) = NULL;

// Multi-slot hardware alarm_pool stand-in (supports start-snap + hard-stop alarms!)
typedef int32_t alarm_id_t;
typedef int64_t (*alarm_callback_t)(alarm_id_t id, void *user_data);
static alarm_id_t        s_burst_stop_alarm     = -1;
static volatile bool     s_burst_pre_stop_armed = false;
static volatile bool     s_burst_stop_accepting = false;
static volatile uint32_t s_pre_stop_token       = 0u;
static volatile uint32_t s_burst_pre_stop_tok   = 0u;
static volatile uint64_t s_ch1_loss_deadline_us   = 0u;
static volatile bool     s_supply_stalled_latched = false;
static volatile bool     s_frozen_burst_held      = false;
static volatile uint32_t s_frozen_burst_gen     = 0u;
static volatile bool     s_burst_hw_stopped     = false;
static bool              g_fire_obsolete_alarm_on_dma_clear = false;
static bool              g_obsolete_alarm_hijacked = false;
static alarm_id_t        g_obsolete_alarm_id    = -1;
static bool              g_fire_due_alarms_on_unmask = false;
static bool              g_fire_due_alarms_unconditional = false;
static uint32_t          g_fire_due_alarms_unmask_skip = 0u;
static uint32_t          g_v154_f5_unmask_fires = 0u;
static bool              g_v155_f1_stall_idle_dma = false;
static bool              g_v155_f3_wrap_on_closing_snap = false;
static bool              g_v155_f3_inject_fcs_over = false;
static uint32_t          g_v155_f3_snap_countdown = 0u;
static bool             g_v161_hw_2us_ring = false;
static uint64_t         g_v161_last_snap_us = 0u;
static bool             g_v161_stall_main_dma = false;
static bool              g_v156_f2_inflight_conv = false;
static uint32_t          g_v156_f2_conv_polls = 0u;
static bool              g_v156_f2_phase_shifted = false;
static uint16_t          g_v156_f2_ch2_code = 100u;
static volatile bool     s_burst_hw_dma_failed = false;
static volatile uint32_t s_burst_hw_arm_gen = 0u;
static volatile uint32_t s_burst_hw_stop_gen = 0u;
static volatile uint32_t s_burst_hw_stop_cs = 0u;
static volatile uint64_t s_burst_hw_stop_us = 0u;
static volatile uint64_t s_burst_hw_stop_t0_us = 0u;
static volatile uint32_t s_burst_hw_stop_fcs = 0u;
static volatile uint32_t s_burst_hw_stop_flags = 0u;
static volatile size_t   s_burst_hw_stop_w = 0u;
static volatile uint64_t s_burst_hw_stop_total = 0u;
static volatile bool     s_burst_hw_stop_wrap = false;
static volatile bool     s_burst_hw_snap_ok = false;
static adc_ring_snap_t   s_burst_hw_snap;
static alarm_id_t        s_burst_en_alarm = -1;
static volatile bool     s_burst_en_snap_done = false;
static volatile uint32_t s_burst_en_snap_gen = 0u;
static adc_ring_snap_t   s_burst_en_snap;

typedef struct {
    bool             active;
    alarm_id_t       id;
    uint64_t         at_us;
    alarm_callback_t cb;
    void            *ud;
} mock_alarm_t;
#define MAX_MOCK_ALARMS 4
static mock_alarm_t     g_alarms[MAX_MOCK_ALARMS];
static uint64_t         g_now_us = 1000000u;
static alarm_id_t       g_alarm_next_id = 1;
static bool             g_alarm_suppress = false;

static void *alarm_pool_get_default(void) { return NULL; }
static absolute_time_t from_us_since_boot(uint64_t us) { return us; }
static alarm_id_t alarm_pool_add_alarm_at(void *pool, absolute_time_t t,
                                          alarm_callback_t cb, void *ud, bool fire_if_past) {
    (void)pool;
    if (g_fail_alarm_alloc && ud == NULL) return -1;
    alarm_id_t id = g_alarm_next_id++;
    if (fire_if_past && g_now_us >= t && cb) {
        cb(id, ud);
        return id;
    }
    for (int i = 0; i < MAX_MOCK_ALARMS; i++) {
        if (!g_alarms[i].active) {
            g_alarms[i].active = true;
            g_alarms[i].id     = id;
            g_alarms[i].at_us  = t;
            g_alarms[i].cb     = cb;
            g_alarms[i].ud     = ud;
            return id;
        }
    }
    return -1;
}
static bool cancel_alarm(alarm_id_t id) {
    for (int i = 0; i < MAX_MOCK_ALARMS; i++) {
        if (g_alarms[i].active && g_alarms[i].id == id) {
            // F2 test hook: simulate pending hard-stop IRQ firing right as cancel runs!
            if (g_fire_alarm_during_cancel && g_alarms[i].ud == NULL && g_alarms[i].cb) {
                g_fire_alarm_during_cancel = false;
                alarm_callback_t cb = g_alarms[i].cb;
                void *ud = g_alarms[i].ud;
                g_alarms[i].active = false;
                cb(id, ud);
                return false;
            }
            g_alarms[i].active = false;
            return true;
        }
    }
    return false;
}
static void fire_due_alarms_at(uint64_t t_now) {
    if (g_alarm_suppress) return;
    for (int pass = 0; pass < MAX_MOCK_ALARMS; pass++) {
        int best = -1;
        for (int i = 0; i < MAX_MOCK_ALARMS; i++) {
            if (g_alarms[i].active && g_alarms[i].at_us <= t_now) {
                if (best < 0 || g_alarms[i].at_us < g_alarms[best].at_us) best = i;
            }
        }
        if (best < 0) break;
        alarm_callback_t cb = g_alarms[best].cb;
        alarm_id_t id       = g_alarms[best].id;
        void *ud            = g_alarms[best].ud;
        g_alarms[best].active = false;
        if (cb) cb(id, ud);
    }
}

// Time, GPIO, PIO, PWM models
#define NPINS 48
static struct { gpio_function_t fn; bool out, dir_out, in; } g_pin[NPINS];
typedef struct {
    bool     enabled;
    unsigned pc;
    unsigned tx;
    uint32_t rx[8];
    unsigned rx_head, rx_n;
} sm_model_t;
pio_hw_t          standin_pio[3];
static sm_model_t g_sm[3][4];
static bool       g_irq[3][8];
static bool       g_pio_drive[3][32];
static pwm_hw_t   g_pwm;
pwm_hw_t         *pwm_hw = &g_pwm;

// Simulated monotonic wall clock (us) + 24-bit SysTick @ 150 MHz.
static uint32_t   g_systick_24 = 0x00F00000u; // counts DOWN at 150 MHz (300 cycles / 2 us)
static fault_t    g_fault = FAULT_NONE;
static uint32_t   g_fault_gen = 0u;
static bool       g_beam_on = false;
static float      g_beam_duty = 0.05f;
static uint32_t   g_beam_level = 100u;
static unsigned   g_beam_enable_requests;
static bool       g_detect_armed = false;
static bool       g_detect_shot_mode = false;
static hpf_mode_t g_hpf_mode = HPF_TRACK;
static float      g_path_mm = 40.0f;
static bool       g_det_ev_pending = false;
static detect_shot_event_t g_det_ev_next;

// Ring simulation knobs
static bool     g_fail_ring_dma_stop = false;
static bool     g_stall_burst_ring = false;
static bool     g_auto_tick_4ch_ring = true;
static bool     g_auto_tick_burst_ring = false; // true ONLY during blocking strobe_run() staircase setup
static bool     g_staircase_auto_irq0 = false;
static bool     g_inject_fcs_over_in_burst = false;
static uint16_t g_v5_code = 3220u; // ~5.19 V (above V5_MIN_FOR_LATCH 5.05 V and V5_MIN_SUSTAINED 4.90 V)
static uint16_t g_burst_base_code = 10u;

// Synthetic live pulse waveform generator for ADC0 BURST ring
typedef enum {
    WAVE_HEALTHY = 0,
    WAVE_OVERCURRENT_12A,
    WAVE_PEAK_14A,
    WAVE_STUCK_ON_WIDE,
    WAVE_SHAPE_SPIKE,
    WAVE_BOUNDARY_HEALTHY,
    WAVE_BOUNDARY_OVERCURRENT,
    WAVE_MISSING_PULSE0,
    WAVE_OVERCURRENT_AT_PULSE1,
    WAVE_EXCURSION_27950_13A8,
    WAVE_OPEN_LOAD,
    WAVE_DARK_GAP_TRANSIENT,
    WAVE_NEAR_EDGE_40US_TRANSIENT,
} wave_fault_t;

static wave_fault_t     g_wave_fault = WAVE_HEALTHY;
static strobe_profile_t g_wave_prof;
static bool             g_wave_active = false;
static uint64_t         g_wave_fire_us = 0u;
static uint64_t         g_ring_sim_us = 0u; // last simulated timestamp for BURST ring writes

// Track live ring index
static size_t g_ring_w = 0u;
static int    g_next_dma_ch = 2;

static unsigned blk(PIO p) { return (unsigned)(p - standin_pio); }

void standin_hard_assert(int ok, const char *what, const char *file, int line) {
    if (ok) return;
    fprintf(stderr, "hard_assert(%s) failed at %s:%d\n", what, file, line);
    exit(3);
}

static void sim_advance_us(uint64_t dt_us);
static void maybe_fire_pio1_irq0(void);

uint32_t clock_get_hz(int clk) {
    (void)clk;
    // F1 test hook: inject a pause during argument evaluation RIGHT BEFORE
    // camera_start_for_deadline() (after the outer precheck in shot.c)!
    if (g_pause_on_clk_hz_us > 0u) {
        const uint64_t pause = g_pause_on_clk_hz_us;
        g_pause_on_clk_hz_us = 0u;
        sim_advance_us(pause);
    }
    return 150000000u;
}
uint64_t        time_us_64(void) { return g_now_us; }
absolute_time_t get_absolute_time(void) { return g_now_us; }
uint32_t        to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }
uint32_t        save_and_disable_interrupts(void) {
    uint32_t prev = g_irq_masked ? 1u : 0u;
    g_irq_masked = true;
    return prev;
}
void restore_interrupts(uint32_t s) {
    g_irq_masked = (s != 0u);
    if (!g_irq_masked) {
        maybe_fire_pio1_irq0();
        if (g_pause_after_cam_enable_us > 0u && g_sm[1][0].enabled) {
            const uint64_t pause = g_pause_after_cam_enable_us;
            g_pause_after_cam_enable_us = 0u;
            sim_advance_us(pause);
        }
        if (g_fire_due_alarms_on_unmask &&
            (g_fire_due_alarms_unconditional || s_burst_pre_stop_armed)) {
            if (g_fire_due_alarms_unmask_skip > 0u) {
                g_fire_due_alarms_unmask_skip--;
            } else {
                g_fire_due_alarms_on_unmask     = false;
                g_fire_due_alarms_unconditional = false;
                g_alarm_suppress                = false;
                g_v154_f5_unmask_fires++;
                fire_due_alarms_at(g_now_us);
            }
        }
    }
}
void            tight_loop_contents(void) {
    // V156-F2 hardware-faithful model: advance 1 us per bounded wait poll; if a
    // normal in-flight conversion is completing after START_MANY=0, it finishes
    // in g_v156_f2_conv_polls us, sets READY=1, and pushes its word into FIFO!
    if (g_v156_f2_inflight_conv && !g_adc_ready_stuck_low) {
        g_now_us += 1u;
        if (g_v156_f2_conv_polls > 0u) {
            g_v156_f2_conv_polls--;
        }
        if (g_v156_f2_conv_polls == 0u) {
            g_v156_f2_inflight_conv = false;
            mock_adc.cs |= ADC_CS_READY_BITS;
            uint lvl = (mock_adc.fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB;
            if (lvl < 8u) {
                lvl++;
                mock_adc.fcs = (mock_adc.fcs & ~ADC_FCS_LEVEL_BITS) | (lvl << ADC_FCS_LEVEL_LSB);
            }
        }
    } else if (g_adc_ready_stuck_low) {
        g_now_us += 1u;
    }
}

static uint16_t amps_to_code_u16(float amps, uint16_t base) {
    float c = (float)base + strobe_amps_to_code(amps);
    if (c < 0.0f) c = 0.0f;
    if (c > 4095.0f) c = 4095.0f;
    return (uint16_t)lroundf(c);
}

static bool g_wave_cal_linear = false;

// Compute the synthetic ADC0 sample code at timestamp `t_us` during BURST mode.
static uint16_t synth_burst_sample(uint64_t t_us) {
    if (!g_wave_active || t_us < g_wave_fire_us || g_wave_fault == WAVE_OPEN_LOAD) {
        return g_burst_base_code;
    }
    const uint64_t rel = t_us - g_wave_fire_us;
    if (g_wave_cal_linear && rel >= 3u && rel < 3u + STROBE_CAL_WIDTH_US) {
        const uint16_t lvl = strobe_gate_level();
        if (lvl <= 300u) return g_burst_base_code;
        const float a = ((float)(lvl - 300u)) * (9.0f / 137.0f);
        return amps_to_code_u16(a, g_burst_base_code);
    }

    if (g_wave_fault == WAVE_EXCURSION_27950_13A8 &&
        rel >= (uint64_t)(STROBE_LIVE_WATCH_MAX_US - 50u) &&
        rel < (uint64_t)(STROBE_LIVE_WATCH_MAX_US - 20u)) {
        return amps_to_code_u16(13.8f, g_burst_base_code);
    }
    if (g_wave_fault == WAVE_DARK_GAP_TRANSIENT) {
        // W1-3: Clean 5 A pulse strictly inside a known dark gap (+1000..+1020 us
        // after FIRE/enable, far from scheduled pulses at 0 and >=2000 us) with 0 A
        // in ALL scheduled pulse windows!
        if (rel >= 1000u && rel < 1020u) {
            return amps_to_code_u16(5.0f, g_burst_base_code);
        }
        return g_burst_base_code;
    }
    if (g_wave_fault == WAVE_NEAR_EDGE_40US_TRANSIENT) {
        // F1: Clean 5 A transient at [+40, +60) us (16 us after commanded 20 us
        // window [+4, +24) us, all commanded windows at baseline).
        if (rel >= 40u && rel < 60u) {
            return amps_to_code_u16(5.0f, g_burst_base_code);
        }
        return g_burst_base_code;
    }
    for (uint32_t i = 0u; i < g_wave_prof.count; i++) {
        const uint64_t rise = (uint64_t)g_wave_prof.t_rise_us[i] + STROBE_PIO_GATE_TO_EDGE_US;
        uint64_t w = g_wave_prof.width_us[i];
        if (g_wave_fault == WAVE_STUCK_ON_WIDE && i == 0u) w = 240u; // > 200 us clamp!
        if (rel >= rise && rel < rise + w) {
            if (g_wave_fault == WAVE_MISSING_PULSE0 && i == 0u) return g_burst_base_code;
            float amps = 8.9f;
            if (g_wave_fault == WAVE_OVERCURRENT_12A && i == 1u) amps = 12.0f;
            else if (g_wave_fault == WAVE_OVERCURRENT_AT_PULSE1 && i == 1u) amps = 13.8f;
            else if (g_wave_fault == WAVE_PEAK_14A && i == 0u && rel == rise + 4u) amps = 14.0f;
            else if (g_wave_fault == WAVE_SHAPE_SPIKE && i == 1u && w >= 8u && rel == rise + 4u) amps = 11.8f;
            else if (g_wave_fault == WAVE_BOUNDARY_OVERCURRENT && i == 2u) amps = 13.8f;
            return amps_to_code_u16(amps, g_burst_base_code);
        }
    }
    return g_burst_base_code;
}

static void sync_dma_write_addr(void) {
    if (s_ring_dma >= 0) {
        if (s_idle_handoff_active) {
            mock_dma.ch[s_ring_dma].write_addr =
                (uintptr_t)&s_idle_ring[g_idle_ring_w & (ADC_IDLE_RING_SAMPLES - 1u)];
        } else {
            mock_dma.ch[s_ring_dma].write_addr =
                (uintptr_t)&s_ring[g_ring_w & (ADC_RING_SAMPLES - 1u)];
        }
    }
}

// Advance simulated wall clock + SysTick + ADC DMA ring samples smoothly,
// honoring ADC_CS_START_MANY_BITS (F5!) and firing armed RP2350 hardware timer
// alarms AT THEIR EXACT SCHEDULED MICROSECONDS (including SRAM IDLE handoff, F3!).
static void sim_advance_us(uint64_t dt_us) {
    const uint64_t target = g_now_us + dt_us;
    if (s_ring_on && s_mode == ADC_MODE_BURST && !g_stall_burst_ring &&
        (mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u) {
        if (g_ring_sim_us < s_ring_t0_us) g_ring_sim_us = s_ring_t0_us;
        while (s_ring_on && s_mode == ADC_MODE_BURST &&
               (mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u &&
               g_ring_sim_us + STROBE_LIVE_SAMPLE_US <= target) {
            if (!g_alarm_suppress) {
                bool due = false;
                for (int i = 0; i < MAX_MOCK_ALARMS; i++) {
                    if (g_alarms[i].active && g_alarms[i].at_us <= g_ring_sim_us) { due = true; break; }
                }
                if (due) {
                    const uint64_t step_dt = (g_ring_sim_us > g_now_us) ? (g_ring_sim_us - g_now_us) : 0u;
                    g_now_us = g_ring_sim_us;
                    g_systick_24 = (g_systick_24 - (uint32_t)(step_dt * 150u)) & 0x00FFFFFFu;
                    sync_dma_write_addr();
                    fire_due_alarms_at(g_now_us);
                    if (s_mode != ADC_MODE_BURST || (mock_adc.cs & ADC_CS_START_MANY_BITS) == 0u) {
                        if (target > g_now_us) sim_advance_us(target - g_now_us);
                        return;
                    }
                }
            }
            g_ring_sim_us += STROBE_LIVE_SAMPLE_US;
            s_ring[g_ring_w & (ADC_RING_SAMPLES - 1u)] = synth_burst_sample(g_ring_sim_us);
            g_ring_w = (g_ring_w + 1u) & (ADC_RING_SAMPLES - 1u);
            if (g_ring_w == 0u) s_ring_wrapped = true;
            s_ring_total_samples++;
            s_ring_prev_w = g_ring_w;
            if (g_inject_fcs_over_in_burst && g_ring_w == 120u) {
                mock_adc.fcs |= ADC_FCS_OVER_BITS;
            }
        }
        sync_dma_write_addr();
    } else if (s_ring_on && (s_mode == ADC_MODE_IDLE || s_mode == ADC_MODE_ARMED) &&
               (mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u) {
        if (g_ring_sim_us < g_now_us) g_ring_sim_us = g_now_us;
        if (g_v161_hw_2us_ring) {
            // Hardware-faithful 500 ksps (1 raw word per 2 us, 4-ch round-robin):
            while (g_ring_sim_us + 2u <= target) {
                g_ring_sim_us += 2u;
                if (s_idle_handoff_active) {
                    if (g_v155_f1_stall_idle_dma) continue;
                    size_t idx = g_idle_ring_w & (ADC_IDLE_RING_SAMPLES - 1u);
                    uint slot = (uint)(idx & 3u);
                    uint16_t val = (slot == 0u) ? g_v5_code :
                                   (slot == 1u) ? 100u :
                                   (slot == 2u) ? g_idle_ch5_code : g_idle_mic_code;
                    s_idle_ring[idx] = val;
                    g_idle_ring_w = (g_idle_ring_w + 1u) & (ADC_IDLE_RING_SAMPLES - 1u);
                } else {
                    if (g_v161_stall_main_dma) continue;
                    size_t idx = g_ring_w & (ADC_RING_SAMPLES - 1u);
                    uint slot = (uint)(idx & 3u);
                    uint16_t val = (slot == 0u) ? g_v5_code :
                                   (slot == 1u) ? g_v156_f2_ch2_code :
                                   (slot == 2u) ? (g_armed_ch5_fn ? g_armed_ch5_fn(g_ring_sim_us) : g_idle_ch5_code)
                                                : (g_armed_ch7_fn ? g_armed_ch7_fn(g_ring_sim_us) : g_idle_mic_code);
                    s_ring[idx] = val;
                    g_ring_w = (g_ring_w + 1u) & (ADC_RING_SAMPLES - 1u);
                }
            }
            sync_dma_write_addr();
        } else {
        while (g_ring_sim_us + 8u <= target) {
            g_ring_sim_us += 8u;
            if (s_idle_handoff_active) {
                if (g_v155_f1_stall_idle_dma) continue;
                size_t base = g_idle_ring_w & (ADC_IDLE_RING_SAMPLES - 1u);
                s_idle_ring[(base + 0u) & (ADC_IDLE_RING_SAMPLES - 1u)] = g_v5_code;
                s_idle_ring[(base + 1u) & (ADC_IDLE_RING_SAMPLES - 1u)] = 100u;
                s_idle_ring[(base + 2u) & (ADC_IDLE_RING_SAMPLES - 1u)] = g_idle_ch5_code;
                s_idle_ring[(base + 3u) & (ADC_IDLE_RING_SAMPLES - 1u)] = g_idle_mic_code;
                g_idle_ring_w = (g_idle_ring_w + 4u) & (ADC_IDLE_RING_SAMPLES - 1u);
            } else {
                size_t base = g_ring_w & (ADC_RING_SAMPLES - 1u);
                const uint16_t c1 = g_v5_code;
                const uint16_t c2 = g_v156_f2_ch2_code;
                const uint16_t c5 = g_armed_ch5_fn ? g_armed_ch5_fn(g_ring_sim_us) : g_idle_ch5_code;
                const uint16_t c7 = g_armed_ch7_fn ? g_armed_ch7_fn(g_ring_sim_us) : g_idle_mic_code;
                if (g_v156_f2_phase_shifted) {
                    // RP2350 SDK contract: late conversion completing after
                    // AINSEL/RROBIN and before FIFO enable advances AINSEL to ch2!
                    s_ring[(base + 0u) & (ADC_RING_SAMPLES - 1u)] = c2;
                    s_ring[(base + 1u) & (ADC_RING_SAMPLES - 1u)] = c5;
                    s_ring[(base + 2u) & (ADC_RING_SAMPLES - 1u)] = c7;
                    s_ring[(base + 3u) & (ADC_RING_SAMPLES - 1u)] = c1;
                } else {
                    s_ring[(base + 0u) & (ADC_RING_SAMPLES - 1u)] = c1;
                    s_ring[(base + 1u) & (ADC_RING_SAMPLES - 1u)] = c2;
                    s_ring[(base + 2u) & (ADC_RING_SAMPLES - 1u)] = c5;
                    s_ring[(base + 3u) & (ADC_RING_SAMPLES - 1u)] = c7;
                }
                g_ring_w = (g_ring_w + 4u) & (ADC_RING_SAMPLES - 1u);
            }
        }
        sync_dma_write_addr();
        }
    }
    // Also fire any armed hardware alarm AT ITS EXACT SCHEDULED MICROSECOND
    // even when ADC is stopped (e.g. V151-F2 pre-BURST recovery alarm!), then
    // continue simulating the resumed ring for the remaining time to `target`!
    if (!g_alarm_suppress) {
        uint64_t earliest = UINT64_MAX;
        for (int i = 0; i < MAX_MOCK_ALARMS; i++) {
            if (g_alarms[i].active && g_alarms[i].at_us <= target && g_alarms[i].at_us < earliest) {
                earliest = g_alarms[i].at_us;
            }
        }
        if (earliest <= target && earliest >= g_now_us) {
            const uint64_t d1 = earliest - g_now_us;
            g_now_us = earliest;
            g_systick_24 = (g_systick_24 - (uint32_t)(d1 * 150u)) & 0x00FFFFFFu;
            fire_due_alarms_at(g_now_us);
            if (target > g_now_us) {
                sim_advance_us(target - g_now_us);
            }
            return;
        }
    }
    const uint64_t rem = (target > g_now_us) ? (target - g_now_us) : 0u;
    g_now_us = target;
    g_systick_24 = (g_systick_24 - (uint32_t)(rem * 150u)) & 0x00FFFFFFu;
    fire_due_alarms_at(g_now_us);
}

// Advance simulated time while calling pitrac_service() every <= 1,000 us
// (matching normal superloop cadence during healthy TAIL_WAIT/TAIL_RUN waits so
// V157-N1's >= 3,000 us unobserved-gap guard is not tripped by artificial
// multi-ms test jumps).
static void sim_advance_serviced_until(uint64_t target_us) {
    while (g_now_us + 1000u < target_us) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    if (target_us > g_now_us) sim_advance_us(target_us - g_now_us);
}

static void sim_advance_serviced_us(uint64_t total_us) {
    sim_advance_serviced_until(g_now_us + total_us);
}

// Observe live 4-ch ring progress across > 1,048 us (524 words) without
// invoking pitrac_service() so shot_busy() fast-path preconditions
// (total_w >= 524 && !gap_unconfirmed) are established after a 37 ms stall.
static void observe_primed_ring_5vin(void) {
    (void)adc_ring_supply_health();
    sim_advance_us(600u);
    (void)adc_ring_supply_health();
    sim_advance_us(600u);
    (void)adc_ring_supply_health();
}

void busy_wait_us(uint64_t us) { g_blocking_wait_calls++; sim_advance_us(us); }
void sleep_ms(uint32_t ms) { g_blocking_wait_calls++; sim_advance_us((uint64_t)ms * 1000u); }
absolute_time_t make_timeout_time_ms(uint32_t ms) { return g_now_us + (uint64_t)ms * 1000u; }
int64_t absolute_time_diff_us(absolute_time_t a, absolute_time_t b) { return (int64_t)(b - a); }

// GPIO
bool gpio_get(uint p) {
    if (p >= NPINS) return false;
    switch (g_pin[p].fn) {
        case GPIO_FUNC_SIO:  return g_pin[p].dir_out ? g_pin[p].out : g_pin[p].in;
        case GPIO_FUNC_PIO0: return g_pio_drive[0][p & 31u];
        case GPIO_FUNC_PIO1: return g_pio_drive[1][p & 31u];
        case GPIO_FUNC_PIO2: return g_pio_drive[2][p & 31u];
        default:             return g_pin[p].in;
    }
}
bool            gpio_get_out_level(uint p) { return (p < NPINS) ? g_pin[p].out : false; }
bool            gpio_is_dir_out(uint p)    { return (p < NPINS) ? g_pin[p].dir_out : false; }
gpio_function_t gpio_get_function(uint p)  { return (p < NPINS) ? g_pin[p].fn : GPIO_FUNC_NULL; }
void            gpio_put(uint p, bool v)   { if (p < NPINS) g_pin[p].out = v; }
void            gpio_set_dir(uint p, bool out) { if (p < NPINS) g_pin[p].dir_out = out; }
void            gpio_set_function(uint p, gpio_function_t fn) {
    // F7 test hook: if GPIO25 leaves PIO0 while STROBE_PIO SM0 is STILL enabled,
    // advance the real assembled strobe_burst.pio state machine by 1 cycle so
    // `irq nowait 1 side 1` clocks off-pad (proving F7 order: SM0 MUST be
    // disabled BEFORE gpio_set_function(GPIO25, SIO)!).
    if (p < NPINS) g_pin[p].fn = fn;
    if (g_f7_pio_hook_active && g_f7_pio_sm && p == PIN_STROBE_PULSE &&
        fn == GPIO_FUNC_SIO && g_sm[0][0].enabled) {
        pio_sim_step(g_f7_pio_sm);
        if (g_f7_pio_sm->irq[1]) g_irq[0][1] = true;
        if (g_f7_pio_sm->irq[0]) g_irq[0][0] = true;
        g_sm[0][0].pc = g_f7_pio_sm->pc;
    }
}
void            gpio_init(uint p)          { if (p < NPINS) g_pin[p].fn = GPIO_FUNC_SIO; }
void            gpio_pull_up(uint p)       { (void)p; }
void            gpio_pull_down(uint p)     { (void)p; }
void            gpio_disable_pulls(uint p) { (void)p; }

// PIO
uint pio_get_index(PIO p)   { return blk(p); }
uint pio_get_funcsel(PIO p) { return (uint)GPIO_FUNC_PIO0 + blk(p); }
uint pio_get_gpio_base(PIO p) { return p == pio2 ? 16u : 0u; }
void pio_sm_claim(PIO p, uint sm) { (void)p; (void)sm; }
int  pio_add_program(PIO p, const pio_program_t *prog) { (void)p; return 32 - (int)prog->length; }
int  pio_add_program_at_offset(PIO p, const pio_program_t *prog, uint off) { (void)p; (void)prog; return (int)off; }
static void cam_rx_push(uint32_t w);

static uint32_t g_pio0_clkdiv_restarts = 0u;
static uint32_t g_pio0_words[36];
static size_t   g_pio0_words_n = 0u;
static uint32_t g_pio1_words[64];
static size_t   g_pio1_words_n = 0u;
static bool     g_legacy_1frame = false;
static uint64_t g_pio0_enable_us = 0u;
static uint32_t g_pio0_feed_delay_us;
static bool     g_end_at_clkdiv_restart;
static unsigned g_pio0_stop_pending;
static uint32_t g_phase_a_analysis_us;
static uint64_t g_end_after_irq0_read_us;

void pio_sm_set_enabled(PIO p, uint sm, bool en) {
    if (en && p == PIO_BLK_CAMERA && sm == PIO_SM_CAMERA) g_cam_sm_enable_count++;
    if (en && blk(p) == 0u && sm == 0u) g_pio0_enable_us = g_now_us;
    g_sm[blk(p)][sm].enabled = en;
    if (en) p->ctrl |= 1u << sm; else p->ctrl &= ~(1u << sm);
}
void pio_sm_clear_fifos(PIO p, uint sm) {
    g_sm[blk(p)][sm].tx = 0;
    g_sm[blk(p)][sm].rx_n = 0;
    if (blk(p) == 0u && sm == 0u) g_pio0_words_n = 0u;
}
void pio_sm_restart(PIO p, uint sm) { (void)p; (void)sm; }
void pio_sm_clkdiv_restart(PIO p, uint sm) {
    if (blk(p) == 0u && sm == 0u) {
        g_pio0_clkdiv_restarts++;
        if (g_end_at_clkdiv_restart) cam_rx_push(CAM_WORD_END);
    }
}
uint pio_encode_jmp(uint addr) { return addr & 31u; }
void pio_sm_exec(PIO p, uint sm, uint instr) {
    if ((instr >> 13) == 0u) g_sm[blk(p)][sm].pc = instr & 31u;
}
void pio_sm_set_pins_with_mask(PIO p, uint sm, uint32_t v, uint32_t m) {
    (void)sm;
    for (unsigned i = 0; i < 32; i++) if (m & (1u << i)) g_pio_drive[blk(p)][i] = (v >> i) & 1u;
}
void pio_sm_set_pindirs_with_mask(PIO p, uint sm, uint32_t d, uint32_t m) { (void)p; (void)sm; (void)d; (void)m; }
void pio_gpio_init(PIO p, uint pin) { g_pin[pin].fn = (gpio_function_t)(GPIO_FUNC_PIO0 + blk(p)); }
uint pio_get_dreq(PIO p, uint sm, bool tx) { (void)p; (void)sm; (void)tx; return 0u; }
uint pio_sm_get_pc(PIO p, uint sm) { return g_sm[blk(p)][sm].pc; }
uint pio_sm_get_tx_fifo_level(PIO p, uint sm) { return g_sm[blk(p)][sm].tx; }
uint pio_sm_get_rx_fifo_level(PIO p, uint sm) { return g_sm[blk(p)][sm].rx_n; }
bool pio_sm_is_rx_fifo_empty(PIO p, uint sm) { return g_sm[blk(p)][sm].rx_n == 0u; }
void pio_sm_put(PIO p, uint sm, uint32_t d) {
    if (blk(p) == 0u && sm == 0u) {
        if (g_pio0_words_n < count_of(g_pio0_words)) g_pio0_words[g_pio0_words_n++] = d;
        g_pio0_tx_puts++;
        // F6(a) test hook: inject CAM_WORD_END during Phase B TX pushes!
        if (g_inject_end_on_pio0_put) {
            g_inject_end_on_pio0_put = false;
            cam_rx_push(CAM_WORD_END);
        }
    } else if (blk(p) == 1u && sm == 0u) {
        if (g_pio1_words_n < count_of(g_pio1_words)) g_pio1_words[g_pio1_words_n++] = d;
    }
    if (g_sm[blk(p)][sm].tx < 8u) g_sm[blk(p)][sm].tx++;
}
uint32_t pio_sm_get(PIO p, uint sm) {
    sm_model_t *s = &g_sm[blk(p)][sm];
    if (!s->rx_n) return 0u;
    uint32_t v = s->rx[s->rx_head];
    s->rx_head = (s->rx_head + 1u) % 8u;
    s->rx_n--;
    return v;
}
bool pio_interrupt_get(PIO p, uint n) {
    const bool seen = g_irq[blk(p)][n & 7u];
    if (p == pio0 && n == 0u && !seen && g_end_after_irq0_read_us) {
        // Foreground preempted just after the read. PIO completes one tick
        // later, then END arrives while the old IRQ0 sample is still false.
        const uint64_t end = g_end_after_irq0_read_us;
        g_end_after_irq0_read_us = 0u;
        sim_advance_us(1u);
        g_irq[0][0] = true;
        g_sm[0][0].pc = strobe_tail_CUT_OFFSET;
        if (end > g_now_us) sim_advance_us(end - g_now_us);
        cam_rx_push(CAM_WORD_END);
    }
    return seen;
}
void pio_interrupt_clear(PIO p, uint n) { g_irq[blk(p)][n & 7u] = false; }

static void maybe_fire_pio1_irq0(void) {
    if (!g_irq_masked && !g_defer_pio1_irq0 && g_pio1_irq0_en && g_pio1_rx_irq_src_en &&
        g_sm[blk(PIO_BLK_CAMERA)][PIO_SM_CAMERA].rx_n > 0u && g_pio1_irq0_handler) {
        g_pio1_irq0_pending = false;
        g_pio1_irq0_handler();
    } else if (g_pio1_irq0_en && g_pio1_rx_irq_src_en &&
               g_sm[blk(PIO_BLK_CAMERA)][PIO_SM_CAMERA].rx_n > 0u) {
        g_pio1_irq0_pending = true;
    }
}

void pio_set_irq0_source_enabled(PIO p, uint src, bool en) {
    if (p == PIO_BLK_CAMERA && src == pis_sm0_rx_fifo_not_empty) {
        g_pio1_rx_irq_src_en = en;
        maybe_fire_pio1_irq0();
    }
}
void irq_set_exclusive_handler(uint num, irq_handler_t h) {
    if (num == PIO1_IRQ_0) g_pio1_irq0_handler = h;
}
void irq_set_enabled(uint num, bool en) {
    if (num == PIO1_IRQ_0) {
        g_pio1_irq0_en = en;
        if (!en) g_pio1_irq0_pending = false;
        maybe_fire_pio1_irq0();
    }
}

static void cam_rx_push(uint32_t w) {
    sm_model_t *s = &g_sm[blk(PIO_BLK_CAMERA)][PIO_SM_CAMERA];
    s->rx[(s->rx_head + s->rx_n) % 8u] = w;
    if (s->rx_n < 8u) s->rx_n++;
    maybe_fire_pio1_irq0();
}

// DMA + PWM
int dma_claim_unused_channel(bool req) { (void)req; return g_next_dma_ch++; }
dma_channel_config dma_channel_get_default_config(uint ch) { (void)ch; dma_channel_config c = {0}; return c; }
void channel_config_set_transfer_data_size(dma_channel_config *c, enum dma_channel_transfer_size s) { (void)c; (void)s; }
void channel_config_set_read_increment(dma_channel_config *c, bool incr) { (void)c; (void)incr; }
void channel_config_set_write_increment(dma_channel_config *c, bool incr) { (void)c; (void)incr; }
void channel_config_set_dreq(dma_channel_config *c, uint dreq) { (void)c; (void)dreq; }
static void channel_config_set_ring(dma_channel_config *c, bool write, uint bits) { (void)c; (void)write; (void)bits; }
void dma_channel_configure(uint ch, const dma_channel_config *c, volatile void *wa,
                           const volatile void *ra, uint cnt, bool trig) {
    (void)ch; (void)c;
    // Capture DMA-fed words (> 8) appended to PIO0 SM0 TX stream for pio_sim verification.
    if (ra && trig && wa == &pio0->txf[0]) {
        if (g_pio0_feed_delay_us) sim_advance_us(g_pio0_feed_delay_us);
        const uint32_t *src = (const uint32_t *)ra;
        for (uint i = 0u; i < cnt && g_pio0_words_n < count_of(g_pio0_words); i++) {
            g_pio0_words[g_pio0_words_n++] = src[i];
        }
    }
    // Pre-fill PIO0 SM0 TX FIFO immediately when strobe configures DMA.
    g_sm[0][0].tx = cnt < 8u ? cnt : 8u;
}
static inline void adc_retire_stop_alarm_locked(void);
static int64_t adc_burst_stop_cb(alarm_id_t id, void *user_data);

void dma_clear_errors(uint ch) {
    // V153-F4 test hook: simulate a stale/obsolete pre-stop alarm firing right
    // before dma_clear_errors() during synchronous adc_engine_set_mode(ARMED)!
    if (g_fire_obsolete_alarm_on_dma_clear && (int)ch == s_ring_dma) {
        g_fire_obsolete_alarm_on_dma_clear = false;
        (void)adc_burst_stop_cb(g_obsolete_alarm_id, NULL);
        if (s_idle_handoff_active || s_ring_on) g_obsolete_alarm_hijacked = true;
    }
    g_dma_clear_errors_calls++;
    mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS);
}
static void dma_channel_set_config(uint ch, const dma_channel_config *c, bool trig) {
    (void)ch; (void)c; (void)trig;
    g_dma_reconfig_calls++;
}
static void dma_channel_set_read_addr(uint ch, const volatile void *ra, bool trig) { (void)ch; (void)ra; (void)trig; }
static void dma_channel_set_write_addr(uint ch, volatile void *wa, bool trig) {
    (void)trig;
    mock_dma.ch[ch].write_addr = (uintptr_t)wa;
    if ((int)ch == s_ring_dma) {
        if ((uintptr_t)wa == (uintptr_t)s_idle_ring) g_idle_ring_w = 0u;
        else                                         g_ring_w      = 0u;
    }
}
static uint32_t dma_encode_endless_transfer_count(void) { return 0xFFFFFFFFu; }
static void dma_channel_set_trans_count(uint ch, uint32_t cnt, bool trig) {
    mock_dma.ch[ch].transfer_count = cnt;
    if (trig) {
        mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS;
        // V152-N1: Transfer any pending peripheral FIFO word into slot 0 right
        // when the destination DMA starts (after write_addr was reset to 0).
        if ((int)ch == s_ring_dma && g_mock_pending_fifo_valid) {
            g_mock_pending_fifo_valid = false;
            if (mock_dma.ch[ch].write_addr == (uintptr_t)s_idle_ring) {
                s_idle_ring[0u] = g_mock_pending_fifo_word;
                g_idle_ring_w = 1u;
                mock_dma.ch[ch].write_addr = (uintptr_t)&s_idle_ring[1u];
            }
        }
    }
}

static void dma_hw_abort_trigger(uint ch) {
    if ((int)ch == s_ring_dma && g_fail_ring_dma_stop) {
        mock_dma.abort |= 1u << ch;
        mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_BUSY_BITS;
        return;
    }
    mock_dma.abort &= ~(1u << ch);
    mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS);
}

static bool dma_hw_abort_done(uint ch) {
    return (mock_dma.abort & (1u << ch)) == 0u &&
           (mock_dma.ch[ch].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) == 0u;
}

static void dma_hw_clear_errors_inline(uint ch) {
    const uint32_t wc = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS;
    mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_EN_BITS | wc);
    mock_dma.ch[ch].al1_ctrl  &= ~(DMA_CH0_CTRL_TRIG_EN_BITS | wc);
}

dma_stop_t dma_stop_safely(uint ch) {
    g_dma_stop_safely_calls++;
    dma_stop_t st = { true, false, false, 0u };
    if ((int)ch == s_ring_dma && g_fail_ring_dma_stop) {
        st.completed = false;
        return st;
    }
    mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS);
    return st;
}

void dma_stop_nb_begin(uint ch) {
    if ((int)ch != s_ring_dma && g_phase_a_analysis_us) {
        // Charge judgement at Phase A's PIO stop: after the real post-copy
        // progress refresh, before the production tail supply check.
        const uint32_t dt = g_phase_a_analysis_us;
        g_phase_a_analysis_us = 0u;
        sim_advance_us(dt);
    }
    if ((int)ch == s_ring_dma && g_fail_ring_dma_stop) {
        mock_dma.ch[ch].ctrl_trig |= DMA_CH0_CTRL_TRIG_BUSY_BITS;
        return;
    }
    mock_dma.ch[ch].ctrl_trig &= ~(DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS);
}

bool dma_stop_nb_poll(uint ch, dma_stop_t *out) {
    if ((int)ch != s_ring_dma && g_pio0_stop_pending) {
        g_pio0_stop_pending--;
        return false;
    }
    if ((int)ch == s_ring_dma && g_fail_ring_dma_stop) return false;
    if ((int)ch == s_ring_dma && g_delay_dma_stop_polls > 0u) {
        g_delay_dma_stop_polls--;
        return false;
    }
    if (out) {
        out->completed   = true;
        out->read_error  = (mock_dma.ch[ch].ctrl_trig & DMA_CH0_CTRL_TRIG_READ_ERROR_BITS) != 0u;
        out->write_error = (mock_dma.ch[ch].ctrl_trig & DMA_CH0_CTRL_TRIG_WRITE_ERROR_BITS) != 0u;
        out->remaining   = 0u;
    }
    // V152-F3 test hook: deliver a due pre-stop ISR right after foreground
    // observes DMA idle and before foreground takes over stop completion!
    if ((int)ch == s_ring_dma && g_fire_alarm_after_nb_poll_ack) {
        g_fire_alarm_after_nb_poll_ack = false;
        g_alarm_suppress = false;
        fire_due_alarms_at(g_now_us);
    }
    return true;
}

// ADC hardware register helpers for verbatim adc_engine.c
static void adc_run(bool run) {
    const uint32_t rdy = (g_adc_ready_stuck_low || (!run && g_v156_f2_inflight_conv))
                       ? 0u : ADC_CS_READY_BITS;
    if (run) mock_adc.cs = (mock_adc.cs & ~ADC_CS_READY_BITS) | ADC_CS_START_MANY_BITS | ADC_CS_EN_BITS | rdy;
    else     mock_adc.cs = (mock_adc.cs & ~(ADC_CS_START_MANY_BITS | ADC_CS_READY_BITS)) | ADC_CS_EN_BITS | rdy;
}
static bool adc_fifo_is_empty(void) {
    return ((mock_adc.fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB) == 0u;
}
static uint16_t adc_fifo_get(void) {
    uint lvl = (mock_adc.fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB;
    if (lvl > 0u) {
        lvl--;
        mock_adc.fcs = (mock_adc.fcs & ~ADC_FCS_LEVEL_BITS) | (lvl << ADC_FCS_LEVEL_LSB);
    }
    return 0u;
}
static uint32_t g_burst_switch_delay_us;
static void adc_select_input(uint ch) {
    // FW-1: charge setup time after stopping ARMED but before ADC0 and
    // its DMA ring start. The original ch1-loss alarm is already running.
    if (ch == ADC_CH_CURRENT && g_burst_switch_delay_us) {
        const uint32_t dt = g_burst_switch_delay_us;
        g_burst_switch_delay_us = 0u;
        sim_advance_us(dt);
    }
    // V151-F1 + V152-N1 test hook: hold the late in-flight ADC0 word in the
    // modeled peripheral FIFO when adc_select_input(1) runs; it transfers into
    // s_idle_ring[0] when destination DMA starts (shifting 4-ch phase by +1!).
    if (g_inject_late_fifo_on_select && ch == ADC_CH_5VIN) {
        g_inject_late_fifo_on_select = false;
        g_mock_pending_fifo_valid = true;
        g_mock_pending_fifo_word  = 0u;
    }
}
static void adc_set_round_robin(uint mask) {
    // V156-F2 hardware-faithful model: if a non-zero round-robin mask is
    // programmed while an old conversion is STILL in flight (caller failed to
    // wait for READY == 1!), that conversion completes before FIFO re-enable
    // and advances AINSEL from ch1 to ch2!
    if (mask != 0u && g_v156_f2_inflight_conv) {
        g_v156_f2_inflight_conv = false;
        g_v156_f2_phase_shifted = true;
        mock_adc.cs |= ADC_CS_READY_BITS;
    }
}
static void adc_fifo_setup(bool en, bool dreq, uint thresh, bool err, bool shift) {
    (void)en; (void)dreq; (void)thresh; (void)err; (void)shift;
}
static uint adc_fifo_get_level(void) { return (mock_adc.fcs & ADC_FCS_LEVEL_BITS) >> ADC_FCS_LEVEL_LSB; }
static bool set_rate(uint32_t hz, uint32_t *actual) { if (actual) *actual = hz; return true; }
static void fifo_clear_sticky(void) { mock_adc.fcs &= ~(ADC_FCS_OVER_BITS | ADC_FCS_UNDER_BITS); }
// Account for DMA progress during the Bin 4 immutable two-channel copy.
static unsigned g_slow_copy_reads;
static uint32_t g_slow_copy_advance_us = 512u;
static size_t ring_write_index(void) {
    if (g_slow_copy_reads && shot_state() == SHOT_TRIGGERED && --g_slow_copy_reads == 0u)
        sim_advance_us(g_slow_copy_advance_us); // third index read: closing bracket
    if (g_v161_hw_2us_ring && s_ring_on && (s_mode == ADC_MODE_IDLE || s_mode == ADC_MODE_ARMED) &&
        !s_idle_handoff_active && !s_ring_dma_unsafe) {
        if (g_now_us == g_v161_last_snap_us) {
            // Repeated poll inside adc_5vin_read() wait loop: advance 2 us (1 real 500 ksps word).
            if (g_v161_stall_main_dma || (mock_adc.cs & ADC_CS_START_MANY_BITS) == 0u) {
                g_now_us += 2u;
            } else {
                sim_advance_us(2u);
            }
        }
        g_v161_last_snap_us = g_now_us;
        return ((mock_dma.ch[s_ring_dma].write_addr - (uintptr_t)s_ring) / sizeof(uint16_t)) & (ADC_RING_SAMPLES - 1u);
    }
    // Advance IDLE/ARMED ring ONLY when START_MANY is set (F5 faithful!).
    if (s_ring_on && (s_mode == ADC_MODE_IDLE || s_mode == ADC_MODE_ARMED) &&
        (mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u &&
        !s_idle_handoff_active && g_auto_tick_4ch_ring && !s_ring_dma_unsafe) {
        g_auto_tick_4ch_ring = false;
        sim_advance_us(8u);
        g_auto_tick_4ch_ring = true;
    } else if (s_ring_on && s_mode == ADC_MODE_BURST && g_auto_tick_burst_ring && !g_stall_burst_ring &&
               (mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u) {
        sim_advance_us(STROBE_LIVE_SAMPLE_US);
    }
    return ((mock_dma.ch[s_ring_dma].write_addr - (uintptr_t)s_ring) / sizeof(uint16_t)) & (ADC_RING_SAMPLES - 1u);
}

static size_t ring_write_index_idle(void) {
    // V155-F3 test hook: inject a 2,082 us preemption + full s_idle_ring lap
    // (and optional FCS.OVER) right when adc_5vin_read() takes its closing snapshot!
    if (g_v155_f3_wrap_on_closing_snap) {
        if (g_v155_f3_snap_countdown > 0u) {
            g_v155_f3_snap_countdown--;
        } else {
            g_v155_f3_wrap_on_closing_snap = false;
            g_now_us += 2082u;
            if (g_v155_f3_inject_fcs_over) mock_adc.fcs |= ADC_FCS_OVER_BITS;
            return ((mock_dma.ch[s_ring_dma].write_addr - (uintptr_t)s_idle_ring) / sizeof(uint16_t))
                 & (ADC_IDLE_RING_SAMPLES - 1u);
        }
    }
    if (g_v161_hw_2us_ring && s_ring_on && s_idle_handoff_active && !s_ring_dma_unsafe) {
        if (g_now_us == g_v161_last_snap_us) {
            if (g_v155_f1_stall_idle_dma ||
                (mock_adc.cs & ADC_CS_START_MANY_BITS) == 0u ||
                (mock_dma.ch[s_ring_dma].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) == 0u) {
                g_now_us += 2u;
            } else {
                sim_advance_us(2u);
            }
        }
        g_v161_last_snap_us = g_now_us;
        return ((mock_dma.ch[s_ring_dma].write_addr - (uintptr_t)s_idle_ring) / sizeof(uint16_t))
             & (ADC_IDLE_RING_SAMPLES - 1u);
    }
    // Only advance s_idle_ring when BOTH START_MANY and DMA BUSY are active and
    // the converter is not stalled (V155-F1)!
    if (s_ring_on && s_idle_handoff_active && !g_v155_f1_stall_idle_dma &&
        (mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u &&
        (mock_dma.ch[s_ring_dma].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) != 0u &&
        g_auto_tick_4ch_ring && !s_ring_dma_unsafe) {
        g_auto_tick_4ch_ring = false;
        sim_advance_us(8u);
        g_auto_tick_4ch_ring = true;
    } else if (s_ring_on && s_idle_handoff_active &&
               ((mock_dma.ch[s_ring_dma].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) == 0u ||
                g_v155_f1_stall_idle_dma) &&
               g_auto_tick_4ch_ring) {
        // Halted DMA or stalled converter: clock still advances during adc_5vin_read() poll loop!
        g_now_us += 100u;
    }
    return ((mock_dma.ch[s_ring_dma].write_addr - (uintptr_t)s_idle_ring) / sizeof(uint16_t))
         & (ADC_IDLE_RING_SAMPLES - 1u);
}

// Forward-declare adc_ring_snapshot() and active_ring_newest_of() for verbatim adc_engine.c!
bool adc_ring_snapshot(adc_ring_snap_t *s);
static bool active_ring_newest_of(const adc_active_ring_t *r, uint chan, size_t *out);

// Pull in VERBATIM production adc_engine.c functions (including production
// adc_burst_stop_cb(), active-ring view/avg/history/depth, retarget, nb_stop, 5vin)!
// Wrap adc_5vin_read() transparently to record exact call start/end/status for
// V162-F2 interval-overlap assertions without modifying production behavior!
static uint64_t          g_v162_v5in_start_us = 0u;
static uint64_t          g_v162_v5in_end_us   = 0u;
static adc_5vin_status_t g_v162_v5in_status   = ADC_5VIN_NOT_SAMPLED;
static uint32_t          g_v162_v5in_calls    = 0u;
#define adc_5vin_read adc_5vin_read_prod_impl
#include "adc_live_extract.c"
#undef adc_5vin_read
adc_5vin_status_t adc_5vin_read(float *volts) {
    const uint64_t t0 = time_us_64();
    const adc_5vin_status_t st = adc_5vin_read_prod_impl(volts);
    g_v162_v5in_start_us = t0;
    g_v162_v5in_end_us   = time_us_64();
    g_v162_v5in_status   = st;
    g_v162_v5in_calls++;
    return st;
}

uint32_t adc_ring_freeze_flags(void) { return s_freeze_flags; }
uint32_t adc_ring_generation(void)   { return s_ring_gen; }
uint32_t adc_cycles_per_sample(void) { return 300u; } // 150 MHz / 500 ksps

// Bracketed SRAM snapshot model
bool adc_ring_snapshot(adc_ring_snap_t *s) {
    if (!s || !s_ring_on || s_mode != ADC_MODE_BURST || g_stall_burst_ring) return false;
    if (g_ring_sim_us < s_ring_t0_us) g_ring_sim_us = s_ring_t0_us;
    const uint64_t next_edge = g_ring_sim_us + STROBE_LIVE_SAMPLE_US;
    const uint64_t dt = (next_edge > g_now_us) ? (next_edge - g_now_us) : STROBE_LIVE_SAMPLE_US;
    const bool saved_sup = g_alarm_suppress;
    g_alarm_suppress = true;
    sim_advance_us(dt);
    g_alarm_suppress = saved_sup;
    s->w             = ring_write_index();
    s->total_samples = s_ring_total_samples;
    s->tick_lo       = g_systick_24;
    s->bracket       = 12u;
    s->t_us          = g_now_us;
    s->gen           = s_ring_gen;
    return true;
}

// PWM (gate DAC and power-button ring)
uint       pwm_gpio_to_slice_num(uint pin) { return (pin >> 1) & 7u; }
uint       pwm_gpio_to_channel(uint pin)   { return pin & 1u; }
pwm_config pwm_get_default_config(void)    { pwm_config c = {0, 0, 0}; return c; }
void       pwm_config_set_wrap(pwm_config *c, uint16_t wrap) { c->top = wrap; }
void       pwm_config_set_clkdiv(pwm_config *c, float div) { c->div = (uint32_t)div; }
void       pwm_config_set_clkdiv_int(pwm_config *c, uint div) { c->div = div; }
void       pwm_init(uint slice, const pwm_config *c, bool start) {
    pwm_hw->slice[slice].top = c->top;
    pwm_hw->slice[slice].div = c->div;
    (void)start;
}
void pwm_set_chan_level(uint slice, uint chan, uint16_t level) {
    uint32_t cc = pwm_hw->slice[slice].cc;
    if (chan) cc = (cc & 0x0000FFFFu) | ((uint32_t)level << 16);
    else      cc = (cc & 0xFFFF0000u) | level;
    pwm_hw->slice[slice].cc = cc;
}
void pwm_set_enabled(uint slice, bool en) { (void)slice; (void)en; }

// PIO program descriptors
const pio_program_t strobe_burst_program = {
    strobe_burst_program_instructions,
    (uint8_t)(sizeof strobe_burst_program_instructions / 2u), -1
};
const pio_program_t strobe_gate_program = {
    strobe_gate_program_instructions,
    (uint8_t)(sizeof strobe_gate_program_instructions / 2u), -1
};
const pio_program_t strobe_tail_program = {
    strobe_tail_program_instructions,
    (uint8_t)(sizeof strobe_tail_program_instructions / 2u), -1
};
const pio_program_t cam_handshake_program = {
    cam_handshake_program_instructions,
    (uint8_t)(sizeof cam_handshake_program_instructions / 2u), -1
};
void strobe_burst_program_init(PIO pio, uint sm, uint offset, uint pin) {
    (void)pio; (void)sm; (void)offset; (void)pin;
}
void strobe_tail_configure_sm(PIO pio, uint sm, uint out_pin, uint cam_trig_pin) {
    (void)pio; (void)sm;
    g_strobe_out_pin = out_pin;
    g_strobe_jmp_pin = cam_trig_pin;
}
void cam_handshake_program_init(PIO pio, uint sm, uint offset, uint trig, uint s0, uint s1) {
    (void)pio; (void)sm; (void)offset; (void)trig; (void)s0; (void)s1;
}

// Board module stubs (beam, detect, safe_state, link/fwu)
fault_t  fault_current(void) { return g_fault; }
uint32_t fault_generation(void) { return g_fault_gen; }
void     fault_raise(fault_t f) { if (g_fault == FAULT_NONE) { g_fault = f; g_fault_gen++; } }
void     fault_clear(void) { g_fault = FAULT_NONE; }
void     safe_state_pi_shutdown_line(pi_line_t mode) { (void)mode; }
static bool g_pi_uart_connected = false;
void     safe_state_pi_uart_lines(bool on) { g_pi_uart_connected = on; }
bool     safe_state_pi_uart_connected(void) { return g_pi_uart_connected; }
void     safe_state_all_off(void) {
    g_beam_on = false;
    gpio_put(PIN_LATCH_CONTROL, 0);
    gpio_put(PIN_SYSTEM_READY, 0);
    gpio_put(PIN_IRQ_OUT, 0);
}
void     pi_link_uart_enable(bool on) { (void)on; }

// Keep the staircase simulator and count shot.c calls, but drive the real
// panel on every service pass: polling can latch even with zero notify calls.
#define panel_onboard_update        panel_onboard_update_impl
#define panel_notify_shot_triggered panel_notify_shot_triggered_impl
#define panel_clear_shot_trigger    panel_clear_shot_trigger_impl
void panel_clear_shot_trigger_impl(void);
#include "../src/panel.c"
#undef panel_clear_shot_trigger
#undef panel_notify_shot_triggered
#undef panel_onboard_update

static uint32_t g_staircase_auto_dur_us = 32u;
void     panel_onboard_update(void) {
    panel_onboard_update_impl();
    if (g_staircase_auto_irq0 && g_sm[0][0].enabled && !g_irq[0][0]) {
        g_wave_fire_us = g_now_us;
        sim_advance_us(g_staircase_auto_dur_us);
        g_irq[0][0] = true;
    }
}
static uint32_t g_panel_trig_notify_count = 0u;
static uint64_t g_triggered_us;
static uint32_t g_beam_read_delay_us;
static uint32_t g_panel_trig_clear_count  = 0u;
void panel_notify_shot_triggered(void) {
    g_triggered_us = g_now_us;
    g_panel_trig_notify_count++;
    panel_notify_shot_triggered_impl();
}
void panel_clear_shot_trigger(void) {
    g_panel_trig_clear_count++;
    panel_clear_shot_trigger_impl();
}
static uint16_t ring_pwm(void) { return (uint16_t)(g_pwm.slice[5].cc >> 16); } // GPIO11 = 5B

static bool ring_is_breathing(void) {
    const uint32_t phase = (uint32_t)(g_now_us / 1000u) % 2500u;
    const uint32_t ramp = (phase < 1250u) ? phase : (2500u - phase);
    return ring_pwm() == (ramp * 100u / 1250u) * 10u;
}

static pitrac_cfg_t g_cfg_ram;
const pitrac_cfg_t *cfg(void) { return &g_cfg_ram; }
pitrac_cfg_t       *cfg_mut(void) { return &g_cfg_ram; }

bool     beam_enabled(void) { return g_beam_on; }
uint32_t beam_level(void)   { return g_beam_level; }
uint32_t beam_top(void) {
    if (g_beam_read_delay_us) {
        sim_advance_us(g_beam_read_delay_us);
        g_beam_read_delay_us = 0u;
    }
    return 1999u; // 100 compare ticks at default 50 permille
}
float    beam_duty(void)    { return g_beam_duty; }
bool     beam_enable(bool on) {
    if (on) ++g_beam_enable_requests;
    if (on && !power_rails_ready()) return false;
    g_beam_on = on;
    return true;
}
void     beam_safe_off(void) { g_beam_on = false; }

bool     detect_armed(void) { return g_detect_armed; }
bool     detect_arm_shot(bool on, struct detect_shot_fsm *fsm) {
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
void       detect_service(void) { adc_ring_poll_wrap(); }
float detect_path_mm(void) {
    if (g_probe_refine) {
        ++g_refine_calls;
        g_refine_mode = adc_engine_mode();
        g_refine_written = adc_ring_written();
    }
    if (g_refine_delay_us > 0u) {
        const uint64_t d = g_refine_delay_us;
        g_refine_delay_us = 0u;
        sim_advance_us(d);
    }
    return g_path_mm;
}
bool       detect_hpf_set(hpf_mode_t m) {
    if (!power_rails_ready()) return false;
    g_hpf_mode = m;
    gpio_put(PIN_HPF_TOGGLE, (m == HPF_TRACK) ? HPF_SEL_TRACK : HPF_SEL_HOLD);
    return true;
}
void       detect_hpf_safe_off(void) { g_hpf_mode = HPF_TRACK; gpio_put(PIN_HPF_TOGGLE, HPF_SEL_TRACK); }
hpf_mode_t detect_hpf_mode(void) { return g_hpf_mode; }
void       detect_threshold_set_duty(float duty) {
    if (duty < 0.0f) duty = 0.0f;
    if (duty > 1.0f) duty = 1.0f;
    s_thr_level = (uint16_t)(duty * 1023.0f + 0.5f);
}
bool       detect_comparator(void) { return s_thr_level < g_mock_cmp_flip_level; }

// Pull in VERBATIM production detect_threshold_sweep() from src/detect.c (V152-F5)!
#include "detect_sweep_extract.c"

// V158-F1: Pull in VERBATIM production Pi power-stop handlers (pi_power_now,
// pi_rule_admits, cmd_off, cmd_forceoff) from src/cli.c with a controllable
// 35 ms USB CDC back-pressure hook on printf() that clocks autonomous PIO0!
static bool       s_from_pi = false;
static unsigned   probe_acks;
void pi_link_probe_ack(void) { ++probe_acks; }
static bool       g_v158_f1_usb_backpressure = false;
static uint32_t   g_v158_f1_usb_writes = 0u;
static bool       g_v158_f1_sm0_on_at_usb_write = false;
static uint32_t   g_v158_f1_post_rises = 0u;
static pio_sim_t *g_v158_f1_pio = NULL;

static int v158_f1_usb_printf(const char *fmt, ...) {
    (void)fmt;
    g_v158_f1_usb_writes++;
    if (g_sm[0][0].enabled) g_v158_f1_sm0_on_at_usb_write = true;
    if (g_v158_f1_usb_backpressure && g_v158_f1_pio) {
        uint32_t prev = (g_v158_f1_pio->out_level >> 25u) & 1u;
        for (uint32_t us = 0u; us < 35000u; us++) {
            if (g_sm[0][0].enabled) {
                pio_sim_step(g_v158_f1_pio);
                uint32_t cur = (g_v158_f1_pio->out_level >> 25u) & 1u;
                if (!prev && cur) g_v158_f1_post_rises++;
                prev = cur;
            }
        }
        g_now_us += 35000u;
    }
    return 1;
}

#define printf v158_f1_usb_printf
#include "cli_power_extract.c"
#undef printf

// Minimal link_proto.c dependencies
const char *cli_build_stamp(void) { return "Dec  1 2026 00:00:00"; }
static const fwu_layout_t s_fwu_layout = { 0 };
const fwu_layout_t *fwu_port_layout(void) { return &s_fwu_layout; }
void      fwu_status(fwu_status_t *out) { if (out) memset(out, 0, sizeof(*out)); }
fwu_err_t fwu_begin(uint32_t s, const uint8_t d[32]) { (void)s; (void)d; return FWU_OK; }
fwu_err_t fwu_data(uint32_t o, const uint8_t *p, uint32_t n, uint32_t *nx) { (void)o; (void)p; (void)n; (void)nx; return FWU_OK; }
fwu_err_t fwu_end(uint32_t *v) { (void)v; return FWU_OK; }
fwu_err_t fwu_apply(void) { return FWU_OK; }
fwu_err_t fwu_abort(void) { return FWU_OK; }

// ===========================================================================
// Test harness helpers
// ===========================================================================

static uint16_t le16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }

static uint64_t s_test_epoch_us = 1000000u;

static void reset_all(bool pi_present) {
    memset(g_pin, 0, sizeof g_pin);
    memset(g_sm, 0, sizeof g_sm);
    memset(g_irq, 0, sizeof g_irq);
    memset(g_pio_drive, 0, sizeof g_pio_drive);
    memset(&standin_pio, 0, sizeof standin_pio);
    memset(&g_pwm, 0, sizeof g_pwm);
    memset(&mock_adc, 0, sizeof mock_adc);
    memset(&mock_dma, 0, sizeof mock_dma);
    memset(&mock_watchdog_hw, 0, sizeof mock_watchdog_hw);
    memset(s_ring, 0, sizeof s_ring);

    // Advance monotonically across tests so strobe_gate_settling() and the 10 s
    // rolling budget never see a backwards clock or stale bookings.
    s_test_epoch_us += 60000000u;
    g_now_us = s_test_epoch_us;
    g_systick_24 = 0x00F00000u;
    g_fault = FAULT_NONE;
    g_fault_gen = 0u;
    g_beam_on = false;
    g_beam_duty = 0.05f;
    g_beam_level = 100u;
    g_triggered_us = 0u;
    g_beam_read_delay_us = 0u;
    g_pio0_clkdiv_restarts = 0u;
    g_pio0_words_n = 0u;
    g_pio1_words_n = 0u;
    g_pio0_enable_us = 0u;
    g_pio0_feed_delay_us = 0u;
    g_end_at_clkdiv_restart = false;
    g_pio0_stop_pending = 0u;
    g_phase_a_analysis_us = 0u;
    g_end_after_irq0_read_us = 0u;
    g_detect_armed = false;
    g_detect_shot_mode = false;
    g_hpf_mode = HPF_TRACK;
    g_det_ev_pending = false;
    g_fail_ring_dma_stop = false;
    g_slow_copy_reads = 0u;
    g_slow_copy_advance_us = 512u;
    g_burst_switch_delay_us = 0u;
    g_stall_burst_ring = false;
    g_inject_fcs_over_in_burst = false;
    g_v5_code = 3220u;
    g_wave_fault = WAVE_HEALTHY;
    g_wave_active = false;
    g_wave_cal_linear = false;
    g_pi_uart_connected = pi_present;
    g_ring_w = 0u;
    g_idle_ring_w = 0u;
    g_ring_sim_us = 0u;
    g_next_dma_ch = 2;
    memset(g_alarms, 0, sizeof g_alarms);
    g_alarm_suppress = false;
    s_burst_stop_alarm     = -1;
    s_burst_pre_stop_armed = false;
    s_burst_stop_accepting = false;
    s_pre_stop_token       = 0u;
    s_burst_pre_stop_tok   = 0u;
    s_ch1_loss_deadline_us   = 0u;
    s_supply_stalled_latched = false;
    s_frozen_burst_held      = false;
    s_frozen_burst_gen     = 0u;
    s_burst_en_alarm       = -1;
    s_burst_en_snap_done   = false;
    s_burst_en_snap_gen    = 0u;
    s_burst_hw_stopped     = false;
    s_burst_hw_dma_failed  = false;
    g_fire_obsolete_alarm_on_dma_clear = false;
    g_obsolete_alarm_hijacked = false;
    g_obsolete_alarm_id    = -1;
    g_fire_due_alarms_on_unmask = false;
    g_fire_due_alarms_unconditional = false;
    g_fire_due_alarms_unmask_skip = 0u;
    g_v154_f5_unmask_fires = 0u;
    g_v155_f1_stall_idle_dma = false;
    g_v155_f3_wrap_on_closing_snap = false;
    g_v155_f3_inject_fcs_over = false;
    g_v155_f3_snap_countdown = 0u;
    g_v161_hw_2us_ring = false;
    g_v161_last_snap_us = 0u;
    g_v161_stall_main_dma = false;
    g_v162_v5in_start_us = 0u;
    g_v162_v5in_end_us   = 0u;
    g_v162_v5in_status   = ADC_5VIN_NOT_SAMPLED;
    g_v162_v5in_calls    = 0u;
    g_v156_f2_inflight_conv = false;
    g_v156_f2_conv_polls = 0u;
    g_v156_f2_phase_shifted = false;
    g_v156_f2_ch2_code = 100u;
    s_burst_hw_stop_flags = 0u;
    s_burst_hw_snap_ok = false;
    s_burst_hw_arm_gen = 0u;
    s_burst_hw_stop_gen = 0u;
    s_idle_handoff_active = false;
    s_active_base = NULL;
    s_active_samples = 0u;
    s_active_mask = 0u;
    s_active_gen = 0u;
    s_active_prev_w = 0u;
    s_active_total_w = 0u;
    s_active_start_us = 0u;
    s_active_last_us = 0u;
    s_active_ch1_retired = 0u;
    s_active_ch1_last_us = 0u;
    s_active_prev_obs_us = 0u;
    s_active_gap_unconfirmed = false;
    s_nb_stop_active = false;
    s_nb_stop_gen    = 0u;
    s_nb_want_idle = false;
    s_nb_dma_aborted = false;
    s_nb_stop_ready = false;
    s_nb_flags = 0u;
    g_blocking_wait_calls = 0u;
    g_dma_stop_safely_calls = 0u;
    g_pio0_tx_puts = 0u;
    g_adc_ready_stuck_low = false;
    g_delay_dma_stop_polls = 0u;
    g_fire_alarm_during_cancel = false;
    g_fail_alarm_alloc = false;
    g_pause_on_clk_hz_us = 0u;
    g_pause_after_cam_enable_us = 0u;
    g_probe_refine = false;
    g_refine_delay_us = 0u;
    g_refine_calls = 0u;
    g_cam_sm_enable_count = 0u;
    g_idle_ch5_code = 100u;
    g_idle_mic_code = 2048u;
    g_inject_late_fifo_on_select = false;
    g_mock_pending_fifo_valid = false;
    g_mock_pending_fifo_word = 0u;
    g_fire_alarm_after_nb_poll_ack = false;
    g_dma_clear_errors_calls = 0u;
    g_dma_reconfig_calls = 0u;
    g_inject_end_on_pio0_put = false;
    g_defer_pio1_irq0 = false;
    g_strobe_jmp_pin = 0u;
    g_strobe_out_pin = 0u;
    s_thr_level = 0u;
    s_vref = 3.3f;
    g_mock_cmp_flip_level = 512u;
    g_irq_masked = false;
    g_pio1_rx_irq_src_en = false;
    g_pio1_irq0_en = false;
    g_pio1_irq0_pending = false;
    g_f7_pio_hook_active = false;
    g_f7_pio_sm = NULL;
    g_f7_pad_rises = 0u;
    g_armed_ch5_fn = NULL;
    g_armed_ch7_fn = NULL;

    s_ring_on = false;
    s_ring_dma_unsafe = false;
    s_capture_dma_unsafe = false;
    s_bench_capture = false;
    s_shot_adc_owned = false;
    s_mode = ADC_MODE_OFF;
    s_mode_busy = false;
    s_ring_gen = 1u;
    s_5vin_scale = 1.0f;
    s_5vin_valid = false;

    // Safe-state pin defaults: GPIO27 SIO output low, GPIO12 SIO, GPIO33 HPF_TRACK,
    // PWR_TOGGLE active-low idle high, PI_3V3_SENSE per test mode.
    gpio_set_function(PIN_PULSE_LIMIT_DIS, GPIO_FUNC_SIO);
    gpio_set_dir(PIN_PULSE_LIMIT_DIS, GPIO_OUT);
    gpio_put(PIN_PULSE_LIMIT_DIS, 0);
    gpio_set_function(PIN_READY_LED, GPIO_FUNC_SIO);
    gpio_set_dir(PIN_READY_LED, GPIO_OUT);
    gpio_set_function(PIN_LATCH_CONTROL, GPIO_FUNC_SIO);
    gpio_set_dir(PIN_LATCH_CONTROL, GPIO_OUT);
    gpio_set_function(PIN_HPF_TOGGLE, GPIO_FUNC_SIO);
    gpio_set_dir(PIN_HPF_TOGGLE, GPIO_OUT);
    gpio_put(PIN_HPF_TOGGLE, HPF_SEL_TRACK);
    gpio_set_function(PIN_SYSTEM_READY, GPIO_FUNC_SIO);
    gpio_set_dir(PIN_SYSTEM_READY, GPIO_OUT);
    gpio_set_function(PIN_IRQ_OUT, GPIO_FUNC_SIO);
    gpio_set_dir(PIN_IRQ_OUT, GPIO_OUT);
    g_pin[PIN_PWR_TOGGLE].fn = GPIO_FUNC_SIO;
    g_pin[PIN_PWR_TOGGLE].in = true; // button released (active low)
    g_pin[PIN_PI_3V3_SENSE].fn = GPIO_FUNC_SIO;
    g_pin[PIN_PI_3V3_SENSE].in = pi_present;
    g_pin[PIN_RPI5_ON].fn = GPIO_FUNC_SIO;
    g_pin[PIN_RPI5_ON].in = pi_present;

    telemetry_init(NULL, (tele_boot_t)0);
    memset(&g_cfg_ram, 0, sizeof g_cfg_ram);
    adc_engine_set_mode(ADC_MODE_IDLE);
    sim_advance_us(1000u);
    power_fsm_init();
    panel_init();
    strobe_init();
    camera_init();
    shot_init();
    if (g_legacy_1frame) (void)shot_param_set_u32(shot_param_find("piv_mode"), 0u);
    pitrac_watchdog_enable(false);

    // Power up cleanly through REAL unchanged power_fsm.c to settled RUNNING / BENCH_RUNNING!
    power_request_on();
    const pstate_t want_state = pi_present ? PS_RUNNING : PS_BENCH_RUNNING;
    for (int i = 0; i < 800 && power_fsm_state() != want_state; i++) {
        sim_advance_us(50000u);
        pitrac_service();
    }
    // One extra pass after settling.
    for (int i = 0; i < 10; i++) {
        sim_advance_us(5000u);
        pitrac_service();
    }
}

// Prove gate level `target_level` on the staircase via real strobe_live_arm()
// and real blocking strobe_run() pulses (zero cheating!).
static bool arm_and_prove_live_gate(uint16_t target_level) {
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(strobe_live_armed());
    uint16_t cur = 0u;
    while (cur < target_level) {
        uint16_t next = (uint16_t)(cur + STROBE_LIVE_GATE_STEP_MAX);
        if (next > target_level) next = target_level;
        CHECK(strobe_gate_set(next) == STROBE_OK);
        sim_advance_us((uint64_t)(STROBE_LIVE_MIN_INTERVAL_MS + 10u) * 1000u);

        memset(&g_wave_prof, 0, sizeof g_wave_prof);
        g_wave_prof.count = 1u;
        g_wave_prof.width_us[0] = 20u;
        g_wave_fault = WAVE_HEALTHY;
        g_wave_active = true;
        g_auto_tick_burst_ring = true;
        g_staircase_auto_irq0 = true;

        strobe_burst_t b = { 20u, 0u, 1u };
        strobe_result_t r = strobe_run(&b, (uint32_t)STROBE_SW_MAX_US);

        g_auto_tick_burst_ring = false;
        g_staircase_auto_irq0 = false;
        g_wave_active = false;

        CHECK(r.outcome == STROBE_RUN_OK && r.live);
        CHECK(strobe_live_armed());
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
        cur = next;
    }
    // Wait past min interval so the test shot is immediately pace-eligible.
    sim_advance_us((uint64_t)(STROBE_LIVE_MIN_INTERVAL_MS + 20u) * 1000u);
    return true;
}

// Stream a real-time Gaussian golf-ball optical bump on ch5 into the running
// 4-ch ADC_MODE_ARMED ring through the REAL verbatim adc_armed_read_ch5_since()
// cursor and REAL detect_adc_feed_batch() software Schmitt-trigger FSM!
static uint64_t g_ball_center_us = 0u;
static double   g_ball_sigma_us  = 100.0;
static double   g_ball_amp       = 2000.0;

static uint16_t synth_ball_ch5(uint64_t t_us) {
    const double dt = (double)((int64_t)t_us - (int64_t)g_ball_center_us);
    const double d  = dt / g_ball_sigma_us;
    double v = (double)g_idle_ch5_code + g_ball_amp * exp(-0.5 * d * d);
    if (v > 4095.0) v = 4095.0;
    if (v < 0.0)    v = 0.0;
    return (uint16_t)llround(v);
}

static void inject_ball_pass_ex(float speed_mps, double amp) {
    const double fwhm_us = ((double)g_path_mm / (double)speed_mps) * 1000.0;
    const double sigma_us = fwhm_us / (2.0 * sqrt(2.0 * log(2.0)));
    const double thr_lo   = (double)shot_cfg()->thr_low_delta;
    const double ratio    = (amp > thr_lo) ? (amp / thr_lo) : 2.0;
    const double half_tail_us = sigma_us * sqrt(2.0 * log(ratio));
    const double pre_lead_us  = 240.0;

    uint16_t (*saved_fn)(uint64_t) = g_armed_ch5_fn;
    g_ball_sigma_us  = sigma_us;
    g_ball_amp       = amp;
    g_ball_center_us = g_now_us + (uint64_t)ceil(half_tail_us + pre_lead_us);
    g_armed_ch5_fn   = synth_ball_ch5;

    // Stream samples in 200 us steps (25 ch5 samples/step) up to just past
    // falling thr_low crossing (+16 us < quiet_us = 50 us), leaving the final
    // confirming quiet samples in s_ring[] so the caller's next pitrac_service()
    // call completes quiet_us and triggers SHOT_TRIGGERED cleanly.
    const uint64_t t_fall_est = g_ball_center_us + (uint64_t)llround(half_tail_us);
    const uint64_t t_stop     = t_fall_est + 16u;
    while (g_now_us + 200u <= t_stop && shot_state() == SHOT_ARMED) {
        sim_advance_us(200u);
        pitrac_service();
    }
    if (g_now_us < t_stop && shot_state() == SHOT_ARMED) {
        sim_advance_us(t_stop - g_now_us);
        pitrac_service();
    }
    g_armed_ch5_fn = saved_fn;
    // Advance 96 us (12 quiet groups > quiet_us = 50 us + 2-group in-flight guard)
    // WITHOUT calling pitrac_service() yet, so the caller's next pitrac_service()
    // / shot_step() immediately drains the confirming quiet samples and fires!
    if (shot_state() == SHOT_ARMED) {
        sim_advance_us(96u);
    }
}

static void inject_ball_pass(float speed_mps) {
    inject_ball_pass_ex(speed_mps, 2000.0);
}

// Arm live shot through the F7/F8 non-blocking monitored SHOT_SETTLING phase
// (250 ms min dwell + 3 consecutive 100 ms flat ch5 windows in HPF_TRACK with
// beam ON, detector disarmed, READY=0) until SHOT_ARMED.
static bool arm_live_and_settle(void) {
    if (!shot_arm_live()) return false;
    if (shot_state() != SHOT_SETTLING) return false;
    for (int i = 0; i < 160 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u);
        pitrac_service();
    }
    return shot_state() == SHOT_ARMED && shot_armed_live();
}

// Pump non-blocking SHOT_ANALYSING (including slow-ball ADC_MODE_IDLE pre-fire
// dwell + 200 us RING_WAIT) until SHOT_CAM_WAIT is entered.
static bool pump_ring_wait_to_cam_wait(void) {
    for (int i = 0; i < 2000 && shot_state() == SHOT_ANALYSING; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    return shot_state() == SHOT_CAM_WAIT;
}

// Simulate camera strobes answering after `cam_delay_us` and opening the PIO0
// strobe gate strictly past `set pins, 1` (`s_offset + 4`, F5!).
static unsigned strobe_info_pc_past_gate(void) {
    strobe_info_t si;
    strobe_info(&si);
    return si.pio_offset + 4u; // strictly past `set pins, 1` (s_offset + 3)
}

static bool trigger_cam_ready_and_open_gate_ex(const strobe_profile_t *expected_prof,
                                               wave_fault_t wfault,
                                               uint32_t cam_delay_us,
                                               uint32_t late_poll_us,
                                               uint64_t *fire_us_out) {
    const cam_run_t *cr = camera_last();
    CHECK(cr && cr->state == CAM_RUN_WAITING);
    uint32_t word;
    if (cam_delay_us == 0u) {
        // Early phase: remaining count X = plan.d (immediate strobe response).
        word = cr->plan.d;
    } else {
        // Late phase: compute exact cam_handshake.pio inverted remaining-T word (~x).
        const uint64_t target_cyc = (uint64_t)cam_delay_us * (cr->plan.sys_hz / 1000000u);
        const uint64_t early_cyc  = (uint64_t)CAM_PIO_LOOP_CYCLES * cr->plan.d + CAM_PIO_LATE_POLL0_CYCLES;
        uint64_t j = (target_cyc > early_cyc) ? ((target_cyc - early_cyc) / CAM_PIO_LOOP_CYCLES) : 0u;
        if (j > cr->plan.t) j = cr->plan.t;
        const uint32_t x = cr->plan.t - (uint32_t)j;
        word = ~x;
    }
    const cam_decoded_t dec = cam_decode(word, &cr->plan);
    CHECK(dec.outcome == CAM_OUT_EARLY || dec.outcome == CAM_OUT_LATE);
    const uint32_t fire_us = (uint32_t)cam_cycles_to_us(dec.fire_cycles, cr->plan.sys_hz);
    const uint64_t t_fire  = cr->t_start_us + (uint64_t)fire_us;
    cam_rx_push(word);

    g_wave_prof    = *expected_prof;
    g_wave_fault   = wfault;
    g_wave_fire_us = t_fire;
    g_wave_active  = true;

    // Advance up to FIRE (+ optional late poll delay), move PIO0 SM0 PC past gate,
    // and latch hardware sticky IRQ1 (STROBE_IRQ_EMITTED) as `irq nowait 1 side 1` does!
    const uint64_t poll_at = t_fire + (uint64_t)late_poll_us;
    if (poll_at > g_now_us) sim_advance_us(poll_at - g_now_us);
    g_sm[0][0].pc = strobe_info_pc_past_gate();
    g_irq[0][1]   = true;
    pitrac_service(); // SHOT_CAM_WAIT -> SHOT_FIRING
    if (fire_us_out) *fire_us_out = t_fire;
    return shot_state() == SHOT_FIRING;
}

static bool trigger_cam_ready_and_open_gate(const strobe_profile_t *expected_prof,
                                            wave_fault_t wfault,
                                            uint64_t *fire_us_out) {
    return trigger_cam_ready_and_open_gate_ex(expected_prof, wfault, 0u, 0u, fire_us_out);
}

static uint64_t burst_stop_alarm_at_us(uint64_t fallback_us) {
    if (s_burst_stop_alarm >= 0) {
        for (int i = 0; i < MAX_MOCK_ALARMS; i++) {
            if (g_alarms[i].active && g_alarms[i].id == s_burst_stop_alarm) {
                return g_alarms[i].at_us;
            }
        }
    }
    return fallback_us;
}

static bool complete_live_profile_from_cam_wait(const strobe_profile_t *prof,
                                                wave_fault_t wfault) {
    strobe_watch_plan_t wp;
    CHECK(strobe_live_watch_plan(prof->t_rise_us, prof->width_us, prof->gap_us, prof->count,
                                 strobe_profile_duration_us(prof), STROBE_LIVE_WATCH_MAX_US, &wp));
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(prof, wfault, &t_fire));
    if (wp.full_burst) {
        const uint32_t dur = strobe_profile_duration_us(prof);
        sim_advance_us(dur + 20u);
        g_irq[0][0] = true;
        pitrac_service();
        sim_advance_us(STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 50u);
        pitrac_service();
    } else {
        const uint32_t phase_a_end = prof->t_rise_us[wp.n_watched - 1u] +
                                     prof->width_us[wp.n_watched - 1u] + 20u;
        sim_advance_us(phase_a_end);
        g_irq[0][0] = true;
        pitrac_service();
        if (t_fire + (uint64_t)wp.freeze_rel_us + 250u > g_now_us) {
            sim_advance_us((t_fire + (uint64_t)wp.freeze_rel_us + 250u) - g_now_us);
        }
        pitrac_service();
        CHECK(strobe_live_last()->covered && strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
        // v1.76: Phase B launches immediately into strobe_tail.pio pre_wait (PC == 0)
        // with hardware pre-delay D once Phase A is judged OK and supply is healthy.
        CHECK(g_sm[0][0].enabled && g_sm[0][0].pc == 0u && shot_state() == SHOT_FIRING);
        CHECK(g_pio0_clkdiv_restarts >= 1u);
        const uint32_t dur = strobe_profile_duration_us(prof);
        if (t_fire + (uint64_t)dur + 50u > g_now_us) {
            sim_advance_serviced_until(t_fire + (uint64_t)dur + 50u);
        }
        g_irq[0][0] = true;
        pitrac_service();
    }
    cam_rx_push(CAM_WORD_END);
    for (int i = 0; i < 16 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    g_wave_active = false;
    return shot_state() == SHOT_IDLE;
}

// ===========================================================================
// Test 1: Healthy live detected shot <= 28 ms (42 m/s LUT bin 42)
// ===========================================================================
static bool wp5_live_short_burst_e2e(void) {
    reset_all(true /* Pi present */);
    CHECK(power_rails_ready() && power_pi_present());
    CHECK(arm_and_prove_live_gate(93u)); // 3 steps x 31 = 93 (proven!)

    // Dry `shot_arm(true)` MUST refuse while live mode is active!
    CHECK(!shot_arm(true) && shot_state() == SHOT_IDLE);

    // `cam shot` (`strobe_gated_arm()`) MUST STILL refuse with STROBE_REFUSE_GATED_LIVE!
    {
        strobe_burst_t b = { 20u, 500u, 3u };
        strobe_result_t sr;
        CHECK(!strobe_gated_arm(&b, 10000u, &sr));
        CHECK(sr.refusal == STROBE_REFUSE_GATED_LIVE);
    }

    // Explicit `shot_arm_live()` enters SHOT_SETTLING, then settles into SHOT_ARMED!
    shot_cfg_t cfg;
    shot_cfg_default(&cfg);
    cfg.hand = STROBE_HAND_RH;
    cfg.pattern_mode = STROBE_PAT_LUT;
    shot_set_cfg(&cfg);

    CHECK(arm_live_and_settle());
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
    CHECK(beam_enabled() && !detect_armed() && adc_engine_mode() == ADC_MODE_ARMED);
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY));

    // Real unchanged power_fsm.c sees ADC_5VIN_FRESH continuously while armed!
    for (int i = 0; i < 6; i++) {
        sim_advance_us(10000u);
        pitrac_service();
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
        CHECK(shot_state() == SHOT_ARMED && strobe_live_armed());
    }

    // Trigger 20.5 m/s ball (LUT bin 20, 6 pulses, ~11.9 ms <= 28 ms) -> A9 snapshot -> ADC_MODE_BURST -> D2(A) overlapped RING_WAIT!
    inject_ball_pass(20.5f);
    shot_step();
    CHECK(!beam_enabled() && !detect_armed());
    CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_running());
    CHECK(shot_state() == SHOT_ANALYSING); // non-blocking RING_WAIT in progress!

    // Advance non-blocking RING_WAIT -> enters SHOT_CAM_WAIT with full charge booked!
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_info_t si;
    strobe_info(&si);
    CHECK(si.gated && si.budget_used_mc > 0.0f);

    // Expected LUT bin 20 profile for waveform synthesis
    strobe_pattern_cfg_t pcfg;
    strobe_pattern_result_t pres;
    strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
    pcfg.hand = STROBE_HAND_RH;
    CHECK(strobe_build_pattern(&pcfg, 20.5f, &pres) == STROBE_PLAN_OK && !pres.used_fallback);

    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));

    // Play out entire short burst (<= 28 ms) to IRQ0 + camera END + POST_US!
    const uint32_t dur_us = strobe_profile_duration_us(&pres.profile);
    sim_advance_us(dur_us + 2u);
    g_irq[0][0] = true; // STROBE_IRQ0
    pitrac_service();
    CHECK(shot_state() == SHOT_FIRING); // non-blocking POST_US wait!

    // Camera hold finishes (+50 us) BEFORE POST_US (+200 us) -- must NOT false-fault!
    sim_advance_us(CAM_HOLD_MARGIN_US);
    cam_rx_push(CAM_WORD_END);
    pitrac_service();
    CHECK(shot_state() == SHOT_FIRING);

    // Remaining POST_US completes -> freeze, judge OK, ADC back to IDLE, LOGGING -> IDLE!
    sim_advance_us(STROBE_LIVE_POST_US);
    pitrac_service();
    pitrac_service(); // SHOT_LOGGING -> SHOT_IDLE
    CHECK(shot_state() == SHOT_IDLE && !shot_armed_live());
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
    CHECK(strobe_live_armed()); // stayed live after clean OK shot!
    CHECK(fault_current() == FAULT_NONE);

    // Verify shot result + real Protocol 5 LINK_SHOT_REPORT!
    const shot_result_t *res = shot_last_ref();
    CHECK(res != NULL && res->end == SHOT_END_FIRED && res->strobe.live);
    CHECK(res->gate == STROBE_GATE_OPENED && res->pulses_fired == pres.profile.count);
    CHECK(res->lut_bin == 20u);
    for (uint32_t i = 0u; i < pres.profile.count; i++) {
        CHECK(res->pulse_peak_ma[i] >= 8500u && res->pulse_peak_ma[i] <= 9300u);
    }

    uint8_t rsp[LINK_MAX_PAYLOAD];
    size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_HEADER_BYTES + (size_t)pres.profile.count * LINK_SHOT_PULSE_BYTES);
    CHECK((rsp[9] & LINK_SHOT_F_LIVE) == LINK_SHOT_F_LIVE);
    for (uint32_t i = 0u; i < pres.profile.count; i++) {
        uint16_t ma = le16(&rsp[LINK_SHOT_HEADER_BYTES + (size_t)i * LINK_SHOT_PULSE_BYTES + 6u]);
        CHECK(ma >= 8500u && ma <= 9300u);
    }
    return true;
}

// ===========================================================================
// Test 2: Healthy live detected shot > 28 ms: bin 4 (68.6 ms) AND putter (145 ms)
// ===========================================================================
static bool run_long_burst_case(bool putter, bool tight_restart, uint32_t timeout_us) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));

    strobe_profile_t exp_prof;
    shot_cfg_t cfg;
    shot_cfg_default(&cfg);
    cfg.cam_timeout_us = timeout_us;
    if (tight_restart) {
        g_path_mm = 7.0f;
        cfg.x_ref_mm = 1.0f;
    }
    if (putter) {
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &exp_prof) == STROBE_BURST_OK);
        cfg.pattern_mode = STROBE_PAT_CUSTOM;
        cfg.custom       = exp_prof;
    } else {
        strobe_pattern_cfg_t pcfg;
        strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
        pcfg.hand = STROBE_HAND_RH;
        CHECK(strobe_build_pattern(&pcfg, 4.2f, &pres) == STROBE_PLAN_OK && !pres.used_fallback);
        exp_prof = pres.profile;
        cfg.pattern_mode = STROBE_PAT_LUT;
    }
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());

    // Measure budget before trigger; verify full burst charge (incl. unwatched tail) booked!
    strobe_info_t si0;
    strobe_info(&si0);
    const float budget_before = si0.budget_used_mc;

    inject_ball_pass(putter ? (tight_restart ? 12.5f : 20.0f) : 4.2f);
    if (!putter) g_slow_copy_reads = 3u;
    pitrac_service();
    CHECK(g_slow_copy_reads == 0u);
    if (tight_restart) {
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_BURST);
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_IDLE);
    }
    CHECK(pump_ring_wait_to_cam_wait());

    strobe_info_t si1;
    strobe_info(&si1);
    const float exp_charge = strobe_profile_charge_mc(&exp_prof);
    CHECK(fabsf((si1.budget_used_mc - budget_before) - exp_charge) < 0.01f);

    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&exp_prof, WAVE_HEALTHY, &t_fire));

    // F2 + F3: Even on putter (pulses at 0 and 5 ms, then dark until 35 ms), the
    // watched window MUST stay open for the FULL 28,000 us (POST fits inside)!
    // Mid-window (10 ms): still in ADC_MODE_BURST, Phase B NOT loaded!
    sim_advance_us(10000u);
    pitrac_service();
    CHECK(shot_state() == SHOT_FIRING);
    CHECK(adc_engine_mode() == ADC_MODE_BURST);

    // Phase A finishes inside 28 ms -> raises PIO0 IRQ0 (F1!); advance to 28,250 us.
    g_irq[0][0] = true;
    sim_advance_us(18250u);
    pitrac_service();

    // Watched window MUST now be frozen, judged OK, ADC ALREADY back in IDLE,
    // and (v1.76) Phase B ALREADY launched early into strobe_tail.pio pre_wait
    // (PC == 0, clock divider restarted, hardware pre-delay D > 0)!
    strobe_watch_plan_t wp;
    CHECK(strobe_live_watch_plan(exp_prof.t_rise_us, exp_prof.width_us, exp_prof.gap_us,
                                 exp_prof.count, strobe_profile_duration_us(&exp_prof),
                                 STROBE_LIVE_WATCH_MAX_US, &wp));
    CHECK(shot_state() == SHOT_FIRING);
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
    CHECK(g_sm[0][0].enabled && g_sm[0][0].pc == 0u && g_pio0_clkdiv_restarts >= 1u);
    CHECK(g_pio0_words_n >= 4u && g_pio0_words[0] > 0u); // hardware pre_wait D > 0!
    CHECK(strobe_live_last()->covered && strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
    CHECK(fault_current() == FAULT_NONE);

    // Advance past Phase B's hardware-timed pre_wait into the active tail.
    const uint64_t tail_rise_us = t_fire + (uint64_t)wp.next_unwatched_rise_us;
    if (tail_rise_us + 5u > g_now_us) sim_advance_serviced_us((tail_rise_us + 5u) - g_now_us);
    pitrac_service();
    CHECK(shot_state() == SHOT_FIRING);
    CHECK(g_sm[0][0].enabled);

    // During the remaining unwatched tail (up to 145 ms), real unchanged power_fsm.c
    // continues seeing ADC_5VIN_FRESH with zero supply fault!
    const uint32_t dur_us = strobe_profile_duration_us(&exp_prof);
    const uint32_t elapsed_us = (uint32_t)(g_now_us - t_fire);
    const uint32_t rem_us = (dur_us > elapsed_us) ? (dur_us - elapsed_us) : 1000u;
    for (uint32_t el = 0u; el < rem_us; el += 20000u) {
        uint32_t chunk = (rem_us - el > 20000u) ? 20000u : (rem_us - el);
        sim_advance_serviced_us(chunk);
        pitrac_service();
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK(power_rails_ready() && fault_current() == FAULT_NONE);
    }

    // Tail finishes: IRQ0 + camera END!
    g_irq[0][0] = true;
    cam_rx_push(CAM_WORD_END);
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && strobe_live_armed() && fault_current() == FAULT_NONE);

    const shot_result_t *res = shot_last_ref();
    CHECK(res != NULL && res->end == SHOT_END_FIRED && res->strobe.live);
    CHECK(res->pulses_fired == exp_prof.count);
    CHECK(res->cam_req.timeout_us <= timeout_us && res->first_delay_us <= res->cam_req.timeout_us);
    if (tight_restart) CHECK(res->det_ev.cmp_transit_us <= 1500u && !res->late);
    const uint32_t expected_watched = putter ? 2u : 3u;
    for (uint32_t i = 0u; i < expected_watched; i++) {
        CHECK(res->pulse_peak_ma[i] >= 8500u && res->pulse_peak_ma[i] <= 9300u);
    }
    for (uint32_t i = expected_watched; i < exp_prof.count; i++) {
        CHECK(res->pulse_peak_ma[i] == LINK_SHOT_PEAK_UNWATCHED);
    }

    // Verify Protocol 5 wire payload encodes watched mA + 0xFFFF unwatched sentinel!
    uint8_t rsp[LINK_MAX_PAYLOAD];
    size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_HEADER_BYTES + (size_t)exp_prof.count * LINK_SHOT_PULSE_BYTES);
    CHECK((rsp[9] & LINK_SHOT_F_LIVE) == LINK_SHOT_F_LIVE);
    for (uint32_t i = expected_watched; i < exp_prof.count; i++) {
        CHECK(le16(&rsp[LINK_SHOT_HEADER_BYTES + (size_t)i * LINK_SHOT_PULSE_BYTES + 6u]) ==
              LINK_SHOT_PEAK_UNWATCHED);
    }
    return true;
}

static bool wp5_live_long_bin4_and_putter_e2e(void) {
    CHECK(run_long_burst_case(false, false, SHOT_CAM_TIMEOUT_DEFAULT)); // bin 4
    CHECK(run_long_burst_case(true, false, SHOT_CAM_TIMEOUT_DEFAULT));  // putter, 145 ms
    return true;
}

// ===========================================================================
// Test 3: Early cut on watched-window faults during a 145 ms putter burst
//         (STUCK_ON, OVERCURRENT, readback_err / FCS.OVER, SHAPE)
// ===========================================================================
static bool wp5_live_early_cut_faults_on_145ms_burst(void) {
    static const struct {
        wave_fault_t       wfault;
        bool               fcs_over;
        fault_t            exp_fault;
        strobe_live_exit_t exp_exit;
    } cases[] = {
        { WAVE_STUCK_ON_WIDE,   false, FAULT_STROBE_CLAMP,       STROBE_LIVE_EXIT_CLAMP },
        { WAVE_OVERCURRENT_12A, false, FAULT_STROBE_OVERCURRENT, STROBE_LIVE_EXIT_OVERCURRENT },
        { WAVE_PEAK_14A,        false, FAULT_STROBE_OVERCURRENT, STROBE_LIVE_EXIT_OVERCURRENT },
        { WAVE_HEALTHY,         true,  FAULT_NONE,               STROBE_LIVE_EXIT_READBACK },
        { WAVE_SHAPE_SPIKE,     false, FAULT_NONE,               STROBE_LIVE_EXIT_SHAPE },
    };

    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); c++) {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));

        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM;
        cfg.custom       = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_inject_fcs_over_in_burst = cases[c].fcs_over;
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, cases[c].wfault, &t_fire));

        // Advance 250 us past the full 28 ms watched-window freeze -- STILL
        // BEFORE pulse 2 at 35 ms (which is NEVER loaded into PIO0 until OK)!
        g_irq[0][0] = true; // Phase A finished its 2 pulses inside 28 ms
        sim_advance_us(STROBE_LIVE_WATCH_MAX_US + STROBE_LIVE_POST_US + 50u);
        pitrac_service();
        pitrac_service();

        // IMMEDIATE CUT: PIO0 SM0 disabled, GPIO25 SIO low, gate DAC == 0, live dropped!
        CHECK(!g_sm[0][0].enabled);
        CHECK(gpio_get_function(PIN_STROBE_PULSE) == GPIO_FUNC_SIO && !gpio_get(PIN_STROBE_PULSE));
        CHECK(strobe_gate_level() == 0u && !strobe_live_armed());
        CHECK(adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(fault_current() == cases[c].exp_fault); // NO spurious FAULT_INTERNAL!

        strobe_info_t si;
        strobe_info(&si);
        CHECK(si.live_exit == cases[c].exp_exit);

        const shot_result_t *res = shot_last_ref();
        CHECK(res != NULL && res->end == SHOT_END_ABORTED && res->pulses_fired == 0u);
        CHECK(res->gate == STROBE_GATE_OPENED);
        // Aborted tail pulses MUST stay 0 (NOT unwatched sentinel 0xFFFF)!
        for (uint32_t i = 2u; i < putter.count; i++) {
            CHECK(res->pulse_peak_ma[i] == 0u);
        }
    }
    return true;
}

// ===========================================================================
// Test 4: Boundary pulse straddling the 28 ms watch limit (F2 + F3!)
//         Pulse 2 starts at 27,950 us (width 100 us -> ends 28,050 us), so it
//         IS INCLUDED in Phase A (n_watched = 3, freeze_rel_us = 28,254 us),
//         and Phase B (pulse 3 at 35,000 us, slack = 6,750 us >= 2,000 us) is
//         NEVER loaded into PIO0 until Phase A returns STROBE_VERDICT_OK!
//         (a) Healthy straddling pulse -> full capture, NO false STUCK_ON, OK!
//         (b) Healthy straddling pulse with +1,000 us delayed CAM_WAIT + +100 us
//             late open poll -> STILL OK!
//         (c) 13.8 A OVERCURRENT on straddling pulse 2 -> caught, pulse 3 NEVER loaded!
// ===========================================================================
static bool wp5_live_boundary_straddling_pulse(void) {
    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 4u;
    prof.width_us[0] = 10u;  prof.gap_us[0] = 27390u; prof.t_rise_us[0] = 0u;
    prof.width_us[1] = 50u;  prof.gap_us[1] = 500u;   prof.t_rise_us[1] = 27400u;
    prof.width_us[2] = 100u; prof.gap_us[2] = 6950u;  prof.t_rise_us[2] = 27950u;
    prof.width_us[3] = 50u;  prof.gap_us[3] = 0u;     prof.t_rise_us[3] = 35000u;
    CHECK(strobe_validate_live_profile(&prof, STROBE_SW_MAX_US) == STROBE_BURST_OK);

    // (a) Healthy straddling pulse 2 -> Phase A completes IRQ0 & captures full pulse 2 -> OK -> Phase B at 35 ms!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = prof;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&prof, WAVE_BOUNDARY_HEALTHY, &t_fire));
        sim_advance_us(28100u);
        g_irq[0][0] = true; // Phase A finished all 3 pulses -> IRQ0!
        sim_advance_us(200u); // past 28,254 us freeze target!
        pitrac_service();
        CHECK(!strobe_live_last()->meas.on_at_end);
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
        CHECK(strobe_live_armed() && fault_current() == FAULT_NONE);
        // Advance into Phase B launch window (35,001..35,031 us, F2 strict <= 30 us!)
        const uint64_t tail_us = t_fire + 35004u - 3u;
        sim_advance_serviced_us((tail_us + 5u) - g_now_us);
        pitrac_service();
        CHECK(g_sm[0][0].enabled);
        sim_advance_us(200u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();
        CHECK(shot_last_ref()->end == SHOT_END_FIRED);
        CHECK(shot_last_ref()->pulse_peak_ma[2] >= 8500u && shot_last_ref()->pulse_peak_ma[2] <= 9300u);
        CHECK(shot_last_ref()->pulse_peak_ma[3] == LINK_SHOT_PEAK_UNWATCHED);
    }

    // (b) Healthy straddling pulse 2 with +1,000 us delayed CAM_WAIT (within 32 ms
    //     total BURST ceiling!) + +100 us late open poll -> STILL OK!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = prof;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate_ex(&prof, WAVE_BOUNDARY_HEALTHY, 1000u, 100u, &t_fire));
        sim_advance_us(28000u);
        g_irq[0][0] = true; // Phase A finished -> IRQ0!
        sim_advance_us(200u); // now at t_fire + 28,300 us
        pitrac_service();
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
        CHECK(strobe_live_armed() && fault_current() == FAULT_NONE);
        const uint64_t tail_us = t_fire + 35004u - 3u;
        sim_advance_serviced_until(tail_us + 5u);
        pitrac_service();
        CHECK(g_sm[0][0].enabled);
        sim_advance_us(200u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();
        CHECK(shot_last_ref()->end == SHOT_END_FIRED);
    }

    // (c) 13.8 A OVERCURRENT on straddling pulse 2 (27,950..28,050 us):
    //     MUST catch OVERCURRENT and NEVER load/fire pulse 3!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = prof;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&prof, WAVE_BOUNDARY_OVERCURRENT, &t_fire));
        sim_advance_us(28300u);
        pitrac_service();
        pitrac_service();
        CHECK(!g_sm[0][0].enabled); // pulse 3 NEVER loaded!
        CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->pulse_peak_ma[3] == 0u);
    }
    return true;
}

// ===========================================================================
// Test 5: RING_WAIT timeout & failed ARMED->BURST DMA stop with real power_fsm.c
// ===========================================================================
static bool wp5_live_ring_wait_timeout_and_dma_stop_fail_power_fsm(void) {
    // (a) RING_WAIT timeout: BURST ring stalls below 100 samples past 5,000 us ->
    //     zero pulses fired, live_exit(READBACK), gate 0, ADC back to IDLE.
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        g_stall_burst_ring = true;
        inject_ball_pass(42.0f);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        sim_advance_us(STROBE_LIVE_RING_TIMEOUT_US + 100u);
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_NO_ADC);
        CHECK(shot_last_ref()->gate == STROBE_GATE_UNKNOWN);
        strobe_info_t si; strobe_info(&si);
        CHECK(si.live_exit == STROBE_LIVE_EXIT_READBACK);
    }

    // (b) Failed ARMED -> BURST DMA stop (`s_ring_dma_unsafe = true`):
    //     zero pulses fired, live_exit(READBACK), AND real unchanged power_fsm.c
    //     sees ADC_5VIN_STALLED and trips FAULT_SUPPLY_UNREADABLE + opens latch!
    {
        reset_all(false /* bench mode so power_fsm opens latch immediately on fault */);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        g_fail_ring_dma_stop = true;
        inject_ball_pass(42.0f);
        pitrac_service();
        // F6: Non-blocking ARMED->BURST DMA stop polls for 100 us before marking unsafe!
        for (int i = 0; i < 15 && shot_state() != SHOT_IDLE; i++) {
            sim_advance_us(20u);
            pitrac_service();
        }
        pitrac_service();

        CHECK(shot_state() == SHOT_IDLE);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(s_ring_dma_unsafe);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_NO_ADC);

        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);

        // Advance past V5_LOW_DEBOUNCE_MS (500 ms) servicing real unchanged power_fsm.c!
        for (int i = 0; i < 15 && fault_current() == FAULT_NONE; i++) {
            sim_advance_us(50000u);
            pitrac_service();
        }
        CHECK(fault_current() == FAULT_SUPPLY_UNREADABLE);
        CHECK(!power_rails_ready());
        CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
    }
    return true;
}

// ===========================================================================
// Test 6: CAM_TIMEOUT while live-gated armed proves gate CLOSED, zero fire,
//         ADC back to IDLE, FAULT_CAM_TIMEOUT latched, live dropped, LIVE flag 0
// ===========================================================================
static bool wp5_live_cam_timeout_proves_gate_closed(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());

    inject_ball_pass(42.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    // Camera times out while PIO0 SM0 PC is still on s_gate_offset!
    cam_rx_push(CAM_WORD_TIMEOUT);
    pitrac_service();
    pitrac_service();

    CHECK(shot_state() == SHOT_IDLE);
    CHECK(fault_current() == FAULT_CAM_TIMEOUT);
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(shot_last_ref()->end == SHOT_END_CAM_TIMEOUT);
    CHECK(shot_last_ref()->gate == STROBE_GATE_CLOSED);
    CHECK(shot_last_ref()->pulses_fired == 0u);

    // LINK_SHOT_REPORT MUST report LINK_SHOT_F_LIVE == 0 because nothing fired!
    uint8_t rsp[LINK_MAX_PAYLOAD];
    size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n >= LINK_SHOT_HEADER_BYTES);
    CHECK((rsp[9] & LINK_SHOT_F_LIVE) == 0u);
    return true;
}

// ===========================================================================
// Test 7: Live guards (unproven gate, gate_set while armed, disarm, pacing,
//         rolling 30 mC budget, GPIO27, Pi disconnect, watchdog loss)
// ===========================================================================
static bool wp5_live_guards_staircase_cap_pacing_pi_gpio27(void) {
    // (a) Unproven gate, gate_set refusal while armed, clean disarm, GPIO27, Pi disconnect
    reset_all(true);
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(!shot_arm_live()); // gate == 0 refused!
    CHECK(strobe_gate_set(31u) == STROBE_OK);
    CHECK(!shot_arm_live()); // gate 31 > proven 0 -> refused!

    // Prove gate 62 after waiting DAC_SETTLE_MS (20 ms) for gate decay, then arm live shot!
    strobe_live_disarm();
    sim_advance_us(25000u);
    CHECK(arm_and_prove_live_gate(62u));
    CHECK(arm_live_and_settle());
    // Raising/changing gate to nonzero while live SHOT_ARMED is refused!
    CHECK(strobe_gate_set(31u) == STROBE_REFUSE_BUSY);
    // Clean `shot_arm(false)` disarms, turns beam OFF, returns ADC to IDLE, keeps live armed!
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);
    CHECK(!beam_enabled() && adc_engine_mode() == ADC_MODE_IDLE && strobe_live_armed());

    // Re-arm, then drop gate to 0 -> allowed safe direction -> shot_step disarms!
    CHECK(arm_live_and_settle());
    CHECK(strobe_gate_set(0u) == STROBE_OK);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && !beam_enabled());

    // Re-set proven gate 62, arm, then simulate Pi 3V3 sense loss -> live drops & shot disarms!
    CHECK(strobe_gate_set(62u) == STROBE_OK);
    CHECK(arm_live_and_settle());
    g_pin[PIN_PI_3V3_SENSE].in = false;
    pitrac_service();
    pitrac_service();
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(shot_state() == SHOT_IDLE && !beam_enabled());

    // (b) Without Pi: watchdog loss drops live & disarms; GPIO27 high drops live & disarms!
    reset_all(false);
    CHECK(arm_and_prove_live_gate(62u));
    CHECK(pitrac_watchdog_enabled());
    CHECK(arm_live_and_settle());
    pitrac_watchdog_enable(false);
    pitrac_service();
    pitrac_service();
    CHECK(!strobe_live_armed() && shot_state() == SHOT_IDLE && !beam_enabled());

    reset_all(false);
    CHECK(arm_and_prove_live_gate(62u));
    CHECK(arm_live_and_settle());
    gpio_put(PIN_PULSE_LIMIT_DIS, 1); // simulate defeated U5 limiter!
    pitrac_service();
    pitrac_service();
    CHECK(!strobe_live_armed() && shot_state() == SHOT_IDLE && !beam_enabled());

    // (c) 100 ms interval refusal & 30 mC / 10 s rolling charge budget refusal!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(62u));
    // First shot (heavy 5.4 mC custom burst: 6 x 100 us) fires cleanly.
    strobe_profile_t heavy;
    memset(&heavy, 0, sizeof heavy);
    heavy.count = 6u;
    for (uint32_t i = 0u; i < 6u; i++) {
        heavy.t_rise_us[i] = i * 600u;
        heavy.width_us[i]  = 100u;
        heavy.gap_us[i]    = (i + 1u < 6u) ? 500u : 0u;
    }
    CHECK(strobe_validate_live_profile(&heavy, STROBE_SW_MAX_US) == STROBE_BURST_OK);
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = heavy;
    shot_set_cfg(&cfg);

    // Fire 5 heavy shots (5 x 5.4 = 27.0 mC, spaced 200 ms apart):
    for (int k = 0; k < 5; k++) {
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&heavy, WAVE_HEALTHY, &t_fire));
        sim_advance_us(strobe_profile_duration_us(&heavy) + 5u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service();
        sim_advance_us(STROBE_LIVE_POST_US + 10u);
        pitrac_service(); pitrac_service();
        CHECK(shot_last_ref()->end == SHOT_END_FIRED);

        if (k == 0) {
            // Immediately (< 100 ms!) attempt a blocking live pulse -> MUST refuse with STROBE_REFUSE_INTERVAL!
            strobe_burst_t b1 = { 20u, 0u, 1u };
            strobe_result_t sr1 = strobe_run(&b1, (uint32_t)STROBE_SW_MAX_US);
            CHECK(sr1.outcome == STROBE_RUN_REFUSED && sr1.refusal == STROBE_REFUSE_INTERVAL);
        }
        sim_advance_us(200000u); // 200 ms (> 100 ms interval, well inside 10 s window)
    }

    // 6th heavy shot (27.0 + 5.4 = 32.4 mC > 30.0 mC budget!) -> MUST refuse with STROBE_REFUSE_BUDGET!
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    for (int w = 0; w < 60 && shot_state() == SHOT_ANALYSING; w++) {
        sim_advance_us(10u);
        pitrac_service();
    }
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(shot_last_ref()->end == SHOT_END_REFUSED);
    CHECK(shot_last_ref()->strobe.refusal == STROBE_REFUSE_BUDGET);
    CHECK(adc_engine_mode() == ADC_MODE_IDLE);
    return true;
}

// ===========================================================================
// Test 8 (F8): Non-blocking SHOT_SETTLING phase (50 ms in HPF_TRACK) before
//              HOLD + detect_arm + READY, plus clean unwind on mid-settle drop
// ===========================================================================
static bool wp5_f8_settling_phase_and_unwind(void) {
    // (a) Full settling transition: HPF_TRACK, beam ON, detector OFF, READY=0
    //     for 50 ms, then HPF_HOLD + detector ON + READY=1!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_arm_live());
    CHECK(shot_state() == SHOT_SETTLING && shot_armed_live());
    CHECK(beam_enabled());
    CHECK(g_hpf_mode == HPF_TRACK);
    CHECK(!detect_armed());
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(adc_engine_mode() == ADC_MODE_ARMED);
    // Gate changes refused during settling too!
    CHECK(strobe_gate_set(31u) == STROBE_REFUSE_BUSY);

    // At 200 ms: STILL settling! (Service every 10 ms so adc_ring_poll_wrap stays fresh.)
    for (int i = 0; i < 20; i++) {
        sim_advance_us(10000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_SETTLING);
    CHECK(g_hpf_mode == HPF_TRACK && !detect_armed() && !gpio_get_out_level(PIN_SYSTEM_READY));

    // At 250 ms: first ch5 baseline probe taken, still needs 3 consecutive 100 ms stable intervals!
    for (int i = 0; i < 6; i++) {
        sim_advance_us(10000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_SETTLING);

    // At 450 ms (only 2 stable 100 ms intervals < 3 required!):
    // MUST STILL be settling (catches omitting 250 ms min dwell or 3-interval count!).
    for (int i = 0; i < 19; i++) {
        sim_advance_us(10000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_SETTLING);

    // Advance through remaining 100 ms flat ch5 window -> enters ARMED + READY in default HPF_TRACK!
    for (int i = 0; i < 40 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(!detect_armed() && gpio_get_out_level(PIN_SYSTEM_READY));

    // (b) Clean unwind on Pi drop mid-settle!
    const uint32_t before_disarm = g_panel_trig_clear_count;
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);
    CHECK(g_panel_trig_clear_count == before_disarm + 1u);
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_USER);
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    sim_advance_us(15000u);
    g_pin[PIN_PI_3V3_SENSE].in = false;
    pitrac_service();
    pitrac_service();
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(shot_state() == SHOT_IDLE && !beam_enabled() && !detect_armed());
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_SETTLE_HOLD_LOST);

    // (c) Clean unwind on operator disarm mid-settle!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    sim_advance_us(10000u);
    CHECK(shot_arm(false));
    CHECK(shot_state() == SHOT_IDLE && !beam_enabled() && !detect_armed());
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && strobe_live_armed());
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_USER);

    // (d) boardd can stop LIVE first, then issue shot disarm after the
    // sequencer has already left SETTLING. It is the first stop that matters.
    panel_notify_shot_triggered();
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    const uint32_t before_stop = g_panel_trig_clear_count;
    strobe_live_disarm();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && shot_last_disarm()->reason == SHOT_DISARM_SETTLE_HOLD_LOST);
    CHECK(shot_arm(false) && g_panel_trig_clear_count == before_stop + 1u);
    CHECK(ring_is_breathing());
    return true;
}

// ===========================================================================
// Test 9 (F2 + F3): Full 28 ms watch catches 13.8 A pulse at 24 ms; hardware
//                   alarm stops ADC before ring wrap across a 37 ms stall!
// ===========================================================================
static bool wp5_f2_f3_delayed_cam_full_30ms_and_hw_stop_vs_37ms_stall(void) {
    // (a) 13.8 A overcurrent on pulse 1 at +24,000 us (with Phase B tail at +35,000 us)
    //     MUST be caught during full 28 ms watch and Phase B NEVER loaded!
    {
        strobe_profile_t prof;
        memset(&prof, 0, sizeof prof);
        prof.count = 3u;
        prof.width_us[0] = 20u; prof.gap_us[0] = 23980u; prof.t_rise_us[0] = 0u;
        prof.width_us[1] = 20u; prof.gap_us[1] = 10980u; prof.t_rise_us[1] = 24000u;
        prof.width_us[2] = 20u; prof.gap_us[2] = 0u;     prof.t_rise_us[2] = 35000u;
        CHECK(strobe_validate_live_profile(&prof, STROBE_SW_MAX_US) == STROBE_BURST_OK);

        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = prof;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&prof, WAVE_OVERCURRENT_AT_PULSE1, &t_fire));

        sim_advance_us(30250u);
        pitrac_service();
        pitrac_service();
        CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
        CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->pulse_peak_ma[2] == 0u);
    }

    // (b) 37 ms Core-0 foreground stall during 145 ms putter live watch!
    //     Hardware timer alarm fires at t_fire + 28,000 us, stops ADC BEFORE the
    //     32.768 ms ring can wrap, AND Phase B tail NEVER fires during the stall!
    {
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

        // First: healthy waveform survives 37 ms stall with intact buffer (zero wrap)!
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        // Simulate 37 ms unserviced foreground stall (> 32.768 ms ring capacity!):
        // Phase A completed inside 28 ms (IRQ0 set before stall ended).
        g_irq[0][0] = true;
        sim_advance_us(37000u);
        // The stop callback brackets the next 2 us sample. Ring did NOT wrap!
        CHECK(adc_ring_burst_stopped(NULL));
        CHECK(s_burst_hw_stop_us >= t_fire + STROBE_LIVE_WATCH_MAX_US &&
              s_burst_hw_stop_us <= t_fire + STROBE_LIVE_WATCH_MAX_US + STROBE_LIVE_SAMPLE_US);
        // Now foreground wakes up: freezes cleanly, judges OK!
        pitrac_service();
        CHECK(strobe_live_last()->covered && strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
        CHECK(fault_current() == FAULT_NONE);
        // Note: 37 ms stall passed pulse 2's 35 ms scheduled tail start, so Phase B
        // can either launch late or abort cleanly; here we check overcurrent under 37 ms stall:

        // Second: 12 A OVERCURRENT on pulse 1 + 37 ms stall MUST STILL be caught
        // (because hardware alarm preserved pulse 1 before wrap!) and Phase B NEVER fires!
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_OVERCURRENT_12A, &t_fire));

        sim_advance_us(37000u);
        CHECK(adc_ring_burst_stopped(NULL));
        pitrac_service();
        pitrac_service();
        CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->pulse_peak_ma[2] == 0u); // Phase B NEVER fired!
    }
    return true;
}

// ===========================================================================
// Test 10 (F4): Continuous live supervision across RING_WAIT, CAM_WAIT, WATCH,
//               TAIL_WAIT, and TAIL_RUN + Pi-present manual watchdog refusal!
// ===========================================================================
static bool wp5_f4_inflight_supervision_and_pi_manual_wdog(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;

    // (a) Pi-present + manual watchdog enabled -> live detected shot REFUSED!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        pitrac_watchdog_enable(true);
        CHECK(!shot_arm_live() && shot_state() == SHOT_IDLE);
        pitrac_watchdog_enable(false);
    }

    // (b) Drop Pi sense during RING_WAIT -> immediate safe abort, zero fire!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(shot_state() == SHOT_IDLE && adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (c) Drop Pi sense during CAM_WAIT -> immediate safe abort, gate CLOSED, zero fire!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (d) Drop Pi sense during WATCH -> immediate safe abort, Phase B NEVER fires!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        sim_advance_us(10000u);
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (e) Drop Pi sense during TAIL_RUN (after 35 ms Phase B launch) -> immediate cut!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        sim_advance_us(30250u);
        g_irq[0][0] = true; // Phase A completed -> IRQ0!
        pitrac_service();
        const uint64_t tail_us = t_fire + 35004u - 3u;
        sim_advance_serviced_us((tail_us + 5u) - g_now_us); // Phase B launched cleanly inside <= 30 us!
        pitrac_service();
        CHECK(g_sm[0][0].enabled);
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    }
    return true;
}

// ===========================================================================
// Test 11 (F5): Pacing (100 ms) & 10 s rolling charge budget (30 mC) anchored
//               to ACTUAL FIRE / completion timestamp (not just arm time)!
// ===========================================================================
static bool wp5_f5_pacing_and_budget_fire_anchored(void) {
    // (a) Late first camera (25 ms CAM_WAIT, inside <= 32 ms BURST cap!) ->
    //     at arm1 + 110 ms (which is only +85 ms after t_fire1 < 100 ms!), a
    //     second live pulse MUST be refused with STROBE_REFUSE_INTERVAL!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(62u));
        strobe_profile_t one;
        memset(&one, 0, sizeof one);
        one.count = 1u; one.width_us[0] = 20u;
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = one;
        cfg.cam_timeout_us = 30000u; // within <= 32 ms BURST cap for 1-pulse!
        shot_set_cfg(&cfg);

        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        // Camera answers late at +25 ms!
        uint64_t t_fire1 = 0u;
        CHECK(trigger_cam_ready_and_open_gate_ex(&one, WAVE_HEALTHY, 25000u, 0u, &t_fire1));
        sim_advance_us(250u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();
        CHECK(shot_last_ref()->end == SHOT_END_FIRED);

        // Wait 85 ms after t_fire1 -> 110 ms after arm1 (> 100 ms since arm1,
        // < 100 ms since t_fire1!): blocking live pulse MUST refuse INTERVAL!
        sim_advance_us(85000u);
        g_auto_tick_burst_ring = true;
        g_staircase_auto_irq0  = true;
        strobe_burst_t b = { 20u, 0u, 1u };
        strobe_result_t sr = strobe_run(&b, (uint32_t)STROBE_SW_MAX_US);
        g_auto_tick_burst_ring = false;
        g_staircase_auto_irq0  = false;
        CHECK(sr.outcome == STROBE_RUN_REFUSED && sr.refusal == STROBE_REFUSE_INTERVAL);
    }

    // (b) Rolling 10 s charge budget: first 5.4 mC shot has 25 ms CAM_WAIT
    //     (fits inside 32 ms BURST cap with 3.3 ms watch); 6th 5.4 mC shot
    //     arrives at t_fire1 + 9,985 ms (which is arm1 + 10,010 ms > 10 s from
    //     arm1, yet STILL inside 10 s of t_fire1!) -> MUST refuse BUDGET!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(62u));
        strobe_profile_t heavy;
        memset(&heavy, 0, sizeof heavy);
        heavy.count = 6u;
        for (uint32_t i = 0u; i < 6u; i++) {
            heavy.t_rise_us[i] = i * 600u;
            heavy.width_us[i]  = 100u;
            heavy.gap_us[i]    = (i + 1u < 6u) ? 500u : 0u;
        }
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = heavy;
        cfg.cam_timeout_us = 28000u;
        shot_set_cfg(&cfg);

        // Shot 1 with 25 ms CAM_WAIT:
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire1 = 0u;
        CHECK(trigger_cam_ready_and_open_gate_ex(&heavy, WAVE_HEALTHY, 25000u, 0u, &t_fire1));
        sim_advance_us(strobe_profile_duration_us(&heavy) + STROBE_LIVE_POST_US + 10u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();
        CHECK(shot_last_ref()->end == SHOT_END_FIRED);

        // Shots 2..5 prompt, spaced 200 ms apart:
        for (int k = 1; k < 5; k++) {
            sim_advance_us(200000u);
            CHECK(arm_live_and_settle());
            inject_ball_pass(20.0f);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            uint64_t tf = 0u;
            CHECK(trigger_cam_ready_and_open_gate(&heavy, WAVE_HEALTHY, &tf));
            sim_advance_us(strobe_profile_duration_us(&heavy) + STROBE_LIVE_POST_US + 10u);
            g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
            pitrac_service(); pitrac_service();
            CHECK(shot_last_ref()->end == SHOT_END_FIRED);
        }

        // Advance to t_fire1 + 9,435 ms (+550 ms settle -> t_fire1 + 9,985 ms,
        // which is arm1 + 10,010 ms > 10,000 ms after arm1, yet STILL inside
        // 10,000 ms of t_fire1!): 6th shot (32.4 mC > 30 mC) MUST refuse!
        const uint64_t target6 = t_fire1 + 9435000u;
        if (target6 > g_now_us) sim_advance_us(target6 - g_now_us);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        for (int w = 0; w < 60 && shot_state() == SHOT_ANALYSING; w++) {
            sim_advance_us(10u);
            pitrac_service();
        }
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(shot_last_ref()->end == SHOT_END_REFUSED);
        CHECK(shot_last_ref()->strobe.refusal == STROBE_REFUSE_BUDGET);
    }
    return true;
}

// ===========================================================================
// Test 12 (F6): RING_WAIT checks 5,000 us deadline BEFORE accepting readiness
//               so late recovery at 5,310 us is REFUSED with zero fire!
// ===========================================================================
static bool wp5_f6_late_ring_recovery_refused(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());

    g_stall_burst_ring = true;
    inject_ball_pass(42.0f);
    pitrac_service();
    CHECK(shot_state() == SHOT_ANALYSING);

    // Ring stays at 0 samples through 5,100 us!
    sim_advance_us(5100u);
    // Then un-stalls and writes 105 samples by 5,310 us BEFORE the next poll!
    g_stall_burst_ring = false;
    sim_advance_us(210u);
    CHECK(adc_ring_written() >= STROBE_LIVE_RING_READY_SAMPLES);

    // Next poll MUST STILL refuse because deadline (5,000 us) already expired!
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(adc_engine_mode() == ADC_MODE_IDLE);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_NO_ADC);
    strobe_info_t si; strobe_info(&si);
    CHECK(si.live_exit == STROBE_LIVE_EXIT_READBACK);
    return true;
}

// ===========================================================================
// Test 13 (F7): Time-matched pulse peak_ma slot assignment (missing pulse 0 ->
//               [0, ~8900, 65535, 65535]) AND pre-edge abort clears LINK_SHOT_F_LIVE!
// ===========================================================================
static bool wp5_f7_missing_pulse0_slot_and_pre_edge_abort(void) {
    // (a) Missing pulse 0 on 4-pulse putter burst: pulse 0 = 0 mA, pulse 1 = ~8900 mA,
    //     unwatched pulses 2..3 = 0xFFFF (never shifted into slot 0!).
    {
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_MISSING_PULSE0, &t_fire));

        // Poll at 30,250 us after the 28 ms freeze: pulse 0 had 0 mA, pulse 1 had ~8.9 A.
        g_irq[0][0] = true; // Phase A finished -> IRQ0!
        sim_advance_us(30250u);
        pitrac_service();
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);

        // Launch Phase B cleanly inside strict 30 us window and complete
        const uint64_t tail_us = t_fire + 35004u - 3u;
        sim_advance_serviced_us((tail_us + 5u) - g_now_us);
        pitrac_service();
        CHECK(g_sm[0][0].enabled);
        sim_advance_serviced_us(120000u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();

        const shot_result_t *res = shot_last_ref();
        CHECK(res != NULL && res->end == SHOT_END_FIRED && res->strobe.live_fired);
        CHECK(res->pulse_peak_ma[0] == 0u);
        CHECK(res->pulse_peak_ma[1] >= 8500u && res->pulse_peak_ma[1] <= 9300u);
        for (uint32_t i = 2u; i < putter.count; i++) {
            CHECK(res->pulse_peak_ma[i] == LINK_SHOT_PEAK_UNWATCHED);
        }
    }

    // (b) Safe-off between PIO WAIT exit and first rising edge (pc == s_offset + 1,
    //     dt == 1 us): gate opened, zero pulse emitted -> LINK_SHOT_F_LIVE MUST be 0!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        inject_ball_pass(42.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        // Move PIO0 PC just past WAIT to first pre-edge instruction (s_offset + 1),
        // then drop Pi sense BEFORE the first rising edge!
        strobe_info_t si; strobe_info(&si);
        g_sm[0][0].pc = si.pio_offset + 1u;
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();

        const shot_result_t *res = shot_last_ref();
        CHECK(res != NULL && res->end == SHOT_END_ABORTED);
        CHECK(!res->strobe.live_fired);

        uint8_t rsp[LINK_MAX_PAYLOAD];
        size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
        CHECK(n >= LINK_SHOT_HEADER_BYTES);
        CHECK((rsp[9] & LINK_SHOT_F_LIVE) == 0u);
    }
    return true;
}

// ===========================================================================
// Test 14 (V148-F1): Phase A gate-open & IRQ0 completion REQUIRED before OK,
//                    LIVE=1, or Phase B launch (both full 2-pulse & split 4-pulse)
// ===========================================================================
static bool wp5_v148_f1_phase_a_gate_and_irq_required(void) {
    // (a) Full 2-pulse profile: camera READY/END queued, strobe PC stays at WAIT,
    //     IRQ0 == 0, ADC flat -> MUST abort cleanly with LIVE=0, live_fired=0!
    {
        strobe_profile_t two;
        memset(&two, 0, sizeof two);
        two.count = 2u;
        two.t_rise_us[0] = 0u;    two.width_us[0] = 20u; two.gap_us[0] = 500u;
        two.t_rise_us[1] = 520u;  two.width_us[1] = 20u; two.gap_us[1] = 0u;
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = two;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        const cam_run_t *cr = camera_last();
        cam_rx_push(cr->plan.d);
        cam_rx_push(CAM_WORD_END);
        // Leave strobe PC on s_gate_offset (WAIT) and g_irq[0][0] == false!
        sim_advance_us(1000u);
        pitrac_service();
        pitrac_service();
        pitrac_service();

        const shot_result_t *res = shot_last_ref();
        CHECK(res != NULL && res->end != SHOT_END_FIRED);
        CHECK(res->gate == STROBE_GATE_CLOSED);
        CHECK(!res->strobe.live_fired);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        uint8_t rsp[LINK_MAX_PAYLOAD];
        size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
        CHECK(n >= LINK_SHOT_HEADER_BYTES && (rsp[9] & LINK_SHOT_F_LIVE) == 0u);
    }

    // (b) Split 4-pulse putter profile: camera READY queued (no END yet), strobe PC
    //     stays on WAIT, IRQ0 == 0, ADC flat through the 28 ms freeze -> MUST abort cleanly
    //     with LIVE=0 and ZERO Phase B TX words pushed / B enabled == 0!
    {
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        g_pio0_tx_puts = 0u; // reset counter AFTER Phase A load!
        const cam_run_t *cr = camera_last();
        cam_rx_push(cr->plan.d); // camera READY only; strobe NEVER leaves WAIT!
        pitrac_service();
        sim_advance_us(30300u);
        pitrac_service();
        pitrac_service();

        CHECK(g_pio0_tx_puts == 0u); // ZERO Phase B TX words!
        CHECK(!g_sm[0][0].enabled);  // Phase B NEVER enabled!
        const shot_result_t *res = shot_last_ref();
        CHECK(res != NULL && res->end != SHOT_END_FIRED);
        CHECK(res->gate == STROBE_GATE_CLOSED && !res->strobe.live_fired);
        uint8_t rsp[LINK_MAX_PAYLOAD];
        size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
        CHECK(n >= LINK_SHOT_HEADER_BYTES && (rsp[9] & LINK_SHOT_F_LIVE) == 0u);
    }
    return true;
}

// ===========================================================================
// Test 15 (V148-F2): Strict upper launch deadline & camera-END interlock at
//                    Phase B enable (both before and inside TAIL_WAIT)
// ===========================================================================
static bool wp5_v148_f2_tail_late_and_cam_end_interlock(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Healthy Phase A freezes at +28,000 us, camera END arrives and Core 0
    //     resumes late at +40,250 us -> MUST abort with B enabled == 0, ZERO
    //     Phase B TX words, and tail_cut == CAM_DONE!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_pio0_tx_puts = 0u;
        cam_rx_push(CAM_WORD_END);
        sim_advance_us(40250u); // +40,250 us (5 ms past Phase B start, camera END queued!)
        pitrac_service();
        pitrac_service();

        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.tail_cut_reason == STROBE_TAIL_CUT_CAM_DONE);
        CHECK(strobe_tail_cut_reason() == STROBE_TAIL_CUT_CAM_DONE);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (b) Late resume at +35,100 us (> max launch deadline +35,028 us) even
    //     WITHOUT camera END queued -> MUST abort with B enabled == 0, tx == 0,
    //     tail_cut == LATE!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_pio0_tx_puts = 0u;
        // Advance past freeze (+28,000 us), keep ring healthy, then stall past +35,028 us
        // BEFORE gated_live_analyse() runs:
        sim_advance_us(30250u);
        CHECK(s_idle_handoff_active);
        (void)adc_ring_supply_health();
        sim_advance_us(2400u);
        (void)adc_ring_supply_health();
        sim_advance_us((t_fire + 35100u) - g_now_us);
        (void)adc_ring_supply_health();
        pitrac_service();
        pitrac_service();

        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.tail_cut_reason == STROBE_TAIL_CUT_LATE);
        CHECK(strobe_tail_cut_reason() == STROBE_TAIL_CUT_LATE);
        CHECK(shot_last_ref()->strobe.pin_low_after && !shot_last_ref()->strobe.irq_seen);
        CHECK(shot_last_ref()->strobe.observed_us >= 35100u);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (c) On-time before max launch (+30,250 us), BUT camera END already
    //     arrived early -> MUST STILL refuse Phase B with B enabled == 0, tx == 0!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_pio0_tx_puts = 0u;
        sim_advance_us(30250u);
        cam_rx_push(CAM_WORD_END);
        pitrac_service();
        pitrac_service();

        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.tail_cut_reason == STROBE_TAIL_CUT_CAM_DONE);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }
    return true;
}

// ===========================================================================
// Test 16 (V148-F3): 37 ms foreground stall BEFORE the VERY FIRST step_cam_wait()
//                    FIRE observation with a 12 A pulse at +5 ms -> pre-armed
//                    SRAM hardware stop preserves record & latches OVERCURRENT!
// ===========================================================================
static bool wp5_v148_f3_pre_observation_37ms_stall_preserves_oc(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    // Early camera FIRE happens in hardware, 12 A overcurrent at +5 ms, AND Core 0
    // stalls 37 ms BEFORE its VERY FIRST step_cam_wait() poll!
    const cam_run_t *cr = camera_last();
    const uint32_t fire_us = (uint32_t)cam_cycles_to_us(cam_fire_early_cycles(&cr->plan), cr->plan.sys_hz);
    const uint64_t t_fire  = cr->t_start_us + (uint64_t)fire_us;
    cam_rx_push(cr->plan.d);
    g_wave_prof    = putter;
    g_wave_fault   = WAVE_OVERCURRENT_12A;
    g_wave_fire_us = t_fire;
    g_wave_active  = true;
    g_sm[0][0].pc  = strobe_info_pc_past_gate();
    g_irq[0][1]    = true; // hardware sticky emission flag on first rising edge
    g_pio0_tx_puts = 0u;

    // 37 ms stall BEFORE first foreground step_cam_wait() poll!
    sim_advance_us(37000u);
    // Pre-armed SRAM hardware stop alarm ALREADY halted ADC before 32.768 ms ring wrap!
    CHECK(adc_ring_burst_stopped(NULL));

    // Foreground finally wakes up: MUST preserve 12 A overcurrent & latch OVERCURRENT (NOT NO_DATA)!
    pitrac_service();
    pitrac_service();
    pitrac_service();

    CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
    CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(adc_engine_mode() == ADC_MODE_IDLE);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    return true;
}

// ===========================================================================
// Test 17 (V148-F4): Conservative pacing & 10 s rolling charge-ledger extension
//                    on aborted / safe-off exits BEFORE foreground observation
// ===========================================================================
static bool wp5_v148_f4_aborted_pacing_and_budget_conservatively_extended(void) {
    // (a) 10 ms delayed FIRE -> strobe_safe_off() after first edge BEFORE step_cam_wait()
    //     consumes camera word -> gate decay + re-arm -> second live pulse MUST NOT
    //     fire < 100,000 us after first FIRE!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(62u));
        strobe_profile_t one;
        memset(&one, 0, sizeof one);
        one.count = 1u; one.width_us[0] = 20u;
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = one;
        cfg.cam_timeout_us = 25000u;
        shot_set_cfg(&cfg);

        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        // Hardware fires at +10 ms, moves strictly past SET, then strobe_safe_off()
        // runs BEFORE step_cam_wait() ever polls!
        const cam_run_t *cr = camera_last();
        const uint64_t t_fire1 = cr->t_start_us + 10000u;
        sim_advance_us(10050u);
        g_sm[0][0].pc = strobe_info_pc_past_gate();
        g_irq[0][1]   = true;
        strobe_safe_off();
        pitrac_service(); pitrac_service();

        // Wait gate decay (25 ms), re-arm live session, prove gate 31? Wait: even
        // trying a blocking pulse at t_fire1 + 90,000 us (< 100 ms after t_fire1,
        // even though > 100 ms after arm1!) MUST refuse with STROBE_REFUSE_INTERVAL!
        sim_advance_us(25000u);
        CHECK(strobe_live_arm() == STROBE_OK);
        CHECK(strobe_gate_set(31u) == STROBE_OK);
        const uint64_t try_at = t_fire1 + 90000u;
        if (try_at > g_now_us) sim_advance_us(try_at - g_now_us);
        g_auto_tick_burst_ring = true;
        g_staircase_auto_irq0  = true;
        strobe_burst_t b = { 20u, 0u, 1u };
        strobe_result_t sr = strobe_run(&b, (uint32_t)STROBE_SW_MAX_US);
        g_auto_tick_burst_ring = false;
        g_staircase_auto_irq0  = false;
        CHECK(sr.outcome == STROBE_RUN_REFUSED && sr.refusal == STROBE_REFUSE_INTERVAL);
    }

    // (b) Six 5.4 mC profiles with first safe-off AFTER IRQ0 before foreground
    //     observation -> sixth at t_fire1 + 9,990 ms (> 10,000 ms after arm1!)
    //     MUST be refused by the 30 mC / 10 s rolling charge budget!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(62u));
        strobe_profile_t heavy;
        memset(&heavy, 0, sizeof heavy);
        heavy.count = 6u;
        for (uint32_t i = 0u; i < 6u; i++) {
            heavy.t_rise_us[i] = i * 600u;
            heavy.width_us[i]  = 100u;
            heavy.gap_us[i]    = (i + 1u < 6u) ? 500u : 0u;
        }
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = heavy;
        cfg.cam_timeout_us = 25000u;
        shot_set_cfg(&cfg);

        // Shot 1: fires at +15 ms, finishes IRQ0 at +18.1 ms, safe-off BEFORE poll!
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        const uint64_t t_arm1  = g_now_us;
        sim_advance_us(18200u);
        g_sm[0][0].pc = strobe_info_pc_past_gate();
        g_irq[0][0]   = true;
        strobe_safe_off();
        pitrac_service(); pitrac_service();

        // Re-arm live session & prove gate 62 after 200 ms:
        sim_advance_us(200000u);
        CHECK(arm_and_prove_live_gate(62u));

        // Shots 2..5 normal completion:
        for (int k = 1; k < 5; k++) {
            sim_advance_us(200000u);
            CHECK(arm_live_and_settle());
            inject_ball_pass(20.0f);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            uint64_t tf = 0u;
            CHECK(trigger_cam_ready_and_open_gate(&heavy, WAVE_HEALTHY, &tf));
            sim_advance_us(strobe_profile_duration_us(&heavy) + STROBE_LIVE_POST_US + 10u);
            g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
            pitrac_service(); pitrac_service();
            CHECK(shot_last_ref()->end == SHOT_END_FIRED);
        }

        // Attempt 6th 5.4 mC shot at t_arm1 + 10,008 ms (> 10 s after t_arm1,
        // yet STILL < 10 s after t_fire1 + burst1!): MUST refuse BUDGET!
        const uint64_t target6 = t_arm1 + 9448000u; // +550 ms settle + ~10 ms pass -> t_arm1 + 10,008 ms (< t_fire1 + 10 s!)
        if (target6 > g_now_us) sim_advance_us(target6 - g_now_us);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        for (int w = 0; w < 60 && shot_state() == SHOT_ANALYSING; w++) {
            sim_advance_us(10u);
            pitrac_service();
        }
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(shot_last_ref()->end == SHOT_END_REFUSED);
        CHECK(shot_last_ref()->strobe.refusal == STROBE_REFUSE_BUDGET);
    }
    return true;
}

// ===========================================================================
// Test 18 (V148-F5): Strict post-SET emission witness on BOTH sides of
//                    `set pins, 1` (s_offset + 3 vs s_offset + 4)
// ===========================================================================
static bool wp5_v148_f5_strict_post_set_witness(void) {
    // (a) Abort AT `s_offset + 3` (pending `set pins, 1`, NOT yet executed!) ->
    //     live_fired == 0, wire LINK_SHOT_F_LIVE == 0!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        inject_ball_pass(42.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_info_t si; strobe_info(&si);
        g_sm[0][0].pc = si.pio_offset + 3u; // AT pending `set pins, 1`!
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();

        const shot_result_t *res = shot_last_ref();
        CHECK(res != NULL && res->end == SHOT_END_ABORTED && !res->strobe.live_fired);
        uint8_t rsp[LINK_MAX_PAYLOAD];
        size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
        CHECK(n >= LINK_SHOT_HEADER_BYTES && (rsp[9] & LINK_SHOT_F_LIVE) == 0u);
    }

    // (b) Abort AT `s_offset + 4` (strictly PAST `set pins, 1`!) ->
    //     live_fired == 1, wire LINK_SHOT_F_LIVE == 1!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        inject_ball_pass(42.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_info_t si; strobe_info(&si);
        g_sm[0][0].pc = si.pio_offset + 4u; // strictly PAST `irq nowait 1 side 1`!
        g_irq[0][1]   = true;               // hardware-latched IRQ1 set at exact rising edge!
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();

        const shot_result_t *res = shot_last_ref();
        CHECK(res != NULL && res->end == SHOT_END_ABORTED && res->strobe.live_fired);
        uint8_t rsp[LINK_MAX_PAYLOAD];
        size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
        CHECK(n >= LINK_SHOT_HEADER_BYTES && (rsp[9] & LINK_SHOT_F_LIVE) == LINK_SHOT_F_LIVE);
    }
    return true;
}

// ===========================================================================
// Test 19 (V148-F6): Zero blocking waits in shot_step() AND continuous
//                    ADC_MODE_BURST / +5V_IN blackout strictly <= 32,000 us
// ===========================================================================
static bool wp5_v148_f6_nonblocking_shot_step_and_32ms_burst_cap(void) {
    // Slow 4.2 m/s ball (LUT bin 4, nominal 268 mm train):
    // verifies ZERO blocking wait calls (busy_wait_us / sleep_ms) throughout the
    // ENTIRE shot lifecycle AND continuous ADC_MODE_BURST duration <= 32,000 us!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));

    strobe_pattern_cfg_t pcfg;
    strobe_pattern_result_t pres;
    strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
    pcfg.hand = STROBE_HAND_RH;
    CHECK(strobe_build_pattern(&pcfg, 4.2f, &pres) == STROBE_PLAN_OK && !pres.used_fallback);

    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_LUT;
    shot_set_cfg(&cfg);

    g_blocking_wait_calls = 0u;
    CHECK(arm_live_and_settle());
    CHECK(g_blocking_wait_calls == 0u);

    inject_ball_pass(4.2f);
    uint64_t burst_enter_us = 0u;
    uint64_t burst_max_span_us = 0u;
    bool in_burst = false;

    for (int i = 0; i < 2000 && shot_state() != SHOT_CAM_WAIT; i++) {
        sim_advance_us(20u);
        pitrac_service();
        if (adc_engine_mode() == ADC_MODE_BURST && !in_burst) {
            in_burst = true;
            burst_enter_us = g_now_us;
        }
        if (!in_burst && shot_state() == SHOT_ANALYSING) {
            float v5 = 0.0f;
            CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH); // +5V_IN stays FRESH during slow-ball dwell!
        }
    }
    CHECK(shot_state() == SHOT_CAM_WAIT && in_burst);
    CHECK(g_blocking_wait_calls == 0u);

    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
    CHECK(g_blocking_wait_calls == 0u);

    // Advance until ADC returns to IDLE (must happen <= 32,000 us after burst_enter_us!)
    g_irq[0][0] = true;
    for (int i = 0; i < 200 && adc_engine_mode() == ADC_MODE_BURST; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
    burst_max_span_us = g_now_us - burst_enter_us;
    CHECK(burst_max_span_us <= STROBE_LIVE_BURST_MAX_US);
    CHECK(g_blocking_wait_calls == 0u);

    // Direct 32 ms BURST cap refusal test: requesting gate_window_us = 10,000 us
    // with a 28,000 us watched profile (38 ms > 32 ms!) MUST refuse BEFORE emission!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);
        strobe_result_t r;
        CHECK(strobe_live_burst_begin(&r));
        sim_advance_us(250u);
        CHECK(strobe_live_ring_poll(&r) == STROBE_RING_WAIT); // requests SRAM en-snap alarm
        sim_advance_us(5u);
        CHECK(strobe_live_ring_poll(&r) == STROBE_RING_READY);
        CHECK(!strobe_gated_arm_profile_live(&putter, 10000u, &r));
        CHECK(r.outcome == STROBE_RUN_REFUSED && r.refusal == STROBE_REFUSE_ADC);
        CHECK(adc_engine_mode() == ADC_MODE_IDLE && !g_sm[0][0].enabled);
    }
    return true;
}

// ===========================================================================
// Test 20 (V148-F7): Monitored ch5 baseline stability in SHOT_SETTLING
//                    (exponential tau=0.653s transient stays SETTLING past
//                     50 ms until flat; never-settling baseline times out)
// ===========================================================================
static uint64_t g_transient_t0_us = 0u;
static uint16_t exp_transient_ch5(uint64_t t_us) {
    double dt_s = (t_us > g_transient_t0_us) ? ((double)(t_us - g_transient_t0_us) / 1e6) : 0.0;
    double v = 100.0 + 2000.0 * exp(-dt_s / 0.653);
    if (v > 4095.0) v = 4095.0;
    return (uint16_t)llround(v);
}
static uint16_t oscillating_ch5(uint64_t t_us) {
    // 200-code square oscillation every 20 ms -> never settles!
    return ((t_us / 20000u) & 1u) ? 400u : 200u;
}

static bool wp5_v148_f7_monitored_baseline_settling(void) {
    // (a) Exponential tau = 0.653 s optical step transient: MUST NOT arm at 50 ms
    //     or 200 ms; transitions to SHOT_ARMED ONLY after baseline flattens!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_transient_t0_us = g_now_us;
        g_armed_ch5_fn    = exp_transient_ch5;

        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);

        // Advance to 1.5 s (well past old premature ~0.75 s exit!): STILL slewing -> MUST stay SETTLING!
        for (int i = 0; i < 150; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING);
        CHECK(g_hpf_mode == HPF_TRACK && !detect_armed() && !gpio_get_out_level(PIN_SYSTEM_READY));

        // Continue advancing until the tau=0.653 s transient flattens (<= 6 codes/100 ms,
        // 300 ms span <= 12 codes, ~3.1 s): MUST then transition cleanly to SHOT_ARMED!
        for (int i = 0; i < 300 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
        CHECK(g_hpf_mode == HPF_TRACK && !detect_armed() && gpio_get_out_level(PIN_SYSTEM_READY));
    }

    // (b) Never-settling oscillating ch5 baseline: stays SHOT_SETTLING past old
    //     5.0 s cap and cleanly times out at SHOT_LIVE_SETTLE_MAX_US (10.0 s)!
    _Static_assert(SHOT_LIVE_SETTLE_MAX_US == 10000000u,
                   "v1.70: live settle hard cap must be 10.0 s");
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_armed_ch5_fn = oscillating_ch5;
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);

        // Must remain SETTLING well past old 5.0 s cap (at 5.5 s)!
        for (int i = 0; i < 550; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING && shot_armed_live() && beam_enabled());
        CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));

        for (int i = 0; i < 470 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_IDLE && !shot_armed_live());
        CHECK(!beam_enabled() && !detect_armed() && !gpio_get_out_level(PIN_SYSTEM_READY));
        CHECK(adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(shot_last_disarm()->reason == SHOT_DISARM_SETTLE_TIMEOUT);
        CHECK(shot_last_disarm()->elapsed_ms >= 9990u && shot_last_disarm()->elapsed_ms <= 10100u);
    }

    // (c) Quiet arriving between 5.0 s and 10.0 s (6.2 s noisy -> flat): settles cleanly!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        const uint64_t t_arm = g_now_us;
        g_armed_ch5_fn = oscillating_ch5;
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);

        for (int i = 0; i < 620; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING && !gpio_get_out_level(PIN_SYSTEM_READY));

        // Golfer finishes addressing the ball: ch5 goes quiet at 6.2 s -> settles ~6.55 s!
        g_armed_ch5_fn  = NULL;
        g_idle_ch5_code = 100u;
        for (int i = 0; i < 100 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        const uint64_t settle_ms = (g_now_us - t_arm) / 1000u;
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
        CHECK(gpio_get_out_level(PIN_SYSTEM_READY) && shot_last_disarm()->reason == SHOT_DISARM_NONE);
        CHECK(settle_ms >= 6450u && settle_ms <= 6750u);
    }

    // (d) Paired-guard boundary right before 10.0 s: noisy until 9.3 s, then quiet ->
    //     completes 300 ms flat window at ~9.65 s (< 10.0 s cap) and enters SHOT_ARMED!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        const uint64_t t_arm = g_now_us;
        g_armed_ch5_fn = oscillating_ch5;
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);

        for (int i = 0; i < 930; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING);

        g_armed_ch5_fn  = NULL;
        g_idle_ch5_code = 100u;
        for (int i = 0; i < 70 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        const uint64_t settle_ms = (g_now_us - t_arm) / 1000u;
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
        CHECK(gpio_get_out_level(PIN_SYSTEM_READY) && settle_ms >= 9550u && settle_ms < 10000u);
    }
    return true;
}

// ===========================================================================
// Test 21 (V149-F1): Zero unsampled POST credit & launch-time budget check!
//   (a) Short capture ending at FIRE + 27,895 us on 28 ms putter with 13.8 A
//       excursion at +27,950..27,980 us -> MUST NOT judge OK or enable Phase B!
//   (b) 37 ms pre-camera-launch pause -> strobe_gated_budget_ok_at_launch()
//       MUST return false so camera NEVER starts after hard stop expired!
// ===========================================================================
static bool wp5_v149_f1_short_capture_and_pre_cam_pause_refused(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Pause 150 us past gate window before FIRE so hard stop lands at
    //     FIRE + 27,895 us (< 28,000 us) while a 13.8 A excursion happens at
    //     +27,950..27,980 us: MUST refuse (NO Phase B)!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        strobe_result_t r;
        CHECK(strobe_live_burst_begin(&r));
        sim_advance_us(250u);
        CHECK(strobe_live_ring_poll(&r) == STROBE_RING_WAIT);
        sim_advance_us(5u);
        CHECK(strobe_live_ring_poll(&r) == STROBE_RING_READY);
        // Arm with tight 3,200 us gate window (total = 255 + 3200 + 28000 = 31455 <= 31500 hard stop)
        CHECK(strobe_gated_arm_profile_live(&putter, 3200u, &r));

        // Simulate late camera FIRE at +3,350 us -> hard stop at 31,500 us is only
        // FIRE + 27,895 us (< 28,000 us required watch_end_us)!
        sim_advance_us(3350u);
        const uint64_t t_fire = g_now_us;
        g_wave_prof    = putter;
        g_wave_fault   = WAVE_EXCURSION_27950_13A8;
        g_wave_fire_us = t_fire;
        g_wave_active  = true;
        g_sm[0][0].pc  = strobe_info_pc_past_gate();
        g_irq[0][1]    = true;
        g_irq[0][0]    = true;
        g_pio0_tx_puts = 0u;

        CHECK(strobe_gated_note_fire(t_fire));
        sim_advance_us(STROBE_LIVE_WATCH_MAX_US + 200u);
        strobe_result_t sr;
        strobe_gated_t st = strobe_gated_poll(&sr);
        CHECK(st == STROBE_GATED_FINISHED);
        CHECK(sr.outcome == STROBE_RUN_READBACK_LOST && sr.live_fired); // W1-6: fired, short 27,895 us readback unusable
        CHECK(strstr(strobe_run_text(sr.outcome), "NOT FIRED") == NULL);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled); // ZERO Phase B!
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (b) 37 ms pause after strobe arm, BEFORE camera launch -> launch budget check
    //     MUST return false (hard stop already fired!) so camera NEVER starts!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        strobe_result_t r;
        CHECK(strobe_live_burst_begin(&r));
        sim_advance_us(250u);
        CHECK(strobe_live_ring_poll(&r) == STROBE_RING_WAIT);
        sim_advance_us(5u);
        CHECK(strobe_live_ring_poll(&r) == STROBE_RING_READY);
        CHECK(strobe_gated_arm_profile_live(&putter, 1000u, &r));
        CHECK(strobe_gated_budget_ok_at_launch(1000u));

        // 37 ms pause before camera_start_for_deadline():
        sim_advance_us(37000u);
        CHECK(!strobe_gated_budget_ok_at_launch(1000u));
        CHECK(strobe_gated_cancel(&r) == STROBE_GATE_CLOSED);
        CHECK(!g_sm[0][0].enabled);
    }
    return true;
}

// ===========================================================================
// Test 22 (V149-F2): Atomic generation-checked burst-stop retargeting preserves
//                    completed stop witness even if hard-stop IRQ fires during cancel!
// ===========================================================================
static bool wp5_v149_f2_atomic_retarget_preserves_concurrent_stop(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    const cam_run_t *cr = camera_last();
    const uint32_t fire_us = (uint32_t)cam_cycles_to_us(cam_fire_early_cycles(&cr->plan), cr->plan.sys_hz);
    const uint64_t t_fire  = cr->t_start_us + (uint64_t)fire_us;
    cam_rx_push(cr->plan.d);
    g_wave_prof    = putter;
    g_wave_fault   = WAVE_OVERCURRENT_12A;
    g_wave_fire_us = t_fire;
    g_wave_active  = true;
    g_sm[0][0].pc  = strobe_info_pc_past_gate();
    g_irq[0][1]    = true;

    // Advance past pulse 1 (+5 ms, 12 A) to +20 ms, then arm our F2 fault-injection
    // hook so the pending hard-stop IRQ fires RIGHT INSIDE cancel_alarm() during retarget!
    sim_advance_us(20000u);
    g_fire_alarm_during_cancel = true;
    pitrac_service(); // step_cam_wait() -> strobe_gated_note_fire() -> adc_ring_retarget_burst_stop()!
    pitrac_service();
    pitrac_service();

    // Completed SRAM stop witness MUST be preserved -> latches FAULT_STROBE_OVERCURRENT (NOT NO_DATA)!
    CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
    CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    return true;
}

// ===========================================================================
// Test 23 (V149-F3): SRAM hardware handoff resumes +5V_IN ch1 sampling into
//                    s_idle_ring[] <= 32,000 us EVEN ACROSS a 37 ms stall!
// ===========================================================================
static bool wp5_v149_f3_hw_idle_handoff_resumes_5vin_during_37ms_stall(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    const cam_run_t *cr = camera_last();
    const uint32_t fire_us = (uint32_t)cam_cycles_to_us(cam_fire_early_cycles(&cr->plan), cr->plan.sys_hz);
    const uint64_t t_fire  = cr->t_start_us + (uint64_t)fire_us;
    cam_rx_push(cr->plan.d);
    g_wave_prof    = putter;
    g_wave_fault   = WAVE_OVERCURRENT_12A;
    g_wave_fire_us = t_fire;
    g_wave_active  = true;
    g_sm[0][0].pc  = strobe_info_pc_past_gate();
    g_irq[0][1]    = true;

    // 37 ms foreground stall WITHOUT calling pitrac_service()!
    sim_advance_us(37000u);

    // BEFORE foreground wakes up (37,200+ us after BURST start):
    //   1. Hardware stop alarm already fired at <= 32,000 us!
    //   2. ADC_MODE_IDLE ALREADY resumed in hardware via s_idle_ring[]!
    //   3. adc_5vin_read() ALREADY returns ADC_5VIN_FRESH (NOT NOT_SAMPLED)!
    CHECK(adc_ring_burst_stopped(NULL));
    CHECK(s_idle_handoff_active && adc_engine_mode() == ADC_MODE_IDLE);
    observe_primed_ring_5vin();
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);

    // Now foreground wakes up: frozen s_ring[16384] is STILL 100% intact -> OVERCURRENT!
    pitrac_service();
    pitrac_service();
    pitrac_service();
    CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    return true;
}

// ===========================================================================
// Test 24 (V149-F4): Permanently stuck ADC_CS_READY == 0 and permanently busy
//                    DMA reach safe terminal state without hanging (0 blocking waits!)
// ===========================================================================
static bool wp5_v149_f4_stuck_ready_and_busy_dma_never_hang(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));

    // Inject permanently stuck ADC_CS_READY == 0 AND permanently busy DMA stop!
    g_adc_ready_stuck_low = true;
    g_fail_ring_dma_stop  = true;
    mock_adc.cs &= ~ADC_CS_READY_BITS;

    g_blocking_wait_calls = 0u;
    adc_ring_nb_stop_begin();
    adc_nb_stop_t st = ADC_NB_STOP_WAIT;
    for (int i = 0; i < 40 && st == ADC_NB_STOP_WAIT; i++) {
        sim_advance_us(10u);
        st = adc_ring_nb_stop_poll();
    }
    // MUST reach safe terminal ADC_NB_STOP_FAIL with s_ring_dma_unsafe set,
    // ADC_FREEZE_NOT_READY + ADC_FREEZE_STOP_FAILED recorded, and ZERO blocking waits!
    CHECK(st == ADC_NB_STOP_FAIL);
    CHECK(s_ring_dma_unsafe);
    CHECK((adc_ring_freeze_flags() & ADC_FREEZE_NOT_READY) != 0u);
    CHECK((adc_ring_freeze_flags() & ADC_FREEZE_STOP_FAILED) != 0u);
    CHECK(g_blocking_wait_calls == 0u);
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
    return true;
}

// ===========================================================================
// Test 25 (V149-F5): Cancel mid-IDLE->BURST non-blocking stop restores actually
//                    running START_MANY == 1 IDLE with fresh +5V_IN (NO stranded ring!)
// ===========================================================================
static bool wp5_v149_f5_cancel_mid_idle_to_burst_stop_restores_5vin(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));

    // Force IDLE->BURST non-blocking DMA stop to need 2 polls to complete!
    g_delay_dma_stop_polls = 2u;
    strobe_result_t r;
    CHECK(strobe_live_burst_begin(&r));
    // Right now: pending stop is active, START_MANY == 0, s_mode STILL == ADC_MODE_IDLE!
    CHECK(adc_ring_nb_stop_pending());
    CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) == 0u);

    // Drop Pi sense RIGHT AT THIS TRANSITIONAL BOUNDARY!
    g_pin[PIN_PI_3V3_SENSE].in = false;
    for (int i = 0; i < 10; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }

    // Unified cancel/finish path MUST have completed the pending stop AND
    // restarted an actually converting ADC_MODE_IDLE (START_MANY == 1)!
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(!adc_ring_nb_stop_pending());
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
    CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    // Advance > 600 ms servicing unchanged power_fsm.c -> NO spurious FAULT_SUPPLY_UNREADABLE!
    for (int i = 0; i < 15; i++) {
        sim_advance_us(50000u);
        pitrac_service();
    }
    CHECK(fault_current() == FAULT_NONE);
    return true;
}

// ===========================================================================
// Test 26 (V149-F6): Real-time camera END hardware interlock at Phase B enable
//                    AND immediate cut during GATED_LIVE_TAIL_RUN!
// ===========================================================================
static bool wp5_v149_f6_realtime_cam_end_at_phase_b_and_tail_run_cut(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Early END queued directly in CAM RX FIFO right before early Phase B
    //     launch WITHOUT any intervening camera_poll() -> MUST abort (B enabled=0, tx=0)!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_pio0_tx_puts = 0u;
        sim_advance_us(30250u);

        // Push END directly into CAM RX FIFO right before strobe_gated_poll()
        // runs gated_live_analyse() (WITHOUT camera_poll() first!):
        cam_rx_push(CAM_WORD_END);
        strobe_result_t sr;
        CHECK(strobe_gated_poll(&sr) == STROBE_GATED_FINISHED);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(sr.tail_cut_reason == STROBE_TAIL_CUT_CAM_DONE);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (b) Early Phase B launches cleanly into pre_wait (GATED_LIVE_TAIL_RUN),
    //     THEN camera END arrives early while Phase B IRQ0 is still 0 -> MUST
    //     immediately cut SM0 via PIO1_IRQ_0!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service(); // launches Phase B immediately into strobe_tail pre_wait!
        CHECK(g_sm[0][0].enabled && shot_state() == SHOT_FIRING);

        // Deliver early camera END while Phase B tail is STILL running (IRQ0 == 0)!
        cam_rx_push(CAM_WORD_END);
        sim_advance_us(100u);
        pitrac_service();
        pitrac_service();
        CHECK(!g_sm[0][0].enabled); // IMMEDIATELY CUT!
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.tail_cut_reason == STROBE_TAIL_CUT_IRQ_END);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }
    return true;
}

// ===========================================================================
// Test 27 (V150-F1): 37 ms pause RIGHT AFTER the outer precheck, immediately
//                    before camera_start_for_deadline() -> final pre-enable gate
//                    INSIDE the IRQ-masked bracket MUST veto SM enable (0 camera
//                    enables, 0 FIRE, 0 rising edges, LIVE=0, SM disabled)!
// ===========================================================================
static bool wp5_v150_f1_pre_enable_irq_bracket_veto(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());

    inject_ball_pass(20.0f);
    pitrac_service(); // SHOT_TRIGGERED -> SHOT_ANALYSING (enters BURST with <= 31.5 ms hard stop)
    CHECK(shot_state() == SHOT_ANALYSING);

    // Wait for BURST ring baseline + start-snap to be ready, then inject a 37 ms
    // pause inside clock_get_hz(clk_sys) RIGHT AFTER the outer precheck in shot.c
    // and RIGHT BEFORE camera_start_for_deadline()!
    sim_advance_us(220u);
    pitrac_service(); // requests en_snap
    sim_advance_us(5u); // delivers en_snap
    g_cam_sm_enable_count = 0u;
    g_pause_on_clk_hz_us  = 37000u;
    pitrac_service(); // outer precheck passes -> clock_get_hz pauses 37 ms -> inner IRQ-masked gate MUST veto!
    pitrac_service();

    CHECK(g_cam_sm_enable_count == 0u);           // CAM_PIO SM was NEVER enabled!
    CHECK(!g_sm[1][0].enabled && !g_sm[0][0].enabled);
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_last_ref()->cam_start == CAM_START_CAPTURE_EXPIRED);
    CHECK(shot_last_ref()->gate == STROBE_GATE_CLOSED);
    CHECK(!shot_last_ref()->strobe.live_fired);
    uint8_t rsp[LINK_MAX_PAYLOAD];
    size_t rlen = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(rlen >= LINK_SHOT_HEADER_BYTES);
    CHECK((rsp[9] & LINK_SHOT_F_LIVE) == 0u);     // wire LIVE == 0!
    return true;
}

// ===========================================================================
// Test 28 (V150-F2):
//   (a) Due stop callback held pending through foreground deadline poll with
//       +5 ms / 12 A waveform -> MUST wait non-blockingly (NOT cancel alarm or
//       destroy post snapshot!), then latch FAULT_STROBE_OVERCURRENT!
//   (b) Alarm allocation failure during retarget (at note_fire AND early-stop
//       tightening) with +5 ms / 12 A -> MUST preserve existing stop alarm &
//       latch FAULT_STROBE_OVERCURRENT!
// ===========================================================================
static bool wp5_v150_f2_pending_due_callback_and_retarget_alloc_fail(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Due stop callback held pending through foreground deadline poll (+5 ms, 12 A)
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_OVERCURRENT_12A, &t_fire));

        // Hold the due stop callback pending past watch_at!
        g_alarm_suppress = true;
        sim_advance_us(30400u);
        g_irq[0][0] = true;
        // Foreground poll while stop alarm is due-but-pending: MUST NOT start
        // foreground drain or cancel the pending alarm!
        pitrac_service();
        CHECK(shot_state() == SHOT_FIRING);
        CHECK(!adc_ring_nb_stop_pending());
        CHECK(s_burst_stop_alarm >= 0);

        // Now deliver the pending SRAM stop alarm callback:
        g_alarm_suppress = false;
        fire_due_alarms_at(g_now_us);
        CHECK(adc_ring_burst_stopped(NULL));
        pitrac_service();
        pitrac_service();
        CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
        CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (b) Alarm allocation failure during retarget at note_fire() (+5 ms, 12 A)
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        // Inject alarm allocation failure RIGHT BEFORE note_fire() retarget!
        g_fail_alarm_alloc = true;
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_OVERCURRENT_12A, &t_fire));
        CHECK(s_burst_stop_alarm >= 0); // Existing hard-stop alarm MUST be preserved!

        // Let the preserved hard-stop alarm fire at <= 31.5 ms:
        sim_advance_us(31500u);
        g_irq[0][0] = true;
        pitrac_service();
        pitrac_service();
        CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
        CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (c) Alarm allocation failure during short-burst early-stop tightening (+5 ms, 12 A)
    {
        strobe_profile_t two;
        memset(&two, 0, sizeof two);
        two.count = 2u;
        two.t_rise_us[0] = 0u;    two.width_us[0] = 20u; two.gap_us[0] = 4980u;
        two.t_rise_us[1] = 5000u; two.width_us[1] = 20u; two.gap_us[1] = 0u;

        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = two;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&two, WAVE_OVERCURRENT_12A, &t_fire));
        sim_advance_us(5030u);
        g_irq[0][0] = true;
        g_fail_alarm_alloc = true; // fail early-stop tightening retarget!
        pitrac_service();
        CHECK(s_burst_stop_alarm >= 0); // Existing stop alarm MUST NOT be dropped!
        sim_advance_us(500u);
        pitrac_service();
        pitrac_service();
        CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
        CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    }
    return true;
}

// ===========================================================================
// Test 29 (V150-F3): VERBATIM production adc_burst_stop_cb() body with:
//   (a) 1 residual FIFO word held through 64-iter drain -> NOT_DRAINED, B=0!
//   (b) READY held low through 64-iter wait -> NOT_READY, B=0!
//   (c) DMA READ_ERROR with abort complete -> s_ring_dma_unsafe=true,
//       adc_5vin_read() == ADC_5VIN_STALLED (NEVER FRESH 0.000 V!), B=0!
// ===========================================================================
static bool wp5_v150_f3_production_cb_ready_fifo_dma_err_and_5vin(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) 1 residual FIFO word kept through the 64-iteration drain bound
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        sim_advance_us(25000u);
        g_irq[0][0] = true;
        // Inject 1 residual word in ADC FIFO right before production adc_burst_stop_cb() runs:
        mock_adc.fcs = (mock_adc.fcs & ~ADC_FCS_LEVEL_BITS) | (1u << ADC_FCS_LEVEL_LSB);
        g_pio0_tx_puts = 0u;
        sim_advance_us(6000u); // fires production adc_burst_stop_cb()
        pitrac_service();
        pitrac_service();

        CHECK((adc_ring_freeze_flags() & ADC_FREEZE_NOT_DRAINED) != 0u);
        CHECK(strobe_live_last()->readback_err);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled); // Phase B MUST be rejected!
        CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_READBACK_LOST);
        CHECK(shot_last_ref()->strobe.live_fired);
    }

    // (b) ADC_CS_READY held low through the 64-iteration wait
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        sim_advance_us(25000u);
        g_irq[0][0] = true;
        g_adc_ready_stuck_low = true;
        mock_adc.cs &= ~ADC_CS_READY_BITS;
        g_pio0_tx_puts = 0u;
        sim_advance_us(6000u); // fires production adc_burst_stop_cb()
        pitrac_service();
        pitrac_service();

        CHECK((adc_ring_freeze_flags() & ADC_FREEZE_NOT_READY) != 0u);
        CHECK(strobe_live_last()->readback_err);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_READBACK_LOST);
        CHECK(shot_last_ref()->strobe.live_fired);
    }

    // (c) DMA READ_ERROR with abort complete -> s_ring_dma_unsafe=true,
    //     adc_5vin_read() == ADC_5VIN_STALLED (NEVER FRESH 0.000 V!), B=0!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        sim_advance_us(25000u);
        g_irq[0][0] = true;
        mock_dma.ch[s_ring_dma].ctrl_trig |= DMA_CH0_CTRL_TRIG_READ_ERROR_BITS;
        g_pio0_tx_puts = 0u;
        sim_advance_us(6000u); // fires production adc_burst_stop_cb() with READ_ERROR!

        // Immediately after callback (while shot still owns ADC!):
        CHECK(s_ring_dma_unsafe);
        CHECK(adc_engine_mode() == ADC_MODE_OFF);
        float v5 = 9.99f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED); // NEVER ADC_5VIN_FRESH 0.000 V!

        pitrac_service();
        pitrac_service();
        CHECK((adc_ring_freeze_flags() & ADC_FREEZE_DMA_ERROR) != 0u);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
    }
    return true;
}

// ===========================================================================
// Test 30 (V150-F4): 37 ms delay DURING RING_WAIT before gated arm -> hardware
//                    hard-stop alarm armed AT BURST entry fires <= 31,500 us
//                    (<= 32,000 us total!) and adc_5vin_read() is ALREADY FRESH!
// ===========================================================================
static bool wp5_v150_f4_ring_wait_hard_stop_32ms_and_cli_defer(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());

    inject_ball_pass(42.0f);
    pitrac_service(); // enters ADC_MODE_BURST in SHOT_ANALYSING (RING_WAIT, BEFORE gated arm!)
    const uint64_t t_burst_enter = s_ring_t0_us;
    CHECK(shot_state() == SHOT_ANALYSING);
    CHECK(adc_engine_mode() == ADC_MODE_BURST);
    CHECK(adc_ring_burst_stop_armed_for(adc_ring_generation()));

    // Stall foreground for 37,000 us RIGHT IN RING_WAIT (before gated arm!):
    sim_advance_us(37000u);

    // Hardware hard stop MUST have fired strictly <= 31,500 us (< 32,000 us!)
    // from BURST entry and handed off to s_idle_ring[] with FRESH +5V_IN!
    CHECK(adc_ring_burst_stopped(NULL));
    CHECK(s_burst_hw_stop_us <= t_burst_enter + STROBE_LIVE_BURST_HARD_STOP_US + 10u);
    CHECK(s_burst_hw_stop_us - t_burst_enter < STROBE_LIVE_BURST_MAX_US);
    CHECK(s_idle_handoff_active && adc_engine_mode() == ADC_MODE_IDLE);
    observe_primed_ring_5vin();
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);

    // Foreground wakes up -> fails cleanly with zero fire!
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && !g_sm[0][0].enabled && !strobe_live_armed());
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    return true;
}

// ===========================================================================
// Test 31 (V150-F5): Zero dma_stop_safely() entries during live SETTLING /
//                    ARMED unwind on Pi sense loss (and across shot_step()!).
// ===========================================================================
static bool wp5_v150_f5_zero_dma_stop_safely_in_shot_step(void) {
    // (a) Pi sense loss during live SHOT_SETTLING -> 0 dma_stop_safely() calls!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);

        g_dma_stop_safely_calls = 0u;
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();
        CHECK(g_dma_stop_safely_calls == 0u);
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    }

    // (b) Pi sense loss during live SHOT_ARMED -> 0 dma_stop_safely() calls!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        CHECK(shot_state() == SHOT_ARMED);

        g_dma_stop_safely_calls = 0u;
        g_pin[PIN_PI_3V3_SENSE].in = false;
        pitrac_service();
        pitrac_service();
        CHECK(g_dma_stop_safely_calls == 0u);
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    }
    return true;
}

// ===========================================================================
// Test 32 (V150-F6):
//   (a) Camera END queued during Phase B TX pushes -> post-push final check
//       INSIDE IRQ-masked bracket vetoes SM0 enable (B enabled == 0, 0 rises)!
//   (b) Camera END arriving right after Phase B enable with a 31 ms foreground
//       service gap -> SRAM PIO1_IRQ_0 hardware interlock cuts SM0 immediately
//       (0 subsequent rising edges across the 31 ms gap, STROBE_RUN_GATE_CUT)!
// ===========================================================================
static bool wp5_v150_f6_phase_b_post_push_end_veto_and_hw_irq_tail_cut(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) END queued during Phase B TX pushes -> MUST veto enable (B enabled == 0)!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);

        // Inject END on the first Phase B TX push during gated_live_analyse() launch!
        g_inject_end_on_pio0_put = true;
        strobe_result_t sr;
        CHECK(strobe_gated_poll(&sr) == STROBE_GATED_FINISHED);
        CHECK(!g_sm[0][0].enabled);             // SM0 was NEVER enabled!
        CHECK(sr.outcome == STROBE_RUN_GATE_CUT);
        CHECK(sr.tail_cut_reason == STROBE_TAIL_CUT_CAM_DONE);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (b) END arriving right after early Phase B enable with a 31 ms service gap ->
    //     hardware PIO1_IRQ_0 cuts SM0 immediately before ANY pulse can rise!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service(); // launches Phase B immediately into strobe_tail pre_wait!
        CHECK(g_sm[0][0].enabled && shot_state() == SHOT_FIRING);
        CHECK(g_pio1_irq0_en && g_pio1_rx_irq_src_en);

        // Simulate real assembled strobe_burst.pio for Phase B right at cycle 0!
        bool birq[8] = {0};
        pio_sim_t bsm;
        pio_sim_init(&bsm, birq);
        pio_sim_load(&bsm, strobe_burst_program_instructions,
                     (unsigned)count_of(strobe_burst_program_instructions), 20u);
        bsm.set_base = 25u; bsm.set_count = 1u;
        bsm.sideset_base = 25u; bsm.sideset_count = 1u; bsm.sideset_opt = true;
        bsm.out_shift_right = false;
        pio_sim_set_pc(&bsm, 20u);
        bsm.enabled = true;
        // Put Phase B words into simulator (20 us pulse, 30 ms gap, 20 us pulse, sentinel 0)
        CHECK(pio_sim_tx_push(&bsm, 18u));
        CHECK(pio_sim_tx_push(&bsm, 29992u));
        CHECK(pio_sim_tx_push(&bsm, 18u));
        CHECK(pio_sim_tx_push(&bsm, 0u));

        // Camera END arrives immediately after enable (at 1 us < 3 us first rise!),
        // followed by a 31 ms foreground service gap (ZERO pitrac_service() calls!):
        uint32_t rises = 0u;
        uint32_t prev_pin = 0u;
        for (uint32_t cyc = 0u; cyc < 31000u; cyc++) {
            if (cyc == 1u) {
                cam_rx_push(CAM_WORD_END); // fires hardware PIO1_IRQ_0 immediately!
            }
            if (g_sm[0][0].enabled) {
                pio_sim_step(&bsm);
                uint32_t cur_pin = (bsm.out_level >> 25u) & 1u;
                if (!prev_pin && cur_pin) rises++;
                prev_pin = cur_pin;
            }
        }
        // Hardware PIO1_IRQ_0 cut SM0 IMMEDIATELY at cyc=1 -> 0 rises across 31 ms!
        CHECK(!bsm.error);
        CHECK(!g_sm[0][0].enabled);
        CHECK(gpio_get_function(PIN_STROBE_PULSE) == GPIO_FUNC_SIO);
        CHECK(rises == 0u);

        // Foreground wakes up 31 ms later -> reports STROBE_RUN_GATE_CUT cleanly!
        sim_advance_us(31000u);
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_GATE_CUT);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }
    return true;
}

// ===========================================================================
// Test 33 (V150-F7): Calling strobe_safe_off() directly at cycle 4 (pending
//                    first rise in real assembled strobe_burst.pio, 0 pad edges)
//                    disables SM0 BEFORE disconnecting GPIO25 -> wireLIVE == 0,
//                    live_fired == 0!
// ===========================================================================
static bool wp5_v150_f7_safe_off_disables_sm0_before_pad_disconnect(void) {
    strobe_profile_t one;
    memset(&one, 0, sizeof one);
    one.count = 1u; one.width_us[0] = 20u;

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = one;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    // Build real assembled strobe_gate + strobe_burst at offsets 19..31 and step
    // to EXACT cycle 4 (just BEFORE `irq nowait 1 side 1`, 0 pad edges so far!).
    bool sirq[8] = {0};
    pio_sim_t sm;
    pio_sim_init(&sm, sirq);
    pio_sim_load(&sm, strobe_gate_program_instructions, 1u, 19u);
    pio_sim_load(&sm, strobe_burst_program_instructions,
                 (unsigned)count_of(strobe_burst_program_instructions), 20u);
    sm.set_base = 25u; sm.set_count = 1u;
    sm.sideset_base = 25u; sm.sideset_count = 1u; sm.sideset_opt = true;
    sm.out_shift_right = false;
    pio_sim_set_pc(&sm, 19u);
    sm.enabled = true;
    CHECK(pio_sim_tx_push(&sm, 18u)); // width 20 us
    CHECK(pio_sim_tx_push(&sm, 0u));  // sentinel
    sirq[4] = true;                   // FIRE arrives at cycle 0
    for (int c = 0; c < 4; c++) {
        pio_sim_step(&sm);
        CHECK(!sm.error);
        CHECK(((sm.out_level >> 25u) & 1u) == 0u); // 0 pad edges through cycle 4!
        CHECK(!sirq[1]);                           // IRQ1 still 0 at cycle 4!
    }
    // Sync hardware model to exact cycle 4 state:
    g_sm[0][0].pc = sm.pc; // PC is directly on `irq nowait 1 side 1` (offset 23)!
    g_irq[0][1]   = false;
    g_irq[0][0]   = false;

    // Arm F7 hook: if strobe_safe_off() disconnects GPIO25 BEFORE disabling SM0,
    // gpio_set_function() steps `sm` 1 cycle -> sets IRQ1=1 off-pad!
    g_f7_pio_sm          = &sm;
    g_f7_pio_hook_active = true;
    strobe_safe_off();
    g_f7_pio_hook_active = false;
    g_f7_pio_sm          = NULL;

    CHECK(!g_sm[0][0].enabled);
    CHECK(!sirq[1]);                        // SM0 stopped BEFORE pad disconnect -> IRQ1 stayed 0!
    CHECK(!g_irq[0][1]);
    strobe_info_t si; strobe_info(&si);
    CHECK(!si.last.live_fired);             // live_fired == 0!

    // Finish shot through shot_step() and verify wire LINK_SHOT_F_LIVE == 0!
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(!shot_last_ref()->strobe.live_fired);
    uint8_t rsp[LINK_MAX_PAYLOAD];
    size_t rlen = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(rlen >= LINK_SHOT_HEADER_BYTES);
    CHECK((rsp[9] & LINK_SHOT_F_LIVE) == 0u); // wireLIVE == 0!
    return true;
}

// ===========================================================================
// Test 34 (V150-F8): Coherent active-ring descriptor for ALL ADC readers!
//   Complete a healthy split putter shot (leaving s_idle_ring[] active via SRAM
//   handoff while frozen s_ring[] holds baseline 10), disarm, accumulate fresh
//   ch5=777 optical samples in s_idle_ring[], and assert adc_ring_view /
//   adc_ring_avg / adc_ring_history / adc_ring_depth return base==s_idle_ring,
//   depth==256, and ch5 avg==777 (NOT stale 10 from frozen s_ring!).
// ===========================================================================
static bool wp5_v150_f8_coherent_active_ring_readers_after_handoff(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
    g_irq[0][0] = true;
    sim_advance_us(30250u);
    // SRAM handoff left s_idle_ring[] active, s_ring[] frozen (~10) BEFORE
    // pitrac_service() copies s_ring[] and restores full 4,096-sample/ch s_ring[]!
    CHECK(s_idle_handoff_active && adc_engine_mode() == ADC_MODE_IDLE);

    // While SRAM handoff is active, accumulate fresh ch5=777 optical samples in
    // s_idle_ring[] (observed via normal periodic polling, without fabricating laps!)
    // and verify ALL ordinary ADC readers bind coherently to s_idle_ring[]!
    g_idle_ch5_code = 777u;
    for (int p = 0; p < 4; p++) {
        sim_advance_us(1000u);
        (void)adc_ring_written();
    }

    CHECK(adc_ring_depth() == ((ADC_IDLE_RING_SAMPLES - ADC_RING_INFLIGHT_WORDS) / 4u)); // 254 retired groups, NOT 4096!
    adc_ring_view_t v;
    CHECK(adc_ring_view(ADC_CH_DETECT, &v));
    CHECK(v.base == s_idle_ring);
    CHECK(v.mask == ADC_IDLE_RING_SAMPLES - 1u);
    CHECK(v.stride == 4u);
    CHECK(adc_ring_view_at(&v, 0u) == 777u);
    CHECK(adc_ring_view_valid(&v, 16u));

    uint16_t avg = 0u;
    CHECK(adc_ring_avg(ADC_CH_DETECT, 64u, &avg));
    CHECK(avg == 777u); // NOT stale 10 from frozen s_ring[]!

    uint16_t hist[64];
    CHECK(adc_ring_history(ADC_CH_DETECT, hist, 64u) == 64u);
    for (size_t i = 0u; i < 64u; i++) CHECK(hist[i] == 777u);

    // Verify readers explicitly refuse during a non-blocking stop transition:
    s_nb_stop_active = true;
    CHECK(adc_ring_depth() == 0u);
    CHECK(!adc_ring_view(ADC_CH_DETECT, &v));
    CHECK(!adc_ring_avg(ADC_CH_DETECT, 64u, &avg));
    CHECK(adc_ring_history(ADC_CH_DETECT, hist, 64u) == 0u);
    s_nb_stop_active = false;

    // Now service foreground -> copies frozen s_ring[], launches Phase B, and
    // restores full 4,096-sample/ch s_ring[] IDLE ring (V152-F5)!
    pitrac_service();
    const uint64_t on_time = t_fire + 35004u - 3u + 5u;
    if (on_time > g_now_us) sim_advance_us(on_time - g_now_us);
    pitrac_service();
    sim_advance_us(115000u);
    g_irq[0][0] = true;
    cam_rx_push(CAM_WORD_END);
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_FIRED);
    CHECK(!s_idle_handoff_active && s_active_base == s_ring && adc_engine_mode() == ADC_MODE_IDLE);
    return true;
}

// ===========================================================================
// Test 35 (V151-F1): After NOT_READY (or NOT_DRAINED) with a late in-flight
//                    ADC0 FIFO arrival right before adc_select_input(1) and
//                    ch1=0, mic=3200: production adc_burst_stop_cb() MUST NOT
//                    rearm s_idle_ring or publish FRESH (adc_5vin_read() ==
//                    ADC_5VIN_STALLED, B enabled == 0)!
// ===========================================================================
static bool wp5_v151_f1_not_ready_late_fifo_never_reports_fresh(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) NOT_READY + late FIFO arrival with ch1=0 V, mic=3200 (~5.16 V if shifted!):
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        sim_advance_us(25000u);
        g_irq[0][0] = true;
        g_v5_code                    = 0u;     // real +5V_IN is 0 V!
        g_idle_mic_code              = 3200u;  // mic would read ~5.16 V if phase-shifted!
        g_adc_ready_stuck_low        = true;
        mock_adc.cs &= ~ADC_CS_READY_BITS;
        g_inject_late_fifo_on_select = true;
        g_pio0_tx_puts               = 0u;

        sim_advance_us(6000u); // fires production adc_burst_stop_cb()!

        // MUST quarantine handoff: NEVER publish IDLE or FRESH 5.16 V!
        CHECK(s_ring_dma_unsafe);
        CHECK(!s_idle_handoff_active && adc_engine_mode() == ADC_MODE_OFF);
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);

        pitrac_service();
        pitrac_service();
        CHECK((adc_ring_freeze_flags() & ADC_FREEZE_NOT_READY) != 0u);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
    }

    // (b) NOT_DRAINED (1 residual FIFO word) -> ALSO quarantines handoff (STALLED, B=0)!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        sim_advance_us(25000u);
        g_irq[0][0] = true;
        g_v5_code       = 0u;
        g_idle_mic_code = 3200u;
        mock_adc.fcs = (mock_adc.fcs & ~ADC_FCS_LEVEL_BITS) | (1u << ADC_FCS_LEVEL_LSB);
        g_pio0_tx_puts = 0u;

        sim_advance_us(6000u);
        CHECK(s_ring_dma_unsafe && !s_idle_handoff_active);
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
        pitrac_service();
        pitrac_service();
        CHECK((adc_ring_freeze_flags() & ADC_FREEZE_NOT_DRAINED) != 0u);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
    }

    // (c) V152-N1 negative control: prove the peripheral FIFO staging model
    //     genuinely retains the late ADC0 word across dma_channel_set_write_addr()
    //     and shifts s_idle_ring[] by +1 slot so ch1 numerically reads mic=3200
    //     (~5.1575 V for a 0 V real +5V_IN input!) if rearmed without quarantine!
    {
        reset_all(true);
        g_v5_code                    = 0u;
        g_idle_mic_code              = 3200u;
        g_inject_late_fifo_on_select = true;
        adc_select_input(ADC_CH_5VIN);
        CHECK(g_mock_pending_fifo_valid); // staged in peripheral FIFO!
        dma_channel_set_write_addr((uint)s_ring_dma, s_idle_ring, false);
        CHECK(g_idle_ring_w == 0u);
        dma_channel_set_trans_count((uint)s_ring_dma, dma_encode_endless_transfer_count(), true);
        CHECK(!g_mock_pending_fifo_valid && g_idle_ring_w == 1u); // drained into slot 0!
        s_ring_mask           = (1u << ADC_CH_5VIN) | (1u << ADC_CH_TIA) |
                                (1u << ADC_CH_DETECT) | (1u << ADC_CH_MIC);
        s_ring_nch            = 4u;
        s_active_base         = s_idle_ring;
        s_active_samples      = ADC_IDLE_RING_SAMPLES;
        s_active_mask         = ADC_IDLE_RING_SAMPLES - 1u;
        s_active_prev_w       = 0u;
        s_active_total_w      = 0u;
        s_active_gen          = s_active_gen + 1u;
        s_idle_handoff_active = true;
        s_mode                = ADC_MODE_IDLE;
        s_ring_on             = true;
        adc_run(true);
        sim_advance_us(1200u);
        float v5_shifted = 0.0f;
        CHECK(adc_5vin_read(&v5_shifted) == ADC_5VIN_FRESH);
        CHECK(v5_shifted > 5.0f && v5_shifted < 5.3f); // shifted mic=3200 read as ~5.16 V!
    }
    return true;
}

// ===========================================================================
// Test 36 (V151-F2): Exact fast-shot (42 m/s) transition with 2 pending DMA
//                    polls followed by a 37,000 us foreground gap BEFORE BURST
//                    starts -> pre-BURST recovery alarm armed BEFORE adc_run(false)
//                    fires <= 31,500 us and resumes START_MANY=1, ADC_MODE_IDLE,
//                    ADC_5VIN_FRESH! Genuinely stuck DMA still fails closed STALLED!
// ===========================================================================
static bool wp5_v151_f2_pre_burst_recovery_alarm_covers_nb_stop(void) {
    // (a) Delayed foreground observation (2 pending polls) + 37 ms gap -> recovered <= 31.5 ms!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());

        g_delay_dma_stop_polls = 2u; // first 2 foreground polls return WAIT!
        inject_ball_pass(42.0f);
        pitrac_service(); // SHOT_TRIGGERED -> strobe_live_burst_begin() stops ch1 with pre-BURST alarm ARMED!
        const uint64_t t_stop_started = g_now_us;
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(adc_ring_nb_stop_pending());
        CHECK(s_burst_stop_alarm >= 0 && s_burst_pre_stop_armed);

        // 37,000 us foreground service gap WITHOUT calling pitrac_service()!
        sim_advance_us(37000u);

        // Pre-BURST recovery alarm MUST have fired <= 31,500 us (< 32,000 us!)
        // and resumed START_MANY=1, ADC_MODE_IDLE, ADC_5VIN_FRESH!
        CHECK(adc_ring_burst_stopped(NULL));
        CHECK(s_burst_hw_stop_us <= t_stop_started + STROBE_LIVE_BURST_HARD_STOP_US + 10u);
        CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
        CHECK(s_idle_handoff_active && adc_engine_mode() == ADC_MODE_IDLE);
        observe_primed_ring_5vin();
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);

        // Foreground wakes up -> fails closed cleanly with zero fire and keeps +5V_IN fresh!
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && !g_sm[0][0].enabled && !strobe_live_armed());
        CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    }

    // (b) Genuinely stuck DMA abort + 37 ms gap -> MUST still fail closed into STALLED!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());

        g_fail_ring_dma_stop = true;
        inject_ball_pass(42.0f);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(s_burst_stop_alarm >= 0 && s_burst_pre_stop_armed);

        sim_advance_us(37000u);
        CHECK(s_ring_dma_unsafe);
        CHECK(!s_idle_handoff_active && adc_engine_mode() == ADC_MODE_OFF);
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
    }
    return true;
}

typedef struct { uint32_t level; } live_tail_pin_ctx_t;
static uint32_t live_tail_pins_cb(uint64_t cycle, void *ctx) {
    (void)cycle;
    return ((const live_tail_pin_ctx_t *)ctx)->level;
}

// ===========================================================================
// Test 37 (V151-F3): Exact F3 counterexample — Phase B launches strobe_tail.pio
//                    (bound to GPIO10 PIN_CAM_TRIGGER via jmp_pin), then camera
//                    END (GPIO10 LOW + CAM_WORD_END) arrives right before cycle 3
//                    with CPU ISR delivery DEFERRED past cycle 4 -> ZERO rising
//                    edges at GPIO25, IRQ1 == 0, IRQ0 == 0, SM halts at cut!
// ===========================================================================
static bool wp5_v151_f3_hw_tail_interlock_vetoes_with_deferred_isr(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(g_strobe_jmp_pin == PIN_CAM_TRIGGER);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
    g_irq[0][0] = true;
    sim_advance_us(30250u);
    pitrac_service();

    // Early Phase B launch -> SM0 starts at s_tail_offset (0)!
    CHECK(g_sm[0][0].enabled && shot_state() == SHOT_FIRING);
    const unsigned tail_off = 19u - (unsigned)count_of(strobe_tail_program_instructions);
    CHECK(tail_off == 0u && g_sm[0][0].pc == tail_off);

    // Run REAL assembled strobe_tail.pio at real 150 MHz / 1 MHz divider,
    // with CPU PIO1_IRQ_0 ISR DEFERRED past cycle 7 (exact V151-F3 interleaving
    // with v1.76 pre_wait D=0 -> rise at tick 6)!
    bool tirq[8] = { false };
    live_tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
    pio_sim_t tsm;
    pio_sim_init(&tsm, tirq);
    pio_sim_load(&tsm, strobe_tail_program_instructions,
                 (unsigned)count_of(strobe_tail_program_instructions), tail_off);
    tsm.set_base = PIN_STROBE_PULSE; tsm.set_count = 1u;
    tsm.sideset_base = PIN_STROBE_PULSE; tsm.sideset_count = 1u; tsm.sideset_opt = true;
    tsm.in_base = g_strobe_jmp_pin; tsm.in_count = 1u;
    tsm.out_base = g_strobe_out_pin; tsm.out_count = 1u;
    tsm.jmp_pin = g_strobe_jmp_pin;
    tsm.input_sync_bypass = 1u << g_strobe_jmp_pin;
    tsm.out_shift_right = false;
    tsm.clkdiv = 150u;
    tsm.pins = live_tail_pins_cb; tsm.pins_ctx = &pctx;
    pio_sim_set_pc(&tsm, tail_off);
    tsm.enabled = true;
    CHECK(pio_sim_tx_push(&tsm, 0u));     // v1.76 pre_wait D = 0 us -> rise at tick 6
    CHECK(pio_sim_tx_push(&tsm, 16u));    // 20 us pulse (minus 4 us tail width overhead)
    CHECK(pio_sim_tx_push(&tsm, 29992u)); // 30 ms gap (minus 8 us tail gap overhead)
    CHECK(pio_sim_tx_push(&tsm, 16u));    // 20 us pulse

    g_defer_pio1_irq0 = true; // DEFER ISR delivery across cycle 6..7!
    uint32_t rises = 0u, prev_pin = 0u;
    bool pushed_end = false;
    for (uint64_t cyc = 0u; cyc < 50u * 150u; cyc++) {
        if (!pushed_end && tsm.tx.count < 4u) { CHECK(pio_sim_tx_push(&tsm, 0u)); pushed_end = true; }
        // Right before SM tick 6: cam_handshake.pio drops GPIO10 LOW and pushes END!
        if (cyc == 6u * 150u - 10u) {
            pctx.level = 0u;
            cam_rx_push(CAM_WORD_END); // ISR stays DEFERRED!
        }
        // Only deliver deferred CPU ISR AFTER cycle 7 (e.g. at cycle 12)!
        if (cyc == 12u * 150u) {
            g_defer_pio1_irq0 = false;
            maybe_fire_pio1_irq0();
        }
        if (g_sm[0][0].enabled) {
            pio_sim_step(&tsm);
            CHECK(!tsm.error);
            uint32_t cur = (tsm.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev_pin && cur) rises++;
            prev_pin = cur;
        }
    }
    // Hardware `mov pins, pins` + `jmp pin emit` vetoed the rising edge at tick 6 EVEN WITH ISR DEFERRED!
    CHECK(rises == 0u);
    CHECK(!tirq[1] && !tirq[0]);
    CHECK(tsm.pc == tail_off + strobe_tail_CUT_OFFSET);

    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_GATE_CUT);
    return true;
}

// ===========================================================================
// Test 38 (V151-F4):
//   (a) Inactive s_idle_ring pre-filled with 3333, production handoff runs,
//       reads at written == 0 (auto-tick off) -> history returns 0, avg returns
//       false, view returns false, depth returns 0 (NEVER returns 3333!).
//   (b) Primed ch5 == 777 view taken, then advance exactly 2,048 us writing
//       888 (one full lap of 1,024-word s_idle_ring, old_wr == new_wr!) ->
//       adc_ring_view_valid(&v, 16) MUST return false!
// ===========================================================================
static bool wp5_v151_f4_unprimed_prefix_and_full_wrap_expiry(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Unprimed s_idle_ring pre-filled with 3333 -> read at written == 0 MUST refuse!
    {
        reset_all(true);
        for (size_t i = 0u; i < ADC_IDLE_RING_SAMPLES; i++) s_idle_ring[i] = 3333u;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;

        // Fire production adc_burst_stop_cb() at exact watch_at without extra advance:
        g_auto_tick_4ch_ring = false;
        const uint64_t stop_at = burst_stop_alarm_at_us(t_fire + STROBE_LIVE_WATCH_MAX_US);
        if (stop_at > g_now_us) sim_advance_us(stop_at - g_now_us);
        CHECK(adc_ring_burst_stopped(NULL) && s_idle_handoff_active);
        CHECK(adc_ring_written() == 0u);

        uint16_t hist[64];
        memset(hist, 0, sizeof hist);
        uint16_t avg = 0u;
        adc_ring_view_t v;
        CHECK(adc_ring_depth() == 0u);
        CHECK(adc_ring_history(ADC_CH_DETECT, hist, 64u) == 0u);
        CHECK(!adc_ring_avg(ADC_CH_DETECT, 64u, &avg));
        CHECK(!adc_ring_view(ADC_CH_DETECT, &v));

        // After 24 raw samples (6 groups: slots 16..23 withheld by 8-word RP2350
        // DMA write-queue guard -> 4 retired ch5 samples at slots 2, 6, 10, 14):
        // depth == 4 full retired groups, history(ch5, 64) == 4, avg(ch5, 64) refuses, avg(ch5, 4) == 777!
        g_idle_ch5_code = 777u;
        sim_advance_us(48u); // 6 groups of 4 ch @ 8 us/group = 24 raw samples
        CHECK(adc_ring_depth() == 4u);
        CHECK(adc_ring_history(ADC_CH_DETECT, hist, 64u) == 4u);
        for (size_t k = 0u; k < 4u; k++) CHECK(hist[k] == 777u);
        CHECK(!adc_ring_avg(ADC_CH_DETECT, 64u, &avg));
        CHECK(adc_ring_avg(ADC_CH_DETECT, 4u, &avg) && avg == 777u);
        g_auto_tick_4ch_ring = true;
    }

    // (b) Full-wrap expiry: primed ch5 == 777 view on active s_idle_ring, then
    //     advance exactly 2,048 us writing 888 (exact full lap of 1,024-word
    //     s_idle_ring, old_wr == new_wr!) -> adc_ring_view_valid(&v, 16) MUST return false!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        CHECK(s_idle_handoff_active && adc_engine_mode() == ADC_MODE_IDLE);

        g_auto_tick_4ch_ring = false;
        g_idle_ch5_code = 777u;
        sim_advance_us(3000u); // prime full s_idle_ring with 777!
        adc_ring_view_t v;
        CHECK(adc_ring_view(ADC_CH_DETECT, &v));
        CHECK(v.base == s_idle_ring && adc_ring_view_at(&v, 0u) == 777u);
        CHECK(adc_ring_view_valid(&v, 16u));

        const size_t old_wr = v.w_at_snap;
        g_idle_ch5_code = 888u;
        sim_advance_us(2048u); // exact 1,024-word lap: old_wr == new_wr!
        const size_t new_wr = adc_ring_written();
        CHECK(old_wr == new_wr);
        CHECK(adc_ring_view_at(&v, 0u) == 888u); // underlying slot was overwritten!
        CHECK(!adc_ring_view_valid(&v, 16u));    // MUST reject full wrap!
        CHECK(!adc_ring_view_valid(&v, 0u));     // even k=0 expired after full lap!
        g_auto_tick_4ch_ring = true;
    }
    return true;
}

// ===========================================================================
// Test 39 (V152-F1): Zero-gap `mov pins, pins` Phase B tail in integrated
//                    shot_live_test across exact V152-F1 fall clocks (445..465
//                    including 460, and 90,445..90,465 including 90,460) with
//                    CPU ISR deferred -> ZERO rising edges after GPIO10 falls!
// ===========================================================================
static bool wp5_v152_f1_zero_gap_tail_cycle_sweep(void) {
    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 3u;
    prof.t_rise_us[0] = 0u;     prof.width_us[0] = 20u; prof.gap_us[0] = 34980u;
    prof.t_rise_us[1] = 35000u; prof.width_us[1] = 20u; prof.gap_us[1] = 580u;
    prof.t_rise_us[2] = 35600u; prof.width_us[2] = 20u; prof.gap_us[2] = 0u;

    reset_all(true);
    CHECK(g_strobe_jmp_pin == PIN_CAM_TRIGGER && g_strobe_out_pin == PIN_STROBE_PULSE);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = prof;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&prof, WAVE_HEALTHY, &t_fire));
    g_irq[0][0] = true;
    sim_advance_us(30250u);
    pitrac_service();

    CHECK(g_sm[0][0].enabled && shot_state() == SHOT_FIRING);
    const unsigned tail_off = 19u - (unsigned)count_of(strobe_tail_program_instructions);
    CHECK(tail_off == 0u && g_sm[0][0].pc == tail_off);

    strobe_profile_t phase_b;
    memset(&phase_b, 0, sizeof phase_b);
    phase_b.count = 2u;
    phase_b.width_us[0] = 20u; phase_b.gap_us[0] = 580u; phase_b.t_rise_us[0] = 0u;
    phase_b.width_us[1] = 20u; phase_b.gap_us[1] = 0u;   phase_b.t_rise_us[1] = 600u;
    uint32_t words[8];
    words[0] = 0u; // v1.76 pre_wait D = 0 us -> pulse 0 rise at clk 900, pulse 1 at 90,900
    CHECK(strobe_encode_profile_tail(&phase_b, &words[1], count_of(words) - 1u) == 5u);
    const size_t total_w = 6u;

    // Test exact V152-F1 failure points around tick 6 (clk 900) & tick 606 (clk 90,900)
    // with CPU ISR completely deferred!
    const uint64_t probes[] = { 895u, 898u, 899u, 900u, 901u, 910u, 915u,
                                90895u, 90899u, 90900u, 90901u, 90910u, 90915u };
    for (size_t pi = 0u; pi < sizeof(probes) / sizeof(probes[0]); pi++) {
        const uint64_t fall_cyc = probes[pi];
        bool tirq[8] = { false };
        live_tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
        pio_sim_t tsm;
        pio_sim_init(&tsm, tirq);
        pio_sim_load(&tsm, strobe_tail_program_instructions,
                     (unsigned)count_of(strobe_tail_program_instructions), tail_off);
        tsm.set_base = PIN_STROBE_PULSE; tsm.set_count = 1u;
        tsm.sideset_base = PIN_STROBE_PULSE; tsm.sideset_count = 1u; tsm.sideset_opt = true;
        tsm.in_base = g_strobe_jmp_pin; tsm.in_count = 1u;
        tsm.out_base = g_strobe_out_pin; tsm.out_count = 1u;
        tsm.jmp_pin = g_strobe_jmp_pin;
        tsm.input_sync_bypass = 1u << g_strobe_jmp_pin;
        tsm.out_shift_right = false;
        tsm.clkdiv = 150u;
        tsm.pins = live_tail_pins_cb; tsm.pins_ctx = &pctx;
        pio_sim_set_pc(&tsm, tail_off);
        size_t next_w = 0u;
        while (next_w < total_w && tsm.tx.count < 4u) CHECK(pio_sim_tx_push(&tsm, words[next_w++]));
        tsm.enabled = true;

        const uint64_t end_cyc = (fall_cyc < 2000u) ? (24u * 150u) : (625u * 150u);
        uint32_t rises_after = 0u, prev = 0u;
        for (uint64_t cyc = 0u; cyc < end_cyc; cyc++) {
            if (cyc == fall_cyc) pctx.level = 0u;
            while (next_w < total_w && tsm.tx.count < 4u) CHECK(pio_sim_tx_push(&tsm, words[next_w++]));
            pio_sim_step(&tsm);
            CHECK(!tsm.error);
            uint32_t cur = (tsm.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev && cur && cyc >= fall_cyc) rises_after++;
            prev = cur;
        }
        CHECK(rises_after == 0u);
        CHECK(!tirq[0]);
        CHECK(tsm.pc == tail_off + strobe_tail_CUT_OFFSET);
    }
    return true;
}

// ===========================================================================
// Test 40 (V152-F2): Exact slow-shot (4.2 m/s, x_ref_mm=1.0) pre-fire dwell
//                    with 2 pending DMA stop polls + 37,000 us service gap ->
//                    4-ch ring stays continuously running (START_MANY==1,
//                    ADC_5VIN_FRESH > 5.0 V, ZERO unprotected ch1 stop!).
// ===========================================================================
static bool wp5_v152_f2_slow_shot_pre_fire_dwell_5vin_fresh(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.x_ref_mm = 1.0f;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());

    g_delay_dma_stop_polls = 2u;
    inject_ball_pass(4.2f); // cmp_transit_us ~= 9,524 us (> 1,500 us slow-ball dwell!)
    pitrac_service();       // SHOT_TRIGGERED -> SHOT_ANALYSING (keeps 4-ch ARMED running!)
    CHECK(shot_state() == SHOT_ANALYSING);
    CHECK(!adc_ring_nb_stop_pending());
    CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);

    // 37,000 us foreground service gap right after slow-ball trigger:
    sim_advance_us(37000u);
    CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
    observe_primed_ring_5vin();
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);

    // Cleanly unwind via strobe_safe_off() + service without ever stalling ch1:
    strobe_safe_off();
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && adc_engine_mode() == ADC_MODE_IDLE);
    CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    return true;
}

// ===========================================================================
// Test 41 (V152-F3): Due pre-stop adc_burst_stop_cb() fires RIGHT AFTER
//                    adc_ring_nb_stop_poll() observes DMA idle (before
//                    foreground takes ownership) -> foreground detects ISR
//                    takeover inside its IRQ-masked critical section, returns
//                    ADC_NB_STOP_FAIL, NEVER calls dma_clear_errors() or
//                    reconfigures the running s_idle_ring DMA channel!
// ===========================================================================
static bool wp5_v152_f3_nb_stop_poll_isr_takeover_ownership(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());

    g_delay_dma_stop_polls = 2u;
    inject_ball_pass(42.0f);
    pitrac_service(); // starts pre-BURST alarm + NB stop (returns WAIT)
    CHECK(shot_state() == SHOT_ANALYSING);
    CHECK(adc_ring_nb_stop_pending() && s_burst_pre_stop_armed);

    // Hold pre-stop alarm pending past its due time (31,500 us):
    g_alarm_suppress = true;
    sim_advance_us(32000u);
    // Let the next poll observe DMA idle, then deliver the due pre-stop ISR
    // RIGHT AFTER dma_stop_nb_poll() returns true!
    g_delay_dma_stop_polls         = 0u;
    g_fire_alarm_after_nb_poll_ack = true;
    g_dma_clear_errors_calls = 0u;
    g_dma_reconfig_calls     = 0u;

    // Directly poll adc_ring_nb_stop_poll() to test the exact race window:
    adc_nb_stop_t nbs = adc_ring_nb_stop_poll();
    CHECK(nbs == ADC_NB_STOP_FAIL);
    // ISR took over cleanly and resumed s_idle_ring[] (1 reconfig by ISR itself,
    // ZERO dma_clear_errors() or extra DMA reconfig by foreground!).
    CHECK(g_dma_clear_errors_calls == 0u);
    CHECK(g_dma_reconfig_calls == 1u); // ONLY the ISR's own s_idle_ring setup!
    CHECK(s_idle_handoff_active && adc_engine_mode() == ADC_MODE_IDLE && s_ring_on);
    CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
    sim_advance_us(1100u); // allow brand-new s_idle_ring[] to pass <1,048 us priming window (V162-F1)
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);

    // Also verify adc_engine_start_burst_nb() refuses without touching running DMA:
    CHECK(!adc_engine_start_burst_nb());
    CHECK(g_dma_clear_errors_calls == 0u && g_dma_reconfig_calls == 1u);
    CHECK(s_idle_handoff_active && adc_engine_mode() == ADC_MODE_IDLE && s_ring_on);
    return true;
}

// ===========================================================================
// Test 42 (V152-F4):
//   (a) Alternate ring s_idle_ring prefilled with 3333, 2,048 us stall with
//       0 DMA progress, then 16 raw writes (4 ch5=777) -> depth <= 4 (NEVER 256!),
//       history(ch5, 64) == 4 (ALL 777, NEVER 3333!), avg(ch5, 64) == false!
//   (b) Write index 3 with ch5 slot 2 still in flight (holding 3333!) ->
//       avg(ch5, 1) == false, view(ch5) == false, history(ch5, 1) == 0!
//       Write index 4 (slot 2 landed 777) -> avg(ch5, 1) == 777!
//       Write index 7 (slot 6 ch5 still in flight 3333!) -> avg(ch5, 1) == 777
//       (reads landed slot 2, skips in-flight slot 6!).
// ===========================================================================
static bool wp5_v152_f4_stall_partial_progress_and_inflight_word(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) 2,048 us stall with 0 DMA progress, then 16 raw writes -> NEVER fabricates 256!
    {
        reset_all(true);
        for (size_t i = 0u; i < ADC_IDLE_RING_SAMPLES; i++) s_idle_ring[i] = 3333u;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;

        g_auto_tick_4ch_ring = false;
        const uint64_t stop_at = burst_stop_alarm_at_us(t_fire + STROBE_LIVE_WATCH_MAX_US);
        if (stop_at > g_now_us) sim_advance_us(stop_at - g_now_us);
        CHECK(adc_ring_burst_stopped(NULL) && s_idle_handoff_active);

        // Advance wall clock by 2,048 us with ZERO DMA progress (stalled clock/DMA!):
        g_now_us += 2048u;
        CHECK(adc_ring_written() == 0u && adc_ring_depth() == 0u);

        // Now advance ONLY 16 raw writes (4 groups; 8 newest slots 8..15 withheld
        // as potentially in-flight -> 2 retired groups, 2 retired ch5=777 at slots 2,6!):
        g_idle_ch5_code = 777u;
        sim_advance_us(32u); // 16 raw writes
        CHECK(adc_ring_depth() == 2u); // NEVER 256!
        uint16_t hist[64];
        memset(hist, 0, sizeof hist);
        CHECK(adc_ring_history(ADC_CH_DETECT, hist, 64u) == 2u);
        for (size_t k = 0u; k < 2u; k++) CHECK(hist[k] == 777u);
        uint16_t avg = 0u;
        CHECK(!adc_ring_avg(ADC_CH_DETECT, 64u, &avg));
        CHECK(adc_ring_avg(ADC_CH_DETECT, 2u, &avg) && avg == 777u);
        g_auto_tick_4ch_ring = true;
    }

    // (b) Issued-but-in-flight ch5 slots (w_now == 3, 4, 10 with slot 2 still
    //     unretired; w_now == 11 retires slot 2 beyond the 8-word DMA queue;
    //     w_now == 14 leaves slot 6 unretired!) -> NEVER reads unretired 3333!
    {
        reset_all(true);
        for (size_t i = 0u; i < ADC_IDLE_RING_SAMPLES; i++) s_idle_ring[i] = 3333u;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;

        g_auto_tick_4ch_ring = false;
        const uint64_t stop_at = burst_stop_alarm_at_us(t_fire + STROBE_LIVE_WATCH_MAX_US);
        if (stop_at > g_now_us) sim_advance_us(stop_at - g_now_us);
        CHECK(adc_ring_burst_stopped(NULL) && s_idle_handoff_active);

        // Simulate w_now = 3 and w_now = 4 where slots 2..3 are still in flight (3333)!
        s_idle_ring[0u] = g_v5_code;
        s_idle_ring[1u] = 500u;
        s_idle_ring[2u] = 3333u; // NOT YET RETIRED!
        g_idle_ring_w = 3u;
        sync_dma_write_addr();

        uint16_t avg = 0u, h1 = 0u;
        adc_ring_view_t v;
        CHECK(!adc_ring_avg(ADC_CH_DETECT, 1u, &avg));
        CHECK(!adc_ring_view(ADC_CH_DETECT, &v));
        CHECK(adc_ring_history(ADC_CH_DETECT, &h1, 1u) == 0u);

        // Exact V153-F5 counterexample: w_now = 4 (slots 2 & 3 both unretired!) -> STILL refuses!
        g_idle_ring_w = 4u;
        sync_dma_write_addr();
        CHECK(!adc_ring_avg(ADC_CH_DETECT, 1u, &avg));
        CHECK(!adc_ring_view(ADC_CH_DETECT, &v));
        CHECK(adc_ring_history(ADC_CH_DETECT, &h1, 1u) == 0u);

        // Advance to w_now = 11 (slot 2 is 9 words behind w_now > 8-word queue -> RETIRED 777!)
        // while slot 6 is still inside the 8-word in-flight window (3333)!
        s_idle_ring[2u] = 777u;
        s_idle_ring[6u] = 3333u; // STILL IN FLIGHT!
        g_idle_ring_w = 11u;
        sync_dma_write_addr();
        CHECK(adc_ring_avg(ADC_CH_DETECT, 1u, &avg) && avg == 777u);
        CHECK(adc_ring_view(ADC_CH_DETECT, &v) && adc_ring_view_at(&v, 0u) == 777u);

        // Advance to w_now = 14: slot 6 is 8 words behind w_now (STILL withheld!), so
        // newest retired ch5 is STILL slot 2 (777), NEVER unretired slot 6 (3333)!
        g_idle_ring_w = 14u;
        sync_dma_write_addr();
        CHECK(adc_ring_avg(ADC_CH_DETECT, 1u, &avg) && avg == 777u);
        CHECK(adc_ring_view(ADC_CH_DETECT, &v) && adc_ring_view_at(&v, 0u) == 777u);
        g_auto_tick_4ch_ring = true;
    }
    return true;
}

// ===========================================================================
// Test 43 (V152-F5):
//   (a) Complete a healthy split putter shot, disarm, prime ch5=777 ->
//       adc_engine restored full 4,096-sample/ch s_ring[] (!s_idle_handoff_active),
//       and REAL production detect_threshold_sweep() succeeds with flip_code==777!
//   (b) Negative control: when adc_ring_avg() fails, REAL production
//       detect_threshold_sweep() returns false with adc_err==true and found==false
//       (NEVER found==true, flip_code==0 / 0.0000 V!).
// ===========================================================================
static bool wp5_v152_f5_post_shot_idle_restore_and_threshold_sweep(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
    g_irq[0][0] = true;
    sim_advance_us(30250u);
    CHECK(s_idle_handoff_active); // SRAM handoff active before frozen s_ring[] is copied!
    pitrac_service();             // copies frozen s_ring[] -> restores full 4,096-sample/ch s_ring[]!

    const uint64_t on_time = t_fire + 35004u - 3u + 5u;
    sim_advance_serviced_us(on_time - g_now_us);
    pitrac_service();
    sim_advance_serviced_us(115000u);
    g_irq[0][0] = true;
    cam_rx_push(CAM_WORD_END);
    g_dma_stop_safely_calls = 0u;
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_FIRED);
    CHECK(g_dma_stop_safely_calls == 0u); // non-blocking restore!

    // Disarm and verify full 4,096-sample/ch s_ring[] IDLE ring is restored:
    strobe_live_disarm();
    pitrac_service();
    CHECK(!s_idle_handoff_active && s_active_base == s_ring && adc_engine_mode() == ADC_MODE_IDLE);

    // Prime ch5 = 777 across full s_ring[] and run REAL production detect_threshold_sweep()!
    g_idle_ch5_code = 777u;
    sim_advance_us(5000u); // > 600 groups of 4-ch @ 125 ksps
    g_mock_cmp_flip_level = 512u;
    threshold_sweep_t sw;
    CHECK(detect_threshold_sweep(&sw, 0.1f, 0.9f, 8u));
    CHECK(!sw.adc_err && sw.found);
    CHECK(sw.adc5_at_flip == 777u); // NOT 0 / 0.0000 V!
    CHECK(sw.adc5_at_flip_v > 0.60f && sw.adc5_at_flip_v < 0.65f);

    // Negative control: stop ring so adc_ring_avg() fails -> detect_threshold_sweep()
    // MUST return false with adc_err==true and found==false (NEVER fake 0 / 0.0000 V!).
    s_ring_on = false;
    memset(&sw, 0xAA, sizeof sw);
    CHECK(!detect_threshold_sweep(&sw, 0.1f, 0.9f, 8u));
    CHECK(sw.adc_err && !sw.found && sw.adc5_at_flip == 0u);
    return true;
}

// ===========================================================================
// Test 44 (V153-F1): Exact counterexample -- +5 ms / 12 A putter waveform,
//                    SRAM stop completes cleanly at +28,002 us, THEN FCS.OVER
//                    occurs on the resumed s_idle_ring[] stream and power FSM
//                    runs adc_5vin_read() at +102 ms BEFORE shot_step()!
//                    Supply recovery MUST restart strictly on s_idle_ring[] and
//                    preserve the frozen BURST capture -> MUST latch
//                    FAULT_STROBE_OVERCURRENT (NEVER STROBE_RUN_NO_ADC / FAULT_NONE)!
// ===========================================================================
static bool wp5_v153_f1_idle_fcs_over_preserves_frozen_12a_oc(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_OVERCURRENT_12A, &t_fire));
    g_irq[0][0] = true;

    // Poll at +30,250 us, past the 28 ms stop: s_ring[] holds frozen 12 A BURST record
    // with s_frozen_burst_held == true, s_idle_ring[] is running IDLE!
    sim_advance_us(30250u);
    CHECK(adc_ring_burst_stopped(NULL) && s_frozen_burst_held && s_idle_handoff_active);

    // Hold foreground until +102 ms (power check due inside pitrac_service() BEFORE
    // shot_step()!) and inject FCS.OVER strictly on the NEW resumed s_idle_ring[] stream!
    sim_advance_us(72000u);
    mock_adc.fcs |= ADC_FCS_OVER_BITS;

    // pitrac_service() calls power_fsm_step() -> adc_5vin_read() FIRST, then shot_step()!
    pitrac_service();
    pitrac_service();

    // Frozen 12 A BURST record MUST survive s_idle_ring[] restart and latch OVERCURRENT!
    CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
    CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_ABORT_FAULT);
    return true;
}

// ===========================================================================
// Test 45 (V153-F2):
//   (a) Healthy split putter shot keeps known-good s_idle_ring[] running
//       continuously through TAIL_WAIT and TAIL_RUN (ZERO mid-shot DMA stop!),
//       then restores full 4,096-sample/ch s_ring[] cleanly AFTER Phase B!
//   (b) If ADC DMA is quarantined (s_ring_dma_unsafe=1 / ADC_5VIN_STALLED)
//       before Phase B launch -> gated_live_launch_phase_b() / inflight_check()
//       MUST refuse Phase B (0 TX pushes, SM0 NEVER enabled)!
// ===========================================================================
static bool wp5_v153_f2_quarantined_adc_blocks_phase_b_and_healthy_keeps_idle_ring(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Healthy putter shot keeps s_idle_ring running through Phase B, then restores s_ring!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        g_dma_reconfig_calls = 0u;
        pitrac_service(); // copies frozen s_ring[], judges OK, enters TAIL_WAIT keeping s_idle_ring!
        // Even an explicit adc_engine_ensure_idle_nb() during TAIL_WAIT MUST keep
        // s_idle_ring[] running while s_shot_adc_owned == true (ZERO mid-shot DMA stop)!
        adc_engine_ensure_idle_nb();
        CHECK(s_idle_handoff_active && adc_ring_supply_healthy());
        CHECK(g_dma_reconfig_calls == 0u); // ZERO mid-shot DMA stop/reconfig before Phase B!

        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        sim_advance_serviced_us(on_time - g_now_us);
        pitrac_service(); // Phase B launches cleanly!
        CHECK(g_sm[0][0].enabled && s_idle_handoff_active && adc_ring_supply_healthy());

        sim_advance_serviced_us(115000u);
        g_irq[0][0] = true;
        cam_rx_push(CAM_WORD_END);
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_FIRED);
        CHECK(!s_idle_handoff_active && s_active_base == s_ring && adc_engine_mode() == ADC_MODE_IDLE);
    }

    // (b) Quarantined ADC DMA before Phase B launch -> Phase B MUST be REFUSED (0 TX, SM0=0)!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service(); // Phase A OK -> TAIL_WAIT

        // Quarantine ADC DMA BEFORE on-time Phase B launch!
        s_ring_dma_unsafe = true;
        s_ring_on         = false;
        s_mode            = ADC_MODE_OFF;
        g_pio0_tx_puts    = 0u;
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);

        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        sim_advance_us(on_time - g_now_us);
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled); // Phase B NEVER launched!
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }
    return true;
}

// V153-F3 / V154-F4: no foreground recovery service between cancellation
// and the absolute 32 ms deadline. Observe the new ring before the 3 ms
// V157-N1 gap limit, then again at 32 ms. Never move the deadline with
// the alarm under test: the first FRESH read must already finish by 32 ms.
static bool check_unserviced_ch1_recovery(uint64_t t_burst0) {
    const uint64_t at_32ms = t_burst0 + STROBE_LIVE_BURST_MAX_US;
    const uint64_t hard_stop = t_burst0 + STROBE_LIVE_BURST_HARD_STOP_US;
    const uint64_t after_stop = burst_stop_alarm_at_us(hard_stop) + 1500u;
    CHECK(g_now_us < after_stop && after_stop < at_32ms);
    sim_advance_us(after_stop - g_now_us);
    CHECK(s_burst_hw_stop_us >= t_burst0 && s_burst_hw_stop_us <= hard_stop + 10u);
    CHECK(s_idle_handoff_active && s_active_start_us >= s_burst_hw_stop_us);
    CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    CHECK(g_now_us < at_32ms);
    sim_advance_us(at_32ms - g_now_us);
    CHECK(g_now_us == at_32ms);
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    return true;
}

// ===========================================================================
// Test 46 (V153-F3):
//   (a) Emergency disarm (strobe_safe_off / strobe_live_disarm) during initial
//       fast-shot pending NB stop + 37,000 us gap -> original recovery alarm
//       STILL fires <= 31,500 us from ch1 loss & restores START_MANY=1, FRESH!
//   (b) Emergency disarm of healthy shot at FIRE +25,000 us with delayed ack
//       AND with alarm allocation failure -> original BURST stop alarm is
//       converted IN PLACE (0 cancel, 0 alloc, deadline <= BURST + 31,500 us,
//       NEVER +56,720 us and NEVER alarm=-1!) and restores START_MANY=1, FRESH!
// ===========================================================================
static bool wp5_v153_f3_cancel_preserves_absolute_32ms_ch1_deadline(void) {
    // (a) Disarm during initial fast-shot pending stop + 37 ms service gap!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());

        g_delay_dma_stop_polls = 4u;
        inject_ball_pass(42.0f);
        pitrac_service(); // pre-BURST alarm armed + NB stop WAIT
        const uint64_t t_loss = g_now_us;
        CHECK(adc_ring_nb_stop_pending() && s_burst_stop_alarm >= 0);

        // Emergency disarm while NB stop is still pending (returns WAIT):
        strobe_live_disarm();
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(s_burst_stop_alarm >= 0); // Recovery alarm MUST NOT be cancelled!

        // 37,000 us unserviced gap -> original recovery alarm fires <= 31,500 us!
        sim_advance_us(37000u);
        CHECK(s_burst_hw_stop_us <= t_loss + STROBE_LIVE_BURST_HARD_STOP_US + 10u);
        CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
        observe_primed_ring_5vin();
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    }

    // (b) Disarm healthy shot at FIRE +25,000 us with delayed ack + alarm alloc fail!
    {
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        const uint64_t t_burst0 = s_ring_t0_us;
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        sim_advance_us(25000u);
        const alarm_id_t orig_alarm = s_burst_stop_alarm;
        CHECK(orig_alarm >= 0);
        g_delay_dma_stop_polls = 4u;
        g_fail_alarm_alloc     = true; // EVEN WITH ALLOC FAILURE!
        strobe_live_disarm();          // emergency cut at FIRE +25,000 us!
        CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(s_burst_stop_alarm == orig_alarm && s_burst_pre_stop_armed);
        CHECK(check_unserviced_ch1_recovery(t_burst0));
    }
    return true;
}

// ===========================================================================
// Test 47 (V153-F4):
//   (a) Live disarm returns SHOT_IDLE while recovery alarm is pending ->
//       adcmode armed (`adc_engine_set_mode(ADC_MODE_ARMED)`) succeeds ->
//       advance 37 ms -> mode MUST stay ADC_MODE_ARMED (never hijacked)!
//   (b) Obsolete pre-stop alarm fires right before dma_clear_errors() during
//       synchronous adc_engine_set_mode(ADC_MODE_ARMED) -> retired no-op,
//       zero interference with ARMED startup!
// ===========================================================================
static bool wp5_v153_f4_retired_pre_stop_alarm_never_hijacks_new_mode(void) {
    // (a) Disarm with pending recovery alarm -> adc_engine_set_mode(ARMED) -> 37 ms later STILL ARMED!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());

        g_delay_dma_stop_polls = 8u;
        inject_ball_pass(42.0f);
        pitrac_service();
        CHECK(adc_ring_nb_stop_pending() && s_burst_stop_alarm >= 0);

        strobe_live_disarm();
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(s_burst_stop_alarm >= 0); // recovery alarm pending

        // Now user invokes `adcmode armed`!
        g_delay_dma_stop_polls = 0u;
        adc_engine_set_mode(ADC_MODE_ARMED);
        CHECK(adc_engine_mode() == ADC_MODE_ARMED && !s_idle_handoff_active);
        CHECK(s_burst_stop_alarm == -1 && !s_burst_pre_stop_armed);

        // Advance 37 ms -> obsolete alarm MUST NOT hijack ARMED to s_idle_ring!
        sim_advance_us(37000u);
        CHECK(adc_engine_mode() == ADC_MODE_ARMED && !s_idle_handoff_active && s_active_base == s_ring);
    }

    // (b) Stale/obsolete alarm fires right before dma_clear_errors() during
    //     adc_engine_set_mode(ADC_MODE_ARMED) -> 100% retired no-op!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());

        g_delay_dma_stop_polls = 8u;
        inject_ball_pass(42.0f);
        pitrac_service();
        const alarm_id_t stale_id = s_burst_stop_alarm;
        CHECK(stale_id >= 0);

        strobe_live_disarm();
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE);

        // Hook dma_clear_errors() to deliver the obsolete alarm callback mid-startup!
        g_delay_dma_stop_polls             = 0u;
        g_obsolete_alarm_id                = stale_id;
        g_obsolete_alarm_hijacked          = false;
        g_fire_obsolete_alarm_on_dma_clear = true;
        adc_engine_set_mode(ADC_MODE_ARMED);
        CHECK(!g_fire_obsolete_alarm_on_dma_clear); // hook actually fired!
        CHECK(!g_obsolete_alarm_hijacked);          // obsolete alarm was a 100% NO-OP before dma_clear_errors()!
        CHECK(adc_engine_mode() == ADC_MODE_ARMED && !s_idle_handoff_active && s_active_base == s_ring);
        CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
    }
    return true;
}

// ===========================================================================
// Test 48 (V153-F5): Exact multi-word in-flight DMA retirement guard test:
//                    With slots 0..1 landed and slots 2..3 issued-but-unretired
//                    (w_now = 4, stale ch5 = 3333 in slot 2), ALL ordinary
//                    readers MUST refuse (avg(1)==false, view==false, history==0)
//                    until slot 2 clears the full 8-word RP2350 DMA write queue
//                    (w_now == 11)!
// ===========================================================================
static bool wp5_v153_f5_multi_word_inflight_dma_guard_rejects_w4_stale(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    for (size_t i = 0u; i < ADC_IDLE_RING_SAMPLES; i++) s_idle_ring[i] = 3333u;
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
    g_irq[0][0] = true;

    g_auto_tick_4ch_ring = false;
    const uint64_t stop_at = burst_stop_alarm_at_us(t_fire + STROBE_LIVE_WATCH_MAX_US);
    if (stop_at > g_now_us) sim_advance_us(stop_at - g_now_us);
    CHECK(adc_ring_burst_stopped(NULL) && s_idle_handoff_active);

    // Exact V153-F5 counterexample: w_now = 4, slots 0..1 landed, slots 2..3 unretired (3333)!
    s_idle_ring[0u] = g_v5_code;
    s_idle_ring[1u] = 500u;
    s_idle_ring[2u] = 3333u;
    s_idle_ring[3u] = 3333u;
    g_idle_ring_w = 4u;
    sync_dma_write_addr();

    uint16_t avg = 0u, h1 = 0u;
    adc_ring_view_t v;
    CHECK(!adc_ring_avg(ADC_CH_DETECT, 1u, &avg));
    CHECK(!adc_ring_view(ADC_CH_DETECT, &v));
    CHECK(adc_ring_history(ADC_CH_DETECT, &h1, 1u) == 0u);
    CHECK(adc_ring_depth() == 0u);

    // Even at w_now = 10 (slot 2 is 8 words behind w_now = still inside 8-word queue!):
    g_idle_ring_w = 10u;
    sync_dma_write_addr();
    CHECK(!adc_ring_avg(ADC_CH_DETECT, 1u, &avg));
    CHECK(!adc_ring_view(ADC_CH_DETECT, &v));

    // At w_now = 11 (slot 2 is 9 words behind w_now -> strictly past 8-word queue!):
    s_idle_ring[2u] = 777u;
    g_idle_ring_w = 11u;
    sync_dma_write_addr();
    CHECK(adc_ring_avg(ADC_CH_DETECT, 1u, &avg) && avg == 777u);
    CHECK(adc_ring_view(ADC_CH_DETECT, &v) && adc_ring_view_at(&v, 0u) == 777u);
    CHECK(adc_ring_history(ADC_CH_DETECT, &h1, 1u) == 1u && h1 == 777u);
    g_auto_tick_4ch_ring = true;
    return true;
}

// ===========================================================================
// Test 49 (V153-F6): Exact counterexample -- Disarm AFTER a healthy SRAM BURST
//                    freeze BEFORE foreground harvest (discarding the frozen
//                    record, even when s_nb_stop_ready was left true earlier!)
//                    -> releases s_frozen_burst_held, restores full 4,096-sample/ch
//                    s_ring[] IDLE ring, and real detect_threshold_sweep()
//                    succeeds on healthy ch5=777 (NO adc_err=1)!
// ===========================================================================
static bool wp5_v153_f6_discarded_frozen_shot_restores_main_ring_and_sweep(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
    g_irq[0][0] = true;

    // Healthy SRAM freeze runs at +28,002 us -> s_frozen_burst_held=true, s_idle_handoff_active=true!
    sim_advance_us(30250u);
    CHECK(adc_ring_burst_stopped(NULL) && s_frozen_burst_held && s_idle_handoff_active);

    // Operator disarms BEFORE foreground harvest (discarding frozen record!):
    strobe_live_disarm();
    pitrac_service();
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE);
    CHECK(!s_frozen_burst_held && !s_nb_stop_ready);
    CHECK(!s_idle_handoff_active && s_active_base == s_ring && adc_engine_mode() == ADC_MODE_IDLE);

    // Prime healthy ch5 = 777 across full s_ring[] and run real detect_threshold_sweep():
    g_idle_ch5_code = 777u;
    sim_advance_us(5000u);
    g_mock_cmp_flip_level = 512u;
    threshold_sweep_t sw;
    CHECK(detect_threshold_sweep(&sw, 0.1f, 0.9f, 8u));
    CHECK(!sw.adc_err && sw.found && sw.adc5_at_flip == 777u);
    return true;
}

// ===========================================================================
// Test 50 (V153-N1): BURST FCS.OVER freeze_flags (0x20) MUST be preserved in
//                    strobe_live_last()->freeze_flags even after IDLE restore!
// ===========================================================================
static bool wp5_v153_n1_burst_freeze_flags_preserved_after_idle_restore(void) {
    strobe_profile_t one;
    memset(&one, 0, sizeof one);
    one.count = 1u; one.width_us[0] = 20u;

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = one;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&one, WAVE_HEALTHY, &t_fire));
    mock_adc.fcs |= ADC_FCS_OVER_BITS; // real BURST FIFO overflow!
    g_irq[0][0] = true;
    sim_advance_us(1000u);
    // Allow immediate primary s_ring[] restore inside gated_live_poll_drain()
    // so live adc_ring_freeze_flags() is overwritten to 0 BEFORE gated_live_analyse()
    // runs, proving s_gated_copy_flags preserves ADC_FREEZE_FIFO_OVER (0x20)!
    adc_engine_set_shot_owned(false);
    pitrac_service();
    pitrac_service();

    CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(strobe_live_last()->readback_err);
    CHECK((strobe_live_last()->freeze_flags & ADC_FREEZE_FIFO_OVER) != 0u); // 0x20 preserved!
    return true;
}

// ===========================================================================
// Test 51 (V154-F1): Exact counterexample -- After healthy putter Phase A watch,
//                    halt the alternate s_idle_ring DMA with READ_ERROR,
//                    BUSY = 0, FCS.OVER (while leaving s_ring_on=true and
//                    s_ring_dma_unsafe=false!). Real adc_5vin_read() returns
//                    ADC_5VIN_STALLED -> adc_ring_supply_healthy() MUST return
//                    false and Phase B MUST be refused (0 TX pushes, SM0 off)!
// ===========================================================================
static bool wp5_v154_f1_halted_dma_bus_err_stalled_blocks_phase_b(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Halted alternate DMA with READ_ERROR, BUSY=0, FCS.OVER, s_ring_dma_unsafe=false!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service(); // Phase A OK -> TAIL_WAIT with s_idle_ring active!
        CHECK(s_idle_handoff_active && adc_ring_supply_healthy());

        // Inject exact V154-F1 hardware state: READ_ERROR | EN, BUSY = 0, FCS.OVER,
        // leaving s_ring_on = true and s_ring_dma_unsafe = false!
        mock_dma.ch[s_ring_dma].ctrl_trig = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_EN_BITS;
        mock_adc.fcs |= ADC_FCS_OVER_BITS;
        CHECK(!s_ring_dma_unsafe && s_ring_on);

        // Real adc_5vin_read() returns STALLED!
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
        CHECK(!adc_ring_supply_healthy());

        // Advance to on-time Phase B launch -> MUST refuse (0 TX pushes, SM0 disabled)!
        g_pio0_tx_puts = 0u;
        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_us(on_time - g_now_us);
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (b) Even BEFORE any adc_5vin_read() call (so s_supply_stalled_latched is
    //     still false!), hardware READ_ERROR / BUSY=0 / FCS.OVER ALONE makes
    //     adc_ring_supply_healthy() return false and blocks Phase B!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service();
        CHECK(!s_supply_stalled_latched && adc_ring_supply_healthy());

        mock_dma.ch[s_ring_dma].ctrl_trig = DMA_CH0_CTRL_TRIG_READ_ERROR_BITS | DMA_CH0_CTRL_TRIG_EN_BITS;
        CHECK(!adc_ring_supply_healthy());

        g_pio0_tx_puts = 0u;
        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_us(on_time - g_now_us);
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
    }
    return true;
}

// ===========================================================================
// Test 52 (V154-F2): Exact counterexample -- Fault (FCS.OVER) on the resumed
//                    4-ch s_idle_ring stream while conversion is still in
//                    flight (READY == 0) with ch1=0, ch2=3200:
//                    adc_restart_idle_handoff_ring() MUST prove READY==1 and
//                    empty FIFO before touching AINSEL/RROBIN; on NOT_READY it
//                    quarantines (ADC_5VIN_STALLED, NEVER FRESH 5.15751 V!)
//                    while STILL preserving frozen s_ring[] 12 A OVERCURRENT!
//                    Matched quiescent control (READY==1) returns FRESH 0.000 V!
// ===========================================================================
static bool wp5_v154_f2_handoff_restart_not_ready_quarantines_preserves_12a_oc(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) NOT_READY during alternate-ring restart -> quarantines to STALLED
    //     (NEVER reports FRESH 5.15751 V!) AND still latches FAULT_STROBE_OVERCURRENT!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_OVERCURRENT_12A, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        CHECK(adc_ring_burst_stopped(NULL) && s_frozen_burst_held && s_idle_handoff_active);

        // Inject FCS.OVER on resumed s_idle_ring with READY stuck low (in-flight
        // conversion!) and ch1=0 V, mic/ch2=3200 (~5.16 V if shifted!):
        g_v5_code             = 0u;
        g_idle_mic_code       = 3200u;
        g_adc_ready_stuck_low = true;
        mock_adc.cs &= ~ADC_CS_READY_BITS;
        mock_adc.fcs |= ADC_FCS_OVER_BITS;

        float v5 = 9.99f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
        CHECK(s_ring_dma_unsafe && !s_idle_handoff_active);
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED); // NEVER FRESH 5.15751 V!
        // Frozen 12 A BURST record MUST still be held intact!
        CHECK(s_frozen_burst_held && adc_ring_burst_stopped(NULL));

        // Now shot_step() judges the preserved frozen 12 A record -> OVERCURRENT!
        pitrac_service();
        pitrac_service();
        CHECK(fault_current() == FAULT_STROBE_OVERCURRENT);
        CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    }

    // (b) Matched quiescent control (READY == 1, FIFO empty) with ch1=0 V ->
    //     first read INVALID (triggers clean restart), next read FRESH 0.00000 V!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        CHECK(s_idle_handoff_active);

        g_v5_code = 0u;
        mock_adc.fcs |= ADC_FCS_OVER_BITS;
        float v5 = 9.99f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_INVALID); // restarts cleanly on s_idle_ring!
        CHECK(!s_ring_dma_unsafe && s_idle_handoff_active);
        sim_advance_us(1100u); // allow restarted s_idle_ring[] to pass <1,048 us priming window (V162-F1)
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK(v5 >= 0.0f && v5 < 0.001f); // FRESH 0.00000 V!
    }
    return true;
}

// ===========================================================================
// Test 53 (V154-F3): Exact counterexample -- 520 issued words, first 512
//                    retired with ch1 = 3038 (4.89641 V < V5_MIN_SUSTAINED 4.90 V),
//                    final 8 slots [512..519] unretired holding stale 4095!
//                    adc_5vin_from_ring() MUST withhold ALL 8 in-flight words
//                    (returning 3038 = 4.89641 V, NEVER 4.90930 V!), AND
//                    adc_5vin_read() MUST wait for >= 524 issued words!
// ===========================================================================
static bool wp5_v154_f3_5vin_read_8_word_inflight_guard_rejects_4v909_stale(void) {
    reset_all(true);
    g_auto_tick_4ch_ring = false;

    // Direct adc_5vin_from_ring() check across all 4 alignments w = 520..523:
    for (size_t w = 520u; w <= 523u; w++) {
        for (size_t i = 0u; i < ADC_RING_SAMPLES; i++) s_ring[i] = 4095u;
        // All slots strictly before (w - ADC_RING_INFLIGHT_WORDS) have retired with ch1=3038;
        // final 8 slots [w - 8 .. w - 1] remain unretired holding stale prior-gen 4095!
        for (size_t i = 0u; i < w - ADC_RING_INFLIGHT_WORDS; i++) {
            s_ring[i] = ((i % 4u) == 0u) ? 3038u : 100u;
        }
        uint16_t code = 0u;
        CHECK(adc_5vin_from_ring(s_ring, ADC_RING_SAMPLES - 1u, w, 4u, 0u,
                                 V5IN_FRESH_SAMPLES, false, &code) == ADC_5VIN_FRESH);
        CHECK(code == 3038u);
        const float v = adc_code_to_volts(code) * V5IN_DIVIDER * s_5vin_scale;
        CHECK(v < 4.90f && v > 4.89f); // 4.89641 V, NEVER 4.90930 V!
    }

    // Production adc_5vin_read() wait check: with g_v5_code = 3038, requires
    // 524 raw words (> 520) and returns FRESH 4.89641 V < 4.90 V!
    g_auto_tick_4ch_ring = true;
    g_v5_code = 3038u;
    float v5 = 0.0f;
    CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
    CHECK(v5 < 4.90f && v5 > 4.89f);
    return true;
}

// ===========================================================================
// Test 54 (V154-F4): Exact counterexample -- Automatic in-flight supervision
//                    abort (Pi sense dropped at FIRE +25,000 us during putter
//                    watch) with delayed DMA-stop ack AND replacement alarm
//                    allocation failure -> strobe cuts immediately, original
//                    BURST recovery alarm STAYS armed (NEVER cancelled to -1!),
//                    and ch1 resumes <= 31,500 us from BURST entry with
//                    START_MANY = 1 and ADC_5VIN_FRESH!
// ===========================================================================
static bool wp5_v154_f4_auto_pi_loss_preserves_recovery_alarm_on_alloc_fail(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    const uint64_t t_burst0 = s_ring_t0_us;
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

    sim_advance_us(25000u);
    const alarm_id_t orig_alarm = s_burst_stop_alarm;
    CHECK(orig_alarm >= 0);

    // Drop Pi sense (automatic in-flight supervision abort) with delayed DMA ack
    // AND alarm allocation failure!
    g_delay_dma_stop_polls     = 4u;
    g_fail_alarm_alloc         = true;
    g_pin[PIN_PI_3V3_SENSE].in = false;
    pitrac_service();

    // Strobe MUST be cut immediately AND original alarm MUST remain armed (NOT -1)!
    CHECK(!g_sm[0][0].enabled && !strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(s_burst_stop_alarm == orig_alarm && s_burst_pre_stop_armed);

    CHECK(check_unserviced_ch1_recovery(t_burst0));
    return true;
}

// ===========================================================================
// Test 55 (V154-F5): Exact counterexample -- Explicit live disarm right at the
//                    existing stop deadline, delivering the real due recovery
//                    ISR on BOTH sides of the convert-to-stop boundary:
//                    (a) ISR fires right BEFORE atomic convert+stop enters ->
//                        foreground sees IDLE already resumed and does NOT
//                        stop the new stream!
//                    (b) ISR fires at the VERY FIRST unmask right AFTER atomic
//                        convert+stop commits -> ISR completes recovery and
//                        foreground poll does NOT undo it!
//                    In BOTH cases after 37 ms gap: START_MANY=1, ADC_5VIN_FRESH!
// ===========================================================================
static bool wp5_v154_f5_atomic_convert_and_stop_survives_boundary_irq(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    for (int side = 0; side < 2; side++) {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        // Hold due alarm pending right at its scheduled deadline:
        g_alarm_suppress = true;
        sim_advance_us(31500u);
        CHECK(s_burst_stop_alarm >= 0 && !adc_ring_burst_stopped(NULL));

        g_delay_dma_stop_polls = 2u;
        if (side == 0) {
            // Side A: Due recovery alarm fires right before atomic convert+stop!
            // adc_ring_convert_and_begin_nb_stop(false) MUST return 0 and NEVER
            // stop the newly recovered healthy IDLE stream!
            g_alarm_suppress = false;
            fire_due_alarms_at(g_now_us);
            adc_ring_release_frozen_burst();
            CHECK(adc_ring_convert_and_begin_nb_stop(false) == 0);
            CHECK(!adc_ring_nb_stop_pending());
            CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
        } else {
            // Side B: Exact V154-F5 boundary -- deliver the real due recovery
            // interrupt on the VERY FIRST PRIMASK unmask inside
            // adc_engine_ensure_idle_nb()! Because conversion and stop commit
            // share ONE IRQ-masked section, the ISR cannot split them to leave
            // the newly recovered stream stopped with alarm=-1!
            adc_ring_release_frozen_burst();
            g_v154_f5_unmask_fires      = 0u;
            g_fire_due_alarms_on_unmask = true;
            adc_engine_ensure_idle_nb();
            CHECK(g_v154_f5_unmask_fires >= 1u);
            CHECK(!adc_ring_nb_stop_pending());
        }

        // Advance 37,000 us with NO foreground service -> newly recovered IDLE
        // stream MUST STILL be running (START_MANY=1, ADC_5VIN_FRESH)!
        sim_advance_us(37000u);
        CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
        CHECK(adc_engine_mode() == ADC_MODE_IDLE && s_ring_on);
        observe_primed_ring_5vin();
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    }
    return true;
}

// ===========================================================================
// Test 56 (V155-F1): Exact counterexamples --
//   (a) Stalled converter on resumed s_idle_ring after valid Phase A
//       (START_MANY=1, DMA EN|BUSY, w==0, zero DMA/FCS errors, NO adc_5vin_read
//       poll!) -> adc_ring_supply_healthy() == false, 0 Phase B TX, SM0 off!
//   (b) Moving writer with conversion-error-tagged ch1 words (0x8000) ->
//       adc_5vin_read() == ADC_5VIN_INVALID, adc_ring_supply_healthy() == false,
//       0 Phase B TX, SM0 off!
//   (c) Healthy moving control still launches Phase B cleanly!
// ===========================================================================
static bool wp5_v155_f1_stalled_converter_and_invalid_5vin_block_phase_b(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Stalled converter (w==0, DMA EN|BUSY, START_MANY=1, NO adc_5vin_read poll!)
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_v155_f1_stall_idle_dma = true; // converter stalls immediately after handoff (w stays 0)!
        sim_advance_us(30250u);
        CHECK(s_idle_handoff_active && g_idle_ring_w == 0u);
        CHECK((mock_adc.cs & ADC_CS_START_MANY_BITS) != 0u);
        CHECK((mock_dma.ch[s_ring_dma].ctrl_trig & (DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS)) ==
              (DMA_CH0_CTRL_TRIG_EN_BITS | DMA_CH0_CTRL_TRIG_BUSY_BITS));
        CHECK(!s_supply_stalled_latched); // NO adc_5vin_read() poll ran!

        // Without any adc_5vin_read() poll: adc_ring_supply_healthy() MUST be false!
        CHECK(!adc_ring_supply_healthy());
        g_pio0_tx_puts = 0u;
        pitrac_service(); // analyses Phase A -> enters TAIL_WAIT!
        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_us(on_time - g_now_us);
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled); // Phase B NEVER launched!
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (b) Moving writer with conversion-error-tagged ch1 words -> ADC_5VIN_INVALID -> B blocked!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_v5_code = (uint16_t)(3220u | 0x8000u); // conversion-error bit set on ch1!
        sim_advance_us(30250u);
        pitrac_service();

        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_INVALID);
        CHECK(s_supply_stalled_latched);
        CHECK(!adc_ring_supply_healthy());

        g_pio0_tx_puts = 0u;
        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_us(on_time - g_now_us);
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    }
    return true;
}

// ===========================================================================
// Test 57 (V155-F2): Exact counterexample -- At end of healthy split shot,
//                    hold old ch1 conversion in flight (READY == 0) across the
//                    25 us NOT_READY timeout during primary s_ring[] restore!
//                    adc_ring_nb_stop_poll() MUST quarantine (ADC_NB_STOP_FAIL,
//                    s_ring_dma_unsafe=true, ADC_5VIN_STALLED) and NEVER
//                    publish a phase-rotated primary ring (FRESH 5.15751 V)!
//                    Quiescent control returns FRESH 0.00000 V!
// ===========================================================================
static bool wp5_v155_f2_primary_ring_restore_not_ready_quarantines(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) NOT_READY during primary s_ring[] restore -> quarantines to STALLED!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service();

        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_us(on_time - g_now_us);
        pitrac_service();
        sim_advance_us(115000u);
        g_irq[0][0] = true;
        cam_rx_push(CAM_WORD_END);

        // Hold READY == 0 right as Phase B ends and primary s_ring[] restore begins!
        g_v5_code             = 0u;
        g_idle_mic_code       = 3200u;
        g_adc_ready_stuck_low = true;
        mock_adc.cs &= ~ADC_CS_READY_BITS;
        pitrac_service(); // finishes Phase B -> SHOT_LOGGING
        pitrac_service(); // SHOT_LOGGING -> SHOT_IDLE: initiates s_idle_ring -> s_ring NB stop (WAIT on READY==0)
        sim_advance_us(30u); // past 25 us NOT_READY timeout!
        pitrac_service();
        pitrac_service();

        // MUST quarantine rather than publish a rotated primary ring!
        CHECK(s_ring_dma_unsafe);
        CHECK(adc_engine_mode() == ADC_MODE_OFF);
        CHECK((adc_ring_freeze_flags() & ADC_FREEZE_NOT_READY) != 0u);
        float v5 = 9.99f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED); // NEVER FRESH 5.15751 V!
    }

    // (b) Matched quiescent control (READY == 1) with ch1=0 -> primary ring
    //     restored cleanly, adc_5vin_read() returns FRESH 0.00000 V!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service();
        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_us(on_time - g_now_us);
        pitrac_service();
        sim_advance_us(115000u);
        g_irq[0][0] = true;
        cam_rx_push(CAM_WORD_END);
        g_v5_code = 0u;
        pitrac_service();
        pitrac_service();

        CHECK(!s_ring_dma_unsafe && !s_idle_handoff_active && s_active_base == s_ring);
        float v5 = 9.99f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK(v5 >= 0.0f && v5 < 0.001f); // FRESH 0.00000 V!
    }
    return true;
}

// ===========================================================================
// Test 58 (V155-F3): Exact counterexample -- 2,082 us preemption + full lap
//                    of 1,024-word s_idle_ring (with AND without FCS.OVER!)
//                    between selection and closing bracket of adc_5vin_read()
//                    -> MUST NOT return FRESH (returns ADC_5VIN_INVALID,
//                    latches unhealthy, restarts on FCS.OVER)!
//                    Unpreempted control returns FRESH cleanly!
// ===========================================================================
static bool wp5_v155_f3_5vin_read_closing_bracket_rejects_sum_wrap_and_fcs_over(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    for (int with_fcs = 0; with_fcs < 2; with_fcs++) {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        CHECK(s_idle_handoff_active);

        // Prime s_idle_ring[] cleanly (> 524 words observed advancing while
        // shot_busy() == true) so adc_5vin_read() takes the V161-F2 1-word
        // live-motion fast path: call #0 = initial snapshot r, call #1 = 1-word
        // live-motion wait snapshot cur, call #2 (countdown 2) = closing bracket!
        sim_advance_serviced_us(1500u);
        g_v155_f3_snap_countdown       = 2u;
        g_v155_f3_inject_fcs_over      = (with_fcs != 0);
        g_v155_f3_wrap_on_closing_snap = true;

        float v5 = 9.99f;
        const adc_5vin_status_t st = adc_5vin_read(&v5);
        CHECK(!g_v155_f3_wrap_on_closing_snap); // closing-bracket hook fired!
        CHECK(st == ADC_5VIN_INVALID);          // MUST reject wrap / FCS.OVER, NEVER FRESH!
        CHECK(s_supply_stalled_latched);

        // Clean unpreempted control succeeds once restarted s_idle_ring[] passes
        // its <1,048 us priming window (V162-F1):
        sim_advance_us(1100u);
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
    }
    return true;
}

// ===========================================================================
// Test 59 (V155-F4 + N1): Exact counterexample -- Disarm a healthy putter shot
//                         1 us before its stop deadline, delivering the due
//                         BURST interrupt right at adc_ring_release_frozen_burst()
//                         unmask -> atomic discard-and-convert redirects the
//                         alarm to recovery so s_frozen_burst_held stays 0,
//                         primary s_ring[] restores cleanly, and real
//                         detect_threshold_sweep() succeeds at 777!
//                         Also verifies V155-N1 retarget frozen-gen enforcement!
// ===========================================================================
static bool wp5_v155_f4_disarm_at_release_unmask_never_recreates_frozen_held(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Due interrupt delivered at exact adc_ring_release_frozen_burst() unmask (1 us before stop)!
    for (int side = 0; side < 2; side++) {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

        g_alarm_suppress = true;
        sim_advance_us(31500u); // due right now!
        CHECK(s_burst_stop_alarm >= 0 && !s_frozen_burst_held);

        if (side == 0) {
            // Side 0: ISR fires right BEFORE disarm (frozen held, then released)
            g_alarm_suppress = false;
            fire_due_alarms_at(g_now_us);
            CHECK(s_frozen_burst_held);
            strobe_live_disarm();
        } else {
            // Side 1: Exact V155-F4 -- ISR fires UNCONDITIONALLY at the exact
            // unmask of adc_ring_release_frozen_burst() inside strobe_safe_off()
            // (skipping only strobe_phase_b_irq_disarm()'s earlier unmask #1)!
            g_v154_f5_unmask_fires          = 0u;
            g_fire_due_alarms_unmask_skip   = 1u;
            g_fire_due_alarms_unconditional = true;
            g_fire_due_alarms_on_unmask     = true;
            strobe_live_disarm();
            CHECK(g_v154_f5_unmask_fires >= 1u);
        }

        // Complete shot logging + service -> MUST reach SHOT_IDLE with held=0,
        // primary s_ring[] restored, and real detect_threshold_sweep() == 777!
        for (int k = 0; k < 5; k++) pitrac_service();
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(!s_frozen_burst_held);
        CHECK(!s_idle_handoff_active && s_active_base == s_ring && adc_engine_mode() == ADC_MODE_IDLE);

        g_idle_ch5_code = 777u;
        sim_advance_us(5000u);
        g_mock_cmp_flip_level = 512u;
        threshold_sweep_t sw;
        CHECK(detect_threshold_sweep(&sw, 0.1f, 0.9f, 8u));
        CHECK(!sw.adc_err && sw.found && sw.adc5_at_flip == 777u);
    }

    // (b) V155-N1 diagnostic control: inconsistent s_frozen_burst_gen != gen
    //     while s_frozen_burst_held == true -> BOTH adc_ring_burst_stopped()
    //     and adc_ring_retarget_burst_stop() reject the mismatch!
    {
        reset_all(true);
        s_frozen_burst_held = true;
        s_frozen_burst_gen  = 99u;
        s_burst_hw_stopped  = true;
        s_burst_hw_stop_gen = 42u;
        s_ring_gen          = 42u;
        CHECK(!adc_ring_burst_stopped(NULL));
        CHECK(adc_ring_retarget_burst_stop(42u, g_now_us + 1000u) != ADC_RETARGET_ALREADY_STOPPED);
    }
    return true;
}

// ===========================================================================
// Test 60 (V156-F1): Exact counterexamples --
//   (a) Post-priming stall BEFORE Phase B launch: converter advances to index
//       136 after a healthy watched phase, then stalls (START_MANY=1, DMA
//       EN|BUSY, zero DMA/FCS errors, zero adc_5vin_read() poll!). Regular
//       service steps across 4,734 us -> adc_ring_supply_healthy() == false
//       (>= 3,000 us recency expiry), 0 Phase B TX pushes, SM0 disabled!
//   (b) Post-launch stall DURING Phase B (TAIL_RUN): converter stalls at index
//       472 after a healthy Phase B launch -> inflight_check() cuts Phase B
//       within 3,000 us (SM0 disabled well before 30,008 us)!
//   (c) Healthy moving control launches and completes Phase B cleanly!
// ===========================================================================
static bool wp5_v156_f1_post_priming_stall_blocks_and_cuts_phase_b(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Stall at index 136 after priming, before Phase B launch (no adc_5vin_read poll!)
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        // Advance 30,272 us so s_idle_ring starts and primes ~136 words:
        sim_advance_us(30272u);
        pitrac_service(); // drains Phase A -> enters TAIL_WAIT; healthy right now!
        CHECK(s_idle_handoff_active && adc_ring_supply_healthy());
        CHECK(s_active_total_w >= 120u);

        // Now stall converter at its primed index (START_MANY=1, DMA EN|BUSY,
        // zero DMA/FCS errors, NO forced adc_5vin_read() poll!).
        const size_t stalled_idx = g_idle_ring_w;
        g_v155_f1_stall_idle_dma = true;
        g_pio0_tx_puts = 0u;

        // Drive regular service steps across the ~4,734 us wait up to Phase B launch:
        // verify adc_ring_supply_healthy() turns false at 3,000 us expiry BEFORE
        // the shot aborts & restores primary s_ring[], and Phase B NEVER launches!
        const uint64_t t_stall = g_now_us;
        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        bool saw_unhealthy = false;
        while (g_now_us < on_time && shot_state() != SHOT_IDLE) {
            sim_advance_us(100u);
            if (!saw_unhealthy && (g_now_us - t_stall) >= V5IN_FRESH_TIMEOUT_US) {
                CHECK(g_idle_ring_w == stalled_idx);
                CHECK(!adc_ring_supply_healthy());
                saw_unhealthy = true;
            }
            pitrac_service();
        }
        pitrac_service();
        CHECK(saw_unhealthy);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled); // Phase B NEVER launched!
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (b) Stall AFTER healthy Phase B launch (TAIL_RUN) -> cut within 3,000 us!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service(); // TAIL_WAIT

        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_serviced_us(on_time - g_now_us);
        pitrac_service(); // Phase B launches cleanly!
        CHECK(g_sm[0][0].enabled && adc_ring_supply_healthy());

        // Stall converter right after healthy launch (NO adc_5vin_read() poll!):
        const uint64_t t_stall = g_now_us;
        const size_t stalled_idx = g_idle_ring_w;
        g_v155_f1_stall_idle_dma = true;

        // Drive regular 100 us service steps for 3,500 us (well below 30,008 us!):
        for (int k = 0; k < 35 && g_sm[0][0].enabled; k++) {
            sim_advance_us(100u);
            pitrac_service();
        }
        CHECK(g_idle_ring_w == stalled_idx);
        CHECK(!g_sm[0][0].enabled);
        CHECK((g_now_us - t_stall) <= 3500u); // cut promptly at 3,000 us expiry!
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (c) Healthy moving stream launches and completes Phase B cleanly!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service();
        const uint64_t on_time = t_fire + 35004u - 3u + 5u;
        if (on_time > g_now_us) sim_advance_serviced_us(on_time - g_now_us);
        pitrac_service();
        CHECK(g_sm[0][0].enabled && adc_ring_supply_healthy());
        sim_advance_serviced_us(115000u);
        g_irq[0][0] = true;
        cam_rx_push(CAM_WORD_END);
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_FIRED);
    }
    return true;
}

// ===========================================================================
// Test 61 (V156-F2): Exact counterexamples --
//   (a) Normal in-flight conversion at synchronous shot_arm_live() (IDLE ->
//       ARMED) with ch1=0, ch2=3200: adc_quiesce_sync() proves bounded READY==1
//       and empty FIFO before AINSEL/RROBIN -> adc_5vin_read() returns
//       FRESH 0.00000 V (NEVER FRESH 5.15751 V from ch2!).
//   (b) Normal in-flight conversion at synchronous shot_arm_live() with healthy
//       ch1=3220 (5.19 V), ch2=100 (0.161 V), Pi present: through 700 ms of
//       real unchanged power_fsm.c supervision (> 500 ms debounce!), supply
//       reads FRESH ~5.19 V, fault stays FAULT_NONE, latch stays HIGH (NEVER
//       FRESH 0.16117 V / FAULT_SUPPLY_LOST!).
//   (c) Permanently stuck READY==0 during shot_arm_live() -> refuses cleanly
//       without hanging, quarantines (s_ring_dma_unsafe=true, ADC_5VIN_STALLED),
//       never publishes a phase-rotated readable generation!
// ===========================================================================
static bool wp5_v156_f2_sync_arm_proves_ready_before_rephase_and_protects_pi(void) {
    // (a) In-flight conversion at shot_arm_live(): ch1=0, ch2=3200 -> FRESH 0.00000 V!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_v5_code               = 0u;
        g_v156_f2_ch2_code      = 3200u;
        g_v156_f2_inflight_conv = true;
        g_v156_f2_conv_polls    = 2u;

        CHECK(shot_arm_live());
        CHECK(!g_v156_f2_phase_shifted);
        CHECK(!s_ring_dma_unsafe && adc_engine_mode() == ADC_MODE_ARMED && adc_ring_running());

        float v5 = 9.99f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK(v5 >= 0.0f && v5 < 0.001f); // FRESH 0.00000 V, NEVER 5.15751 V!
    }

    // (b) In-flight conversion at shot_arm_live(): healthy ch1=3220 (5.19 V),
    //     ch2=100 (0.161 V), Pi present -> real power_fsm.c keeps latch HIGH!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_v5_code               = 3220u;
        g_v156_f2_ch2_code      = 100u;
        g_v156_f2_inflight_conv = true;
        g_v156_f2_conv_polls    = 2u;

        CHECK(shot_arm_live());
        CHECK(!g_v156_f2_phase_shifted);

        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK(v5 > 5.15f && v5 < 5.25f); // FRESH ~5.19 V, NEVER 0.16117 V!

        // Run real unchanged power_fsm.c across 700 ms (> 500 ms debounce):
        for (int i = 0; i < 14; i++) {
            sim_advance_us(50000u);
            pitrac_service();
        }
        CHECK(fault_current() == FAULT_NONE);
        CHECK(power_fsm_state() == PS_RUNNING);
        CHECK(gpio_get_out_level(PIN_LATCH_CONTROL)); // Pi latch stays HIGH!
    }

    // (c) Permanently stuck READY==0 during shot_arm_live() -> bounded refusal + quarantine!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_v5_code             = 0u;
        g_v156_f2_ch2_code    = 3200u;
        g_adc_ready_stuck_low = true;
        mock_adc.cs &= ~ADC_CS_READY_BITS;

        const uint64_t t_before = g_now_us;
        CHECK(!shot_arm_live());
        CHECK((g_now_us - t_before) <= 100u); // strictly bounded (no infinite READY spin!)
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(s_ring_dma_unsafe);
        CHECK(!adc_ring_running());
        float v5 = 9.99f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED); // NEVER FRESH 5.15751 V!
    }
    return true;
}

// ===========================================================================
// Test 62 (V157-N1): Exact counterexample -- 24 us of unseen writer progress
//                    to index ~140, then stall + 4,722 us of omitted
//                    foreground service until Phase B launch window!
//                    On resumption, obs #1 sees long observation gap (>= 3 ms)
//                    -> gap_unconfirmed=true -> adc_ring_supply_healthy()=false;
//                    obs #2 on stalled writer sees no ch1 advance -> STILL
//                    false, 0 Phase B TX pushes, SM0 off!
//                    Moving control confirms on obs #2 and recovers health=1!
// ===========================================================================
static bool wp5_v157_n1_long_unobserved_gap_stalled_writer_blocks_phase_b(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Unseen progress + stall + 4,722 us omitted service -> Phase B REFUSED!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service(); // enters TAIL_WAIT; prev_obs recorded here!
        CHECK(s_idle_handoff_active && adc_ring_supply_healthy());

        // 24 us of unseen writer progress (12 words), then stall completely,
        // and OMIT foreground service for 4,722 us until Phase B launch window!
        sim_advance_us(24u);
        g_v155_f1_stall_idle_dma = true;
        sim_advance_us(4722u);

        // Obs #1 right at launch window sees long observation gap -> gap_unconfirmed!
        CHECK(!adc_ring_supply_healthy());
        CHECK(s_active_gap_unconfirmed);
        // Obs #2 (10 us later, stalled) still sees no ch1 advance -> still false!
        sim_advance_us(10u);
        CHECK(!adc_ring_supply_healthy());

        g_pio0_tx_puts = 0u;
        pitrac_service();
        // Inside launch window, stalled writer is still parked (0 TX pushes, SM0 off)!
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        // Past s_gated_tail_max_start_us (30 us window), aborts cleanly with 0 TX pushes!
        sim_advance_us(40u);
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (b) Moving control after a 4,722 us gap: obs #1 flags gap_unconfirmed,
    //     obs #2 (10 us later, ch1 advances!) clears gap_unconfirmed -> healthy!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30250u);
        pitrac_service();
        CHECK(s_idle_handoff_active && adc_ring_supply_healthy());

        // Long 4,722 us unobserved gap on a HEALTHY moving writer:
        sim_advance_us(4722u);
        CHECK(!adc_ring_supply_healthy());  // obs #1 flags long gap
        CHECK(s_active_gap_unconfirmed);
        sim_advance_us(10u);
        CHECK(adc_ring_supply_healthy());   // obs #2 sees fresh ch1 advance -> healthy!
        CHECK(!s_active_gap_unconfirmed);
    }
    return true;
}

static uint32_t v158_f1_pins_high(uint64_t cyc, void *ctx) {
    (void)ctx; (void)cyc;
    return (1u << 10u); // camera exposure HIGH on GPIO10
}

// ===========================================================================
// Test 63 (V158-F1): Exact counterexamples -- Admitted Pi `off` AND `forceoff
//                    confirm` under 35 ms USB CDC back-pressure during BOTH
//                    watched Phase A (`[18,4972,18,0]`, next rise +5,004 us)
//                    AND tail Phase B (`[16,29972,16,29972]`, next rise +30,003 us)
//                    MUST park strobe synchronously via strobe_safe_off() BEFORE
//                    any USB acknowledgement -> 0 post-request GPIO25 rising
//                    edges, SM0 disabled BEFORE handler returns, Pi confirmation
//                    rule (`forceoff` without `confirm` refused) and orderly
//                    latch sequencing preserved!
// ===========================================================================
static bool wp5_v158_f1_power_stops_park_strobe_before_usb_ack(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // 4 subcases: (phase_b = 0..1) x (forceoff = 0..1)
    for (int phase_b = 0; phase_b < 2; phase_b++) {
        for (int is_force = 0; is_force < 2; is_force++) {
            reset_all(true);
            CHECK(arm_and_prove_live_gate(93u));
            shot_cfg_t cfg; shot_cfg_default(&cfg);
            cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());
            inject_ball_pass(20.0f);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            uint64_t t_fire = 0u;
            CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

            if (phase_b) {
                g_irq[0][0] = true;
                sim_advance_us(30250u);
                pitrac_service();
                const uint64_t on_time = t_fire + 35004u - 3u + 5u;
                sim_advance_serviced_until(on_time);
                pitrac_service();
                CHECK(g_sm[0][0].enabled && shot_state() == SHOT_FIRING);
            } else {
                CHECK(g_sm[0][0].enabled && shot_state() == SHOT_FIRING);
            }

            // Verify Pi confirmation rule: `forceoff` WITHOUT `confirm` is refused!
            {
                char w0[] = "forceoff";
                char *av_bad[1] = { w0 };
                int ac_bad = 1;
                CHECK(!pi_rule_admits(&ac_bad, av_bad));
            }

            // Set up real assembled PIO simulator (Phase A strobe_burst or Phase B strobe_tail)
            // positioned 1,000 us after the first pulse with next rise scheduled inside 35 ms!
            bool irq_arr[8] = {0};
            pio_sim_t psm;
            pio_sim_init(&psm, irq_arr);
            psm.pins          = v158_f1_pins_high;
            psm.set_base      = PIN_STROBE_PULSE;
            psm.set_count     = 1u;
            psm.sideset_base  = PIN_STROBE_PULSE;
            psm.sideset_count = 1u;
            psm.sideset_opt   = true;
            psm.out_base      = PIN_STROBE_PULSE;
            psm.out_count     = 1u;
            psm.in_base       = PIN_CAM_TRIGGER;
            psm.in_count      = 1u;
            psm.jmp_pin       = PIN_CAM_TRIGGER;
            psm.clkdiv        = 1u;
            psm.enabled       = true;
            if (!phase_b) {
                pio_sim_load(&psm, strobe_burst_program_instructions,
                             (unsigned)count_of(strobe_burst_program_instructions), 20u);
                psm.pc = 20u;
                pio_sim_tx_push(&psm, 18u);
                pio_sim_tx_push(&psm, 4972u);
                pio_sim_tx_push(&psm, 18u);
                pio_sim_tx_push(&psm, 0u);
            } else {
                const unsigned tail_off = 19u - (unsigned)count_of(strobe_tail_program_instructions);
                pio_sim_load(&psm, strobe_tail_program_instructions,
                             (unsigned)count_of(strobe_tail_program_instructions), tail_off);
                psm.pc = tail_off;
                pio_sim_tx_push(&psm, 16u);
                pio_sim_tx_push(&psm, 29972u);
                pio_sim_tx_push(&psm, 16u);
                pio_sim_tx_push(&psm, 29972u);
                pio_sim_tx_push(&psm, 0u);
            }
            // Clock past first pulse (1,000 us in -> next pulse is +4,000 or +29,000 us away!)
            for (uint32_t k = 0u; k < 1000u; k++) pio_sim_step(&psm);

            // Arm 35 ms USB CDC back-pressure and run VERBATIM production Pi power handler!
            s_from_pi                     = true;
            g_v158_f1_usb_backpressure    = true;
            g_v158_f1_usb_writes          = 0u;
            g_v158_f1_sm0_on_at_usb_write = false;
            g_v158_f1_post_rises          = 0u;
            g_v158_f1_pio                 = &psm;

            if (!is_force) {
                char w0[] = "off";
                char *av[1] = { w0 };
                int ac = 1;
                CHECK(pi_rule_admits(&ac, av));
                cmd_off(ac, av);
            } else {
                char w0[] = "forceoff", w1[] = "confirm";
                char *av[2] = { w0, w1 };
                int ac = 2;
                CHECK(pi_rule_admits(&ac, av));
                CHECK(ac == 1);
                cmd_forceoff(ac, av);
            }
            s_from_pi                  = false;
            g_v158_f1_usb_backpressure = false;
            g_v158_f1_pio              = NULL;

            // SM0 MUST already be disabled BEFORE handler returns (ZERO post-request rises!)
            CHECK(!g_sm[0][0].enabled);
            CHECK(gpio_get_function(PIN_STROBE_PULSE) == GPIO_FUNC_SIO);
            CHECK(!g_v158_f1_sm0_on_at_usb_write);
            CHECK(g_v158_f1_post_rises == 0u);
            CHECK(g_v158_f1_usb_writes == 0u); // zero blocking USB ack while shot_busy()!

            // Verify power FSM honors orderly shutdown (latch stays HIGH while Pi is up)
            // vs forceoff (latch drops immediately on next power_fsm_step)!
            pitrac_service();
            if (!is_force) {
                CHECK(power_fsm_state() == PS_SHUTTING_DOWN);
                CHECK(gpio_get_out_level(PIN_LATCH_CONTROL)); // orderly: Pi latch stays HIGH!
            } else {
                CHECK(power_fsm_state() == PS_STANDBY);
                CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
            }
        }
    }
    return true;
}

// ===========================================================================
// Test 64 (V158-F3): Exact counterexample -- Healthy putter shot with 3,015 us
//                    of simulated CPU work charged for copying + analysing the
//                    15,081 watched samples (reaching FIRE +33,025 us, before
//                    the +35,004 us launch window):
//                    (a) Healthy moving writer sets gap_unconfirmed=1 after the
//                        3,015 us CPU work, stays parked (does NOT disarm live!),
//                        earns its second confirmation on the next service tick,
//                        and launches Phase B cleanly inside +35,004..35,031 us!
//                    (b) Stalled writer under the same gap STILL never confirms
//                        (0 Phase B pushes, SM0 off)!
// ===========================================================================
static bool wp5_v158_f3_healthy_3015us_analysis_confirms_and_launches_tail(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Healthy moving writer with 3,015 us simulated copy+analysis work
    //     (FIRE +28,010 -> +31,025 us): gated_live_analyse() observes
    //     ADC_SUPPLY_NEEDS_CONFIRM, parks cleanly in TAIL_WAIT (0 pushes,
    //     does NOT disarm live!), earns its second confirmation on the next
    //     service tick (+10 us), and launches Phase B early into pre_wait!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(28030u);
        CHECK(s_idle_handoff_active);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);

        // Charge 3,015 us CPU work (now FIRE +31,053 us -> triggers gap_unconfirmed!)
        g_pio0_tx_puts = 0u;
        sim_advance_us(3015u);
        g_auto_tick_4ch_ring = false;
        pitrac_service(); // runs gated_live_analyse() -> NEEDS_CONFIRM -> parks in TAIL_WAIT!
        g_auto_tick_4ch_ring = true;
        CHECK(s_active_gap_unconfirmed);
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);

        // Next tick (10 us later) on moving writer confirms cleanly and launches Phase B!
        sim_advance_us(10u);
        pitrac_service();
        CHECK(!s_active_gap_unconfirmed);
        CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 8u && g_pio0_words[0] > 0u);
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
    }

    // (b) Healthy moving writer arriving near +35,000 us right after a 3,015 us gap:
    //     stays parked on ADC_SUPPLY_NEEDS_CONFIRM without aborting, confirms on
    //     the next retired-ch1 observation, and launches Phase B cleanly!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(28030u);
        CHECK(s_idle_handoff_active);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us(2000u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us((t_fire + 31960u) - g_now_us);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);

        // 3,015 us gap lands right before +35,004 us target rise:
        g_pio0_tx_puts = 0u;
        sim_advance_us(3015u);
        g_auto_tick_4ch_ring = false;
        pitrac_service(); // parks on NEEDS_CONFIRM!
        g_auto_tick_4ch_ring = true;
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
        CHECK(!g_sm[0][0].enabled && g_pio0_tx_puts == 0u);
        while (g_now_us < t_fire + 35025u && !g_sm[0][0].enabled) {
            sim_advance_us(2u);
            pitrac_service();
        }
        CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 8u);
    }
    return true;
}

// ===========================================================================
// Test 65 (V159-F1):
//   (a) adc_ring_nb_copy() 1-ch contiguous 32-bit fast-path equivalence:
//       wrap-around, odd oldest index, odd sample count (15,081 / 7 / 1),
//       exact chronological order, 12-bit masking, and bit-15
//       ADC_FREEZE_CONV_ERROR at first, middle, and odd-tail samples!
//   (b) Charge the v1.62 model (3,500 us for copy + judgement + launch overhead):
//       - Bin 4 (4.2 m/s RH, 22,031 us Phase B budget) -> launches Phase B
//         cleanly (and stalled writer still gets 0 pushes)!
//       - Canonical 10 us putter (7,031 us Phase B budget) -> launches Phase B
//         cleanly inside budget WITHOUT even tripping the 3,000 us gap guard!
// ===========================================================================
static bool wp5_v159_f1_bin4_and_putter_upper_bound_timing(void) {
    // (a) adc_ring_nb_copy() 1-ch fast path vs reference: wrap, odd start, odd tail!
    {
        static uint16_t out[15081];
        const size_t cases_n[3]      = { 15081u, 7u, 1u };
        const size_t cases_newest[3] = { 103u, 3u, 16383u }; // wraps around 16384 with odd oldest!
        for (size_t ci = 0; ci < 3u; ci++) {
            const size_t want_n = cases_n[ci];
            const size_t nw     = cases_newest[ci];
            for (int err_pos = -1; err_pos <= 2; err_pos++) {
                reset_all(true);
                for (size_t idx = 0; idx < ADC_RING_SAMPLES; idx++) {
                    s_ring[idx] = (uint16_t)((idx * 37u + 13u) & 0x0FFFu);
                }
                const size_t oldest = (nw + ADC_RING_SAMPLES + 1u - want_n) & (ADC_RING_SAMPLES - 1u);
                size_t err_k = 0u;
                if (err_pos == 0) err_k = 0u;
                else if (err_pos == 1) err_k = want_n / 2u;
                else if (err_pos == 2) err_k = want_n - 1u; // odd tail sample!
                if (err_pos >= 0) {
                    s_ring[(oldest + err_k) & (ADC_RING_SAMPLES - 1u)] |= 0x8000u;
                }
                s_nb_stop_ready     = true;
                s_nb_saved_nch      = 1u;
                s_nb_saved_mask     = (1u << 0u);
                s_nb_saved_wrap     = true;
                s_nb_saved_t0_us    = 1000000u;
                s_nb_stop_us        = 1000000u + 40000u;
                s_nb_written        = nw + 1u;
                s_nb_flags          = 0u;
                const uint64_t since = s_nb_stop_us - (uint64_t)want_n * 2u;
                bool overran = false;
                const size_t got = adc_ring_nb_copy(0u, since, out, want_n, &overran, NULL, NULL);
                CHECK(got == want_n);
                CHECK(overran == (err_pos >= 0));
                CHECK(((adc_ring_freeze_flags() & ADC_FREEZE_CONV_ERROR) != 0u) == (err_pos >= 0));
                for (size_t k = 0; k < want_n; k++) {
                    const size_t ring_i = (oldest + k) & (ADC_RING_SAMPLES - 1u);
                    const uint16_t exp  = (uint16_t)((ring_i * 37u + 13u) & 0x0FFFu);
                    CHECK(out[k] == exp);
                }
            }
        }
    }

    // (b) Bin 4 (4.2 m/s RH) under the conservative copy + judgement model.
    {
        strobe_pattern_cfg_t pcfg;
        strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
        pcfg.hand = STROBE_HAND_RH;
        CHECK(strobe_build_pattern(&pcfg, 4.2f, &pres) == STROBE_PLAN_OK && !pres.used_fallback);
        const strobe_profile_t bin4 = pres.profile;
        CHECK(bin4.count >= 4u);
        uint32_t rises[STROBE_BURST_MAX_PULSES];
        uint32_t acc = 0u;
        for (uint32_t p = 0u; p < bin4.count; p++) {
            rises[p] = acc;
            acc += bin4.width_us[p] + bin4.gap_us[p];
        }
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(rises, bin4.width_us, bin4.gap_us, bin4.count,
                                     acc + 11u, STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.next_unwatched_rise_us > STROBE_LIVE_WATCH_MAX_US);
        const uint32_t bin4_budget_us = wp.next_unwatched_rise_us + 30u - 3u - wp.freeze_rel_us;
        CHECK(bin4_budget_us >= 3500u); // 50,004 + 30 - 3 - 28,000 = 22,031 us

        // Healthy moving writer:
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_LUT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(4.2f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&bin4, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        const uint64_t t_freeze = t_fire + wp.freeze_rel_us + 10u;
        if (t_freeze > g_now_us) sim_advance_us(t_freeze - g_now_us);
        CHECK(s_idle_handoff_active);

        // Charge the full 3,500 us linked v1.62 UNCONDITIONAL worst-case upper bound
        // (including 3x 100-sample strictly descending plateaus + 3,696 isolated 11.0 A
        // spikes + 2-pass radix median + all emit_run loops + copy + IRQ!):
        // split as 450 us copy + 2,750 us judgement + 300 us wrapper/IRQ (each < 3,000 us!).
        sim_advance_us(450u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us(2750u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us(300u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        CHECK(!s_active_gap_unconfirmed);

        // v1.76: Phase B launches immediately into hardware-timed pre_wait with
        // huge margin (> 18 ms on bin 4) even under the adversarial 3,500 us bound!
        g_pio0_tx_puts = 0u;
        const uint64_t t_target = t_fire + wp.next_unwatched_rise_us;
        CHECK(g_now_us + 18000u < t_target);
        pitrac_service(); // copies + analyses Phase A -> launches Phase B into pre_wait!
        CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 4u && g_pio0_words[0] > 18000u);
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());

        // Stalled writer under the same bin 4 schedule STILL gets 0 pushes and SM0 off!
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(4.2f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(trigger_cam_ready_and_open_gate(&bin4, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_v155_f1_stall_idle_dma = true;
        sim_advance_us(wp.freeze_rel_us + 10u);
        g_pio0_tx_puts = 0u;
        pitrac_service();
        sim_advance_us(2300u);
        pitrac_service();
        const uint64_t t_past = t_fire + wp.next_unwatched_rise_us + 50u;
        if (t_past > g_now_us) sim_advance_us(t_past - g_now_us);
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
    }

    // (c) V160-N2: Canonical 10 us putter (7,031 us budget), including 2,010 us
    //     until the foreground poll plus 3,500 us of work after the 28 ms freeze.
    {
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &putter) == STROBE_BURST_OK);
        CHECK(putter.width_us[0] == STROBE_D8_PULSE0_US);
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(30010u);
        sim_advance_us(450u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us(2750u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us(300u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        CHECK(!s_active_gap_unconfirmed);
        g_pio0_tx_puts = 0u;
        const uint64_t target_rise = t_fire + 35004u;
        CHECK(g_now_us + 1450u < target_rise); // > 1.45 ms margin even with 2 ms poll delay + 3.5 ms work!
        pitrac_service(); // launches Phase B early into pre_wait!
        CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 8u && g_pio0_words[0] > 1400u);
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
    }
    return true;
}

// ===========================================================================
// Test 66 (V159-N1): Unify TAIL_WAIT confirmation when gated_live_analyse()
//                    finishes ALREADY inside [s_gated_tail_start_us,
//                    s_gated_tail_max_start_us) with ADC_SUPPLY_NEEDS_CONFIRM!
//                    (a) Healthy moving writer stays parked (does NOT abort),
//                        confirms on next tick (+10 us), and launches Phase B!
//                    (b) Stalled writer stays parked with 0 pushes and aborts
//                        cleanly past s_gated_tail_max_start_us!
// ===========================================================================
static bool wp5_v159_n1_enter_tail_wait_in_window_needs_confirm(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) Healthy moving writer enters TAIL_WAIT at FIRE +35,005 us (inside launch
    //     window) with ADC_SUPPLY_NEEDS_CONFIRM (5,000 us gap since handoff):
    //     MUST park cleanly (NOT abort!), confirm on next tick, and launch Phase B!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        // Advance past handoff (+31,900 us) and take an active-ring observation,
        // then jump +3,105 us into the Phase B launch window (t_fire + 35,005 us).
        // Hold g_auto_tick_4ch_ring=false across strobe_gated_poll() so the mock
        // does not inject synthetic +8 us ticks between poll_drain() and
        // gated_live_analyse() -> gated_live_analyse() enters TAIL_WAIT inside
        // [s_gated_tail_start_us, s_gated_tail_max_start_us) with NEEDS_CONFIRM!
        sim_advance_us((t_fire + 31900u) - g_now_us);
        CHECK(s_idle_handoff_active);
        (void)adc_ring_supply_health(); // records s_active_prev_obs_us (~t_fire + 31,908 us)
        g_pio0_tx_puts = 0u;
        sim_advance_us((t_fire + 34990u) - g_now_us); // gap ~3,082 >= 3,000 us, inside max_launch (+35,028 us)!
        g_auto_tick_4ch_ring = false;
        strobe_gated_poll(NULL); // runs gated_live_analyse() near launch deadline with NEEDS_CONFIRM!
        g_auto_tick_4ch_ring = true;

        // MUST NOT have aborted live mode, and MUST NOT have launched Phase B yet!
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
        CHECK(s_active_gap_unconfirmed);
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);

        // Next tick (+10 us, still inside <= 30 us lateness cap even with mock auto-ticks):
        // healthy moving writer confirms and launches Phase B cleanly with D == 0!
        sim_advance_us(10u);
        pitrac_service();
        CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 8u);
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
    }

    // (b) Stalled writer entering TAIL_WAIT near launch deadline with NEEDS_CONFIRM:
    //     stays parked with 0 pushes and aborts cleanly past s_gated_tail_max_start_us!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        // Take initial observation at +31,900 us, let writer advance 24 us unseen,
        // then stall and land at +35,000 us inside gated_live_analyse()!
        sim_advance_us((t_fire + 31900u) - g_now_us);
        CHECK(s_idle_handoff_active);
        (void)adc_ring_supply_health();
        sim_advance_us(24u);
        g_v155_f1_stall_idle_dma = true;
        g_pio0_tx_puts = 0u;
        sim_advance_us((t_fire + 35000u) - g_now_us);
        g_auto_tick_4ch_ring = false;
        strobe_gated_poll(NULL); // gated_live_analyse() parks on NEEDS_CONFIRM (0 pushes!)
        g_auto_tick_4ch_ring = true;
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);

        sim_advance_us(10u);
        pitrac_service(); // still stalled -> 0 pushes!
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);

        sim_advance_us(30u); // past s_gated_tail_max_start_us -> clean abort!
        pitrac_service();
        pitrac_service();
        CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(shot_last_ref()->strobe.tail_cut_reason == STROBE_TAIL_CUT_SUPPLY &&
              strobe_tail_cut_reason() == STROBE_TAIL_CUT_SUPPLY);
    }
    return true;
}

// ===========================================================================
// Test 67 (V160-F2): Exact counterexamples -- Routine 100 ms power_fsm_step()
//                    supply check (running BEFORE shot_step() in pitrac_service())
//                    landing before, right inside, and after the 30 us Phase B
//                    launch window on BOTH RH bin 4 (4.2 m/s, pre-ball dwells
//                    59,700 / 59,000 / 59,500 / 60,000 / 57,000 us) AND
//                    canonical 9 us putter (58,500 / 58,000 / 58,300 / 58,800
//                    / 57,000 us) at 8 us superloop cadence!
//                    Because adc_5vin_read() uses the primed-fresh fast path
//                    (<= ~8 us instead of 1,048 us spin!), EVERY healthy shot
//                    launches Phase B cleanly inside its 30 us window while
//                    actual fresh voltage, STALLED timeout, 500 ms debounce,
//                    and CAM_WORD_END veto remain intact!
// ===========================================================================
static bool wp5_v160_f2_supply_check_across_tail_launch_window(void) {
    // 1. V161-F2 + V161-N1: End-to-end pre-ball dwell sweeps across routine
    //    100 ms power_fsm_step() landing before, right during, and after the
    //    30 us Phase B launch window using the EXACT SAME verified 3,500 us
    //    unconditional worst-case copy+judgement workload model (450 + 2,750 + 300 us)
    //    AND hardware-faithful 500 ksps (2 us/word) DMA timing!
    //    Explicitly asserts BOTH that every healthy dwell launches Phase B cleanly
    //    AND that at least one actual ADC_5VIN_FRESH read overlaps each launch window!
    strobe_pattern_cfg_t pcfg;
    strobe_pattern_result_t pres;
    strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
    pcfg.hand = STROBE_HAND_RH;
    CHECK(strobe_build_pattern(&pcfg, 4.2f, &pres) == STROBE_PLAN_OK && !pres.used_fallback);
    const strobe_profile_t bin4 = pres.profile;

    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &putter) == STROBE_BURST_OK);
    CHECK(putter.width_us[0] == STROBE_D8_PULSE0_US);

    for (int is_putter = 0; is_putter < 2; is_putter++) {
        const strobe_profile_t *prof = is_putter ? &putter : &bin4;
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(prof->t_rise_us, prof->width_us, prof->gap_us,
                                     prof->count, strobe_profile_duration_us(prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        const uint32_t rise_us = wp.next_unwatched_rise_us;

        // Measure exact elapsed delta from end-of-dwell to Phase B aperture midpoint
        // and the exact millisecond-quantized power_fsm 100 ms poll schedule so
        // dwell_center lands the real power_fsm supply poll DEAD CENTER inside the
        // 30 us [rise - 3, rise + 27] Phase B launch aperture (zero magic numbers).
        uint32_t dwell_center = 35000u;
        {
            reset_all(true);
            CHECK(arm_and_prove_live_gate(93u));
            shot_cfg_t cfg; shot_cfg_default(&cfg);
            if (is_putter) {
                cfg.pattern_mode = STROBE_PAT_CUSTOM;
                cfg.custom       = putter;
            } else {
                cfg.pattern_mode = STROBE_PAT_LUT;
            }
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());
            const uint64_t t_armed = g_now_us;
            // Advance 10 ms to observe a known power_fsm poll anchor, then measure
            // exact (ap_mid0 - t_dwell_end) for this profile's Option B ball pass.
            sim_advance_serviced_us(10000u);
            const uint64_t t_dwell_end0 = g_now_us;
            inject_ball_pass(is_putter ? 20.0f : 4.2f);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            uint64_t t_fire0 = 0u;
            CHECK(trigger_cam_ready_and_open_gate(prof, WAVE_HEALTHY, &t_fire0));
            // v1.76: Phase B launches immediately upon completing the 3,500 us
            // copy+judgement workload after wp.freeze_rel_us (+10 us)!
            const uint64_t ap_mid0 = t_fire0 + (uint64_t)wp.freeze_rel_us + 3510u + 15u;
            const uint64_t delta_to_ap = ap_mid0 - t_dwell_end0;

            // Now start fresh after arm_live_and_settle() and advance in 1 ms steps
            // until the first power_fsm 100 ms supply poll fires, pinning `poll_ms`
            // so the NEXT poll is guaranteed at `(poll_ms + 100) * 1000 us`.
            reset_all(true);
            CHECK(arm_and_prove_live_gate(93u));
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());
            const uint64_t t_armed2 = g_now_us;
            const uint32_t c0 = g_v162_v5in_calls;
            while (g_v162_v5in_calls == c0 && (g_now_us - t_armed2) < 120000u) {
                sim_advance_us(1000u);
                pitrac_service();
            }
            CHECK(g_v162_v5in_calls > c0);
            const uint64_t next_poll_us = ((g_v162_v5in_start_us / 1000u) + 100u) * 1000u;
            // Land ap_mid == next_poll_us (or +100 ms if delta_to_ap > remaining).
            uint64_t target_end = (next_poll_us > delta_to_ap) ? (next_poll_us - delta_to_ap) : next_poll_us;
            if (target_end <= g_now_us) target_end += 100000u;
            dwell_center = (uint32_t)(target_end - t_armed2);
            (void)t_armed;
        }
        const uint32_t dwells[7] = {
            (dwell_center > 2000u) ? (dwell_center - 2000u) : (dwell_center + 98000u),
            (dwell_center > 20u)   ? (dwell_center - 20u)   : (dwell_center + 99980u),
            (dwell_center > 8u)    ? (dwell_center - 8u)    : (dwell_center + 99992u),
            dwell_center,
            dwell_center + 8u,
            dwell_center + 20u,
            dwell_center + 2000u,
        };
        const size_t n_dwells = sizeof(dwells) / sizeof(dwells[0]);
        uint32_t aperture_overlap_count = 0u;
        uint32_t non_overlap_control_count = 0u;

        for (size_t di = 0; di < n_dwells; di++) {
            reset_all(true);
            CHECK(arm_and_prove_live_gate(93u));
            shot_cfg_t cfg; shot_cfg_default(&cfg);
            if (is_putter) {
                cfg.pattern_mode = STROBE_PAT_CUSTOM;
                cfg.custom       = putter;
            } else {
                cfg.pattern_mode = STROBE_PAT_LUT;
            }
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());

            // Pre-ball dwell at normal foreground cadence (drives 100 ms power_fsm_step!)
            sim_advance_serviced_us(dwells[di]);
            inject_ball_pass(is_putter ? 20.0f : 4.2f);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());

            uint64_t t_fire = 0u;
            CHECK(trigger_cam_ready_and_open_gate(prof, WAVE_HEALTHY, &t_fire));
            g_irq[0][0] = true;
            // Advance to exact watch completion (wp.freeze_rel_us + 10 us), switch to
            // exact 2 us/word hardware-faithful DMA model, and charge the full 3,500 us
            // unconditional worst-case copy+judgement work (450 us copy -> mid-refresh
            // -> 2,750 us judgement + 300 us wrapper/IRQ) BEFORE entering TAIL_WAIT!
            const uint64_t t_watch_end = t_fire + wp.freeze_rel_us + 10u;
            if (t_watch_end > g_now_us) sim_advance_us(t_watch_end - g_now_us);
            CHECK(s_idle_handoff_active);
            g_v161_hw_2us_ring = true;
            g_v161_last_snap_us = 0u;
            sim_advance_us(450u); // copy duration (225 words landed in s_idle_ring[])
            CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
            sim_advance_us(2750u); // worst-case descending-plateau + 3,696-spike judgement
            CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
            sim_advance_us(300u);  // wrapper + IRQ allowance

            // Exact v1.76 early Phase B launch window around completion of analysis:
            const uint64_t ap_start = t_fire + (uint64_t)wp.freeze_rel_us + 3510u;
            const uint64_t ap_end   = ap_start + (uint64_t)STROBE_LIVE_TAIL_MAX_LATE_US;
            bool this_dwell_overlapped = false;

            // Drive REAL pitrac_service() (power_fsm_step() FIRST, then shot_step()!)
            // across the early Phase B launch call AND subsequent pre_wait ticks!
            g_pio0_tx_puts = 0u;
            for (uint32_t step = 0u; step < 6u; step++) {
                const uint32_t calls_before = g_v162_v5in_calls;
                pitrac_service();
                if (g_v162_v5in_calls != calls_before) {
                    // V162-F2: Exact interval-intersection check against [ap_start, ap_end]!
                    CHECK(g_v162_v5in_status == ADC_5VIN_FRESH);
                    CHECK((g_v162_v5in_end_us - g_v162_v5in_start_us) <= 16u);
                    if (g_v162_v5in_start_us <= ap_end && g_v162_v5in_end_us >= ap_start) {
                        this_dwell_overlapped = true;
                        aperture_overlap_count++;
                    }
                }
                sim_advance_us(8u);
            }
            g_v161_hw_2us_ring = false;
            if (!this_dwell_overlapped) non_overlap_control_count++;
            CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 4u);
            CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
            CHECK(fault_current() == FAULT_NONE);
            (void)rise_us;
        }
        // V162-F2: MUST observe >= 1 actual ADC_5VIN_FRESH interval intersecting
        // the launch window AND retain >= 1 non-overlap control for EACH profile!
        CHECK(aperture_overlap_count >= 1u && non_overlap_control_count >= 1u);
    }

    // 2. V162-F1: Exact unprimed-handoff counterexample -- Routine 100 ms supply
    //    poll due RIGHT AFTER SRAM handoff (FIRE + 28,002 us, total_w == 0,
    //    dwell 63,050 us) on RH bin 4 (4.2 m/s) with the full 3,500 us workload!
    //    (a) Healthy advancing unprimed s_idle_ring -> returns ADC_5VIN_NOT_SAMPLED
    //        in <= 4 us (ZERO 1,048 us spin!), bin 4 finishes copy+judgement and
    //        launches Phase B cleanly inside the 30 us aperture!
    //    (b) Stalled unprimed s_idle_ring (total_w == 0, START_MANY=1, DMA EN|BUSY=1,
    //        converter frozen) -> returns ADC_5VIN_STALLED in <= 20 us (NEVER masks
    //        a dead converter behind NOT_SAMPLED!)!
    {
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(bin4.t_rise_us, bin4.width_us, bin4.gap_us,
                                     bin4.count, strobe_profile_duration_us(&bin4),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        const uint32_t rise_us = wp.next_unwatched_rise_us;

        // (a) Healthy advancing unprimed s_idle_ring at FIRE + 28,002 us (dwell 63,050 us):
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_LUT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        sim_advance_serviced_us(63050u);
        inject_ball_pass(4.2f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&bin4, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        // Advance to FIRE + wp.freeze_rel_us + 2 us (brand-new s_idle_ring, total_w == 0!):
        const uint64_t t_handoff = t_fire + wp.freeze_rel_us + 2u;
        if (t_handoff > g_now_us) sim_advance_us(t_handoff - g_now_us);
        CHECK(s_idle_handoff_active && s_active_total_w == 0u);
        g_v161_hw_2us_ring = true;
        g_v161_last_snap_us = 0u;

        // Trigger unprimed-handoff supply read immediately after freeze (V162-F1):
        float v5 = 0.0f;
        const uint64_t t_u0 = g_now_us;
        const adc_5vin_status_t st_u = adc_5vin_read(&v5);
        CHECK(st_u == ADC_5VIN_NOT_SAMPLED); // 0 ms priming spin, NEVER false FRESH!
        CHECK((g_now_us - t_u0) <= 16u);     // << 1,048 us!

        // Now charge full 3,500 us worst-case copy+judgement work and launch early:
        sim_advance_us(450u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us(2750u);
        CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
        sim_advance_us(300u);
        g_pio0_tx_puts = 0u;
        pitrac_service();
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
        const uint64_t t_end = t_fire + rise_us + 40u;
        while (g_now_us <= t_end && !g_sm[0][0].enabled) {
            sim_advance_us(8u);
            pitrac_service();
        }
        g_v161_hw_2us_ring = false;
        CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 4u);
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
        CHECK(fault_current() == FAULT_NONE);

        // (b) Stalled unprimed s_idle_ring right after handoff -> ADC_5VIN_STALLED!
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(63050u);
        inject_ball_pass(4.2f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(trigger_cam_ready_and_open_gate(&bin4, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        g_v155_f1_stall_idle_dma = true; // converter frozen immediately on handoff!
        const uint64_t t_h2 = t_fire + wp.freeze_rel_us + 2u;
        if (t_h2 > g_now_us) sim_advance_us(t_h2 - g_now_us);
        CHECK(s_idle_handoff_active && s_active_total_w == 0u);
        g_v161_hw_2us_ring = true;
        g_v161_last_snap_us = 0u;
        const uint64_t t_s0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED); // NEVER masked by NOT_SAMPLED!
        CHECK((g_now_us - t_s0) <= 24u);
        g_v155_f1_stall_idle_dma = false;
        g_v161_hw_2us_ring = false;

        // (c) Wrapped unprimed s_idle_ring with (now - start_us) >= 1,048 us AND
        //     r.total_w < 524 (61,000 us dwell + 3,000 us modeled work on bin 4):
        //     adc_5vin_read() while shot_busy() MUST NEVER fall through to the
        //     1,048 us blocking wait -> returns ADC_5VIN_NOT_SAMPLED in <= 16 us
        //     and bin 4 launches Phase B cleanly inside the 30 us aperture!
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(61000u);
        inject_ball_pass(4.2f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(trigger_cam_ready_and_open_gate(&bin4, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        const uint64_t t_h3 = t_fire + wp.freeze_rel_us + 2u;
        if (t_h3 > g_now_us) sim_advance_us(t_h3 - g_now_us);
        CHECK(s_idle_handoff_active && s_active_total_w == 0u);
        g_v161_hw_2us_ring = true;
        g_v161_last_snap_us = 0u;
        // 3,000 us unobserved work wraps 1,024-word s_idle_ring (~1,500 words ->
        // modular delta_w ~476 < 524, while now - start_us = 3,002 >= 1,048 us!):
        sim_advance_us(3000u);
        CHECK(s_active_total_w < 524u);
        const uint64_t t_w0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_NOT_SAMPLED); // NEVER 1,048 us wait!
        CHECK((g_now_us - t_w0) <= 16u);
        // Complete analysis and confirm moving writer -> bin 4 launches cleanly!
        g_pio0_tx_puts = 0u;
        pitrac_service();
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
        const uint64_t t_end3 = t_fire + rise_us + 40u;
        while (g_now_us <= t_end3 && !g_sm[0][0].enabled) {
            sim_advance_us(8u);
            pitrac_service();
        }
        g_v161_hw_2us_ring = false;
        CHECK(g_sm[0][0].enabled && g_pio0_tx_puts >= 4u);
        CHECK(shot_state() == SHOT_FIRING && strobe_live_armed());
        CHECK(fault_current() == FAULT_NONE);

        // (d) Exact w == 9 retired-ch1 check during priming (active_ring_newest_of):
        //     at w == 9 (total_w == 9), slot 0 is retired while slot 1020 is stale!
        //     Tagging ONLY stale slot 1020 -> ADC_5VIN_NOT_SAMPLED; tagging retired
        //     slot 0 with 0x8000 -> ADC_5VIN_INVALID!
        for (int tag_slot0 = 0; tag_slot0 < 2; tag_slot0++) {
            reset_all(true);
            CHECK(arm_and_prove_live_gate(93u));
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());
            inject_ball_pass(4.2f);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            CHECK(trigger_cam_ready_and_open_gate(&bin4, WAVE_HEALTHY, &t_fire));
            g_irq[0][0] = true;
            const uint64_t t_h4 = t_fire + wp.freeze_rel_us + 2u;
            if (t_h4 > g_now_us) sim_advance_us(t_h4 - g_now_us);
            CHECK(s_idle_handoff_active);
            g_v161_hw_2us_ring = true;
            g_v161_last_snap_us = 0u;
            for (size_t i = 0; i < ADC_IDLE_RING_SAMPLES; i++) s_idle_ring[i] = 3220u;
            if (tag_slot0) s_idle_ring[0u]    = (uint16_t)(3220u | 0x8000u); // retired at w=9
            else           s_idle_ring[1020u] = (uint16_t)(3220u | 0x8000u); // stale at w=9
            g_idle_ring_w = 9u;
            s_active_prev_w = 0u;
            s_active_total_w = 0u;
            sync_dma_write_addr();
            if (tag_slot0) {
                CHECK(adc_5vin_read(&v5) == ADC_5VIN_INVALID);
            } else {
                CHECK(adc_5vin_read(&v5) == ADC_5VIN_NOT_SAMPLED);
            }
            g_v161_hw_2us_ring = false;
        }
    }
    return true;
}

// ===========================================================================
// Test 68 (V161-F2): Exact counterexamples --
//   (a) PS_STANDBY latch admission (high 5.19 V for 1,600 us -> USB-only
//       4.65 V [2884 codes = 4.64982 V] for 224 us -> power_request_on(),
//       BOTH without AND with prior progress observation!): because
//       !shot_busy(), adc_5vin_read() MUST collect 524 brand-new post-request
//       raw words (1,048 us), returning FRESH ~4.65 V -> latch stays LOW,
//       FAULT_USB_POWER_ONLY!
//   (b) Steady controls in PS_STANDBY: steady 4.65 V -> latch LOW; steady
//       5.19 V -> latch HIGH (PS_POWERING_ON, FAULT_NONE).
//   (c) Unobserved-stall control: 32 us unseen progress -> converter stalled
//       1,600 us with START_MANY=1 -> adc_5vin_read() MUST return
//       ADC_5VIN_STALLED (NEVER FRESH!) BOTH when !shot_busy() AND when
//       shot_busy() (16 us live-motion timeout)!
// ===========================================================================
static bool wp5_v161_f2_standby_usb_only_and_unobserved_stall_rejected(void) {
    // Helper codes: 3220 -> 5.18974 V (> 5.05 V), 2885 -> 4.64982 V (< 5.05 V)
    const uint16_t code_519 = 3220u;
    const uint16_t code_465 = 2885u;

    // (a) Exact V161-F2 PS_STANDBY high -> USB-only transition (with AND without prior observation!)
    for (int pre_obs = 0; pre_obs < 2; pre_obs++) {
        reset_all(true);
        // Put power_fsm into clean PS_STANDBY with latch LOW, healthy primary IDLE ring!
        power_request_force_off();
        power_fsm_step();
        CHECK(power_fsm_state() == PS_STANDBY && !gpio_get_out_level(PIN_LATCH_CONTROL));
        CHECK(!shot_busy());
        g_v161_hw_2us_ring = true;
        g_v161_last_snap_us = 0u;
        g_v5_code = code_519;

        // Ordinary high status reading at 5.19 V, then continue 5.19 V for 1,600 us:
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.15f);
        sim_advance_us(1600u);
        // Drop supply to USB-only 4.65 V and hold 224 us BEFORE power_request_on():
        g_v5_code = code_465;
        sim_advance_us(224u);
        if (pre_obs) {
            (void)adc_ring_supply_health(); // explicit prior progress observation!
        }

        // Request power-on: !shot_busy() MUST collect 524 brand-new words (~1,048 us),
        // see ~4.65 V (NEVER 5.078 V!), keep latch LOW, and raise FAULT_USB_POWER_ONLY!
        const uint64_t t_req = g_now_us;
        power_request_on();
        power_fsm_step();
        CHECK((g_now_us - t_req) >= 1000u); // full 524-word post-request read!
        CHECK(s_5vin_last > 4.60f && s_5vin_last < 4.70f);
        CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL)); // latch stays LOW!
        CHECK(fault_current() == FAULT_USB_POWER_ONLY);
        CHECK(power_fsm_state() != PS_POWERING_ON && power_fsm_state() != PS_RUNNING);
        g_v161_hw_2us_ring = false;
    }

    // (b) Matched steady controls in PS_STANDBY: steady 4.65 V -> LOW; steady 5.19 V -> HIGH!
    for (int is_high = 0; is_high < 2; is_high++) {
        reset_all(true);
        power_request_force_off();
        power_fsm_step();
        CHECK(power_fsm_state() == PS_STANDBY && !gpio_get_out_level(PIN_LATCH_CONTROL));
        g_v161_hw_2us_ring = true;
        g_v161_last_snap_us = 0u;
        g_v5_code = is_high ? code_519 : code_465;
        sim_advance_us(1200u);
        power_request_on();
        power_fsm_step();
        if (is_high) {
            CHECK(gpio_get_out_level(PIN_LATCH_CONTROL));
            CHECK(power_fsm_state() == PS_POWERING_ON && fault_current() == FAULT_NONE);
        } else {
            CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
            CHECK(fault_current() == FAULT_USB_POWER_ONLY);
        }
        g_v161_hw_2us_ring = false;
    }

    // (c) Single-stall control: 32 us unseen progress -> converter stalled 1,600 us
    //     with START_MANY=1 -> MUST return ADC_5VIN_STALLED (NEVER FRESH!) BOTH
    //     when !shot_busy() AND when shot_busy()!
    for (int busy_mode = 0; busy_mode < 2; busy_mode++) {
        reset_all(true);
        if (busy_mode) {
            strobe_profile_t putter;
            CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &putter) == STROBE_BURST_OK);
            CHECK(arm_and_prove_live_gate(93u));
            shot_cfg_t cfg; shot_cfg_default(&cfg);
            cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());
            inject_ball_pass(20.0f);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            uint64_t t_fire = 0u;
            CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
            g_irq[0][0] = true;
            sim_advance_us(30010u);
            pitrac_service(); // SHOT_FIRING / TAIL_WAIT (shot_busy() == true!)
            CHECK(shot_busy() && s_idle_handoff_active);
            g_v161_hw_2us_ring = true;
            g_v161_last_snap_us = 0u;
            sim_advance_us(1200u);
            CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
            // 32 us of unseen progress, then stall converter for 1,600 us (NO prior stall observation!):
            sim_advance_us(32u);
            g_v155_f1_stall_idle_dma = true;
            sim_advance_us(1600u);
            float v5 = 9.99f;
            const uint64_t t0 = g_now_us;
            CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED); // NEVER FRESH!
            CHECK((g_now_us - t0) <= 24u);                 // bounded <= 16 us live-motion check!
            g_v155_f1_stall_idle_dma = false;
            g_v161_hw_2us_ring = false;
        } else {
            CHECK(!shot_busy());
            g_v161_hw_2us_ring = true;
            g_v161_last_snap_us = 0u;
            (void)adc_ring_supply_health(); // establish baseline observation after boot dwell
            sim_advance_us(1200u);
            CHECK(adc_ring_supply_health() == ADC_SUPPLY_HEALTHY);
            sim_advance_us(32u);
            g_v161_stall_main_dma = true;
            sim_advance_us(1600u);
            float v5 = 9.99f;
            CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED); // NEVER FRESH!
            g_v161_stall_main_dma = false;
            g_v161_hw_2us_ring = false;
        }
    }
    return true;
}

// v1.65 WP0.1: Primed 1-word motion-verified adc_5vin_read() during SHOT_ARMED
// and SHOT_SETTLING with rails up eliminates the 1,048-2,270 us superloop stall
// while preserving:
//   - real +5V drop -> FAULT_SUPPLY_LOST after 500 ms debounce + shot disarm;
//   - stalled DMA -> ADC_5VIN_STALLED in <= 24 us (NEVER FRESH);
//   - PS_STANDBY and PS_RUNNING+SHOT_IDLE full 524-word wait (V161-F2);
//   - post-gap (>= 3 ms unobserved) fallback to full 524-word re-confirmation.
static bool wp5_v165_armed_fast_5vin_no_1ms_stall_and_drop_fault(void) {
    const uint16_t code_520 = 3226u; // ~5.20 V
    const uint16_t code_450 = 2792u; // ~4.50 V (< 4.90 V sustained threshold)

    // (a) SHOT_ARMED with continuous 20 us superloop polling:
    //     adc_5vin_read() and 100 ms power_fsm_step() supply polls complete in
    //     <= 24 us (1 DMA word) instead of blocking 1,048 us!
    reset_all(true);
    g_beam_on = true;
    CHECK(shot_arm(true));
    CHECK(shot_state() == SHOT_ARMED);
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_520;
    // Prime >= 524 words (~1,048 us) via realistic 20 us superloop passes.
    for (int i = 0; i < 80; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED && fault_current() == FAULT_NONE);
    {
        float v5 = 0.0f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) <= 16u); // 1-word fast path, NOT 1,048 us!
        CHECK(v5 > 5.10f && v5 < 5.30f);
    }

    // Run 350 ms of continuous 1 ms superloop passes (crossing 3x 100 ms
    // supply_lost() polls) and verify NO pitrac_service() call stalls >= 100 us!
    uint64_t max_svc_us = 0u;
    for (int i = 0; i < 350; i++) {
        sim_advance_us(1000u);
        const uint64_t ts = g_now_us;
        pitrac_service();
        const uint64_t dt = g_now_us - ts;
        if (dt > max_svc_us) max_svc_us = dt;
    }
    CHECK(max_svc_us <= 24u);
    CHECK(shot_state() == SHOT_ARMED && fault_current() == FAULT_NONE);

    // (b) Real +5V drop to 4.50 V while SHOT_ARMED MUST still latch
    //     FAULT_SUPPLY_LOST after 500 ms debounce and disarm shot to SHOT_IDLE,
    //     with every superloop pass staying <= 24 us!
    g_v5_code = code_450;
    max_svc_us = 0u;
    for (int i = 0; i < 650 && fault_current() == FAULT_NONE; i++) {
        sim_advance_us(1000u);
        const uint64_t ts = g_now_us;
        pitrac_service();
        const uint64_t dt = g_now_us - ts;
        if (dt > max_svc_us) max_svc_us = dt;
    }
    CHECK(max_svc_us <= 24u);
    CHECK(fault_current() == FAULT_SUPPLY_LOST);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE);
    g_v161_hw_2us_ring = false;

    // (c) Stalled DMA during primed SHOT_ARMED MUST still return ADC_5VIN_STALLED
    //     within <= 24 us (NEVER FRESH!).
    reset_all(true);
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_520;
    for (int i = 0; i < 80; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    g_v161_stall_main_dma = true;
    {
        float v5 = 9.99f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_STALLED);
        CHECK((g_now_us - t0) <= 24u);
    }
    g_v161_stall_main_dma = false;
    g_v161_hw_2us_ring = false;

    // (d) SHOT_SETTLING with rails up also uses the primed fast path (<= 16 us).
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_arm_live());
    CHECK(shot_state() == SHOT_SETTLING);
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_520;
    for (int i = 0; i < 80; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_SETTLING);
    {
        float v5 = 0.0f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) <= 16u);
        CHECK(v5 > 5.10f && v5 < 5.30f);
    }
    g_v161_hw_2us_ring = false;

    // (e) SHOT_IDLE (both PS_RUNNING and PS_STANDBY) MUST STILL run the full
    //     524-word (>= 1,000 us) post-request wait (preserving V161-F2!).
    reset_all(true);
    CHECK(shot_state() == SHOT_IDLE && power_fsm_state() == PS_RUNNING);
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_520;
    sim_advance_us(2000u);
    {
        float v5 = 0.0f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) >= 1000u);
    }
    power_request_force_off();
    power_fsm_step();
    CHECK(power_fsm_state() == PS_STANDBY && shot_state() == SHOT_IDLE);
    sim_advance_us(2000u);
    {
        float v5 = 0.0f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) >= 1000u);
    }
    g_v161_hw_2us_ring = false;

    // (f) Post-gap (>= 3 ms unobserved) in SHOT_ARMED MUST fall through to the
    //     full 524-word re-confirmation (never returning NOT_SAMPLED or blinding
    //     supply_lost()).
    reset_all(true);
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_520;
    for (int i = 0; i < 80; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    sim_advance_us(10000u); // >= 3,000 us observation gap without poll!
    {
        float v5 = 0.0f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) >= 1000u);
    }
    // Two intervening service polls confirm ch1 motion, not the whole window.
    sim_advance_us(10000u);
    adc_ring_poll_wrap();
    sim_advance_us(12u);
    adc_ring_poll_wrap();
    g_v5_code = code_450;
    {
        float v5 = 0.0f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) >= 1048u);
        CHECK(v5 > 4.40f && v5 < 4.60f); // no pre-request high samples
    }
    // Witnessing a whole post-gap window by polling alone restores the fast read.
    sim_advance_us(10000u);
    adc_ring_poll_wrap();
    for (unsigned i = 0; i < 60u; i++) {
        sim_advance_us(20u);
        adc_ring_poll_wrap();
    }
    {
        float v5 = 0.0f;
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) <= 16u && v5 > 4.40f && v5 < 4.60f);
    }
    g_v161_hw_2us_ring = false;
    return true;
}

// v1.65: Firmware-level 30 % open-load staircase guard (HANDOFF.md §3 Rule 9,
// STROBE_LIVE_OPEN_LOAD_GATE_MAX = 307) enforced uniformly across:
//   (a) manual staircase firings (level <= 306 allowed, >= 307 exits OPEN_LOAD),
//   (b) `strobe cal 9.0` on open load (last pulse at 307, never beyond it),
//   (c) WP5 detected live 145 ms shot on open load (vetoes Phase B, exits OPEN_LOAD).
static bool wp5_v165_open_load_30pct_guard_manual_cal_and_detected(void) {
    // (a) Manual staircase with open load: sub-30 % (up to 306) succeeds and
    //     proves the staircase; 307 (~30.0 %) with zero current drops gate to 0,
    //     does NOT prove 307, and exits live with STROBE_LIVE_EXIT_OPEN_LOAD!
    reset_all(true);
    CHECK(strobe_live_arm() == STROBE_OK);
    const uint16_t steps[] = { 31u, 62u, 93u, 124u, 155u, 186u, 217u, 248u, 279u, 306u };
    for (size_t i = 0; i < count_of(steps); i++) {
        CHECK(strobe_gate_set(steps[i]) == STROBE_OK);
        sim_advance_us((uint64_t)(STROBE_LIVE_MIN_INTERVAL_MS + 10u) * 1000u);
        memset(&g_wave_prof, 0, sizeof g_wave_prof);
        g_wave_prof.count = 1u;
        g_wave_prof.width_us[0] = 20u;
        g_wave_fault = WAVE_OPEN_LOAD;
        g_wave_active = true;
        g_auto_tick_burst_ring = true;
        g_staircase_auto_irq0 = true;
        strobe_burst_t b = { 20u, 0u, 1u };
        strobe_result_t r = strobe_run(&b, (uint32_t)STROBE_SW_MAX_US);
        g_auto_tick_burst_ring = false;
        g_staircase_auto_irq0 = false;
        g_wave_active = false;
        CHECK(r.outcome == STROBE_RUN_OK && r.live);
        CHECK(!strobe_live_last()->meas.detected);
        CHECK(strobe_live_armed());
        strobe_info_t si;
        strobe_info(&si);
        CHECK(si.live_in.gate_proven == steps[i]);
    }
    // After 306 dark, a +31-level jump to 337 must be refused before any pulse.
    CHECK(strobe_gate_set(337u) == STROBE_REFUSE_STEP);
    CHECK(strobe_gate_level() == 306u);
    // Now fire at level = 307 (STROBE_LIVE_OPEN_LOAD_GATE_MAX) with zero current!
    CHECK(strobe_gate_set(STROBE_LIVE_OPEN_LOAD_GATE_MAX) == STROBE_OK);
    sim_advance_us((uint64_t)(STROBE_LIVE_MIN_INTERVAL_MS + 10u) * 1000u);
    {
        memset(&g_wave_prof, 0, sizeof g_wave_prof);
        g_wave_prof.count = 1u;
        g_wave_prof.width_us[0] = 20u;
        g_wave_fault = WAVE_OPEN_LOAD;
        g_wave_active = true;
        g_auto_tick_burst_ring = true;
        g_staircase_auto_irq0 = true;
        strobe_burst_t b = { 20u, 0u, 1u };
        strobe_result_t r = strobe_run(&b, (uint32_t)STROBE_SW_MAX_US);
        g_auto_tick_burst_ring = false;
        g_staircase_auto_irq0 = false;
        g_wave_active = false;
        CHECK(r.outcome == STROBE_RUN_OPEN_LOAD && r.irq_seen);
        CHECK(!strobe_live_armed());
        CHECK(strobe_gate_level() == 0u);
        CHECK(fault_current() == FAULT_NONE);
        strobe_info_t si;
        strobe_info(&si);
        CHECK(si.live_exit == STROBE_LIVE_EXIT_OPEN_LOAD);
        CHECK(si.last.outcome == r.outcome && si.last.irq_seen);
        CHECK(si.live_in.gate_proven == 306u); // MUST NOT advance staircase to 307!
    }

    // Control at level = 307 with healthy LED current -> stays live and proves 307!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(STROBE_LIVE_OPEN_LOAD_GATE_MAX));
    {
        strobe_info_t si;
        strobe_info(&si);
        CHECK(strobe_live_armed() && si.live_in.gate_proven == STROBE_LIVE_OPEN_LOAD_GATE_MAX);
    }

    // (b) `strobe cal 9.0` with open load MUST abort at first step >= 307
    //     (exactly 307, not the next coarse level 320), dropping gate to 0
    //     and setting STROBE_LIVE_EXIT_OPEN_LOAD.
    reset_all(true);
    CHECK(strobe_live_arm() == STROBE_OK);
    memset(&g_wave_prof, 0, sizeof g_wave_prof);
    g_wave_prof.count = 1u;
    g_wave_prof.width_us[0] = STROBE_CAL_WIDTH_US;
    g_wave_fault = WAVE_OPEN_LOAD;
    g_wave_active = true;
    g_auto_tick_burst_ring = true;
    g_staircase_auto_irq0 = true;
    strobe_cal_t c = strobe_cal(9.0f, NULL);
    g_auto_tick_burst_ring = false;
    g_staircase_auto_irq0 = false;
    g_wave_active = false;
    CHECK(c.res == STROBE_CAL_RES_LIVE_LOST);
    CHECK(strobe_live_last()->gate_level == STROBE_LIVE_OPEN_LOAD_GATE_MAX);
    CHECK(c.session_cap == 0u);
    CHECK(!strobe_live_armed());
    CHECK(strobe_gate_level() == 0u);
    {
        strobe_info_t si;
        strobe_info(&si);
        CHECK(si.live_exit == STROBE_LIVE_EXIT_OPEN_LOAD);
        const strobe_cal_point_t *pts = NULL;
        const size_t npts = strobe_cal_points(&pts);
        CHECK(npts > 0u);
        for (size_t i = 0; i < npts; i++) {
            CHECK(pts[i].level < STROBE_LIVE_OPEN_LOAD_GATE_MAX);
        }
    }

    // (c) WP5 detected live 145 ms putter shot above AND below the 307 guard when
    //     the LED bank opens mid-session (WAVE_OPEN_LOAD): Phase A runs,
    //     gated_live_analyse() detects open load, VETOES Phase B (0 tail words!),
    //     drops gate to 0, and exits live mode with STROBE_LIVE_EXIT_OPEN_LOAD!
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &putter) == STROBE_BURST_OK);
    shot_cfg_t cfg;
    uint64_t t_fire = 0u;
    const shot_result_t *sr;
    uint8_t rsp[LINK_MAX_PAYLOAD];
    const uint16_t levels[] = {310u, 93u};
    for (size_t j = 0; j < 2; j++) {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(levels[j]));
        shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM;
        cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        const uint32_t tx_before_watch = g_pio0_tx_puts;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_OPEN_LOAD, &t_fire));
        g_irq[0][0] = true; // Phase A finished IRQ0 cleanly on PIO0
        sim_advance_us(30010u);
        pitrac_service(); // fires hard-stop alarm -> drain -> gated_live_analyse() -> OPEN_LOAD!
        pitrac_service();
        CHECK(g_pio0_tx_puts == tx_before_watch); // ZERO Phase B tail words loaded!
        CHECK(!strobe_live_armed());
        CHECK(strobe_gate_level() == 0u);
        CHECK(fault_current() == FAULT_NONE);
        {
            strobe_info_t si;
            strobe_info(&si);
            CHECK(si.live_exit == STROBE_LIVE_EXIT_OPEN_LOAD);
        }
        sr = shot_last_ref();
        CHECK(sr != NULL && sr->end == SHOT_END_ABORTED && sr->strobe.outcome == STROBE_RUN_GATE_CUT);
        CHECK(sr->strobe.tail_cut_reason == STROBE_TAIL_CUT_LAUNCH &&
              strobe_tail_cut_reason() == STROBE_TAIL_CUT_LAUNCH);
        CHECK(link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp) >= LINK_SHOT_HEADER_BYTES);
        CHECK(rsp[10] == SHOT_END_ABORTED && (rsp[9] & LINK_SHOT_F_LIVE) != 0u);
    }

    // (d) A fully watched profile has no tail to cut. All programmed edges and
    // the final IRQ0 preceded the dark verdict: preserve both facts in shot last.
    reset_all(true);
    CHECK(arm_and_prove_live_gate(310u));
    shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM;
    memset(&cfg.custom, 0, sizeof cfg.custom);
    cfg.custom.count = 1u;
    cfg.custom.width_us[0] = STROBE_D8_PULSE0_US;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(trigger_cam_ready_and_open_gate(&cfg.custom, WAVE_OPEN_LOAD, &t_fire));
    sim_advance_us(strobe_profile_duration_us(&cfg.custom) + 2u);
    g_irq[0][0] = true;
    pitrac_service();
    sim_advance_us(CAM_HOLD_MARGIN_US);
    cam_rx_push(CAM_WORD_END);
    pitrac_service();
    sim_advance_us(STROBE_LIVE_POST_US);
    pitrac_service();
    pitrac_service();
    sr = shot_last_ref();
    CHECK(sr != NULL && sr->end == SHOT_END_ABORTED && sr->strobe.live_fired);
    CHECK(sr->strobe.outcome == STROBE_RUN_OPEN_LOAD && sr->strobe.irq_seen);
    CHECK(sr->pulses_fired == cfg.custom.count);
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u && fault_current() == FAULT_NONE);
    strobe_info_t info;
    strobe_info(&info);
    CHECK(info.live_exit == STROBE_LIVE_EXIT_OPEN_LOAD && info.last.irq_seen);
    CHECK(info.last.outcome == sr->strobe.outcome);
    CHECK(link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp) >= LINK_SHOT_HEADER_BYTES);
    CHECK(rsp[10] == SHOT_END_ABORTED && (rsp[9] & LINK_SHOT_F_LIVE) != 0u);
    return true;
}

// v1.65 Final-Gate F1 + F2 regression:
//   - No rail admission (PS_STANDBY / !power_rails_ready()) may EVER take the
//     1-word rolling average OR the unprimed shot_busy() ADC_5VIN_NOT_SAMPLED
//     early-return path — even when an aborted dry shot leaves PS_STANDBY +
//     SHOT_LOGGING (`shot_busy() == true`) with a primed IDLE ring!
//   - Steady-high PS_STANDBY + SHOT_LOGGING (both primed and post-gap/unprimed)
//     still runs the full 524-word post-request read and latches ON cleanly.
//   - In-flight rails-up control (`power_rails_ready() && shot_busy()`) keeps
//     both the <= 16 us primed fast path and <= 16 us unprimed NOT_SAMPLED path.
//   - Combined F1+F2 reproducer (physical button release in debounce during dry
//     shot + high -> USB drop + cmd_forceoff) stays in PS_STANDBY with latch 0.
static bool wp5_v165_f1_standby_logging_overlap_uses_fresh_read(void) {
    const uint16_t code_519 = 3220u; // ~5.19 V (valid Meanwell supply)
    const uint16_t code_465 = 2885u; // ~4.65 V (USB-only, < 5.05 V latch floor)

    // Helper pattern: reach the exact reachable PS_STANDBY + SHOT_LOGGING overlap
    // from a real dry detected shot interrupted by cmd_forceoff.
    for (int mode = 0; mode < 3; mode++) {
        // mode 0: high -> USB drop 224 us before admission (MUST stay latch 0 + FAULT_USB_POWER_ONLY)
        // mode 1: steady high 5.19 V, primed ring (MUST run full 524-word read >= 1000 us and latch ON)
        // mode 2: steady high 5.19 V, post-gap unprimed ring (MUST NOT early-return NOT_SAMPLED; MUST latch ON)
        reset_all(true);
        g_beam_on = true;
        CHECK(shot_arm(true));
        CHECK(shot_state() == SHOT_ARMED && power_rails_ready());
        g_v161_hw_2us_ring = true;
        g_v161_last_snap_us = 0u;
        g_v5_code = code_519;
        for (int i = 0; i < 80; i++) {
            sim_advance_us(20u);
            pitrac_service();
        }
        // Trigger a real 20 m/s dry detected shot so shot enters CAM_WAIT / FIRING.
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(shot_busy() && power_rails_ready());

        // Advance into the primed IDLE ring (dry shot switches ADC back to IDLE).
        for (int i = 0; i < 80; i++) {
            sim_advance_us(20u);
            pitrac_service();
        }
        CHECK(shot_busy());
        // Refresh active-ring tracking so the IDLE ring is primed (`!gap_unconfirmed && total_w >= 524`).
        {
            float v_chk = 0.0f;
            CHECK(adc_5vin_read(&v_chk) == ADC_5VIN_FRESH && v_chk > 5.10f);
        }
        if (mode == 0) {
            // Drop input to USB-only 4.65 V 224 us before emergency stop & admission.
            g_v5_code = code_465;
            sim_advance_us(224u);
        } else if (mode == 2) {
            // Force a >= 3 ms observation gap so !shot_fast_eligible in PS_STANDBY + SHOT_LOGGING.
            sim_advance_us(4000u);
        }

        // Invoke real cmd_forceoff (busy-allowed emergency stop):
        {
            char w0[] = "forceoff";
            char *av[1] = { w0 };
            cmd_forceoff(1, av);
        }
        pitrac_service(); // power_fsm_step -> PS_STANDBY (latch 0); shot_step -> SHOT_LOGGING!
        CHECK(power_fsm_state() == PS_STANDBY && !power_rails_ready());
        CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
        CHECK(shot_state() == SHOT_LOGGING && shot_busy());

        // Now request latch admission while STILL in PS_STANDBY + SHOT_LOGGING!
        const uint64_t t_req = g_now_us;
        CHECK(power_request_on());
        power_fsm_step(); // runs BEFORE shot_step() inside pitrac_service()
        CHECK((g_now_us - t_req) >= 1000u); // MUST run full 524-word post-request read!
        if (mode == 0) {
            CHECK(s_5vin_last > 4.60f && s_5vin_last < 4.70f);
            CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
            CHECK(fault_current() == FAULT_USB_POWER_ONLY);
            CHECK(power_fsm_state() == PS_FAULT);
        } else {
            CHECK(s_5vin_last > 5.10f && s_5vin_last < 5.30f);
            CHECK(gpio_get_out_level(PIN_LATCH_CONTROL));
            CHECK(fault_current() == FAULT_NONE);
            CHECK(power_fsm_state() == PS_POWERING_ON);
        }
        g_v161_hw_2us_ring = false;
    }

    // (d) Rails-up in-flight control (`power_rails_ready() && shot_busy()`):
    //     primed read stays <= 16 us (FRESH), and post-gap ineligible read returns
    //     ADC_5VIN_NOT_SAMPLED in <= 16 us (never blocking 1,048 us).
    reset_all(true);
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_519;
    for (int i = 0; i < 80; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    inject_ball_pass(20.0f);
    pitrac_service();
    for (int i = 0; i < 80; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    CHECK(power_rails_ready() && shot_busy());
    {
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH); // prime tracker
        sim_advance_us(20u);
        const uint64_t t0 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH);
        CHECK((g_now_us - t0) <= 16u && v5 > 5.10f);
        // After a >= 3 ms observation gap while rails are up and shot_busy():
        sim_advance_us(4000u);
        const uint64_t t1 = g_now_us;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_NOT_SAMPLED);
        CHECK((g_now_us - t1) <= 16u);
    }
    g_v161_hw_2us_ring = false;

    // (e) End-to-end F1 + F2 reproducer: physical button held 30 ms and released,
    //     dry 20 m/s pass 2.2 ms before release debounce expiry, high -> USB drop
    //     224 us before expiry, cmd_forceoff just before expiry -> service at and
    //     past expiry MUST remain in PS_STANDBY (latch 0, no fault, no restart!).
    reset_all(true);
    g_beam_on = true;
    CHECK(shot_arm(true));
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_519;
    // Hold physical button 30 ms (active low)
    g_pin[PIN_PWR_TOGGLE].in = false;
    for (int i = 0; i < 30; i++) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    // Release physical button, advance 22.8 ms (2.2 ms before 25 ms release debounce)
    g_pin[PIN_PWR_TOGGLE].in = true;
    sim_advance_us(1000u);
    pitrac_service();
    for (int i = 0; i < 21; i++) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    sim_advance_us(800u);
    pitrac_service();
    // Inject dry 20 m/s pass 2.2 ms before release debounce expiry
    inject_ball_pass(20.0f);
    pitrac_service();
    for (int i = 0; i < 95; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    // Drop supply to USB-only 4.65 V ~224 us before expiry
    g_v5_code = code_465;
    sim_advance_us(200u);
    {
        char w0[] = "forceoff";
        char *av[1] = { w0 };
        cmd_forceoff(1, av);
    }
    sim_advance_us(100u);
    pitrac_service(); // PS_FORCE_OFF -> PS_STANDBY (latch 0)
    CHECK(power_fsm_state() == PS_STANDBY && !gpio_get_out_level(PIN_LATCH_CONTROL));
    // Service well past release debounce expiry (50 ms): MUST stay PS_STANDBY, latch 0!
    for (int i = 0; i < 50; i++) {
        sim_advance_us(1000u);
        pitrac_service();
        CHECK(power_fsm_state() == PS_STANDBY && !gpio_get_out_level(PIN_LATCH_CONTROL));
        CHECK(fault_current() == FAULT_NONE);
    }
    g_v161_hw_2us_ring = false;
    return true;
}

// v1.65 r3 (r2 F1): Manual `adcmode burst` MUST be refused whenever the
// switched +5V rail is latched (both PS_RUNNING with Pi and PS_BENCH_RUNNING)
// without disturbing the running ch1 IDLE ring or sustained supply_lost()
// monitoring; allowed in PS_STANDBY (where latch admission still rejects
// NOT_SAMPLED); legitimate bounded live strobe BURST still succeeds!
static bool wp5_v165_r2_f1_adcmode_burst_refused_while_latched(void) {
    const uint16_t code_519 = 3220u; // ~5.19 V
    const uint16_t code_465 = 2885u; // ~4.65 V (USB-only, < V5_MIN_SUSTAINED 4.90 V)

    // (a) Exact r2 F1 Case 1 in PS_RUNNING (Pi present): `adcmode burst` MUST
    //     be refused, leaving ADC_MODE_IDLE undisturbed so a 4.65 V drop cuts
    //     the latch on FAULT_SUPPLY_LOST within the 500 ms debounce!
    reset_all(true);
    CHECK(power_fsm_state() == PS_RUNNING && power_pi_present());
    CHECK(gpio_get_out_level(PIN_LATCH_CONTROL));
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && shot_state() == SHOT_IDLE);
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_519;
    {
        char w0[] = "adcmode", w1[] = "burst";
        char *av[2] = { w0, w1 };
        cmd_adcmode(2, av);
    }
    CHECK(adc_engine_mode() == ADC_MODE_IDLE); // MUST NOT switch to ADC_MODE_BURST!
    g_v5_code = code_465;
    uint64_t t_drop = g_now_us;
    for (int i = 0; i < 80 && gpio_get_out_level(PIN_LATCH_CONTROL); i++) {
        sim_advance_us(10000u); // 10 ms steps
        pitrac_service();
    }
    CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
    CHECK(fault_current() == FAULT_SUPPLY_LOST);
    CHECK((g_now_us - t_drop) <= 750000u);
    g_v161_hw_2us_ring = false;

    // (b) Steady-good 5.19 V control in PS_RUNNING: `adcmode burst` refused,
    //     IDLE ring keeps latch UP for 1,000 ms with FAULT_NONE.
    reset_all(true);
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_519;
    {
        char w0[] = "adcmode", w1[] = "burst";
        char *av[2] = { w0, w1 };
        cmd_adcmode(2, av);
    }
    CHECK(adc_engine_mode() == ADC_MODE_IDLE);
    for (int i = 0; i < 20; i++) {
        sim_advance_us(50000u);
        pitrac_service();
        CHECK(power_fsm_state() == PS_RUNNING && gpio_get_out_level(PIN_LATCH_CONTROL));
        CHECK(fault_current() == FAULT_NONE);
    }
    g_v161_hw_2us_ring = false;

    // (c) PS_STANDBY (unlatched) allows manual `adcmode burst`, and latch
    //     admission refuses NOT_SAMPLED so latch can never close in BURST.
    power_request_force_off();
    pitrac_service();
    CHECK(power_fsm_state() == PS_STANDBY && !gpio_get_out_level(PIN_LATCH_CONTROL));
    {
        char w0[] = "adcmode", w1[] = "burst";
        char *av[2] = { w0, w1 };
        cmd_adcmode(2, av);
    }
    CHECK(adc_engine_mode() == ADC_MODE_BURST);
    CHECK(power_request_on());
    power_fsm_step();
    CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL) && fault_current() == FAULT_SUPPLY_UNREADABLE);

    // (d) Legitimate bounded live strobe BURST firing STILL succeeds in PS_RUNNING
    //     and restores ADC_MODE_IDLE cleanly.
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(power_fsm_state() == PS_RUNNING && gpio_get_out_level(PIN_LATCH_CONTROL));
    CHECK(adc_engine_mode() == ADC_MODE_IDLE && fault_current() == FAULT_NONE);
    return true;
}

// v1.65 r4 (r3 F1): Integrated real power_fsm.c + real adc_engine.c + real
// pitrac_service() verification of sustained supply supervision in latched
// PS_FAULT (FAULT_PI_BOOT_TIMEOUT) and in PS_POWERING_ON after the 250 ms
// one-shot rail check (Pi sense absent).
static bool wp5_v165_r3_f1_real_adc_latched_fault_and_powering_on(void) {
    const uint16_t code_519 = 3220u; // ~5.19 V
    const uint16_t code_465 = 2885u; // ~4.65 V (< V5_MIN_SUSTAINED 4.90 V)

    // Helper: reach latched PS_FAULT via real 90 s Pi boot timeout on 4-ch IDLE ring.
#define E2E_BOOT_TIMEOUT_FAULT() do { \
    reset_all(false); \
    power_request_force_off(); \
    pitrac_service(); \
    CHECK(power_fsm_state() == PS_STANDBY && !gpio_get_out_level(PIN_LATCH_CONTROL)); \
    g_v161_hw_2us_ring = true; \
    g_v161_last_snap_us = 0u; \
    g_v5_code = code_519; \
    g_pin[PIN_PI_3V3_SENSE].in = true; \
    g_pin[PIN_RPI5_ON].in = false; \
    CHECK(power_request_on()); \
    pitrac_service(); \
    CHECK(power_fsm_state() == PS_POWERING_ON && gpio_get_out_level(PIN_LATCH_CONTROL)); \
    sim_advance_us((uint64_t)RAIL_SETTLE_MS * 1000u); \
    pitrac_service(); \
    CHECK(power_fsm_state() == PS_PI_BOOTING && gpio_get_out_level(PIN_LATCH_CONTROL)); \
    sim_advance_us((uint64_t)(PI_BOOT_TIMEOUT_MS + 5u) * 1000u); \
    pitrac_service(); \
    CHECK(power_fsm_state() == PS_FAULT && gpio_get_out_level(PIN_LATCH_CONTROL)); \
    CHECK(fault_current() == FAULT_PI_BOOT_TIMEOUT); \
} while (0)

    // (a) Healthy 5.19 V in latched PS_FAULT stays latched for 2,000 ms.
    E2E_BOOT_TIMEOUT_FAULT();
    for (int i = 0; i < 20; i++) {
        sim_advance_us(100000u);
        pitrac_service();
        CHECK(power_fsm_state() == PS_FAULT && gpio_get_out_level(PIN_LATCH_CONTROL));
        CHECK(fault_current() == FAULT_PI_BOOT_TIMEOUT);
    }

    // (b) 5.19 V -> 4.65 V drop in latched PS_FAULT cuts latch within 650 ms,
    //     stays unlatched in PS_FAULT with FAULT_PI_BOOT_TIMEOUT even if RPI5_ON rises.
    g_v5_code = code_465;
    uint64_t t_drop = g_now_us;
    for (int i = 0; i < 80 && gpio_get_out_level(PIN_LATCH_CONTROL); i++) {
        sim_advance_us(10000u);
        pitrac_service();
    }
    CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
    CHECK((g_now_us - t_drop) <= 650000u);
    CHECK(power_fsm_state() == PS_FAULT && fault_current() == FAULT_PI_BOOT_TIMEOUT);
    g_pin[PIN_RPI5_ON].in = true;
    for (int i = 0; i < 10; i++) {
        sim_advance_us(100000u);
        pitrac_service();
        CHECK(power_fsm_state() == PS_FAULT && !gpio_get_out_level(PIN_LATCH_CONTROL));
        CHECK(fault_current() == FAULT_PI_BOOT_TIMEOUT);
    }

    // (c) Stalled ADC DMA in latched PS_FAULT cuts latch within 650 ms and
    //     preserves FAULT_PI_BOOT_TIMEOUT in unlatched PS_FAULT.
    E2E_BOOT_TIMEOUT_FAULT();
    g_v161_stall_main_dma = true;
    t_drop = g_now_us;
    for (int i = 0; i < 80 && gpio_get_out_level(PIN_LATCH_CONTROL); i++) {
        sim_advance_us(10000u);
        pitrac_service();
    }
    CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
    CHECK((g_now_us - t_drop) <= 650000u);
    CHECK(power_fsm_state() == PS_FAULT && fault_current() == FAULT_PI_BOOT_TIMEOUT);
    g_v161_stall_main_dma = false;

    // (d) PS_POWERING_ON drop at ~300 ms (after 250 ms one-shot passes, Pi 3V3
    //     absent): cuts latch within <= 650 ms (NOT delayed to 3,201 ms!).
    reset_all(false);
    power_request_force_off();
    pitrac_service();
    CHECK(power_fsm_state() == PS_STANDBY && !gpio_get_out_level(PIN_LATCH_CONTROL));
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    g_v5_code = code_519;
    g_pin[PIN_PI_3V3_SENSE].in = false;
    g_pin[PIN_RPI5_ON].in = false;
    CHECK(power_request_on());
    pitrac_service();
    CHECK(power_fsm_state() == PS_POWERING_ON && gpio_get_out_level(PIN_LATCH_CONTROL));
    sim_advance_us((uint64_t)RAIL_SETTLE_MS * 1000u);
    pitrac_service();
    CHECK(power_fsm_state() == PS_POWERING_ON && gpio_get_out_level(PIN_LATCH_CONTROL));
    sim_advance_us(50000u); // t = 300 ms
    pitrac_service();
    CHECK(power_fsm_state() == PS_POWERING_ON && gpio_get_out_level(PIN_LATCH_CONTROL));
    g_v5_code = code_465;
    t_drop = g_now_us;
    for (int i = 0; i < 80 && gpio_get_out_level(PIN_LATCH_CONTROL); i++) {
        sim_advance_us(10000u);
        pitrac_service();
    }
    CHECK(!gpio_get_out_level(PIN_LATCH_CONTROL));
    CHECK((g_now_us - t_drop) <= 650000u);
    CHECK(power_fsm_state() == PS_STANDBY && fault_current() == FAULT_SUPPLY_LOST);
    g_v161_hw_2us_ring = false;

#undef E2E_BOOT_TIMEOUT_FAULT
    return true;
}

// W1-3: Clean transient strictly inside a dark gap with 0 A in all scheduled
// windows MUST trigger abnormal waveform / open-load veto at gate >= 307 (never
// advancing staircase or authorizing Phase B), both in manual strobe_run() and
// in gated live detected shots.
static bool w1_3_dark_gap_transient_vetoes_open_load_and_phase_b(void) {
    // (a) Manual staircase firing at gate 307 (30 %): 2 x 20 us burst with 2000 us
    //     gap; clean 5 A transient at +1000..+1020 us (strictly inside dark gap),
    //     0 A in both scheduled windows -> MUST NOT advance staircase and MUST exit live!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(290u));
    CHECK(strobe_gate_set(STROBE_LIVE_OPEN_LOAD_GATE_MAX) == STROBE_OK);
    {
        strobe_burst_t b = { 20u, 2000u, 2u };
        g_wave_prof.count = 2u;
        g_wave_prof.t_rise_us[0] = 0u; g_wave_prof.width_us[0] = 20u;
        g_wave_prof.t_rise_us[1] = 2020u; g_wave_prof.width_us[1] = 20u;
        g_wave_fault = WAVE_DARK_GAP_TRANSIENT;
        g_wave_active = true;
        g_auto_tick_burst_ring = true;
        g_staircase_auto_irq0 = true;
        g_staircase_auto_dur_us = 2100u;
        sim_advance_us(150000u);
        strobe_result_t r = strobe_run(&b, (uint32_t)STROBE_SW_MAX_US);
        g_auto_tick_burst_ring = false;
        g_staircase_auto_irq0 = false;
        g_staircase_auto_dur_us = 32u;
        g_wave_active = false;
        g_wave_fault = WAVE_HEALTHY;

        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(!strobe_live_last()->load_matched && strobe_live_last()->unmatched_runs == 1u);
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_NOISY);
        strobe_info_t si; strobe_info(&si);
        CHECK(si.live_exit == STROBE_LIVE_EXIT_SHAPE);
        CHECK(si.live_in.gate_proven == 290u);
        (void)r;
    }

    // (b) Gated live 145 ms putter shot at gate 310: Phase A has 2 watched pulses
    //     (0 us and ~12,000 us) with 0 A in both windows and a clean 5 A transient
    //     at +1000..+1020 us (dark gap) -> MUST veto Phase B, drop gate to 0, exit live!
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);
    reset_all(true);
    CHECK(arm_and_prove_live_gate(310u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM;
    cfg.custom       = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_DARK_GAP_TRANSIENT, &t_fire));
    sim_advance_us(25000u);
    g_irq[0][0] = true;
    g_pio0_tx_puts = 0u;
    sim_advance_us(6000u); // fires hard-stop alarm -> drain -> gated_live_analyse()
    pitrac_service();
    pitrac_service();

    CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled); // Phase B MUST be vetoed!
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(!strobe_live_last()->load_matched && strobe_live_last()->unmatched_runs == 1u);
    CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_NOISY);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_last_ref()->pulse_peak_ma[0] == 0u && shot_last_ref()->pulse_peak_ma[1] == 0u);
    CHECK(shot_last_ref()->pulse_peak_ma[2] == 0u && shot_last_ref()->pulse_peak_ma[3] == 0u);
    return true;
}

// W1-5: Manual run_live() extends its rolling 10 s charge budget booking timestamp
// to burst completion so a 27.7 ms 5.94 mC burst + 4 bookings + compact burst at
// t = 10,003 ms MUST be refused (keeping rolling 10 s charge <= 30 mC).
static bool w1_5_manual_run_live_budget_extended_to_burst_end(void) {
    reset_all(true);
    CHECK(arm_and_prove_live_gate(31u));
    // Wait > 10 s so staircase setup bookings completely expire before our window test!
    sim_advance_us(11000000ULL);
    pitrac_service();

    // Burst 0 at t0: 11 pulses x 60 us = 5.94 mC at 9 A, gap 2704 us -> span 27,700 us (27.7 ms)!
    strobe_burst_t b_long = { 60u, 2704u, 11u };
    g_wave_prof.count = 11u;
    for (uint32_t i = 0u; i < 11u; i++) {
        g_wave_prof.t_rise_us[i] = i * (60u + 2704u);
        g_wave_prof.width_us[i]  = 60u;
    }
    g_wave_fault = WAVE_HEALTHY;
    g_wave_active = true;
    g_auto_tick_burst_ring = true;
    g_staircase_auto_irq0 = true;
    g_staircase_auto_dur_us = 27700u;

    const uint64_t t_burst0_start = g_now_us;
    strobe_result_t r0 = strobe_run(&b_long, (uint32_t)STROBE_SW_MAX_US);
    CHECK(r0.outcome == STROBE_RUN_OK && r0.booked && r0.live_fired);
    CHECK(strobe_live_armed());

    // 4 more compact 5.94 mC bookings inside the window (total 5 x 5.94 = 29.70 mC <= 30.0 mC)
    strobe_burst_t b_pack = { 60u, 200u, 11u };
    for (uint32_t i = 0u; i < 11u; i++) {
        g_wave_prof.t_rise_us[i] = i * (60u + 200u);
        g_wave_prof.width_us[i]  = 60u;
    }
    g_staircase_auto_dur_us = 2800u;
    for (int k = 0; k < 4; k++) {
        sim_advance_us(200000u); // +200 ms (> 100 ms interval)
        strobe_result_t rk = strobe_run(&b_pack, (uint32_t)STROBE_SW_MAX_US);
        CHECK(rk.outcome == STROBE_RUN_OK && rk.booked);
    }

    // Advance to exactly t_burst0_start + 10,003,000 us (10,003 ms after burst 0 START,
    // which is ONLY 9,975 ms after burst 0 END at +27.7 ms!).
    const uint64_t target_10003 = t_burst0_start + 10003000ULL;
    CHECK(target_10003 > g_now_us);
    sim_advance_us(target_10003 - g_now_us);

    // Compact 0.54 mC burst (1 x 60 us -> 29.70 + 0.54 = 30.24 mC > 30.0 mC) MUST be REFUSED!
    strobe_burst_t b_compact = { 60u, 0u, 1u };
    g_wave_prof.count = 1u;
    g_wave_prof.t_rise_us[0] = 0u; g_wave_prof.width_us[0] = 60u;
    g_staircase_auto_dur_us = 80u;
    strobe_result_t r_ref = strobe_run(&b_compact, (uint32_t)STROBE_SW_MAX_US);
    CHECK(r_ref.outcome == STROBE_RUN_REFUSED && r_ref.refusal == STROBE_REFUSE_BUDGET);

    // After burst 0's end + 10,000 ms (at +10,035 ms), the same compact burst IS admitted!
    sim_advance_us(32000ULL);
    strobe_result_t r_ok = strobe_run(&b_compact, (uint32_t)STROBE_SW_MAX_US);
    CHECK(r_ok.outcome == STROBE_RUN_OK && r_ok.booked);

    g_auto_tick_burst_ring = false;
    g_staircase_auto_irq0 = false;
    g_staircase_auto_dur_us = 32u;
    g_wave_active = false;
    return true;
}

// W1-6 & W1-15:
//   - W1-6: Witnessed Phase A + bad ADC coverage reports STROBE_RUN_READBACK_LOST
//     with live_fired == true and text containing "FIRED" (never "NOT FIRED").
//   - W1-15: Phase B cut early by END does NOT stamp unfired tail slots as
//     STROBE_PEAK_MA_UNWATCHED (0xFFFF) -- tail slots stay 0 while watched slots
//     keep measured Phase A mA; verified-complete Phase B DOES stamp 0xFFFF.
static bool w1_6_and_w1_15_honest_readback_lost_and_partial_tail_marks(void) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);

    // (a) W1-15: Launch Phase B on 4-pulse putter, then cut Phase B early via
    //     camera END IRQ BEFORE Phase B IRQ0 -> tail slots [2..3] MUST stay 0!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM;
    cfg.custom       = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

    // Complete Phase A cleanly -> enters TAIL_WAIT -> launches Phase B (TAIL_RUN)
    sim_advance_us(25000u);
    g_irq[0][0] = true;
    sim_advance_us(6000u);
    pitrac_service();
    pitrac_service();
    // Advance into Phase B's exact scheduled launch window via serviced ticks
    strobe_watch_plan_t wp;
    CHECK(strobe_live_watch_plan(putter.t_rise_us, putter.width_us, putter.gap_us,
                                 putter.count, strobe_profile_duration_us(&putter),
                                 STROBE_LIVE_WATCH_MAX_US, &wp));
    const uint64_t tail_launch_us = t_fire + (uint64_t)(wp.next_unwatched_rise_us - 3u);
    if (tail_launch_us + 5u > g_now_us) sim_advance_serviced_us((tail_launch_us + 5u) - g_now_us);
    pitrac_service();
    CHECK(shot_state() == SHOT_FIRING);
    CHECK(g_sm[0][0].enabled); // Phase B actively running!

    // Now camera exposure END arrives BEFORE Phase B raises IRQ0!
    g_irq[0][0] = false;
    cam_rx_push(CAM_WORD_END);
    pitrac_service();
    pitrac_service();

    CHECK(shot_state() == SHOT_IDLE);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_last_ref()->strobe.outcome == STROBE_RUN_GATE_CUT);
    // Watched Phase A pulses keep real measured mA; cut tail slots MUST be 0 (NOT 0xFFFF)!
    CHECK(shot_last_ref()->pulse_peak_ma[0] >= 8500u && shot_last_ref()->pulse_peak_ma[1] >= 8500u);
    CHECK(shot_last_ref()->pulse_peak_ma[2] == 0u && shot_last_ref()->pulse_peak_ma[3] == 0u);

    // (b) W1-6: Text check on STROBE_RUN_READBACK_LOST vs STROBE_RUN_NO_ADC
    CHECK(strstr(strobe_run_text(STROBE_RUN_READBACK_LOST), "FIRED") != NULL);
    CHECK(strstr(strobe_run_text(STROBE_RUN_READBACK_LOST), "NOT FIRED") == NULL);
    CHECK(strstr(strobe_run_text(STROBE_RUN_NO_ADC), "NOT FIRED") != NULL);
    return true;
}

// F1: Exact near-edge dark-interval transient at [+40, +60) us (all nominal
// 20 us windows at baseline; first gated window [+4, +24) us) MUST NOT prove
// load, advance the staircase at level 307, or authorize Phase B at level 310!
static bool f1_near_edge_40us_transient_vetoes_staircase_and_phase_b(void) {
    // (a) Manual staircase firing at level 307 (30 %): 2 x 20 us, 2000 us gap
    reset_all(true);
    CHECK(arm_and_prove_live_gate(290u));
    CHECK(strobe_gate_set(STROBE_LIVE_OPEN_LOAD_GATE_MAX) == STROBE_OK);
    {
        strobe_burst_t b = { 20u, 2000u, 2u };
        g_wave_prof.count = 2u;
        g_wave_prof.t_rise_us[0] = 0u; g_wave_prof.width_us[0] = 20u;
        g_wave_prof.t_rise_us[1] = 2020u; g_wave_prof.width_us[1] = 20u;
        g_wave_fault = WAVE_NEAR_EDGE_40US_TRANSIENT;
        g_wave_active = true;
        g_auto_tick_burst_ring = true;
        g_staircase_auto_irq0 = true;
        g_staircase_auto_dur_us = 2100u;
        sim_advance_us(150000u);
        (void)strobe_run(&b, (uint32_t)STROBE_SW_MAX_US);
        g_auto_tick_burst_ring = false;
        g_staircase_auto_irq0 = false;
        g_staircase_auto_dur_us = 32u;
        g_wave_active = false;
        g_wave_fault = WAVE_HEALTHY;

        CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        CHECK(!strobe_live_last()->load_matched && strobe_live_last()->unmatched_runs == 1u);
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_NOISY);
        strobe_info_t si; strobe_info(&si);
        CHECK(si.live_exit == STROBE_LIVE_EXIT_SHAPE);
        CHECK(si.live_in.gate_proven == 290u);
    }

    // (b) Gated live 145 ms putter at level 310 with [+40, +60) us transient:
    //     MUST veto Phase B (0 tail words), exit live, drop gate 0, and leave
    //     pulse_peak_ma[0..3] == 0!
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);
    reset_all(true);
    CHECK(arm_and_prove_live_gate(310u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM;
    cfg.custom       = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_NEAR_EDGE_40US_TRANSIENT, &t_fire));
    sim_advance_us(25000u);
    g_irq[0][0] = true;
    g_pio0_tx_puts = 0u;
    sim_advance_us(6000u);
    pitrac_service();
    pitrac_service();

    CHECK(g_pio0_tx_puts == 0u && !g_sm[0][0].enabled);
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(!strobe_live_last()->load_matched && strobe_live_last()->unmatched_runs == 1u);
    CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_NOISY);
    CHECK(shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_last_ref()->pulse_peak_ma[0] == 0u && shot_last_ref()->pulse_peak_ma[1] == 0u);
    CHECK(shot_last_ref()->pulse_peak_ma[2] == 0u && shot_last_ref()->pulse_peak_ma[3] == 0u);
    return true;
}

// ===========================================================================
// Option B (1.67): End-to-end LIVE detected shot via pure-C11 software Schmitt
// trigger + incremental ch5 DMA cursor + clipped-flank 4:1 FWHM recovery +
// blocked-beam stay-armed recovery + HPF_HOLD idle drift clean disarm!
// ===========================================================================
// Check the actual profile, not just its fallback flag. Protocol 5 still
// carries the nominal measurement, plus SATURATED, FALLBACK and UNCERTAIN.
static bool check_clipped_fallback(const shot_result_t *r) {
    CHECK(r && (r->refined.quality & DQ_SATURATED) && r->refined.adc_sat_samples >= 2u);
    CHECK(r->refined.speed_valid && r->refined.speed_mps > 0.0f && r->refined.adc_transit_ns > 0u);
    CHECK(r->refined.adc_transit_lo_ns == 0u && r->refined.adc_transit_hi_ns == 0u);
    CHECK(r->refined.speed_lo_mps == 0.0f && r->refined.speed_hi_mps == 0.0f);
    CHECK(r->used_fallback && r->interval_rejected && r->lut_bin == STROBE_LUT_NO_BIN);
    CHECK(r->first_delay_us == 0u && !r->late);
    strobe_profile_t driver;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &driver) == STROBE_BURST_OK);
    CHECK(r->profile.count == driver.count);
    for (unsigned i = 0u; i < driver.count; i++) {
        CHECK(r->profile.width_us[i] == driver.width_us[i] && r->profile.t_rise_us[i] == driver.t_rise_us[i]);
    }
    uint8_t rsp[LINK_MAX_PAYLOAD];
    const size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_HEADER_BYTES + driver.count * LINK_SHOT_PULSE_BYTES);
    const uint8_t flags = LINK_SHOT_F_SPEED_VALID | LINK_SHOT_F_FALLBACK | LINK_SHOT_F_UNCERTAIN;
    CHECK((rsp[9] & flags) == flags && le16(&rsp[14]) == r->refined.quality);
    CHECK(rsp[36] == STROBE_LUT_NO_BIN && rsp[46] == driver.count);
    const uint32_t speed_mm_s = le16(&rsp[32]) | ((uint32_t)le16(&rsp[34]) << 16);
    CHECK(speed_mm_s == (uint32_t)((double)r->refined.speed_mps * 1000.0 + 0.5));
    return true;
}

static bool option_b_live_clipped_ball_and_drift_and_blocked(void) {
    g_legacy_1frame = true;
    // A clipped Gaussian still reports the 20.5 m/s nominal, but only the
    // fixed D4/D8 driver profile may fire through the existing live gates.
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    CHECK(!detect_armed() && !g_detect_shot_mode); // PIO2 SM0 / U15 never armed!

    inject_ball_pass_ex(20.5f, 20000.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_profile_t driver;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &driver) == STROBE_BURST_OK);
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&driver, WAVE_HEALTHY, &t_fire));
    const uint32_t dur = strobe_profile_duration_us(&driver);
    sim_advance_us(dur + 20u);
    g_irq[0][0] = true;
    pitrac_service();
    sim_advance_us(STROBE_LIVE_POST_US + 50u);
    pitrac_service();
    cam_rx_push(CAM_WORD_END);
    for (int i = 0; i < 8 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED);
    CHECK(check_clipped_fallback(r));
    CHECK(fabsf(r->refined.speed_mps - 20.5f) < 0.25f && r->pulses_fired == driver.count);
    CHECK(r->strobe.live && r->strobe.live_fired && strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);

    // 2. Blocked beam (> 28 ms) while live SHOT_ARMED: discards pass, STAYS ARMED
    //    (beam stays ON, live stays armed!), clears on quiet, then fires cleanly on
    //    a subsequent real ball!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    g_idle_ch5_code = 2500u; // hand/object blocks curtain for 30 ms (> 28 ms ceiling)
    for (int i = 0; i < 150; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live() && beam_enabled() && strobe_live_armed());
    // Clear blocked object back to baseline 100 for 200 us -> recovers to IDLE ready for real ball!
    g_idle_ch5_code = 100u;
    sim_advance_us(200u);
    pitrac_service();
    CHECK(shot_state() == SHOT_ARMED && shot_last_ref() == NULL);
    // Real 42 m/s ball right after recovery triggers cleanly!
    inject_ball_pass_ex(42.0f, 2000.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(shot_state() == SHOT_CAM_WAIT);

    // 3. Excessive HPF_HOLD baseline drift while live SHOT_ARMED:
    //    idle floor drifts from 100 to 175 (+75 >= 3/4 * 90 = +67, still < thr_high 280)
    //    for > 52 ms -> cleanly disarms to SHOT_IDLE (beam OFF, ADC IDLE, HPF TRACK, READY 0)!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    {
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.armed_hpf_mode = HPF_HOLD;
        shot_set_cfg(&cfg);
    }
    CHECK(arm_live_and_settle());
    CHECK(shot_state() == SHOT_ARMED && beam_enabled() && g_hpf_mode == HPF_HOLD);
    g_idle_ch5_code = 175u;
    for (int i = 0; i < 400 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_IDLE && !shot_armed_live());
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_ARMED_DRIFT_FAULT);
    CHECK(!beam_enabled() && detect_hpf_mode() == HPF_TRACK && adc_engine_mode() == ADC_MODE_IDLE);
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    return true;
}

// ===========================================================================
// Board 5 seq 24: identical time coordinates, varying gain and pedestal. Only
// an unclipped pass is eligible for the speed-dependent LUT and deadline.
// ===========================================================================
static const uint16_t k_v167_f1_seq24[254] = {
    9u, 9u, 9u, 9u, 9u, 9u, 10u, 10u, 9u, 9u, 9u, 9u, 9u, 9u, 10u, 9u,
    9u, 9u, 9u, 10u, 9u, 9u, 10u, 9u, 10u, 9u, 9u, 9u, 9u, 9u, 10u, 9u,
    9u, 9u, 9u, 9u, 9u, 9u, 10u, 9u, 10u, 9u, 9u, 10u, 9u, 9u, 10u, 9u,
    9u, 9u, 9u, 9u, 9u, 9u, 10u, 9u, 9u, 9u, 9u, 9u, 9u, 9u, 10u, 9u,
    9u, 9u, 10u, 10u, 10u, 10u, 10u, 10u, 12u, 11u, 12u, 14u, 14u, 14u, 17u, 16u,
    18u, 19u, 20u, 22u, 25u, 26u, 29u, 32u, 33u, 35u, 40u, 44u, 46u, 54u, 59u, 67u,
    77u, 85u, 96u, 113u, 127u, 140u, 162u, 179u, 200u, 227u, 251u, 276u, 306u, 335u, 368u, 406u,
    439u, 475u, 516u, 553u, 598u, 645u, 690u, 738u, 790u, 840u, 895u, 950u, 1006u, 1064u, 1127u, 1184u,
    1244u, 1309u, 1372u, 1433u, 1500u, 1562u, 1627u, 1694u, 1754u, 1815u, 1881u, 1944u, 2005u, 2069u, 2128u, 2189u,
    2248u, 2304u, 2358u, 2418u, 2468u, 2515u, 2568u, 2615u, 2656u, 2701u, 2740u, 2776u, 2812u, 2843u, 2872u, 2896u,
    2913u, 2932u, 2948u, 2958u, 2962u, 2969u, 2969u, 2963u, 2956u, 2945u, 2927u, 2910u, 2888u, 2862u, 2834u, 2800u,
    2766u, 2731u, 2690u, 2648u, 2606u, 2559u, 2510u, 2460u, 2404u, 2350u, 2295u, 2239u, 2179u, 2122u, 2058u, 1997u,
    1938u, 1875u, 1811u, 1751u, 1686u, 1621u, 1561u, 1495u, 1431u, 1374u, 1311u, 1251u, 1195u, 1135u, 1079u, 1025u,
    970u, 914u, 868u, 817u, 767u, 722u, 676u, 631u, 589u, 547u, 508u, 470u, 435u, 400u, 369u, 339u,
    309u, 281u, 255u, 230u, 211u, 189u, 167u, 152u, 132u, 115u, 103u, 91u, 78u, 68u, 61u, 50u,
    45u, 36u, 31u, 28u, 22u, 18u, 16u, 13u, 10u, 9u, 10u, 9u, 9u, 9u,
};
static uint64_t g_v167_f1_t0_us;
static double   g_v167_f1_gain;

static uint16_t synth_v167_f1_seq24_ch5(uint64_t t_us) {
    if (t_us < g_v167_f1_t0_us) return g_idle_ch5_code;
    const uint64_t dt_us = t_us - g_v167_f1_t0_us;
    const size_t   idx   = (size_t)(dt_us / 64u);
    if (idx + 1u >= 254u) return g_idle_ch5_code;
    const double frac = (double)(dt_us % 64u) / 64.0;
    const double raw  = (double)k_v167_f1_seq24[idx] * (1.0 - frac)
                      + (double)k_v167_f1_seq24[idx + 1u] * frac;
    double scaled = (double)g_idle_ch5_code + g_v167_f1_gain * (raw - 9.0);
    if (scaled < 0.0) scaled = 0.0;
    if (scaled > 4095.0) scaled = 4095.0;
    return (uint16_t)llround(scaled);
}

// Exercise the real cursor, trigger, immutable snapshot and planner. A mock
// camera timeout completes the record without opening the strobe gate.
static bool record_replay(uint16_t (*source)(uint64_t)) {
    uint16_t (*saved)(uint64_t) = g_armed_ch5_fn;
    g_armed_ch5_fn = source;
    for (int step = 0; step < 200 && shot_state() == SHOT_ARMED; step++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    g_armed_ch5_fn = saved;
    CHECK(pump_ring_wait_to_cam_wait());
    cam_rx_push(CAM_WORD_TIMEOUT);
    for (int step = 0; step < 8 && shot_state() != SHOT_IDLE; step++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_CAM_TIMEOUT && r->gate == STROBE_GATE_CLOSED && r->pulses_fired == 0u);
    return true;
}

// Independent, native 64-us trace crossings for the nominal 4:1 oracle.
static double seq24_width_us(double level) {
    double rise = -1.0, fall = -1.0;
    for (size_t i = 0u; i + 1u < 254u; i++) {
        const double a = k_v167_f1_seq24[i], b = k_v167_f1_seq24[i + 1u];
        if (a < level && level <= b && rise < 0.0) rise = (double)i + (level - a)/(b - a);
        if (a >= level && level > b) fall = (double)i + (level - a)/(b - a);
    }
    return (rise >= 0.0 && fall > rise) ? 64.0 * (fall - rise) : 0.0;
}

static bool option_b_f1_seq24_gain_invariance_sequencer(void) {
    g_legacy_1frame = true;
    const double gains[] = {0.75, 1.0, 1.5, 2.0, 3.0, 4.0, 8.0, 11.0, 12.0};
    const uint16_t bases[] = {9u, 1700u};
    const double true_width_us = seq24_width_us(9.0 + (2969.0 - 9.0)/2.0);
    CHECK(fabs(true_width_us - 4304.507) < 0.001);
    for (size_t bi = 0; bi < 2u; bi++) {
        for (size_t gi = 0; gi < sizeof(gains)/sizeof(gains[0]); gi++) {
            reset_all(true);
            g_idle_ch5_code = bases[bi];
            g_path_mm = bi == 0u ? 41.0f : 38.3f;
            CHECK(arm_and_prove_live_gate(93u));
            CHECK(arm_live_and_settle());
            sim_advance_serviced_us(12000u);
            g_v167_f1_t0_us = g_now_us;
            g_v167_f1_gain = gains[gi];
            CHECK(record_replay(synth_v167_f1_seq24_ch5));
            const shot_result_t *r = shot_last_ref();
            const double true_speed = (double)g_path_mm * 1000.0 / true_width_us;
            if ((double)bases[bi] + gains[gi] * (2969.0 - 9.0) < DETECT_SAT_CODE) {
                CHECK(!(r->refined.quality & DQ_SATURATED) && r->refined.speed_valid);
                CHECK(r->refined.speed_lo_mps <= true_speed && true_speed <= r->refined.speed_hi_mps);
                CHECK(r->refined.adc_transit_lo_ns <= true_width_us*1000.0 &&
                      r->refined.adc_transit_hi_ns >= true_width_us*1000.0);
                CHECK(!r->used_fallback && !r->interval_rejected && r->lut_bin == (bi == 0u ? 9u : 8u));
                CHECK(r->profile.count == 5u);
            } else {
                CHECK(check_clipped_fallback(r));
                // The diagnostic follows visible flank levels, not the hidden
                // FWHM. It must remain available, including the former bin-11 case.
                const double l1 = bi == 0u ? 800.0 : 400.0;
                const double w1 = seq24_width_us(9.0 + l1 / gains[gi]);
                const double w2 = seq24_width_us(9.0 + 4.0*l1 / gains[gi]);
                CHECK(w1 > w2 && w2 > 0.0);
                const double nominal_us = sqrt((w1*w1 - w2*w2)/2.0);
                CHECK(fabs(r->refined.adc_transit_ns/1000.0 - nominal_us) < 16.0);
                CHECK(fabs(r->refined.speed_mps - g_path_mm*1000.0/nominal_us) < 0.07);
            }
        }
    }
    return true;
}

// Both optical profiles quantize identically at every ADC conversion. Only
// the unobservable core differs; its half-height width is not the Gaussian's.
static bool g_twin_extra_core;
static uint64_t g_twin_center_us;
static uint16_t twin_code(uint64_t t_us, bool extra_core) {
    const double sigma = (40000.0 / 20.5) / sqrt(8.0 * log(2.0));
    const double x = ((double)t_us - (double)g_twin_center_us) / sigma;
    double h = 20000.0 * exp(-0.5*x*x);
    if (extra_core && fabs(x) < 1.0) {
        const double u = 1.0 - x*x;
        h += 4000.0*u*u*u;  // added only where the broad component already exceeds the rail
    }
    return (uint16_t)llround(fmin(4095.0, 100.0 + h));
}
static uint16_t synth_twin_ch5(uint64_t t_us) { return twin_code(t_us, g_twin_extra_core); }

static bool option_b_identical_clipped_peaks_fallback(void) {
    g_legacy_1frame = true;
    const double hidden_speed = 20.5 * sqrt(log(2.0)/log(20000.0/12000.0));
    CHECK(hidden_speed > 23.8 && hidden_speed < 24.0);
    // First replay the two indistinguishable profiles in LUT mode. Then check
    // that no other requested pattern (even an explicit custom one) can
    // consume the estimate or override the fixed fallback.
    const strobe_pattern_mode_t modes[] = {STROBE_PAT_LUT, STROBE_PAT_LUT, STROBE_PAT_SHORT,
                                           STROBE_PAT_MIXED, STROBE_PAT_UPSTREAM, STROBE_PAT_CUSTOM};
    uint32_t first_width = 0u;
    for (size_t i = 0u; i < sizeof(modes)/sizeof(modes[0]); i++) {
        reset_all(true);
        g_path_mm = 40.0f;
        g_idle_ch5_code = 100u;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.pattern_mode = modes[i];
        if (modes[i] == STROBE_PAT_CUSTOM)
            CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &cfg.custom) == STROBE_BURST_OK);
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        g_twin_extra_core = i != 0u;
        g_twin_center_us = g_now_us + 5000u;
        for (unsigned dt = 0u; dt <= 10000u; dt += 8u)
            CHECK(twin_code(g_now_us + dt, false) == twin_code(g_now_us + dt, true));
        CHECK(record_replay(synth_twin_ch5));
        const shot_result_t *r = shot_last_ref();
        CHECK(check_clipped_fallback(r));
        CHECK(fabsf(r->refined.speed_mps - 20.5f) < 0.25f);
        CHECK(r->pattern_mode == modes[i]);
        if (i == 0u) first_width = r->refined.adc_transit_ns;
        else CHECK(first_width == r->refined.adc_transit_ns);
    }
    return true;
}

static uint64_t g_v168_sq_t0_us;
static uint16_t synth_v168_clipped_square_ch5(uint64_t t_us) {
    if (t_us >= g_v168_sq_t0_us && t_us < g_v168_sq_t0_us + 2000u) return 4095u;
    return g_idle_ch5_code;
}

static uint64_t g_v168_mic_onset_us;
static uint16_t synth_v168_mic_ch7(uint64_t t_us) {
    if (t_us >= g_v168_mic_onset_us && t_us < g_v168_mic_onset_us + 400u) {
        return (((t_us - g_v168_mic_onset_us) / 8u) & 1u) ? (2048u - 250u) : (2048u + 412u);
    }
    return 2048u;
}

// ===========================================================================
// Upgrade A (1.68 -> 1.70): Live armed HPF mode (`track` default vs `hold`),
// SHOT_SETTLING stays HPF_TRACK in both modes, armed integrity monitor checks
// bound s_armed_hpf, and (1.70 owner policy) DSHOT_ADC_DRIFT_FAULT is gated
// strictly to HPF_HOLD while HPF_TRACK stays armed across sustained golfer-
// setup reflections and post-BLOCKED_WAIT tau=0.653 s decay tails!
// ===========================================================================
static uint64_t g_v170_decay_t0_us = 0u;
static uint16_t v170_post_block_decay_ch5(uint64_t t_us) {
    const double dt_s = (t_us > g_v170_decay_t0_us)
                      ? ((double)(t_us - g_v170_decay_t0_us) / 1e6) : 0.0;
    const double v = 100.0 + 90.0 * exp(-dt_s / 0.653);
    return (uint16_t)llround(v);
}

static bool v168_upgrade_a_live_hpf_track_hold_and_drift_fault(void) {
    // 1. Default HPF_TRACK: settles in TRACK, arms in TRACK, tamper to HOLD disarms cleanly.
    reset_all(true);
    CHECK(shot_cfg()->armed_hpf_mode == HPF_TRACK);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    gpio_put(PIN_HPF_TOGGLE, HPF_SEL_HOLD != 0);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && !shot_armed_live() && !beam_enabled());
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_ARMED_HOLD_LOST);

    // 2. Explicit HPF_HOLD: settles in TRACK, switches to HOLD on ARMED, tamper to TRACK disarms.
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    {
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.armed_hpf_mode = HPF_HOLD;
        shot_set_cfg(&cfg);
    }
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    for (int i = 0; i < 160 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
    CHECK(g_hpf_mode == HPF_HOLD && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_HOLD != 0));
    gpio_put(PIN_HPF_TOGGLE, HPF_SEL_TRACK != 0);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && !shot_armed_live() && !beam_enabled());
    CHECK(g_hpf_mode == HPF_TRACK && gpio_get_out_level(PIN_HPF_TOGGLE) == (HPF_SEL_TRACK != 0));
    CHECK(!gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_ARMED_HOLD_LOST);

    // 3. Explicit HPF_HOLD: sustained baseline drift STILL trips SHOT_DISARM_ARMED_DRIFT_FAULT!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    {
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.armed_hpf_mode = HPF_HOLD;
        shot_set_cfg(&cfg);
    }
    CHECK(arm_live_and_settle());
    CHECK(shot_state() == SHOT_ARMED && g_hpf_mode == HPF_HOLD);
    g_idle_ch5_code = 175u; // +75 >= 3/4 * 90 (+67) while < thr_high (280)
    for (int i = 0; i < 400 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_IDLE && !shot_armed_live() && !beam_enabled());
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_ARMED_DRIFT_FAULT);
    CHECK(shot_last_disarm()->last_drift >= 67u && shot_last_disarm()->base_code == 100u);

    // 4. Default HPF_TRACK (1.70): stays armed across BOTH:
    //    (4a) sustained [0.75 * thr_low, thr_high) golfer-setup reflections (> 200 ms), AND
    //    (4b) a > 28 ms BLOCKED_WAIT followed by a tau = 0.653 s decay tail from thr_low (190)
    //         down through 0.75 * thr_low (167, > 188 ms),
    //    then triggers, refines, and fires a subsequent real ball pass cleanly live!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live() && g_hpf_mode == HPF_TRACK);
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_NONE);

    // (4a) Sustained golfer-setup reflection: base=100, thr_low=190, thr_high=280;
    //      hold 220 codes (+120, well inside [0.75*90=+67, +180)) for 250 ms (> 200 ms).
    g_idle_ch5_code = 220u;
    for (int i = 0; i < 250; i++) {
        sim_advance_us(1000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live() && beam_enabled());
    }
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY) && shot_last_disarm()->reason == SHOT_DISARM_NONE);

    // (4b) > 28 ms BLOCKED_WAIT (35 ms at 2500 codes) followed by tau = 0.653 s decay
    //      tail from thr_low (190) down through 0.75 * thr_low (167, > 188 ms):
    g_idle_ch5_code = 2500u;
    for (int i = 0; i < 175; i++) { // 35 ms > 28 ms DETECT_ADC_BLOCKED_MAX_US
        sim_advance_us(200u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live() && beam_enabled());
    }
    g_v170_decay_t0_us = g_now_us;
    // Assert exact decay premise: starts at thr_low (190), still >= 167 (+67 drift_limit) at 188 ms,
    // and decays below 167 by 300 ms.
    CHECK(v170_post_block_decay_ch5(g_v170_decay_t0_us) == 190u);
    CHECK(v170_post_block_decay_ch5(g_v170_decay_t0_us + 188000u) >= 167u);
    CHECK(v170_post_block_decay_ch5(g_v170_decay_t0_us + 300000u) < 167u);
    g_armed_ch5_fn = v170_post_block_decay_ch5;
    for (int i = 0; i < 300; i++) { // 300 ms decay tail
        sim_advance_us(1000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live() && beam_enabled());
    }
    CHECK(gpio_get_out_level(PIN_SYSTEM_READY) && shot_last_disarm()->reason == SHOT_DISARM_NONE);

    // Return to quiet 100-code baseline for 20 ms, then inject and fire a real 20.5 m/s ball!
    g_armed_ch5_fn  = NULL;
    g_idle_ch5_code = 100u;
    for (int i = 0; i < 20; i++) {
        sim_advance_us(1000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ARMED);
    }
    inject_ball_pass_ex(20.5f, 2000.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_pattern_cfg_t pcfg;
    strobe_pattern_result_t pres;
    strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
    pcfg.hand = STROBE_HAND_RH;
    CHECK(strobe_build_pattern(&pcfg, 20.5f, &pres) == STROBE_PLAN_OK && !pres.used_fallback);
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
    const uint32_t dur_us = strobe_profile_duration_us(&pres.profile);
    sim_advance_us(dur_us + 20u);
    g_irq[0][0] = true;
    pitrac_service();
    sim_advance_us(STROBE_LIVE_POST_US + 50u);
    pitrac_service();
    cam_rx_push(CAM_WORD_END);
    for (int i = 0; i < 8 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    const shot_result_t *r = shot_last_ref();
    CHECK(r != NULL && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 20.5f) < 0.25f);
    CHECK(r->strobe.live && r->strobe.live_fired && r->pulses_fired == pres.profile.count);
    CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
    CHECK(shot_last_disarm()->reason == SHOT_DISARM_NONE);
    return true;
}

// ===========================================================================
// Upgrade B (1.68): Selectable / Hybrid Clipped-Flank Strobe Planning
// (`fallback`, `hybrid`, `estimate`, `clip_max`, `clip_derate`) + strict
// honesty & safety invariants (`DQ_SATURATED`, zero certified bounds,
// `LINK_SHOT_F_UNCERTAIN = 1`, conservative `delay_us = 0`, live guards).
// ===========================================================================
static bool check_clipped_derated_plan(const shot_result_t *r, uint8_t expect_bin) {
    CHECK(r && (r->refined.quality & DQ_SATURATED) && r->refined.adc_sat_samples >= 2u);
    CHECK(r->refined.speed_valid && r->refined.speed_mps > 0.0f && r->refined.adc_clip_frac_q8 > 0u);
    // NEVER fabricate certified bounds on a clipped peak!
    CHECK(r->refined.adc_transit_lo_ns == 0u && r->refined.adc_transit_hi_ns == 0u);
    CHECK(r->refined.speed_lo_mps == 0.0f && r->refined.speed_hi_mps == 0.0f);
    // Clipped plan selected: NOT fallback, STILL marked uncertain, conservative delay_us == 0!
    CHECK(!r->used_fallback && r->clip_plan_used && r->interval_rejected);
    CHECK(r->lut_bin == expect_bin && r->first_delay_us == 0u && !r->late);
    // Protocol 5 wire check: SPEED_VALID=1, FALLBACK=0, UNCERTAIN=1, bin == expect_bin!
    uint8_t rsp[LINK_MAX_PAYLOAD];
    const size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_HEADER_BYTES + r->profile.count * LINK_SHOT_PULSE_BYTES);
    CHECK((rsp[9] & LINK_SHOT_F_SPEED_VALID) != 0u);
    CHECK((rsp[9] & LINK_SHOT_F_FALLBACK) == 0u);
    CHECK((rsp[9] & LINK_SHOT_F_UNCERTAIN) != 0u);
    CHECK((rsp[9] & LINK_SHOT_F_LATE) == 0u);
    CHECK(rsp[36] == expect_bin && rsp[46] == r->profile.count);
    const uint32_t delay_wire = le16(&rsp[42]) | ((uint32_t)le16(&rsp[44]) << 16);
    CHECK(delay_wire == 0u);
    return true;
}

static bool v168_upgrade_b_clip_fallback_hybrid_estimate_live_and_proto5(void) {
    g_legacy_1frame = true;
    // 1. HYBRID (default clip_max=100%, clip_derate=8%) on Board 5 seq 24 @ 2x clip
    //    (nominal ~10.13 m/s, clip_frac < 100%, derated ~9.32 m/s -> LUT bin 9!)
    //    Fires LIVE end-to-end through full readback + schedule-matched load proof!
    {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.clip_mode = SHOT_CLIP_HYBRID;
        cfg.clip_max_pct = 100u;
        cfg.clip_derate_pct = 8u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 2.0;
        g_armed_ch5_fn = synth_v167_f1_seq24_ch5;
        for (int step = 0; step < 200 && shot_state() == SHOT_ARMED; step++) {
            sim_advance_us(200u);
            pitrac_service();
        }
        g_armed_ch5_fn = NULL;
        CHECK(pump_ring_wait_to_cam_wait());
        // Fire live using the actual planned bin 9 profile through strobe_live readback!
        strobe_pattern_cfg_t pcfg;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
        strobe_pattern_result_t pres;
        CHECK(strobe_build_pattern(&pcfg, 9.32f, &pres) == STROBE_PLAN_OK && pres.lut_bin == 9u);
        CHECK(complete_live_profile_from_cam_wait(&pres.profile, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live && r->strobe.live_fired);
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
        CHECK(check_clipped_derated_plan(r, 9u));
        CHECK((uint32_t)r->refined.adc_clip_frac_q8 * 100u <= 100u * 256u);
    }

    // 2. HYBRID (clip_max=100%) on Board 5 seq 24 @ 12x heavy clip (clip_frac > 100%):
    //    MUST fall back to STROBE_UPSTREAM_DRIVER!
    {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.clip_mode = SHOT_CLIP_HYBRID;
        cfg.clip_max_pct = 100u;
        cfg.clip_derate_pct = 8u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 12.0;
        CHECK(record_replay(synth_v167_f1_seq24_ch5));
        const shot_result_t *r = shot_last_ref();
        CHECK(check_clipped_fallback(r));
        CHECK(!r->clip_plan_used && (uint32_t)r->refined.adc_clip_frac_q8 * 100u > 100u * 256u);
    }

    // 3. HYBRID with clip_max=0%: ALWAYS falls back even on mild 1.5x clip!
    {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.clip_mode = SHOT_CLIP_HYBRID;
        cfg.clip_max_pct = 0u;
        cfg.clip_derate_pct = 8u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 1.5;
        CHECK(record_replay(synth_v167_f1_seq24_ch5));
        const shot_result_t *r = shot_last_ref();
        CHECK(check_clipped_fallback(r));
        CHECK(!r->clip_plan_used && r->refined.adc_clip_frac_q8 > 0u);
    }

    // 4. ESTIMATE (clip_derate=8%) on heavy 12x seq 24 (clip_frac > 100%):
    //    4:1 fit passes -> uses derated LUT bin (11.97 * 0.92 ~ 11.01 -> bin 11)!
    {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.clip_mode = SHOT_CLIP_ESTIMATE;
        cfg.clip_derate_pct = 8u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 12.0;
        CHECK(record_replay(synth_v167_f1_seq24_ch5));
        const shot_result_t *r = shot_last_ref();
        const uint8_t exp_bin = (uint8_t)floor((double)r->refined.speed_mps * 0.92);
        CHECK(check_clipped_derated_plan(r, exp_bin));
        CHECK((uint32_t)r->refined.adc_clip_frac_q8 * 100u > 100u * 256u);
    }

    // 5. ESTIMATE on clipped flat-top square (4:1 fit fails quality gates -> !speed_valid):
    //    MUST STILL fall back safely to STROBE_UPSTREAM_DRIVER!
    {
        reset_all(true);
        g_idle_ch5_code = 100u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.clip_mode = SHOT_CLIP_ESTIMATE;
        cfg.clip_derate_pct = 8u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v168_sq_t0_us = g_now_us;
        CHECK(record_replay(synth_v168_clipped_square_ch5));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && (r->refined.quality & (DQ_SATURATED | DQ_NO_CROSSING)) == (DQ_SATURATED | DQ_NO_CROSSING));
        CHECK(!r->refined.speed_valid && r->refined.adc_clip_frac_q8 == 0u);
        CHECK(r->used_fallback && !r->clip_plan_used && r->interval_rejected);
        CHECK(r->lut_bin == STROBE_LUT_NO_BIN && r->first_delay_us == 0u);
    }

    // 6. Derate shift & missing-bin fallback under ESTIMATE:
    //    20.5 m/s clipped Gaussian: derate 0% -> bin 20; derate 20% (16.4 m/s) -> bin 16;
    //    5.0 m/s clipped Gaussian with derate 25% (3.75 m/s -> missing bin 3) -> 1.72-C 6-pulse putter!
    //    97.0 m/s clipped Gaussian with derate 0% (97.0 m/s -> missing bin 97) -> 8-pulse driver fallback!
    {
        const struct { float speed; uint8_t derate; uint8_t expect_bin; bool expect_fb; uint32_t expect_cnt; } cases[] = {
            { 20.5f,  0u, 20u, false, 5u },
            { 20.5f, 20u, 16u, false, 5u },
            {  5.0f, 25u, STROBE_LUT_NO_BIN, true, 6u },
            { 97.0f,  0u, STROBE_LUT_NO_BIN, true, 8u },
        };
        for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
            reset_all(true);
            g_idle_ch5_code = 100u;
            g_path_mm = 40.0f;
            CHECK(arm_and_prove_live_gate(93u));
            shot_cfg_t cfg;
            shot_cfg_default(&cfg);
            cfg.clip_mode = SHOT_CLIP_ESTIMATE;
            cfg.clip_derate_pct = cases[ci].derate;
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());
            inject_ball_pass_ex(cases[ci].speed, 20000.0);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            cam_rx_push(CAM_WORD_TIMEOUT);
            for (int step = 0; step < 8 && shot_state() != SHOT_IDLE; step++) {
                sim_advance_us(20u);
                pitrac_service();
            }
            const shot_result_t *r = shot_last_ref();
            CHECK(r != NULL && r->end == SHOT_END_CAM_TIMEOUT);
            if (cases[ci].expect_fb) {
                if (cases[ci].expect_cnt == 8u) {
                    CHECK(check_clipped_fallback(r));
                } else {
                    CHECK(r->used_fallback && r->interval_rejected && r->lut_bin == STROBE_LUT_NO_BIN);
                    CHECK(r->profile.count == 6u && r->profile.width_us[0] == STROBE_PUTTER_WIDTH_US);
                }
                CHECK(!r->clip_plan_used && (r->lut_flags & STROBE_LUT_F_MISSING) != 0u);
            } else {
                CHECK(check_clipped_derated_plan(r, cases[ci].expect_bin));
            }
        }
    }

    // Explicit fixed patterns ignore speed: retain that pattern and uncertainty,
    // but do not claim a derated planning speed in the operator's shot report.
    const strobe_pattern_mode_t fixed[] = { STROBE_PAT_UPSTREAM, STROBE_PAT_CUSTOM };
    for (size_t i = 0u; i < sizeof fixed / sizeof fixed[0]; i++) {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.clip_mode = SHOT_CLIP_ESTIMATE;
        cfg.pattern_mode = fixed[i];
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &cfg.custom) == STROBE_BURST_OK);
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 2.0;
        CHECK(record_replay(synth_v167_f1_seq24_ch5));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->refined.speed_valid && (r->refined.quality & DQ_SATURATED));
        CHECK(r->interval_rejected && !r->used_fallback && r->first_delay_us == 0u);
        CHECK(!r->clip_plan_used && r->clip_plan_speed_mps == 0.0f);
    }

    // 7. Unclipped seq 24 under HYBRID / ESTIMATE keeps 100% certified unclipped behavior!
    {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.clip_mode = SHOT_CLIP_ESTIMATE;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 1.0;
        CHECK(record_replay(synth_v167_f1_seq24_ch5));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && !(r->refined.quality & DQ_SATURATED) && r->refined.speed_valid);
        CHECK(!r->used_fallback && !r->clip_plan_used && !r->interval_rejected);
        CHECK(r->lut_bin == 9u && r->refined.adc_clip_frac_q8 == 0u);
    }
    return true;
}

// ===========================================================================
// Upgrade C (1.68): End-to-end live mic onset scoring on existing s_snap_ch7
// (`mic=log` vs `mic=off`) + Protocol 5 wire-layout invariance!
// ===========================================================================
static bool v168_upgrade_c_live_mic_scoring_and_proto5_invariance(void) {
    // 1. Default mic_diag == true (log): scores acoustic onset leading optical fall.
    {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_idle_mic_code = 2048u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 1.0;
        // seq 24 falling thr_low crossing occurs near ~15,000 us after t0; place mic
        // impact onset at t0 + 13,160 us (~1840 us lead before optical fall!).
        g_v168_mic_onset_us = g_v167_f1_t0_us + 13160u;
        g_armed_ch7_fn = synth_v168_mic_ch7;
        CHECK(record_replay(synth_v167_f1_seq24_ch5));
        g_armed_ch7_fn = NULL;
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->refined.speed_valid && !r->used_fallback && r->lut_bin == 9u);
        CHECK(r->mic.valid && r->mic.onset_valid && !r->mic.conv_err);
        CHECK(r->mic.baseline == 2048u && r->mic.peak_dev == 412u && r->mic.rms_x16 > 0u);
        const int32_t exp_lead_us = (int32_t)(r->det_ev.t_last_fall_est_us - g_v168_mic_onset_us);
        CHECK(r->mic.samples > 1000u && exp_lead_us > 1700 && exp_lead_us < 2000);
        CHECK(abs(r->mic.onset_lead_us - exp_lead_us) <= 16);
        // Verify Protocol 5 wire length is strictly unchanged (47 + n_pulses * 8)!
        uint8_t rsp[LINK_MAX_PAYLOAD];
        const size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
        CHECK(n == LINK_SHOT_HEADER_BYTES + r->profile.count * LINK_SHOT_PULSE_BYTES);
    }

    // 2. mic_diag == false (off): skips mic scoring cleanly without affecting optical shot!
    {
        reset_all(true);
        g_idle_ch5_code = 9u;
        g_idle_mic_code = 2048u;
        g_path_mm = 41.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg;
        shot_cfg_default(&cfg);
        cfg.mic_diag = false;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_serviced_us(12000u);
        g_v167_f1_t0_us = g_now_us;
        g_v167_f1_gain = 1.0;
        g_v168_mic_onset_us = g_v167_f1_t0_us + 11960u;
        g_armed_ch7_fn = synth_v168_mic_ch7;
        CHECK(record_replay(synth_v167_f1_seq24_ch5));
        g_armed_ch7_fn = NULL;
        const shot_result_t *r = shot_last_ref();
        CHECK(r != NULL && r->refined.speed_valid && !r->used_fallback && r->lut_bin == 9u);
        CHECK(!r->mic.valid && !r->mic.onset_valid && r->mic.samples == 0u);
    }
    // Real DMA snapshot rejects MIC conversion errors. It cannot certify speed,
    // but the optical event must still reach the camera with the existing fallback.
    reset_all(true);
    g_idle_ch5_code = 9u;
    g_idle_mic_code = 0x8000u;
    g_path_mm = 41.0f;
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_serviced_us(12000u);
    g_v167_f1_t0_us = g_now_us;
    g_v167_f1_gain = 1.0;
    CHECK(record_replay(synth_v167_f1_seq24_ch5));
    const shot_result_t *bad = shot_last_ref();
    CHECK(bad && bad->snap_meta.conv_err && bad->snap_meta.valid_samples == 0u);
    CHECK(bad->used_fallback && (bad->refined.quality & DQ_NO_ADC) && !bad->refined.speed_valid);
    CHECK(!bad->mic.valid && !bad->mic.onset_valid && bad->mic.conv_err);
    return true;
}

// ===========================================================================
// v1.69 Item 1: Board 5 exact tau = 0.653 s cold decay (9 + 1300*exp(-t/0.653)),
//               non-monotonic post-strobe peak/bounce, and every disarm reason
//               + diagnostic snapshot (elapsed_ms, mean, p2p, drift, base_code).
// ===========================================================================
static uint16_t board5_cold_decay_ch5(uint64_t t_us) {
    const double dt_s = (t_us > g_transient_t0_us) ? ((double)(t_us - g_transient_t0_us) / 1e6) : 0.0;
    double v = 9.0 + 1300.0 * exp(-dt_s / 0.653);
    if (v > 4095.0) v = 4095.0;
    return (uint16_t)llround(v);
}

static uint16_t diagnostic_ch5(uint64_t t_us) {
    return ((t_us / 8u) & 1u) ? 144u : 136u;
}

static uint16_t board5_shallow_peak_ch5(uint64_t t_us) {
    const uint64_t dt = t_us >= g_transient_t0_us ? t_us - g_transient_t0_us : 0u;
    if (dt < 300000u) return 100u;
    if (dt < 400000u) return 105u;
    if (dt < 500000u) return 110u;
    return dt < 600000u ? 115u : 110u;
}

static uint16_t board5_post_strobe_bounce_ch5(uint64_t t_us) {
    const double dt_s = (t_us > g_transient_t0_us) ? ((double)(t_us - g_transient_t0_us) / 1e6) : 0.0;
    double v;
    if (dt_s < 0.45) {
        // Rising recovery after strobe undershoot into a local peak around 0.45 s.
        v = 20.0 + 240.0 * sin((dt_s / 0.45) * 1.5707963267948966);
    } else if (dt_s < 0.60) {
        // Brief 150 ms flat-ish peak where dV/dt crosses zero (~260 codes).
        const double d = dt_s - 0.50;
        v = 260.0 - 1200.0 * d * d;
    } else {
        // Exponential decay back down to steady-state 9 codes.
        v = 9.0 + 240.0 * exp(-(dt_s - 0.60) / 0.653);
    }
    if (v < 0.0) v = 0.0;
    if (v > 4095.0) v = 4095.0;
    return (uint16_t)llround(v);
}

static bool v169_item1_board5_decay_bounce_and_disarm_reasons(void) {
    // (a) Board 5 exact cold 25% beam-on decay: 9 + 1300 * exp(-t / 0.653)
    //     at default thr_high=180 / thr_low=90 (drift_limit = 67 codes).
    {
        reset_all(true);
        CHECK(shot_last_disarm()->reason == SHOT_DISARM_NONE);
        CHECK(arm_and_prove_live_gate(93u));
        g_transient_t0_us = g_now_us;
        g_armed_ch5_fn    = board5_cold_decay_ch5;

        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);

        // Must stay SETTLING past 0.75 s (old premature exit ~467 codes) and 2.0 s!
        for (int i = 0; i < 200; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING);

        // Converges cleanly within 2.3..3.2 s (< 10.0 s cap) with residual < 50 codes!
        for (int i = 0; i < 150 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
        const uint64_t settle_ms = (g_now_us - g_transient_t0_us) / 1000u;
        CHECK(settle_ms >= 2300u && settle_ms <= 3200u);
        const uint16_t armed_v = board5_cold_decay_ch5(g_now_us);
        CHECK(armed_v >= 9u && (armed_v - 9u) < 50u); // residual < 50 < default drift_limit (67)!

        // Hold ARMED for 3.0 s while ch5 decays all the way to steady-state 9 codes:
        // MUST NOT trip DSHOT_ADC_DRIFT_FAULT!
        for (int i = 0; i < 3000; i++) {
            sim_advance_us(1000u);  // 125 samples: all fit in a single cursor batch
            pitrac_service();
            CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
        }
        CHECK(shot_last_disarm()->reason == SHOT_DISARM_NONE);
    }

    // (b) Post-strobe non-monotonic peak/bounce: MUST NOT exit on local peak at ~0.5 s;
    //     converges cleanly after peak decays and holds ARMED with zero drift fault!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_transient_t0_us = g_now_us;
        g_armed_ch5_fn    = board5_post_strobe_bounce_ch5;

        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
        for (int i = 0; i < 100; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING); // did NOT exit on the 0.45-0.60 s peak!

        for (int i = 0; i < 350 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
        const uint16_t armed_v = board5_post_strobe_bounce_ch5(g_now_us);
        CHECK(armed_v >= 9u && (armed_v - 9u) < 50u);
        const uint64_t tenths = (g_now_us - g_transient_t0_us + 50000u) / 100000u;
        CHECK(tenths >= 23u && tenths <= 32u);

        for (int i = 0; i < 3000; i++) {
            sim_advance_us(1000u);
            pitrac_service();
            CHECK(shot_state() == SHOT_ARMED);
        }
    }

    // At 250/350/450/550 ms, every step is +5 (passes 6), but the
    // four means span 15 (>12). The next 110 gives [105,110,115,110].
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_transient_t0_us = g_now_us;
        g_armed_ch5_fn = board5_shallow_peak_ch5;
        CHECK(shot_arm_live());
        sim_advance_serviced_until(g_transient_t0_us + 590000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_SETTLING && !gpio_get_out_level(PIN_SYSTEM_READY));
        sim_advance_serviced_until(g_transient_t0_us + 690000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY));
    }

    // (c) All disarm reasons + diagnostic fields:
    //   1. SETTLE_TIMEOUT (10.0 s in v1.70, preserved across no-op shot_arm(false) in IDLE)
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_armed_ch5_fn = oscillating_ch5;
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
        for (int i = 0; i < 550; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING); // still settling past old 5.0 s cap
        for (int i = 0; i < 470 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(10000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_IDLE);
        CHECK(shot_arm(false)); // no-op in IDLE MUST NOT overwrite SETTLE_TIMEOUT with USER!
        const shot_disarm_info_t *d = shot_last_disarm();
        CHECK(d->reason == SHOT_DISARM_SETTLE_TIMEOUT);
        CHECK(d->elapsed_ms >= 9990u && d->elapsed_ms <= 10100u &&
              d->last_mean >= 200u && d->last_drift == 200u && d->base_code == 0u);
    }

    //   2. 1.72-A rail-flat guard: flat 3950 (3950+180 >= DETECT_SAT_CODE) now
    //      stays SHOT_SETTLING instead of premature SETTLE_ADC_INIT, then settles
    //      cleanly into SHOT_ARMED once ch5 drops off the rail to 100!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        g_idle_ch5_code = 3950u;
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
        for (int i = 0; i < 200; i++) {
            sim_advance_us(5000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_SETTLING); // 1.72-A: still waiting off the rail past 1.0 s!
        g_idle_ch5_code = 100u;
        for (int i = 0; i < 120 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(5000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED);
        CHECK(shot_arm(false));
    }

    //   3. ARMED_DRIFT_FAULT (explicit HPF_HOLD in v1.70)
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        {
            shot_cfg_t cfg;
            shot_cfg_default(&cfg);
            cfg.armed_hpf_mode = HPF_HOLD;
            shot_set_cfg(&cfg);
        }
        CHECK(arm_live_and_settle());
        CHECK(g_hpf_mode == HPF_HOLD);
        g_idle_ch5_code = 175u; // +75 >= 67 drift_limit
        for (int i = 0; i < 400 && shot_state() == SHOT_ARMED; i++) {
            sim_advance_us(200u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_IDLE);
        const shot_disarm_info_t *d = shot_last_disarm();
        CHECK(d->reason == SHOT_DISARM_ARMED_DRIFT_FAULT);
        CHECK(d->base_code == 100u && d->last_mean == 175u && d->last_drift == 75u && d->last_p2p == 0u);
    }

    //   4. ARMED_HW_ERR (DMA unsafe flagged while ARMED ring still marked on)
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        // Last good ARMED batch differs from the flat settling baseline. An
        // empty poll and a rejected conversion batch must not overwrite it.
        g_armed_ch5_fn = diagnostic_ch5;
        for (int i = 0; i < 4; ++i) {
            sim_advance_us(256u);
            pitrac_service();
        }
        pitrac_service();
        g_armed_ch5_fn = NULL;
        g_idle_ch5_code = 0x8001u;
        sim_advance_us(256u);
        pitrac_service();
        s_ring_dma_unsafe = true;
        sim_advance_us(200u);
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE);
        const shot_disarm_info_t *d = shot_last_disarm();
        CHECK(d->reason == SHOT_DISARM_ARMED_HW_ERR && d->base_code == 100u);
        // Integer mean of alternating 136/144 with either parity of retired groups.
        CHECK(d->last_mean >= 139u && d->last_mean <= 140u && d->last_p2p == 8u);
        CHECK(d->last_drift == d->last_mean - 100u);
    }
    return true;
}

// ===========================================================================
// v1.69 Item 2: SHOT_CAM_TIMEOUT_DEFAULT == 4000 us, max_cam 1000 us headroom
//               clamp vs strobe_gated_budget_ok_at_launch under tmo=20000 us
//               and worst-case freeze_rel_us, plus post-launch t_trig_launch
//               timeout anchoring vs actually expired hard stop.
// ===========================================================================
static bool v169_item2_cam_timeout_default_max_cam_and_post_launch_budget(void) {
    _Static_assert(SHOT_CAM_TIMEOUT_DEFAULT == 4000u, "default cam timeout must be 4000 us");
    _Static_assert(SHOT_LIVE_CAM_BUDGET_MARGIN_US == 1000u, "live max_cam margin must be 1000 us");

    // (a) q1-style shot (22.56 m/s LUT bin 22) with worst-case tmo=20000 us +
    //     400 us pre-launch setup delay (which blew old 200 us margin!) +
    //     500 us post-launch ISR right after CAM_PIO enable: MUST fire cleanly!
    {
        reset_all(true);
        CHECK(shot_cfg()->cam_timeout_us == 4000u);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_LUT;
        cfg.cam_timeout_us = 20000u; // explicit worst-case 20 ms timeout
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        strobe_pattern_cfg_t pcfg;
        strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
        CHECK(strobe_build_pattern(&pcfg, 22.56f, &pres) == STROBE_PLAN_OK && !pres.used_fallback);

        inject_ball_pass(22.56f); // cmp > 1500 us -> q1-style mid shot
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);

        // Advance through RING_WAIT until en_snap is ready, then inject BOTH a
        // 400 us pre-launch delay and a 500 us post-launch ISR!
        sim_advance_us(220u);
        pitrac_service(); // requests en_snap
        sim_advance_us(5u);
        g_pause_on_clk_hz_us        = 400u;
        g_pause_after_cam_enable_us = 500u;
        pitrac_service();
        CHECK(shot_state() == SHOT_CAM_WAIT); // NOT aborted by shot.c:1132!

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 20u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_FIRED);
        // max_cam clamped timeout_us strictly <= rem_burst - freeze_rel_us - 1000 us:
        CHECK(shot_last_ref()->cam_req.timeout_us < 20000u);
        // Only the 400 us before launch belongs to the trigger-to-launch stages.
        const shot_stage_timing_t *st = shot_last_stage_timing();
        CHECK(st && st->arm_cam_us == 400u);
        CHECK(st->arm_cam_us + st->loop_gap_us <= shot_last_ref()->analysis_us);
    }

    // (b) Split putter freeze_rel_us = 28,000 us with tmo = 20,000 us:
    //     clamps cleanly to ~2,245 us >= CAM_TIMEOUT_MIN_US and completes FIRED!
    {
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &putter) == STROBE_BURST_OK);
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_CUSTOM;
        cfg.custom         = putter;
        cfg.cam_timeout_us = 20000u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        const float encoded_tmo_us = cam_cycles_to_us(
            cam_timeout_release_cycles(&camera_last()->plan), camera_last()->plan.sys_hz);
        CHECK(encoded_tmo_us >= 1500.0f && encoded_tmo_us <= 2500.0f);
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(STROBE_LIVE_WATCH_MAX_US + 250u);
        pitrac_service();
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
    }

    // (c) Post-launch 37 ms ISR (hard-stop alarm ACTUALLY expired after enable):
    //     post-launch check MUST still abort fail-closed!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_MIXED;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass(22.56f);
        pitrac_service();
        sim_advance_us(220u);
        pitrac_service();
        sim_advance_us(5u);
        g_pause_after_cam_enable_us = 37000u; // hardware stop alarm fires right after enable!
        pitrac_service();
        pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_ABORTED);
        CHECK(!g_sm[1][0].enabled && !g_sm[0][0].enabled);
        CHECK(shot_last_stage_timing() && shot_last_stage_timing()->arm_cam_us == 0u);
    }

    // A clamped putter handshake has already timed out at the post-launch
    // check. Its watch deadline still fits relative to the real trigger; the
    // sequencer must read the PIO timeout, not abort on a fictitious new FIRE.
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US,
                                    &cfg.custom) == STROBE_BURST_OK);
        cfg.cam_timeout_us = 20000u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        sim_advance_us(220u);
        pitrac_service();
        sim_advance_us(5u);
        g_pause_on_clk_hz_us = 700u;
        g_pause_after_cam_enable_us = 2500u;
        pitrac_service();
        CHECK(g_pause_after_cam_enable_us == 0u && shot_state() == SHOT_CAM_WAIT);
        CHECK(cam_cycles_to_us(cam_timeout_release_cycles(&camera_last()->plan),
                               camera_last()->plan.sys_hz) < 2500.0f);
        cam_rx_push(CAM_WORD_TIMEOUT);
        pitrac_service(); pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_CAM_TIMEOUT);
    }

    // A fully watched last rise at 27,999 us with a 100 us width needs
    // 28,311 us (including gated PIO END and post samples), NOT 28,000.
    // With a 3,000 us cam_margin_us reserve (28,000 + 3,000 + 200 = 31,200 would
    // fit, whereas 28,311 + 3,000 + 200 = 31,511 > 31,500 hard stop), it must never launch.
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("cam_margin_us"), 3000u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM;
        cfg.custom.count = 2u;
        cfg.custom.width_us[0] = 10u;
        cfg.custom.gap_us[0] = 27989u;
        cfg.custom.width_us[1] = 100u;
        cfg.custom.t_rise_us[1] = 27999u;
        cfg.cam_timeout_us = 20000u;
        strobe_watch_plan_t w;
        CHECK(strobe_live_watch_plan(cfg.custom.t_rise_us, cfg.custom.width_us, cfg.custom.gap_us,
                                     2u, strobe_profile_duration_us(&cfg.custom),
                                     STROBE_LIVE_WATCH_MAX_US, &w));
        CHECK(w.full_burst && w.freeze_rel_us == 28311u);
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        const uint32_t n_cam = g_cam_sm_enable_count;
        inject_ball_pass(20.0f);
        pitrac_service();
        for (int i = 0; i < 80 && shot_state() != SHOT_IDLE; ++i) {
            sim_advance_us(20u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_REFUSED &&
              shot_last_ref()->strobe.refusal == STROBE_REFUSE_ADC);
        CHECK(g_cam_sm_enable_count == n_cam && !g_sm[0][0].enabled);
    }
    return true;
}

// ===========================================================================
// v1.69 Item 3: Fast shot (cmp <= 1500 us, like Board 5 q2 @ 29.31 m/s)
//               completes non-blocking ARMED->BURST transition BEFORE running
//               synchronous refine+mic+plan so BURST fills baseline in parallel
//               (ring_first_us <= 50 us, NOT +1794 us!), while q1-style slow
//               shots (cmp > 1500 us) preserve F6 slow-ball dwell in ARMED.
// ===========================================================================
static bool v169_item3_fast_shot_burst_overlap_before_analysis_and_slow_dwell(void) {
    // (a) Fast shot (29.31 m/s, measured Schmitt transit 1398 us) with 2 pending DMA stop polls:
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_MIXED;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_delay_dma_stop_polls = 2u; // realistic ~2-20 us RP2354B ARMED->BURST stop
        g_blocking_wait_calls  = 0u;
        // At this FWHM the 2000-code Gaussian crosses the Schmitt thresholds
        // too far apart (>1500 us); it exercises the slow branch, not overlap.
        inject_ball_pass_ex(29.31f, 275.0);
        g_probe_refine = true;
        pitrac_service(); // poll #1 in begin(), poll #2 in pre-plan step_analysing() -> WAIT!
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(g_refine_calls == 0u);
        CHECK(adc_ring_nb_stop_pending());
        CHECK(adc_engine_mode() != ADC_MODE_BURST);

        // Next superloop tick (+15 us): DMA stop finishes and starts ADC_MODE_BURST!
        sim_advance_us(15u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(!adc_ring_nb_stop_pending());
        CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_running());

        // +10 us later: first ADC0 samples written -> ring_first_us stamped (~25 us)
        // BEFORE synchronous refine+mic+plan runs!
        sim_advance_us(10u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(g_refine_calls == 1u && g_refine_mode == ADC_MODE_BURST &&
              g_refine_written > 0u && g_refine_written < STROBE_LIVE_RING_READY_SAMPLES);
        g_probe_refine = false;

        // Finish remaining ~175 us baseline -> SHOT_CAM_WAIT -> FIRED!
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(g_blocking_wait_calls == 0u);

        strobe_pattern_cfg_t pcfg;
        strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&pcfg, 29.31f, &pres) == STROBE_PLAN_OK);

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 20u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 5u);
        CHECK(r->det_ev.cmp_transit_us > 0u && r->det_ev.cmp_transit_us <= 1500u);
        CHECK(r->strobe.ring_first_us <= 50u);  // stamped BEFORE analysis, NOT +1794 us!
        CHECK(r->strobe.ring_ready_us <= 300u);
    }

    // (b) Slow/mid shot (cmp > 1500 us, e.g. 4.2 m/s with x_ref=1 mm):
    //     stays in ADC_MODE_ARMED (+5V_IN fresh) during pre-fire dwell!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_MIXED;
        cfg.x_ref_mm     = 1.0f;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass(4.2f);
        g_probe_refine = true;
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(adc_engine_mode() == ADC_MODE_ARMED && adc_ring_running());
        CHECK(g_refine_calls == 1u && g_refine_mode == ADC_MODE_ARMED);
        g_probe_refine = false;
        float v5 = 0.0f;
        CHECK(adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f);
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(adc_engine_mode() == ADC_MODE_BURST);
    }
    return true;
}

// ===========================================================================
// v1.69 Item 4: Full 2.0 .. 100.0 m/s sweep (step 0.1 m/s = 981 speeds)
//               verifying strobe_build_pattern() + strobe_validate_live_profile()
//               + REAL strobe_live_watch_plan() across MIXED, SHORT (10 us &
//               auto), LUT (RH/LH, slot0 false/true), and UPSTREAM, PLUS live
//               E2E firing of mode=mixed inside the 9.3 m/s Phase B tail band!
// ===========================================================================
static bool v169_item4_watch_plan_sweep_2_to_100_mps(void) {
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;
    strobe_watch_plan_t wp;

    for (int vi = 20; vi <= 1000; vi++) {
        const float v = (float)vi / 10.0f;

        // 1. MIXED default (2x10 + 3x35 aperiodic)
        strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
        CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
        CHECK(strobe_live_watch_plan(res.profile.t_rise_us, res.profile.width_us,
                                     res.profile.gap_us, res.profile.count,
                                     strobe_profile_duration_us(&res.profile),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));

        // 2. SHORT default (10 us) and auto blur-budget (0 us)
        for (int auto_w = 0; auto_w < 2; auto_w++) {
            strobe_pattern_cfg_default(&cfg, STROBE_PAT_SHORT);
            cfg.short_width_us = auto_w ? 0u : STROBE_D8_PULSE0_US;
            CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
            CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
            CHECK(strobe_live_watch_plan(res.profile.t_rise_us, res.profile.width_us,
                                         res.profile.gap_us, res.profile.count,
                                         strobe_profile_duration_us(&res.profile),
                                         STROBE_LIVE_WATCH_MAX_US, &wp));
        }

        // 3. LUT (both hands, require_slot0 false & true)
        for (unsigned h = 0u; h < STROBE_HAND__COUNT; h++) {
            for (int req0 = 0; req0 < 2; req0++) {
                strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
                cfg.hand = (strobe_hand_t)h;
                cfg.require_slot0 = (req0 != 0);
                CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
                CHECK(strobe_validate_live_profile(&res.profile, STROBE_SW_MAX_US) == STROBE_BURST_OK);
                CHECK(strobe_live_watch_plan(res.profile.t_rise_us, res.profile.width_us,
                                             res.profile.gap_us, res.profile.count,
                                             strobe_profile_duration_us(&res.profile),
                                             STROBE_LIVE_WATCH_MAX_US, &wp));
            }
        }
    }

    // 4. Live E2E firing of default mode=mixed at 9.3 m/s (where raw pulse #4 at
    //    268/9.3 = 28,817 us is shifted by tail-slack to 29,996 us for clean Phase B!):
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t scfg; shot_cfg_default(&scfg);
        scfg.pattern_mode = STROBE_PAT_MIXED;
        shot_set_cfg(&scfg);
        CHECK(arm_live_and_settle());

        strobe_pattern_cfg_default(&cfg, STROBE_PAT_MIXED);
        // Distinguish exact nominal geometry from the live tail-slack adjustment.
        // Both contracts cannot hold at this speed: the nominal 268 mm pulse
        // rises at FIRE+28,821 us, just 821 us after freeze (2,000 required).
        const uint32_t widths[] = {10u, 10u, 35u, 35u, 35u};
        strobe_profile_t nominal;
        CHECK(strobe_profile_from_nonuniform_slots(9.3f, widths, 5u, &nominal, NULL)
              == STROBE_BURST_OK);
        CHECK(nominal.t_rise_us[4] == 28817u);
        CHECK(!strobe_live_watch_plan(nominal.t_rise_us, nominal.width_us, nominal.gap_us,
                                      nominal.count, strobe_profile_duration_us(&nominal),
                                      STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(strobe_build_pattern(&cfg, 9.3f, &res) == STROBE_PLAN_OK);
        CHECK(res.profile.count == 5u && res.profile.t_rise_us[4] >= 29996u);
        CHECK(strobe_live_watch_plan(res.profile.t_rise_us, res.profile.width_us,
                                     res.profile.gap_us, res.profile.count,
                                     strobe_profile_duration_us(&res.profile),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 4u);

        inject_ball_pass(9.3f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&res.profile, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(STROBE_LIVE_WATCH_MAX_US + 250u);
        pitrac_service();
        CHECK(strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
        const uint64_t tail_us = t_fire + (uint64_t)(wp.next_unwatched_rise_us - 3u);
        if (tail_us + 5u > g_now_us) sim_advance_serviced_us((tail_us + 5u) - g_now_us);
        pitrac_service();
        CHECK(g_sm[0][0].enabled); // Phase B pulse #4 launched cleanly!
        sim_advance_us(200u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();
        CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->end == SHOT_END_FIRED);
        CHECK(shot_last_ref()->pulses_fired == 5u);
    }
    return true;
}

// ===========================================================================
// v1.69 FINAL_GATE F1: Healthy long-delay LUT shots (x_ref_mm = 1.0 mm ->
//                      35.3 mm upstream travel > 4,000 us at 7.5 / 9.0 m/s)
//                      at the 4,000 us default cam_timeout_us MUST dwell
//                      non-blockingly and fire all 5 pulses at exact absolute
//                      target timestamps in BOTH dry mode and live fast-shot
//                      mode (0 us and 1,800 us analysis time), while explicit
//                      short-timeout live controls still refuse fail-closed
//                      with ZERO charge booked!
// ===========================================================================
static bool lut_default_4ms_deadlines(bool skipped) {
    // Historical rows let the same real shot/camera path prove that a nonzero
    // first_slot_offset survives all the way to launch, not merely to the planner.
    const strobe_lut_bin_t slot2[] = {
        {{0u, 0u, 31u, 38u, 51u, 100u}, STROBE_LUT_F_NO_SLOT0},
        {{0u, 0u, 36u, 45u, 56u,  68u}, STROBE_LUT_F_NO_SLOT0}
    };
    // (a) Dry long-delay LUT controls (x_ref_mm = 1.0 -> x_exit - x_ref = 35.3 mm):
    //     1) 40 mm, 7.5 m/s, RH bin 7 (travel 4,707 + 250 = 4,957 us > 4,000 us)
    //     2) 40 mm, 9.2 m/s, RH bin 9 (travel 3,837 + 250 = 4,087 us > 4,000 us)
    const struct { float path_mm; float v_mps; uint8_t expect_bin; } dry_cases[2] = {
        { 40.0f, 7.5f, 7u },
        { 40.0f, 9.2f, 9u },
    };
    for (size_t ci = 0u; ci < 2u; ci++) {
        reset_all(true);
        const uint8_t bin = skipped ? (ci == 0u ? 9u : 14u) : dry_cases[ci].expect_bin;
        const float speed = skipped ? (ci == 0u ? 9.5f : 14.5f) : dry_cases[ci].v_mps;
        if (skipped) lut_test_override_set(STROBE_HAND_RH, bin, &slot2[ci]);
        g_path_mm = dry_cases[ci].path_mm;
        g_beam_on = true;
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        CHECK(cfg.cam_timeout_us == 4000u);
        cfg.pattern_mode = STROBE_PAT_LUT;
        cfg.hand         = STROBE_HAND_RH;
        cfg.x_ref_mm     = skipped ? STROBE_EXIT_CENTER_MM : 1.0f;
        shot_set_cfg(&cfg);
        CHECK(shot_cfg()->x_ref_mm == cfg.x_ref_mm);
        CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
        // Prime ARMED 100 ms (500 x 200 us) just like reviewer F1 probe.
        for (int i = 0; i < 500; i++) {
            sim_advance_us(200u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED);

        g_cam_sm_enable_count = 0u;
        inject_ball_pass(speed);
        pitrac_service();
        // Must dwell non-blockingly in SHOT_ANALYSING (NOT refuse immediately!).
        CHECK(shot_state() == SHOT_ANALYSING && g_cam_sm_enable_count == 0u);
        for (int i = 0; i < 1500 && shot_state() == SHOT_ANALYSING; i++) {
            sim_advance_us(20u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_CAM_WAIT && g_cam_sm_enable_count == 1u);

        // Complete dry handshake and burst cleanly.
        const cam_run_t *cr = camera_last();
        CHECK(cr && cr->state == CAM_RUN_WAITING);
        cam_rx_push(cr->plan.d);
        pitrac_service();
        CHECK(shot_state() == SHOT_FIRING);
        sim_advance_us(40000u);
        g_irq[0][0] = true;
        cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && !r->used_fallback);
        CHECK(r->lut_bin == bin && r->pulses_fired == (skipped ? 4u : 5u));
        CHECK(!r->late && r->first_delay_us <= 4000u);
        // Verify exact absolute first-pulse deadline (analysis_us + first_delay_us)
        // matches strobe_compute_first_delay(v, ..., first_slot_offset_us, 0) within 2 us!
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
        CHECK(strobe_build_pattern(&pcfg, r->refined.speed_mps, &pres) == STROBE_PLAN_OK);
        CHECK(skipped ? pres.first_slot_offset_us > 4000u : pres.first_slot_offset_us == 0u);
        strobe_first_delay_t fd = strobe_compute_first_delay(
            r->refined.speed_mps, STROBE_EXIT_CENTER_MM, cfg.x_ref_mm,
            STROBE_LUT_READINESS_US, STROBE_LUT_DELAY_US, pres.first_slot_offset_us, 0u);
        CHECK(fd.valid && !fd.late);
        const uint64_t realized_rel = (uint64_t)r->analysis_us + (uint64_t)r->first_delay_us;
        const uint64_t diff = (realized_rel >= fd.first_delay_us)
                            ? (realized_rel - fd.first_delay_us)
                            : (fd.first_delay_us - realized_rel);
        CHECK(diff <= 2u);
    }

    // (b) Live fast-shot branch: 6.0 mm, 9.2 m/s, RH bin 9, x_ref_mm = 1.0 mm
    //     (measured Schmitt transit <= 1,500 us -> step_triggered starts BURST
    //     immediately; two-phase burst at 28 ms watch; target ~4,087 us > 4,000 us
    //     default timeout), tested with BOTH 0 us and 1,800 us modeled analysis time!
    const uint64_t analysis_delays[2] = { 0u, 1800u };
    const float live_speed = skipped ? 14.5f : 9.2f;
    if (skipped) lut_test_override_set(STROBE_HAND_RH, 14u, &slot2[1]);
    for (size_t ai = 0u; ai < 2u; ai++) {
        reset_all(true);
        g_path_mm = skipped ? 10.5f : 6.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        CHECK(cfg.cam_timeout_us == 4000u);
        cfg.pattern_mode = STROBE_PAT_LUT;
        cfg.hand         = STROBE_HAND_RH;
        cfg.x_ref_mm     = skipped ? STROBE_EXIT_CENTER_MM : 1.0f;
        shot_set_cfg(&cfg);
        CHECK(shot_cfg()->x_ref_mm == cfg.x_ref_mm);
        CHECK(arm_live_and_settle());
        for (int i = 0; i < 500; i++) {
            sim_advance_us(200u);
            pitrac_service();
        }
        strobe_info_t si0; strobe_info(&si0);
        g_cam_sm_enable_count = 0u;
        g_refine_delay_us     = analysis_delays[ai];
        inject_ball_pass(live_speed);
        pitrac_service();
        // Fast-shot overlap started BURST immediately!
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_running());
        const uint32_t gen_first_burst = adc_ring_generation();

        // Advance 20 us -> refine+plan runs, detects budget/cam dwell needed,
        // aborts premature BURST cleanly with ZERO charge booked, returns to IDLE!
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && g_cam_sm_enable_count == 0u);
        strobe_info_t si_mid; strobe_info(&si_mid);
        CHECK(fabsf(si_mid.budget_used_mc - si0.budget_used_mc) < 1e-4f);
        CHECK(strobe_live_armed());

        // Dwell in ADC_MODE_IDLE (+5V_IN refreshes!) until target_fire - pre_fire ->
        // re-enters a fresh BURST -> RING_WAIT -> SHOT_CAM_WAIT!
        bool saw_idle_fresh = false;
        for (int i = 0; i < 1000 && shot_state() == SHOT_ANALYSING; i++) {
            sim_advance_us(20u);
            pitrac_service();
            if (adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running()) {
                float v5 = 0.0f;
                if (adc_5vin_read(&v5) == ADC_5VIN_FRESH && v5 > 5.0f) saw_idle_fresh = true;
            }
        }
        CHECK(saw_idle_fresh);
        CHECK(shot_state() == SHOT_CAM_WAIT && g_cam_sm_enable_count == 1u);
        CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_generation() != gen_first_burst);

        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
        CHECK(strobe_build_pattern(&pcfg, live_speed, &pres) == STROBE_PLAN_OK && !pres.used_fallback);

        CHECK(complete_live_profile_from_cam_wait(&pres.profile, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && !r->used_fallback);
        CHECK(r->det_ev.cmp_transit_us > 0u && r->det_ev.cmp_transit_us <= 1500u);
        CHECK(r->lut_bin == (skipped ? 14u : 9u) && r->pulses_fired == (skipped ? 4u : 5u) && r->strobe.live_fired);
        CHECK(!r->late && r->first_delay_us <= 4000u);
        // Verify exact absolute first-pulse deadline (no schedule shortening!).
        strobe_pattern_result_t pres_r;
        CHECK(strobe_build_pattern(&pcfg, r->refined.speed_mps, &pres_r) == STROBE_PLAN_OK);
        CHECK(skipped ? pres_r.first_slot_offset_us > 4000u : pres_r.first_slot_offset_us == 0u);
        strobe_first_delay_t fd = strobe_compute_first_delay(
            r->refined.speed_mps, STROBE_EXIT_CENTER_MM, cfg.x_ref_mm,
            STROBE_LUT_READINESS_US, STROBE_LUT_DELAY_US, pres_r.first_slot_offset_us, 0u);
        CHECK(fd.valid && !fd.late);
        const uint64_t realized_rel = (uint64_t)r->analysis_us + (uint64_t)r->first_delay_us;
        const uint64_t diff = (realized_rel >= fd.first_delay_us)
                            ? (realized_rel - fd.first_delay_us)
                            : (fd.first_delay_us - realized_rel);
        CHECK(diff <= 2u);
    }

    if (skipped) return true;

    // (c) Live explicit short-timeout refusal (tmo = 100 us < 800 us on long-delay
    //     bin 14, x_ref = 1.0 -> travel ~2,434 us): MUST fail closed with
    //     CAM_START_DELAY_EXCEEDS_TIMEOUT, 0 camera enables, 0 pulses, AND ZERO
    //     charge booked against the 30 mC rolling cap!
    {
        reset_all(true);
        g_path_mm = 10.5f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_LUT;
        cfg.hand           = STROBE_HAND_RH;
        cfg.x_ref_mm       = 1.0f;
        cfg.cam_timeout_us = 100u;
        shot_set_cfg(&cfg);
        CHECK(shot_cfg()->x_ref_mm == 1.0f);
        CHECK(arm_live_and_settle());
        for (int i = 0; i < 500; i++) {
            sim_advance_us(200u);
            pitrac_service();
        }
        strobe_info_t si0; strobe_info(&si0);
        g_cam_sm_enable_count = 0u;
        inject_ball_pass(14.5f);
        pitrac_service();
        for (int i = 0; i < 80 && shot_state() != SHOT_IDLE; i++) {
            sim_advance_us(20u);
            pitrac_service();
        }
        strobe_info_t si1; strobe_info(&si1);
        const shot_result_t *r = shot_last_ref();
        CHECK(shot_state() == SHOT_IDLE && r && r->end == SHOT_END_REFUSED);
        CHECK(r->cam_start == CAM_START_DELAY_EXCEEDS_TIMEOUT && r->plan_err == CAM_PLAN_TIMEOUT);
        CHECK(g_cam_sm_enable_count == 0u && r->pulses_fired == 0u && !r->strobe.booked);
        CHECK(fabsf(si1.budget_used_mc - si0.budget_used_mc) < 1e-4f);
        CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_running());
    }

    // (d) Short live dwell (< 1.5 ms) inside EXISTING BURST: cam_timeout_us = 1,000 us,
    //     x_ref = 1.0 mm, v = 20.0 m/s, mixed mode (rem ~ 1,700 us in (800, 2,300) us).
    //     MUST dwell inside the SAME BURST generation without extending hard stop or
    //     booking charge early, then launch on time and fire all 5 live pulses!
    {
        reset_all(true);
        g_path_mm = 10.5f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_MIXED;
        cfg.x_ref_mm       = 1.0f;
        cfg.cam_timeout_us = 1000u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        for (int i = 0; i < 500; i++) {
            sim_advance_us(200u);
            pitrac_service();
        }
        strobe_info_t si0; strobe_info(&si0);
        g_cam_sm_enable_count = 0u;
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_BURST);
        const uint32_t gen0 = adc_ring_generation();
        // Step 20 us -> still dwelling inside SAME BURST with ZERO charge booked!
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && g_cam_sm_enable_count == 0u);
        CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_generation() == gen0);
        strobe_info_t si_mid; strobe_info(&si_mid);
        CHECK(fabsf(si_mid.budget_used_mc - si0.budget_used_mc) < 1e-4f);
        // Dwell to launch -> STILL exact same BURST generation!
        for (int i = 0; i < 200 && shot_state() == SHOT_ANALYSING; i++) {
            sim_advance_us(20u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_CAM_WAIT && g_cam_sm_enable_count == 1u);
        CHECK(adc_ring_generation() == gen0);

        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&pcfg, 20.0f, &pres) == STROBE_PLAN_OK);
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 20u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 5u && r->strobe.live_fired);
        CHECK(!r->late && r->first_delay_us <= 1000u);
    }
    return true;
}

static bool v169_f1_skipped_slot_lut_default_4ms_dry_and_live(void) {
    CHECK(!lut_test_override_active());
    CHECK(lut_default_4ms_deadlines(false)); // shipping table, geometry-only delays
    const bool ok = lut_default_4ms_deadlines(true); // historical skipped-slot deadlines
    lut_test_override_clear();
    return ok;
}

static bool v169_f1_prefire_supply_reentry_and_slow_short_timeout(void) {
    // Slow live shots already dwelt safely in ARMED before 1.69, even with
    // a timeout shorter than 800 us. Once the baseline fills, 700 us is ample.
    reset_all(true);
    g_path_mm = 40.0f;
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.x_ref_mm       = 1.0f; // 35.3 mm upstream travel -> ~2,684 us dwell
    cfg.cam_timeout_us = 700u;
    shot_set_cfg(&cfg);
    CHECK(shot_cfg()->x_ref_mm == 1.0f);
    CHECK(arm_live_and_settle());
    inject_ball_pass(14.5f);
    pitrac_service();
    CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_ARMED);
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
    strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
    CHECK(strobe_build_pattern(&pcfg, 14.5f, &pres) == STROBE_PLAN_OK && pres.lut_bin == 14u);
    uint64_t fire;
    CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &fire));
    sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 20u);
    g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
    pitrac_service(); pitrac_service();
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->lut_bin == 14u && r->pulses_fired == 5u);
    CHECK(r->det_ev.cmp_transit_us > 1500u && !r->late && r->first_delay_us <= 700u);

    // After abort of a premature fast-shot BURST (6.0 mm, 9.2 m/s, x_ref = 1.0 ->
    // cmp_transit_us <= 1,500 us and target ~4,087 us > 4,000 us), fail closed on
    // a faulty or USB-only IDLE window. No blocking ring reset, second blackout or booking.
    for (unsigned fault = 0u; fault < 4u; ++fault) {
        reset_all(true);
        g_path_mm = 6.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t fcfg; shot_cfg_default(&fcfg);
        fcfg.x_ref_mm = 1.0f;
        shot_set_cfg(&fcfg);
        CHECK(shot_cfg()->x_ref_mm == 1.0f);
        CHECK(arm_live_and_settle());
        strobe_info_t before; strobe_info(&before);
        g_cam_sm_enable_count = 0u;
        inject_ball_pass(9.2f);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_BURST);
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_IDLE);
        const uint32_t idle_gen = adc_ring_generation();
        const uint32_t stops = g_dma_stop_safely_calls;
        if (fault == 0u) mock_adc.fcs |= ADC_FCS_OVER_BITS;
        if (fault == 1u) { s_5vin_scale = V5IN_SCALE_MAX; g_v5_code = 2851u; }
        if (fault == 2u) g_v5_code = (uint16_t)(3220u | 0x8000u);
        if (fault == 3u) { g_v161_hw_2us_ring = true; g_v161_stall_main_dma = true; }
        for (int i = 0; i < 1000 && shot_state() == SHOT_ANALYSING; ++i) {
            sim_advance_us(20u);
            adc_engine_service();
            (void)adc_ring_supply_health(); // observe the writer; never restart the ring
            shot_step();
            CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_generation() == idle_gen);
            CHECK(g_dma_stop_safely_calls == stops);
        }
        CHECK(shot_state() == SHOT_LOGGING);
        CHECK(s_supply_stalled_latched == (fault != 1u));
        shot_step();
        r = shot_last_ref();
        CHECK(r && shot_state() == SHOT_IDLE && r->end == SHOT_END_ABORTED);
        CHECK(g_cam_sm_enable_count == 0u && r->pulses_fired == 0u && !r->strobe.booked);
        strobe_info_t after; strobe_info(&after);
        CHECK(fabsf(after.budget_used_mc - before.budget_used_mc) < 1e-4f);
    }
    // At 12.5 m/s (7 mm path -> fast-shot overlap), retaining the original capture
    // cannot fit a 28 ms watch and the launch margin. A verified fresh IDLE interval
    // and new BURST *do* fit.
    return run_long_burst_case(true, true, SHOT_CAM_TIMEOUT_DEFAULT);
}

// ===========================================================================
// v1.69 FINAL_GATE r2 F1: Stock `short` mode (ten 10 us pulses), path=10.5 mm,
//                         x_ref=1.0 mm, default 4,000 us timeout, near 22.74 m/s
//                         with 3,000 us reserve (post-reserve budget in (200, 300]
//                         us). MUST fire all 10 pulses on time
//                         (late == false) with fresh supply, required baseline,
//                         zero blocking DMA stops, and single charge booking,
//                         while late-dwell low-supply drop and missed (R <= 200)
//                         window still refuse fail-closed with zero booking!
// ===========================================================================
static bool v169_r2_f1_short_mode_tight_restart_window_and_refusals(void) {
    g_legacy_1frame = true;
    // (a) Positive controls across the tight (200, 300] us post-reserve floor in stock
    //     `short` mode (ten 10 us pulses, path=10.5 mm, x_ref=1.0 mm, default 4,000 us tmo,
    //     with cam_margin_us=3,000 us so 28 ms watch reproduces the exact (200, 300] us floor):
    const struct { float inj_mps; float ref_mps; bool hw_before_settle; } cases[4] = {
        { 22.738f, 22.72527f, true  },
        { 22.740f, 22.72727f, true  },
        { 22.738f, 22.72518f, false },
        { 22.741f, 22.72727f, false },
    };
    int transition_tick = -1;
    for (size_t si = 0u; si < 4u; si++) {
        reset_all(true);
        if (cases[si].hw_before_settle) g_v161_hw_2us_ring = true;
        g_path_mm = 10.5f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("cam_margin_us"), 3000u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        CHECK(cfg.cam_timeout_us == 4000u);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.x_ref_mm     = 1.0f;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        g_v161_hw_2us_ring = true;
        strobe_info_t si0; strobe_info(&si0);
        const uint32_t stops0 = g_dma_stop_safely_calls;
        g_cam_sm_enable_count = 0u;

        inject_ball_pass(cases[si].inj_mps);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_BURST);
        const uint32_t gen_first = adc_ring_generation();

        // First analysis tick releases premature fast BURST cleanly to IDLE (0 booking).
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(g_dma_stop_safely_calls == stops0);
        strobe_info_t si_mid; strobe_info(&si_mid);
        CHECK(fabsf(si_mid.budget_used_mc - si0.budget_used_mc) < 1e-4f);

        // Pump 20 us ticks through IDLE dwell -> re-enters fresh BURST inside
        // (200, post_reserve] us -> RING_WAIT -> SHOT_CAM_WAIT!
        for (int i = 0; i < 400 && shot_state() == SHOT_ANALYSING; i++) {
            sim_advance_us(20u);
            const bool was_idle = adc_engine_mode() == ADC_MODE_IDLE;
            pitrac_service();
            if (si == 2u && was_idle && adc_engine_mode() == ADC_MODE_BURST) transition_tick = i;
        }
        CHECK(shot_state() == SHOT_CAM_WAIT && g_cam_sm_enable_count == 1u);
        CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_generation() != gen_first);
        CHECK(g_dma_stop_safely_calls == stops0);

        // Synthesize optical pulse current from the expected refined-speed profile.
        const cam_run_t *cr = camera_last();
        CHECK(cr && cr->state == CAM_RUN_WAITING);
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_SHORT);
        CHECK(strobe_build_pattern(&pcfg, cases[si].ref_mps, &pres) == STROBE_PLAN_OK && !pres.used_fallback);
        CHECK(pres.profile.count == 10u);

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        CHECK(shot_state() == SHOT_FIRING);
        sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + 30u);
        g_irq[0][0] = true;
        cam_rx_push(CAM_WORD_END);
        for (int i = 0; i < 64 && shot_state() != SHOT_IDLE; i++) {
            pitrac_service();
            if (shot_state() != SHOT_IDLE) sim_advance_us(20u);
        }

        const shot_result_t *r = shot_last_ref();
        CHECK(shot_state() == SHOT_IDLE && r && r->end == SHOT_END_FIRED && !r->used_fallback);
        CHECK(r->det_ev.cmp_transit_us > 0u && r->det_ev.cmp_transit_us <= 1500u);
        CHECK(r->pulses_fired == 10u && r->strobe.live_fired && r->strobe.booked && !r->late);
        // Verify the ACTUALLY planned profile sits in the (200, 300] us post-reserve window!
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(r->profile.t_rise_us, r->profile.width_us,
                                     r->profile.gap_us, r->profile.count,
                                     strobe_profile_duration_us(&r->profile),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        const uint32_t post_res = (uint32_t)STROBE_LIVE_BURST_HARD_STOP_US
                                - wp.freeze_rel_us - shot_proto()->cam_margin_us;
        CHECK(post_res > STROBE_LIVE_PRE_US && post_res <= 300u);
        CHECK(r->first_delay_us > 0u && r->first_delay_us <= post_res - STROBE_LIVE_PRE_US);
        // Single charge booking equal to profile charge!
        strobe_info_t si1; strobe_info(&si1);
        const float exp_mc = strobe_profile_charge_mc(&r->profile);
        CHECK(fabsf((si1.budget_used_mc - si0.budget_used_mc) - exp_mc) < 1e-3f);
    }

    // (b) Negative control 1: missed re-entry window (pause during IDLE dwell past
    //     target - 200 us) MUST refuse cleanly with zero camera enable, zero second
    //     BURST, and zero charge booking!
    {
        reset_all(true);
        g_v161_hw_2us_ring = true;
        g_path_mm = 10.5f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("cam_margin_us"), 3000u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.x_ref_mm     = 1.0f;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        strobe_info_t si0; strobe_info(&si0);
        g_cam_sm_enable_count = 0u;
        inject_ball_pass(22.738f);
        pitrac_service();
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_IDLE);
        const uint32_t idle_gen = adc_ring_generation();
        // Advance past target - 200 us in one jump so R <= STROBE_LIVE_PRE_US when shot_step() next runs!
        sim_advance_us(1600u + STROBE_LUT_READINESS_US);
        pitrac_service();
        pitrac_service();
        const shot_result_t *r = shot_last_ref();
        CHECK(shot_state() == SHOT_IDLE && r && r->end == SHOT_END_REFUSED);
        CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_generation() == idle_gen);
        CHECK(g_cam_sm_enable_count == 0u && r->pulses_fired == 0u && !r->strobe.booked);
        strobe_info_t si1; strobe_info(&si1);
        CHECK(fabsf(si1.budget_used_mc - si0.budget_used_mc) < 1e-4f);
    }

    // (c) Negative control 2: late-dwell supply fault injected right before the
    //     (200, 300] us transition (after supply had ALREADY passed early in dwell)
    //     MUST still reject at transition with zero second BURST, zero camera enable,
    //     zero blocking DMA stop, and zero charge booking!
    {
        reset_all(true);
        g_path_mm = 10.5f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("cam_margin_us"), 3000u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.x_ref_mm     = 1.0f;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        g_v161_hw_2us_ring = true; // identical to the healthy 22.738 m/s control
        strobe_info_t si0; strobe_info(&si0);
        const uint32_t stops0 = g_dma_stop_safely_calls;
        g_cam_sm_enable_count = 0u;
        inject_ball_pass(22.738f);
        pitrac_service();
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_IDLE);
        const uint32_t idle_gen = adc_ring_generation();
        CHECK(transition_tick > 0);
        for (int i = 0; i < transition_tick; i++) {
            sim_advance_us(20u);
            pitrac_service();
            CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_IDLE);
        }
        // Tag the newest retired ch1 word on the *actual* restart tick. A
        // fault earlier in dwell can be caught by the preparatory poll alone.
        sim_advance_us(20u);
        CHECK(!s_idle_handoff_active && adc_ring_generation() == idle_gen);
        const size_t newest = (g_ring_w - ADC_RING_INFLIGHT_WORDS - 1u) & (ADC_RING_SAMPLES - 1u);
        s_ring[newest & ~(size_t)3u] |= 0x8000u; // {1,2,5,7}: ch1 = slot 0
        pitrac_service();
        CHECK(adc_engine_mode() == ADC_MODE_IDLE && adc_ring_generation() == idle_gen);
        CHECK(g_dma_stop_safely_calls == stops0);
        CHECK(shot_state() == SHOT_LOGGING);
        shot_step();
        const shot_result_t *r = shot_last_ref();
        CHECK(shot_state() == SHOT_IDLE && r && r->end == SHOT_END_ABORTED);
        CHECK(g_cam_sm_enable_count == 0u && r->pulses_fired == 0u && !r->strobe.booked);
        strobe_info_t si1; strobe_info(&si1);
        CHECK(fabsf(si1.budget_used_mc - si0.budget_used_mc) < 1e-4f);
    }
    return true;
}

static bool v169_staged_burst_short_camera_windows(void) {
    g_legacy_1frame = true;
    // Both fired on r2. With the larger post-reserve lookahead the ADC may
    // now be ready *before* the 200/225 us camera window. Neither the absolute
    // target nor the immutable ADC hard stop should be moved to make them fit.
    const struct { strobe_pattern_mode_t mode; float speed; float refined; uint32_t tmo, count; } cases[] = {
        { STROBE_PAT_MIXED, 9.0f,   8.99928f, 200u, 5u },
        { STROBE_PAT_SHORT, 21.35f, 21.35231f, 225u, 10u },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        reset_all(true);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = cases[i].mode;
        cfg.x_ref_mm = 1.0f;
        cfg.cam_timeout_us = cases[i].tmo;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        g_v161_hw_2us_ring = true;
        g_cam_sm_enable_count = 0u;
        const uint32_t stops = g_dma_stop_safely_calls;
        strobe_info_t before; strobe_info(&before);
        inject_ball_pass(cases[i].speed);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_ARMED);
        uint32_t first_ready_bound = UINT32_MAX;
        for (int j = 0; j < 1000 && shot_state() == SHOT_ANALYSING; ++j) {
            sim_advance_us(20u);
            pitrac_service();
            if (first_ready_bound == UINT32_MAX && shot_state() == SHOT_ANALYSING &&
                adc_ring_en_snap_ready(NULL)) {
                shot_step(); // consume a ready baseline, still before the camera window
                CHECK(shot_state() == SHOT_ANALYSING && !g_cam_sm_enable_count);
                first_ready_bound = STROBE_LIVE_BURST_HARD_STOP_US - strobe_live_burst_remaining_us();
            }
        }
        CHECK(shot_state() == SHOT_CAM_WAIT && first_ready_bound != UINT32_MAX);
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t plan;
        strobe_pattern_cfg_default(&pcfg, cases[i].mode);
        CHECK(strobe_build_pattern(&pcfg, cases[i].refined, &plan) == STROBE_PLAN_OK);
        CHECK(complete_live_profile_from_cam_wait(&plan.profile, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && !r->late && !r->used_fallback);
        CHECK(r->pulses_fired == cases[i].count && r->strobe.live_fired);
        CHECK(r->strobe.ring_ready_us >= STROBE_LIVE_PRE_US && r->strobe.ring_ready_us <= first_ready_bound);
        CHECK(r->cam_req.timeout_us <= cases[i].tmo && r->first_delay_us <= r->cam_req.timeout_us);
        const strobe_first_delay_t fd = strobe_compute_first_delay(
            r->refined.speed_mps, STROBE_EXIT_CENTER_MM, cfg.x_ref_mm,
            STROBE_LUT_READINESS_US, STROBE_LUT_DELAY_US, 0u, 0u);
        const uint64_t actual = (uint64_t)r->analysis_us + r->first_delay_us;
        CHECK(fd.valid && !fd.late && actual <= fd.first_delay_us + 2u && fd.first_delay_us <= actual + 2u);
        strobe_info_t after; strobe_info(&after);
        CHECK(g_cam_sm_enable_count == 1u && g_dma_stop_safely_calls == stops);
        CHECK(fabsf(after.budget_used_mc - before.budget_used_mc - strobe_profile_charge_mc(&r->profile)) < 1e-3f);
    }

    // Missing the entire short handshake window after a staged baseline was
    // ready must not turn a previously unbooked wait into a known-late FIRE.
    reset_all(true);
    g_path_mm = 40.0f;
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.x_ref_mm       = 1.0f; // 35.3 mm upstream travel -> staged dwell + short 200 us camera window
    cfg.cam_timeout_us = 200u;
    shot_set_cfg(&cfg);
    CHECK(shot_cfg()->x_ref_mm == 1.0f);
    CHECK(arm_live_and_settle());
    g_v161_hw_2us_ring = true;
    g_cam_sm_enable_count = 0u;
    inject_ball_pass(14.5f); // long-delay bin 14: ample ADC budget, short camera window
    pitrac_service();
    for (int i = 0; i < 800 && !adc_ring_en_snap_ready(NULL); ++i) {
        sim_advance_us(20u);
        pitrac_service();
    }
    CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_en_snap_ready(NULL));
    shot_step(); // baseline ready, target still more than 200 us away
    CHECK(shot_state() == SHOT_ANALYSING && !g_cam_sm_enable_count);
    CHECK(strobe_live_burst_remaining_us() > 30000u);
    sim_advance_us(1000u);
    pitrac_service(); pitrac_service();
    const shot_result_t *r = shot_last_ref();
    CHECK(shot_state() == SHOT_IDLE && r && r->end == SHOT_END_REFUSED && !r->strobe.booked);
    CHECK(!g_cam_sm_enable_count && !r->pulses_fired);

    // Same camera-window case after a genuine fast BURST -> fresh IDLE ->
    // BURST re-entry, through both watched and unwatched phases of the putter.
    return run_long_burst_case(true, true, 225u);
}

// ===========================================================================
// 1.72-A: SHOT_SETTLING 4095 Rail-Flat Guard (post-strobe decay, boundary
// 3900 vs 3899, and 10 s timeout when permanently railed).
// ===========================================================================
static bool v172_a_settling_4095_rail_flat_guard(void) {
    // 1. Field failure reproduction: re-arm ~95 ms after 9 A strobe while ch5
    //    is pegged flat at 4095 for 1.0 s, then decays exponentially (tau=0.653 s)
    //    down to 120 codes. Must NOT disarm at ~550 ms with SETTLE_ADC_INIT;
    //    must wait cleanly in SHOT_SETTLING and enter SHOT_ARMED once flat!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    g_idle_ch5_code = 4095u;
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    for (int i = 0; i < 200; i++) { // 1.0 s flat at 4095 (well past old 550 ms failure!)
        sim_advance_us(5000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_SETTLING);
    }
    // Exponential HPF_TRACK decay (tau = 653 ms) off 4095 down to 120 codes:
    for (int step = 0; step < 900 && shot_state() == SHOT_SETTLING; step++) {
        const double t_sec = (double)(step * 5) / 1000.0;
        const double v = 120.0 + (4095.0 - 120.0) * exp(-t_sec / 0.653);
        g_idle_ch5_code = (v >= 4095.0) ? 4095u : (uint16_t)llround(v);
        sim_advance_us(5000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live());
    CHECK(g_idle_ch5_code <= 145u);
    CHECK(shot_arm(false));

    // 2. Exact paired-guard boundary (thr_high_delta = 180, DETECT_SAT_CODE = 4080):
    //    mean_v == 3900 (3900 + 180 == 4080 -> invalid) stays SHOT_SETTLING;
    //    mean_v == 3899 (3899 + 180 == 4079 < 4080 -> valid) enters SHOT_ARMED!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    g_idle_ch5_code = 3900u;
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    for (int i = 0; i < 180; i++) { // 900 ms flat at 3900
        sim_advance_us(5000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_SETTLING);
    }
    g_idle_ch5_code = 3899u; // 1 code below saturation threshold -> settles cleanly!
    for (int i = 0; i < 160 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    CHECK(shot_arm(false));

    // 3. Mid-settle rail spike resets s_settle_consec to 0: two flat intervals
    //    at 120 codes (probes at 250/350/450 ms -> consec == 2), then one rail
    //    probe at 4095 (550 ms), then back to 120 codes. Must NOT arm on the
    //    650/750/850 ms probes; must require 3 fresh consecutive flat intervals
    //    after re-seeding (arming on the 950 ms probe).
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    g_idle_ch5_code = 120u;
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    for (int i = 0; i < 100; i++) { // 0..500 ms -> probes at 250, 350, 450 ms (consec = 2)
        sim_advance_us(5000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_SETTLING);
    }
    g_idle_ch5_code = 4095u;
    for (int i = 0; i < 16; i++) { // 500..580 ms -> 550 ms rail probe resets consec -> 0
        sim_advance_us(5000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_SETTLING);
    }
    g_idle_ch5_code = 120u;
    for (int i = 0; i < 60; i++) { // 580..880 ms -> 650 (seed), 750 (1), 850 (2): still SETTLING!
        sim_advance_us(5000u);
        pitrac_service();
        CHECK(shot_state() == SHOT_SETTLING);
    }
    for (int i = 0; i < 30 && shot_state() == SHOT_SETTLING; i++) { // 880..1030 ms -> 950 ms arms!
        sim_advance_us(5000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    CHECK(shot_arm(false));

    // 4. Permanently pegged 4095 across full 10.0 s timeout disarms cleanly with
    //    SHOT_DISARM_SETTLE_TIMEOUT (last_mean == 4095, last_p2p == 0).
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    g_idle_ch5_code = 4095u;
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    for (int i = 0; i < 1050 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(10000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_IDLE);
    const shot_disarm_info_t *d = shot_last_disarm();
    CHECK(d->reason == SHOT_DISARM_SETTLE_TIMEOUT && d->last_mean == 4095u && d->last_p2p == 0u);
    CHECK(d->elapsed_ms >= 9990u && d->elapsed_ms <= 10200u);
    return true;
}

// ===========================================================================
// 1.72-B: Club-Aware U16 (ch7) Acoustic Backup Trigger + Optical Priority
// ===========================================================================
static uint64_t g_v172_mic_t0_us    = 0u;
static uint32_t g_v172_mic_mode_sig = 0u; // 0=quiet, 1=sharp crack, 2=slow 10ms whoosh

static uint16_t synth_v172_ch7(uint64_t t_us) {
    if (g_v172_mic_mode_sig == 0u || t_us < g_v172_mic_t0_us) {
        return (uint16_t)(2048u + ((t_us & 8u) ? 8u : 0u) - 4u); // quiet ~4 code RMS
    }
    const uint64_t dt = t_us - g_v172_mic_t0_us;
    if (g_v172_mic_mode_sig == 1u) {
        // Sharp club impact: rises to +800 codes in 120 us, rings for 1.5 ms.
        if (dt < 120u) return (uint16_t)(2048u + (uint16_t)((dt * 800u) / 120u));
        if (dt < 1500u) {
            double env = 800.0 * exp(-(double)(dt - 120u) / 400.0);
            double s   = cos(2.0 * 3.141592653589793 * 4500.0 * (double)dt / 1e6);
            return (uint16_t)(2048 + (int)(env * s));
        }
        return 2048u;
    }
    // Slow 25 ms linear whoosh ramp up to +750 codes (30 codes/ms):
    // Numerical premise under 1.73 defaults:
    //   - Armed min_dev=120 (pre=30): (120-30)/0.030 = 3000 us > 1500 us rise_max -> REJECTED!
    //   - Idle tap min_dev=80 (pre=20): (80-20)/0.030 = 2000 us > 1000 us rise_max -> REJECTED!
    if (dt < 25000u) {
        return (uint16_t)(2048u + (uint16_t)((dt * 750u) / 25000u));
    }
    return 2048u;
}

static bool complete_live_short_burst_from_cam_wait(const strobe_profile_t *prof) {
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(prof, WAVE_HEALTHY, &t_fire));
    const uint32_t dur = strobe_profile_duration_us(prof);
    sim_advance_us(dur + 2u);
    g_irq[0][0] = true; // strobe burst IRQ0
    pitrac_service();
    sim_advance_us(STROBE_LIVE_POST_US + 100u);
    pitrac_service();
    const cam_run_t *cr = camera_last();
    const uint32_t hold_us = (uint32_t)cam_cycles_to_us(
        cam_release_after_fire_cycles(&cr->plan, 0u), cr->plan.sys_hz) + 1u;
    const uint64_t hold_end = t_fire + (uint64_t)hold_us + 20u;
    if (g_now_us < hold_end) sim_advance_us(hold_end - g_now_us);
    cam_rx_push(CAM_WORD_END);
    for (int i = 0; i < 16 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(50u);
        pitrac_service();
    }
    g_wave_active = false;
    return shot_state() == SHOT_IDLE;
}

static uint32_t g_v172_opt_delay;
static uint16_t timed_mic_step(uint64_t t) {
    return t >= g_v172_mic_t0_us && t - g_v172_mic_t0_us < 80u ? 3048u : 2048u;
}
static uint16_t timed_ch5_step(uint64_t t) {
    const uint64_t rise = g_v172_mic_t0_us + g_v172_opt_delay;
    return t >= rise && t - rise < 200u ? 1000u : g_idle_ch5_code;
}

static bool v172_grace_retired_optical_boundary(void) {
    // ch5 in a group precedes ch7 by 2 us. At 1,000 us grace the
    // onset+125 ch5 group is IN the window; onset+126 is OUT. Neither
    // service batching nor the DMA retirement guard changes the winner.
    for (unsigned c = 0; c < 4; ++c) {
        reset_all(true);
        g_beam_on = true;
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode = SHOT_MIC_BACKUP;
        rt.mic_grace_us = c == 2 ? 12000u : 1000u;
        shot_set_runtime_cfg(&rt);
        g_idle_mic_code = 2048u;
        CHECK(shot_arm(true));
        for (unsigned i = 0; i < 25; ++i) { sim_advance_us(1000u); pitrac_service(); }
        g_v172_mic_t0_us = g_ring_sim_us + 80u;
        g_v172_opt_delay = rt.mic_grace_us + (c == 1 ? 8u : 0u);
        g_armed_ch7_fn = timed_mic_step;
        g_armed_ch5_fn = timed_ch5_step;
        sim_advance_us(208u); pitrac_service();
        shot_mic_diag_t md;
        shot_mic_diag_status(&md);
        CHECK(md.grace_active);
        if (c == 3) {
            g_armed_ch5_fn = NULL;
            g_idle_ch5_code |= 0x8000u;
            sim_advance_us(1200u); pitrac_service();
            shot_mic_diag_status(&md);
            CHECK(shot_state() == SHOT_ARMED && !md.grace_active);
            CHECK(shot_arm(false));
            continue;
        }
        const uint64_t poll = g_v172_mic_t0_us + rt.mic_grace_us + (c == 0 ? 8u : 400u);
        sim_advance_us(poll - g_now_us); pitrac_service();
        if (c != 1) CHECK(shot_state() == SHOT_ARMED); // last eligible ch5 not yet read
        for (unsigned i = 0; i < 14 && shot_state() == SHOT_ARMED; ++i) {
            sim_advance_us(64u); pitrac_service();
        }
        CHECK(shot_state() == SHOT_CAM_WAIT);
        cam_rx_push(CAM_WORD_TIMEOUT);
        for (unsigned i = 0; i < 16 && shot_state() != SHOT_IDLE; ++i) {
            sim_advance_us(20u); pitrac_service();
        }
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->mic_backup_triggered == (c == 1));
        if (c == 2) {
            // Optical winner, mic 12 ms earlier (outside its short snapshot).
            CHECK(r->mic.onset_valid && r->mic_onset_lead_us > 12000 && r->mic_onset_lead_us < 12300);
            uint8_t rsp[LINK_MAX_PAYLOAD];
            CHECK(link_proto_handle(LINK_SHOT_MIC, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_MIC_BYTES);
            CHECK((rsp[5] & (LINK_MIC_F_ONSET_VALID | LINK_MIC_F_BACKUP)) == LINK_MIC_F_ONSET_VALID);
            CHECK(le16(&rsp[15]) == (uint16_t)r->mic_onset_lead_us && le16(&rsp[17]) == 0u);
        }
    }
    return true;
}

static bool v172_b_mic_backup_live_and_optical_priority(void) {
    g_legacy_1frame = true;
    // 1. Driver acoustic backup (grace=1800 us, driver 8-pulse) with ZERO optical bump:
    //    beam stays ON across grace countdown, then fires live 8-pulse driver cleanly!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_BACKUP;
        rt.mic_diag       = true;
        rt.mic_grace_us   = SHOT_MIC_GRACE_DRIVER_US;
        rt.mic_backup_pat = SHOT_MIC_PAT_DRIVER;
        shot_set_runtime_cfg(&rt);
    }
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn = synth_v172_ch7;
    CHECK(arm_live_and_settle());
    // 25 ms quiet warmup in SHOT_ARMED:
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_diag_t md;
    shot_mic_diag_status(&md);
    CHECK(md.ready && !md.grace_active);

    // Slow 25 ms club whoosh -> MUST NOT latch grace or fire!
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 2u;
    for (int i = 0; i < 32; i++) { sim_advance_us(1000u); pitrac_service(); }
    CHECK(shot_state() == SHOT_ARMED && g_beam_on);
    shot_mic_diag_status(&md);
    CHECK(!md.grace_active && md.slow_rejected >= 1u && md.onsets == 0u);

    // Real sharp driver impact with NO optical ball on ch5!
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 6; i++) { sim_advance_us(200u); pitrac_service(); } // +1200 us < 4500 us grace
    CHECK(shot_state() == SHOT_ARMED && g_beam_on); // STILL ARMED, BEAM STILL ON!
    shot_mic_diag_status(&md);
    CHECK(md.grace_active && md.onsets == 1u);

    // Advance past 4500 us grace -> triggers SHOT_ANALYSING -> SHOT_CAM_WAIT!
    for (int i = 0; i < 30 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ANALYSING || shot_state() == SHOT_CAM_WAIT);
    CHECK(!g_beam_on); // beam quenched at trigger!
    CHECK(pump_ring_wait_to_cam_wait());

    strobe_profile_t drv;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &drv) == STROBE_BURST_OK);
    CHECK(complete_live_short_burst_from_cam_wait(&drv));

    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && r->pulses_fired == 8u);
    CHECK(r->mic_backup_triggered && !r->probe && r->mic_backup_pat == SHOT_MIC_PAT_DRIVER);
    CHECK(r->refined.quality == DQ_MIC_BACKUP && !r->refined.speed_valid);
    CHECK(r->mic_onset_lead_us >= (int32_t)SHOT_MIC_GRACE_DRIVER_US);
    CHECK(r->mic.valid && r->mic.onset_valid && r->mic.peak_dev >= 700u);
    CHECK(r->pulse_peak_ma[0] >= 8500u && r->pulse_peak_ma[0] <= 9300u);

    // Verify Protocol 5 LINK_SHOT_REPORT (47 B + 8*8 B) and LINK_SHOT_MIC (19 B):
    uint8_t rsp[LINK_MAX_PAYLOAD];
    size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_HEADER_BYTES + 8u * LINK_SHOT_PULSE_BYTES);
    CHECK((rsp[9] & (LINK_SHOT_F_LIVE | LINK_SHOT_F_FALLBACK | LINK_SHOT_F_MIC_BACKUP)) ==
          (LINK_SHOT_F_LIVE | LINK_SHOT_F_FALLBACK | LINK_SHOT_F_MIC_BACKUP));
    CHECK((rsp[9] & (LINK_SHOT_F_SPEED_VALID | LINK_SHOT_F_PROBE)) == 0u);
    CHECK(le16(&rsp[14]) == DQ_MIC_BACKUP);
    n = link_proto_handle(LINK_SHOT_MIC, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_MIC_BYTES && rsp[0] == FWU_OK);
    CHECK((rsp[5] & (LINK_MIC_F_VALID | LINK_MIC_F_ONSET_VALID | LINK_MIC_F_BACKUP)) ==
          (LINK_MIC_F_VALID | LINK_MIC_F_ONSET_VALID | LINK_MIC_F_BACKUP));
    CHECK(rsp[6] == (uint8_t)SHOT_MIC_PAT_DRIVER);
    const int32_t wire_lead = (int32_t)((uint32_t)rsp[15] | ((uint32_t)rsp[16] << 8) |
                                        ((uint32_t)rsp[17] << 16) | ((uint32_t)rsp[18] << 24));
    CHECK(wire_lead == r->mic_onset_lead_us && wire_lead >= 1800);

    // 2. Optical priority: sharp ch7 impact latches 3800 us iron grace, then real
    //    optical ball crosses ch5 at +1000 us -> cancels acoustic timer & runs normal LUT!
    reset_all(true);
    g_path_mm = 40.0f;
    CHECK(arm_and_prove_live_gate(93u));
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_BACKUP;
        rt.mic_diag       = true;
        rt.mic_grace_us   = SHOT_MIC_GRACE_IRON_US;
        rt.mic_backup_pat = SHOT_MIC_PAT_IRON;
        shot_set_runtime_cfg(&rt);
    }
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn = synth_v172_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }

    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 4; i++) { sim_advance_us(200u); pitrac_service(); }
    shot_mic_diag_status(&md);
    CHECK(shot_state() == SHOT_ARMED && md.grace_active);

    // Real 42 m/s optical ball arrives well before 3800 us expires!
    inject_ball_pass(42.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_pattern_cfg_t pcfg; strobe_pattern_cfg_default(&pcfg, STROBE_PAT_LUT);
    strobe_pattern_result_t pres;
    CHECK(strobe_build_pattern(&pcfg, 42.0f, &pres) == STROBE_PLAN_OK);
    CHECK(complete_live_short_burst_from_cam_wait(&pres.profile));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && !r->mic_backup_triggered && !r->used_fallback);
    CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 42.0f) < 1.0f);
    CHECK((r->refined.quality & DQ_MIC_BACKUP) == 0u && r->lut_bin == 42u);
    CHECK(r->mic.valid && r->mic.onset_valid && r->mic.onset_lead_us > 0);
    g_armed_ch7_fn = NULL;

    // 3. `mic log` (backup OFF) NEVER fires acoustic backup on sharp impact!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_LOG);
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn = synth_v172_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 40; i++) { sim_advance_us(400u); pitrac_service(); } // 16 ms (400 % 8 == 0)
    CHECK(shot_state() == SHOT_ARMED); // zero backup trigger when mic_mode == LOG!
    CHECK(shot_arm(false));
    g_armed_ch7_fn = NULL;

    // 3b. Mid-pulse deferral: optical ch5 crosses thr_high BEFORE grace_us expires
    //     and finishes AFTER grace_us expires -> acoustic backup MUST defer so the
    //     active optical ball pass completes cleanly with valid v_beam!
    reset_all(true);
    g_path_mm = 40.0f;
    CHECK(arm_and_prove_live_gate(93u));
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_BACKUP;
        rt.mic_diag       = true;
        rt.mic_grace_us   = 1000u; // tight 1000 us grace
        rt.mic_backup_pat = SHOT_MIC_PAT_DRIVER;
        shot_set_runtime_cfg(&rt);
    }
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn = synth_v172_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 2; i++) { sim_advance_us(200u); pitrac_service(); } // +400 us, grace active
    shot_mic_diag_status(&md);
    CHECK(shot_state() == SHOT_ARMED && md.grace_active);
    // Slow 18.5 m/s ball (FWHM ~2162 us): crosses thr_high well before 1000 us grace,
    // closes well AFTER 1000 us grace -> must finish optically, NOT mic_backup!
    inject_ball_pass(18.5f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    {
        strobe_pattern_cfg_t pcfg18; strobe_pattern_cfg_default(&pcfg18, STROBE_PAT_LUT);
        strobe_pattern_result_t pres18;
        CHECK(strobe_build_pattern(&pcfg18, 18.5f, &pres18) == STROBE_PLAN_OK);
        CHECK(complete_live_short_burst_from_cam_wait(&pres18.profile));
        r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && !r->mic_backup_triggered && !r->used_fallback);
        CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 18.5f) < 0.4f && r->lut_bin == 18u);
    }
    g_armed_ch7_fn = NULL;

    // 4. Verify iron (5-pulse mixed @ 35 m/s) & wedge (5-pulse mixed @ 20 m/s) live backup fire!
    const struct { shot_mic_backup_pat_t pat; uint32_t grace; uint32_t cnt; float nom_v; } clubs[] = {
        { SHOT_MIC_PAT_IRON,  3800u, 5u, 35.0f },
        { SHOT_MIC_PAT_WEDGE, 7500u, 5u, 20.0f },
    };
    for (size_t ci = 0u; ci < sizeof(clubs) / sizeof(clubs[0]); ci++) {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_BACKUP;
        rt.mic_diag       = true;
        rt.mic_grace_us   = clubs[ci].grace;
        rt.mic_backup_pat = clubs[ci].pat;
        shot_set_runtime_cfg(&rt);
        g_v172_mic_mode_sig = 0u;
        g_armed_ch7_fn = synth_v172_ch7;
        CHECK(arm_live_and_settle());
        for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
        g_v172_mic_t0_us    = g_now_us + 100u;
        g_v172_mic_mode_sig = 1u;
        for (int i = 0; i < 80 && shot_state() == SHOT_ARMED; i++) {
            sim_advance_us(200u);
            pitrac_service();
        }
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_pattern_cfg_t mc; strobe_pattern_cfg_default(&mc, STROBE_PAT_MIXED);
        strobe_pattern_result_t mr;
        CHECK(strobe_build_pattern(&mc, clubs[ci].nom_v, &mr) == STROBE_PLAN_OK);
        CHECK(complete_live_short_burst_from_cam_wait(&mr.profile));
        r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->mic_backup_triggered &&
              r->pulses_fired == clubs[ci].cnt && r->strobe.live_fired);
        g_armed_ch7_fn = NULL;
    }
    return true;
}

// ===========================================================================
// 1.72-C: Live end-to-end q16 reproduction (3.55 m/s putt in mode=lut ->
// 6-pulse 35 us putter with Phase A watched + Phase B unwatched tail!).
// ===========================================================================
static bool v172_c_putter_3p55_live_e2e(void) {
    g_legacy_1frame = true;
    reset_all(true);
    g_path_mm = 38.5f;
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_cfg()->pattern_mode == STROBE_PAT_LUT);
    CHECK(arm_live_and_settle());

    inject_ball_pass_ex(3.55f, 2857.0); // exact q16 speed & optical peak!
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());

    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_PUTTER_WIDTH_US, &putter) == STROBE_BURST_OK);
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));

    // Phase A (2 watched pulses: 0 ms and 5 ms; IRQ0 at ~5.05 ms; freeze at 28 ms):
    sim_advance_us(5100u);
    g_irq[0][0] = true;
    pitrac_service();
    sim_advance_us(23200u); // past 28 ms watch freeze -> Phase A verdict OK -> TAIL_WAIT!
    pitrac_service();
    // Advance through Phase B launch at 35 ms -> 145 ms final pulse:
    const uint64_t t_tail_launch = t_fire + 35000u;
    while (g_now_us + 200u < t_tail_launch) {
        sim_advance_us(200u);
        pitrac_service();
    }
    sim_advance_us((t_tail_launch > g_now_us) ? (t_tail_launch - g_now_us + 2u) : 2u);
    pitrac_service();
    // Complete Phase B tail (final pulse at +145 ms):
    sim_advance_us(112000u);
    g_irq[0][0] = true;
    pitrac_service();
    cam_rx_push(CAM_WORD_END);
    for (int i = 0; i < 16 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(50u);
        pitrac_service();
    }
    g_wave_active = false;

    const shot_result_t *r = shot_last_ref();
    CHECK(shot_state() == SHOT_IDLE && r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
    CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 3.55f) < 0.20f);
    CHECK(r->pulses_fired == 6u && r->profile.count == 6u);
    CHECK(r->profile.width_us[0] == STROBE_PUTTER_WIDTH_US && r->profile.t_rise_us[5] == 145000u);
    CHECK(r->pulse_peak_ma[0] >= 8500u && r->pulse_peak_ma[1] >= 8500u);
    CHECK(r->pulse_peak_ma[2] == LINK_SHOT_PEAK_UNWATCHED &&
          r->pulse_peak_ma[5] == LINK_SHOT_PEAK_UNWATCHED);
    return true;
}

// ===========================================================================
// 1.72-D: Live Hardware-Synced `shot probe` (<=15 us, 1.5 s rate limit, 1.5 ms
// cam hold, budget/watch accounting, CAM_TIMEOUT gate-closed proof) + Idle ch7
// Tap-to-Wake Counter (`mic_tap_seq`, `last_tap_ms`, 500 ms debounce, LINK_STATUS).
// ===========================================================================
static bool v172_d_shot_probe_and_idle_tap_to_wake(void) {
    shot_probe_err_t perr = SHOT_PROBE_OK;
    uint32_t wait_ms = 0u;

    // 1. Preconditions: width bounds & dry refusal.
    reset_all(true);
    CHECK(!shot_probe_start(4u, &perr, &wait_ms) && perr == SHOT_PROBE_ERR_WIDTH);
    CHECK(!shot_probe_start(16u, &perr, &wait_ms) && perr == SHOT_PROBE_ERR_WIDTH);
    CHECK(!shot_probe_start(10u, &perr, &wait_ms) && perr == SHOT_PROBE_ERR_STROBE);

    // Live armed at gate 0 (uncalibrated/unproven) -> MUST REFUSE!
    CHECK(strobe_live_arm() == STROBE_OK);
    CHECK(!shot_probe_start(10u, &perr, &wait_ms) && perr == SHOT_PROBE_ERR_STROBE);
    strobe_live_disarm();

    // 2. Live armed & proven gate -> fire 10 us hardware-synced stereo probe!
    CHECK(arm_and_prove_live_gate(93u));
    strobe_info_t before;
    strobe_info(&before);
    const uint64_t probe_request_us = g_now_us;
    CHECK(shot_probe_start(10u, &perr, &wait_ms) && perr == SHOT_PROBE_OK);
    CHECK(shot_state() == SHOT_ANALYSING);
    CHECK(pump_ring_wait_to_cam_wait());

    // Verify camera hold is 1500 us (1-2 ms slave window) & first delay is 0!
    const cam_run_t *cr = camera_last();
    CHECK(cr != NULL && cr->plan.d == 0u);
    const float hold_actual_us = cam_cycles_to_us(
        cam_release_after_fire_cycles(&cr->plan, 0u), cr->plan.sys_hz);
    CHECK(fabsf(hold_actual_us - (float)SHOT_PROBE_CAM_HOLD_US) < 2.0f);

    strobe_profile_t p10;
    memset(&p10, 0, sizeof p10);
    p10.count = 1u; p10.width_us[0] = 10u; p10.span_us = 10u;
    CHECK(complete_live_short_burst_from_cam_wait(&p10));
    const uint64_t probe_done_at = g_now_us;

    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->probe && !r->mic_backup_triggered);
    const shot_stage_timing_t *stage = shot_last_stage_timing();
    CHECK(stage && stage->seq == r->seq && !stage->snap_us && !stage->refine_us);
    CHECK(r->analysis_us == r->cam.t_start_us - probe_request_us &&
          stage->loop_gap_us == r->analysis_us && stage->loop_gap_us >= 200u);
    CHECK(r->strobe.live_fired && r->pulses_fired == 1u);
    CHECK(r->pulse_peak_ma[0] >= 8500u && r->pulse_peak_ma[0] <= 9300u);
    CHECK(r->cam_req.hold_us == SHOT_PROBE_CAM_HOLD_US);
    CHECK(!gpio_get_out_level(PIN_IRQ_OUT)); // probe does NOT emit a spurious ball-shot IRQ!
    // Verify charge (0.09 mC) accounted in rolling 30 mC / 10 s budget!
    strobe_info_t after;
    strobe_info(&after);
    CHECK(fabsf(after.budget_used_mc - before.budget_used_mc - 0.09f) < 1e-3f);
    // Verify LINK_SHOT_REPORT carries LINK_SHOT_F_PROBE | LINK_SHOT_F_LIVE:
    uint8_t rsp[LINK_MAX_PAYLOAD];
    size_t n = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_HEADER_BYTES + 1u * LINK_SHOT_PULSE_BYTES);
    CHECK((rsp[9] & (LINK_SHOT_F_LIVE | LINK_SHOT_F_PROBE)) == (LINK_SHOT_F_LIVE | LINK_SHOT_F_PROBE));

    // Last completed probe: refuse one microsecond before cooldown expiry.
    sim_advance_us(1400000u);
    pitrac_service();
    CHECK(g_now_us < probe_done_at + 1499999u);
    sim_advance_us(probe_done_at + 1499999u - g_now_us);
    CHECK(!shot_probe_start(15u, &perr, &wait_ms) && perr == SHOT_PROBE_ERR_RATE_LIMIT && wait_ms == 1u);
    sim_advance_us(1u);
    CHECK(shot_probe_start(15u, &perr, &wait_ms) && perr == SHOT_PROBE_OK);
    CHECK(pump_ring_wait_to_cam_wait());
    // Camera timeout on probe -> gate proved CLOSED, FAULT_CAM_TIMEOUT latched!
    cam_rx_push(CAM_WORD_TIMEOUT);
    for (int i = 0; i < 16 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(20u);
        pitrac_service();
    }
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_CAM_TIMEOUT && r->gate == STROBE_GATE_CLOSED &&
          fault_current() == FAULT_CAM_TIMEOUT && !r->strobe.live_fired);

    // Production CLI returns while the probe is still pending. No blocking
    // success printf/yield can swallow a subsequent live-off before launch.
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    char *probe[] = { "shot", "probe" };
    probe_acks = g_v158_f1_usb_writes = 0u;
    cmd_shot_probe(2, probe);
    CHECK(shot_state() == SHOT_ANALYSING && probe_acks == 1u && !g_v158_f1_usb_writes);
    strobe_live_disarm();
    pitrac_service(); pitrac_service();
    r = shot_last_ref();
    CHECK(shot_state() == SHOT_IDLE && r && r->probe && !r->strobe.live_fired &&
          !adc_engine_shot_owned() && !gpio_get_out_level(PIN_IRQ_OUT));

    // 4. Idle ch7 tap-to-wake counter in SHOT_IDLE (`mic_tap_seq`, `last_tap_ms`,
    //    500 ms debounce, slow-whoosh rejection, exposed in LINK_STATUS 22 B!).
    reset_all(true);
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn = synth_v172_ch7;
    // Warm up idle ch7 tracker (~25 ms in SHOT_IDLE with ADC_MODE_IDLE running):
    for (int i = 0; i < 30; i++) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    shot_mic_tap_t tap;
    shot_mic_tap_status(&tap);
    CHECK(tap.ready && tap.seq == 0u && tap.last_tap_ms == 0u);

    // Slow 25 ms rumble -> rejected (seq stays 0)!
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 2u;
    for (int i = 0; i < 32; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 0u);

    // Sharp ball drop / mat tap -> increments mic_tap_seq 0 -> 1 & sets last_tap_ms!
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 6; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 1u && tap.last_tap_ms > 0u && tap.last_peak_dev >= 250u);
    const uint32_t tap1_ms = tap.last_tap_ms;

    // Verify LINK_STATUS (22 B) exposes exact mic_tap_seq & last_tap_ms!
    n = link_proto_handle(LINK_STATUS, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_STATUS_BYTES && rsp[0] == FWU_OK);
    const uint32_t wire_seq = (uint32_t)rsp[14] | ((uint32_t)rsp[15] << 8) |
                              ((uint32_t)rsp[16] << 16) | ((uint32_t)rsp[17] << 24);
    const uint32_t wire_ms  = (uint32_t)rsp[18] | ((uint32_t)rsp[19] << 8) |
                              ((uint32_t)rsp[20] << 16) | ((uint32_t)rsp[21] << 24);
    CHECK(wire_seq == 1u && wire_ms == tap1_ms);

    // Second tap at +250 ms (< 500 ms debounce) -> debounced (seq stays 1)!
    g_v172_mic_mode_sig = 0u;
    for (int i = 0; i < 25; i++) { sim_advance_us(10000u); pitrac_service(); }
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 6; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 1u && tap.last_tap_ms == tap1_ms);

    // Third tap past 500 ms debounce -> increments mic_tap_seq 1 -> 2!
    g_v172_mic_mode_sig = 0u;
    for (int i = 0; i < 35; i++) { sim_advance_us(10000u); pitrac_service(); }
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 6; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 2u && tap.last_tap_ms >= tap1_ms + SHOT_MIC_TAP_DEBOUNCE_MS);
    g_armed_ch7_fn = NULL;
    // More than one whole unobserved lap can alias to <= 256 new groups
    // (including power_fsm_service()'s post-gap adc_5vin_read() recovery words),
    // keeping skipped == false so the lap_us guard is the sole barrier.
    // A plateau after that gap must not manufacture a fresh tap (past debounce).
    for (unsigned i = 0; i < 510; ++i) { sim_advance_us(1000u); pitrac_service(); }
    g_idle_mic_code = 3048u;
    sim_advance_us(32768u + 512u); pitrac_service();
    sim_advance_us(1024u); pitrac_service();
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 2u);
    return true;
}

// ===========================================================================
// 1.73: Live End-to-End Verification:
//   1. Slow 1.2 m/s putter across 39.9 mm (33.3 ms pulse AND 70.3 ms bright
//      Gaussian pulse): does NOT vanish into BLOCKED_WAIT; routes cleanly via
//      cmp_transit_us fallback past the 30.72 ms ring to 6-pulse 35 us putter!
//      Control: setting blocked_max_us = 28000 discards the exact 33.3 ms pass!
//   2. Bin 27 (27.5 m/s @ 39.9 mm): default x_exit_mm=36.3/lut_delay_us=0
//      flags late=1; runtime lut_delay_us=1200 and x_exit_mm=80.0 flow through
//      both plan_interval_consistent() and step_analysing() -> late=0, delay>0!
//   3. SHOT_MIC_PAT_CUSTOM live acoustic backup + arm refusal when custom empty!
//   4. Runtime tap_min_dev / tap_debounce_ms re-init + tap_reset, probe_hold_us,
//      paired settling boundary (settle_min=600, consec=3, settle_max=1000),
//      and runtime MIXED pattern params + custom aperiodic gaps live E2E!
// ===========================================================================
static uint64_t g_v173_box_t0_us  = 0u;
static uint32_t g_v173_box_dur_us = 33300u;
static uint16_t synth_v173_box_ch5(uint64_t t_us) {
    if (t_us >= g_v173_box_t0_us && t_us < g_v173_box_t0_us + g_v173_box_dur_us) {
        return (uint16_t)(g_idle_ch5_code + 1200u);
    }
    return g_idle_ch5_code;
}
static uint64_t g_v173_soft_tap_t0_us = 0u;
static uint16_t synth_v173_soft_tap_ch7(uint64_t t_us) {
    if (g_v173_soft_tap_t0_us > 0u && t_us >= g_v173_soft_tap_t0_us &&
        t_us < g_v173_soft_tap_t0_us + 80u) {
        return 2048u + 50u; // +50 codes: below default 80, above tuned tap_min_dev=30
    }
    return (uint16_t)(2048u + ((t_us & 8u) ? 4u : 0u) - 2u); // quiet ~2 code RMS
}

static bool complete_live_putter_from_cam_wait(uint32_t putter_w_us) {
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, putter_w_us, &putter) == STROBE_BURST_OK);
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
    sim_advance_us(5100u);
    g_irq[0][0] = true;
    pitrac_service();
    sim_advance_us(25200u);
    pitrac_service();
    const uint64_t t_tail_launch = t_fire + 35000u;
    while (g_now_us + 200u < t_tail_launch) {
        sim_advance_us(200u);
        pitrac_service();
    }
    sim_advance_us((t_tail_launch > g_now_us) ? (t_tail_launch - g_now_us + 2u) : 2u);
    pitrac_service();
    sim_advance_us(112000u);
    g_irq[0][0] = true;
    pitrac_service();
    cam_rx_push(CAM_WORD_END);
    for (int i = 0; i < 16 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(50u);
        pitrac_service();
    }
    g_wave_active = false;
    return shot_state() == SHOT_IDLE;
}

static bool v173_slow_putter_1p2mps_custom_backup_geometry_and_tap_live_e2e(void) {
    g_legacy_1frame = true;
    // 1a. 1.2 m/s slow putter across 39.9 mm -> 33.3 ms pulse (exceeds old 28 ms ceiling
    //     AND 30.72 ms ARMED snapshot ring!) -> routes cleanly to 6-pulse 35 us putter!
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    // Sync SYNC_QUIET -> IDLE with 200 us quiet baseline first!
    sim_advance_us(200u);
    pitrac_service();
    CHECK(shot_state() == SHOT_ARMED);

    g_v173_box_t0_us  = g_now_us + 100u;
    g_v173_box_dur_us = 33300u; // exact 39.9 mm / 1.2 m/s = 33.25..33.3 ms!
    g_armed_ch5_fn    = synth_v173_box_ch5;
    for (int i = 0; i < 180 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    g_armed_ch5_fn = NULL;
    CHECK(shot_state() == SHOT_ANALYSING || shot_state() == SHOT_CAM_WAIT);
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_putter_from_cam_wait(STROBE_PUTTER_WIDTH_US));
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
    CHECK((r->refined.quality & DQ_WINDOW_CLIP) != 0u && !r->refined.speed_valid);
    CHECK(r->det_ev.cmp_transit_us >= 33000u && r->det_ev.cmp_transit_us <= 33600u);
    CHECK(r->used_fallback && r->pulses_fired == 6u && r->profile.count == 6u);
    CHECK(r->profile.width_us[0] == STROBE_PUTTER_WIDTH_US && r->profile.t_rise_us[5] == 145000u);

    // 1b. Bright 1.2 m/s Gaussian putt (amp=2000 -> ~66.2 ms Schmitt pulse) ALSO routes to putter!
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    inject_ball_pass_ex(1.2f, 2000.0);
    pitrac_service();
    CHECK(shot_state() == SHOT_ANALYSING || shot_state() == SHOT_CAM_WAIT);
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_putter_from_cam_wait(STROBE_PUTTER_WIDTH_US));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 6u &&
          r->profile.t_rise_us[5] == 145000u && r->det_ev.cmp_transit_us > 60000u);

    // 1c. Control: lowering blocked_max_us to 28,000 us discards the exact 33.3 ms pulse!
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(shot_param_set_u32(shot_param_find("blocked_max_us"), 28000u) == SHOT_PARAM_OK);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    g_v173_box_t0_us  = g_now_us + 100u;
    g_v173_box_dur_us = 33300u;
    g_armed_ch5_fn    = synth_v173_box_ch5;
    for (int i = 0; i < 180; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    g_armed_ch5_fn = NULL;
    CHECK(shot_state() == SHOT_ARMED && shot_last_ref() == NULL); // discarded cleanly into BLOCKED_WAIT!
    CHECK(shot_arm(false));

    // 2. Optical bins 23, 27, 35 (@ 39.9 mm): default x_exit_mm=36.3/lut_delay_us=0 -> late=1;
    //    runtime lut_delay_us=1200 and x_exit_mm=80.0 flow cleanly -> late=0, first_delay_us > 0!
    {
        const float bin_speeds[3] = { 23.5f, 27.5f, 35.5f };
        const uint8_t exp_bins[3] = { 23u, 27u, 35u };
        for (size_t bi = 0u; bi < 3u; bi++) {
            strobe_pattern_cfg_t lcfg; strobe_pattern_cfg_default(&lcfg, STROBE_PAT_LUT);
            strobe_pattern_result_t lres;
            CHECK(strobe_build_pattern(&lcfg, bin_speeds[bi], &lres) == STROBE_PLAN_OK);

            // (a) Default geometry: target = 250 us < quiet + BURST baseline -> late=1, delay=0
            reset_all(true);
            g_path_mm = 39.9f;
            CHECK(arm_and_prove_live_gate(93u));
            CHECK(arm_live_and_settle());
            inject_ball_pass(bin_speeds[bi]);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            CHECK(complete_live_short_burst_from_cam_wait(&lres.profile));
            r = shot_last_ref();
            CHECK(r && r->end == SHOT_END_FIRED && r->lut_bin == exp_bins[bi] &&
                  r->late && r->first_delay_us == 0u);

            // (b) Runtime lut_delay_us = 1200 -> target = 1450 us -> late=0, delay > 0!
            reset_all(true);
            g_path_mm = 39.9f;
            CHECK(shot_param_set_u32(shot_param_find("lut_delay_us"), 1200u) == SHOT_PARAM_OK);
            CHECK(arm_and_prove_live_gate(93u));
            CHECK(arm_live_and_settle());
            inject_ball_pass(bin_speeds[bi]);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            CHECK(complete_live_short_burst_from_cam_wait(&lres.profile));
            r = shot_last_ref();
            CHECK(r && r->end == SHOT_END_FIRED && r->lut_bin == exp_bins[bi] &&
                  !r->late && r->first_delay_us >= 500u && r->first_delay_us <= 1450u);

            // (c) Runtime x_exit_mm = 80.0 (travel = 43.7 mm / v > 1200 us) -> late=0, delay > 0!
            reset_all(true);
            g_path_mm = 39.9f;
            CHECK(shot_param_set_f32(shot_param_find("x_exit_mm"), 80.0f) == SHOT_PARAM_OK);
            CHECK(arm_and_prove_live_gate(93u));
            CHECK(arm_live_and_settle());
            inject_ball_pass(bin_speeds[bi]);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            CHECK(complete_live_short_burst_from_cam_wait(&lres.profile));
            r = shot_last_ref();
            CHECK(r && r->end == SHOT_END_FIRED && r->lut_bin == exp_bins[bi] &&
                  !r->late && r->first_delay_us > 0u);
        }
    }

    // 3. SHOT_MIC_PAT_CUSTOM: refused to set/arm when empty; fires exact custom train live when set!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    {
        // 1.74 (Rev 07): Direct shot_set_cfg with empty custom + mic_backup_pat=CUSTOM
        // is refused right at public API selection (leaving s_cfg uncorrupted), and
        // empty optical CUSTOM restore also blocks shot_arm_live() cleanly!
        shot_cfg_t badc = *shot_cfg();
        badc.mic_mode       = SHOT_MIC_BACKUP;
        badc.mic_diag       = true;
        badc.mic_backup_pat = SHOT_MIC_PAT_CUSTOM;
        badc.mic_grace_us   = 2000u;
        memset(&badc.custom, 0, sizeof badc.custom);
        CHECK(!shot_set_cfg_checked(&badc));
        CHECK(shot_cfg()->mic_mode != SHOT_MIC_BACKUP);
        {
            shot_cfg_t rest = *shot_cfg();
            rest.pattern_mode = STROBE_PAT_CUSTOM;
            memset(&rest.custom, 0, sizeof rest.custom);
            shot_restore_cfg(&rest);
            CHECK(shot_custom_restore_blocked());
            CHECK(!shot_arm_live() && shot_state() == SHOT_IDLE);
            rest.pattern_mode = STROBE_PAT_LUT;
            CHECK(shot_set_cfg_checked(&rest) && !shot_custom_restore_blocked());
        }

        // Configure valid 3-pulse custom profile {10, 600, 25, 900, 40}:
        strobe_profile_t cp;
        memset(&cp, 0, sizeof cp);
        cp.count       = 3u;
        cp.width_us[0] = 10u; cp.gap_us[0] = 600u;
        cp.width_us[1] = 25u; cp.gap_us[1] = 900u;
        cp.width_us[2] = 40u; cp.gap_us[2] = 0u;
        CHECK(shot_set_custom_profile(&cp) == STROBE_BURST_OK);
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_BACKUP;
        rt.mic_diag       = true;
        rt.mic_grace_us   = 2000u;
        rt.mic_backup_pat = SHOT_MIC_PAT_CUSTOM;
        shot_set_runtime_cfg(&rt);
        CHECK(shot_cfg()->mic_backup_pat == SHOT_MIC_PAT_CUSTOM);
    }
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn      = synth_v172_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 20 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_short_burst_from_cam_wait(&shot_cfg()->custom));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->mic_backup_triggered &&
          r->mic_backup_pat == SHOT_MIC_PAT_CUSTOM && r->pulses_fired == 3u &&
          r->profile.width_us[0] == 10u && r->profile.width_us[1] == 25u && r->profile.width_us[2] == 40u);
    g_armed_ch7_fn = NULL;

    // 3b. Optical detected shot in `mode=custom` fires exact custom profile live!
    {
        shot_cfg_t cc = *shot_cfg();
        cc.pattern_mode = STROBE_PAT_CUSTOM;
        cc.mic_mode     = SHOT_MIC_LOG;
        shot_set_cfg(&cc);
        CHECK(arm_live_and_settle());
        inject_ball_pass(30.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(complete_live_short_burst_from_cam_wait(&shot_cfg()->custom));
        r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && !r->mic_backup_triggered && !r->used_fallback &&
              r->pattern_mode == STROBE_PAT_CUSTOM && r->pulses_fired == 3u &&
              r->profile.width_us[0] == 10u && r->profile.width_us[1] == 25u && r->profile.width_us[2] == 40u);
    }

    // 4. Idle tap re-init + tap_reset + probe_hold_us + tight settling boundary + MIXED custom params!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    g_v173_soft_tap_t0_us = 0u;
    g_armed_ch7_fn        = synth_v173_soft_tap_ch7;
    for (int i = 0; i < 30; i++) { sim_advance_us(1000u); pitrac_service(); }
    // +50 code tap ignored at default tap_min_dev=80:
    g_v173_soft_tap_t0_us = g_now_us + 100u;
    for (int i = 0; i < 6; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_tap_t tap;
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 0u);

    // Lower tap_min_dev=30, tap_debounce_ms=100 -> immediately re-inits tracker & detects +50 tap!
    CHECK(shot_param_set_u32(shot_param_find("tap_min_dev"), 30u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("tap_debounce_ms"), 100u) == SHOT_PARAM_OK);
    shot_mic_tap_status(&tap);
    CHECK(tap.thr_peak == 30u);
    g_v173_soft_tap_t0_us = 0u;
    for (int i = 0; i < 30; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v173_soft_tap_t0_us = g_now_us + 100u;
    for (int i = 0; i < 6; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 1u && tap.last_peak_dev == 50u);
    // Second tap at +120 ms (>= 100 ms custom debounce, < 500 ms default) -> increments to 2!
    g_v173_soft_tap_t0_us = 0u;
    for (int i = 0; i < 12; i++) { sim_advance_us(10000u); pitrac_service(); }
    g_v173_soft_tap_t0_us = g_now_us + 100u;
    for (int i = 0; i < 6; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 2u);
    // tap_reset zeroes counter cleanly!
    CHECK(shot_mic_tap_reset());
    shot_mic_tap_status(&tap);
    CHECK(tap.seq == 0u && tap.last_tap_ms == 0u);
    g_armed_ch7_fn = NULL;

    // probe_hold_us flows into shot_probe_start!
    CHECK(shot_param_set_u32(shot_param_find("probe_hold_us"), 5000u) == SHOT_PARAM_OK);
    shot_probe_err_t perr = SHOT_PROBE_OK;
    CHECK(shot_probe_start(10u, &perr, NULL));
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_profile_t p1;
    memset(&p1, 0, sizeof p1);
    p1.count = 1u; p1.width_us[0] = 10u; strobe_profile_finalize(&p1);
    CHECK(complete_live_short_burst_from_cam_wait(&p1));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->probe && r->cam_req.hold_us == 5000u);

    // Paired-guard boundary settling E2E: settle_max_ms=1000, settle_min_ms=600, consec=3
    // (600 + 300 = 900 < 1000) settles cleanly before timeout, and custom MIXED pattern fires!
    CHECK(shot_param_set_u32(shot_param_find("settle_max_ms"), 1000u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("settle_min_ms"), 600u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("settle_consec"), 3u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("mix_n_short"), 1u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("mix_n_long"), 2u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("mix_short_w"), 15u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("mix_long_w"), 45u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_f32(shot_param_find("mix_spacing_mm"), 54.0f) == SHOT_PARAM_OK);
    {
        shot_cfg_t mc = *shot_cfg();
        mc.pattern_mode = STROBE_PAT_MIXED;
        shot_set_cfg(&mc);
    }
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    for (int i = 0; i < 200 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED); // proves tight 600+300 < 1000 window settles cleanly!
    inject_ball_pass(30.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    {
        strobe_pattern_cfg_t mcfg;
        strobe_pattern_result_t mres;
        shot_fill_pattern_cfg(&mcfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&mcfg, 30.0f, &mres) == STROBE_PLAN_OK);
        CHECK(mres.profile.count == 3u && mres.profile.width_us[0] == 15u &&
              mres.profile.width_us[1] == 45u && mres.profile.t_rise_us[1] == 1800u &&
              mres.profile.t_rise_us[2] == 3600u); // exact uniform 54 mm @ 30 m/s!
        CHECK(complete_live_short_burst_from_cam_wait(&mres.profile));
    }
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 3u &&
          r->profile.width_us[0] == 15u && r->profile.width_us[2] == 45u);
    return true;
}

static bool v173_saturated_window_clip_keeps_driver_fallback(void) {
    g_legacy_1frame = true;
    const shot_clip_mode_t policies[] = { SHOT_CLIP_FALLBACK, SHOT_CLIP_HYBRID, SHOT_CLIP_ESTIMATE };
    for (size_t i = 0u; i < sizeof policies / sizeof policies[0]; ++i) {
        reset_all(true);
        g_path_mm = 39.9f;
        shot_cfg_t c = *shot_cfg();
        c.clip_mode = policies[i];
        shot_set_cfg(&c);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        sim_advance_us(200u); pitrac_service();
        // ~37.6 ms Schmitt pulse: missing early flank AND a rail-clipped peak.
        // Its comparator width alone must not select the 145 ms putter train.
        inject_ball_pass_ex(2.5f, 6000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_profile_t driver;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &driver) == STROBE_BURST_OK);
        CHECK(complete_live_short_burst_from_cam_wait(&driver));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK((r->refined.quality & (DQ_SATURATED | DQ_WINDOW_CLIP)) == (DQ_SATURATED | DQ_WINDOW_CLIP));
        CHECK(!r->refined.speed_valid && r->used_fallback && r->interval_rejected && !r->clip_plan_used);
        CHECK(r->first_delay_us == 0u && r->pulses_fired == driver.count);
        for (uint32_t j = 0; j < driver.count; ++j) {
            CHECK(r->profile.width_us[j] == driver.width_us[j] && r->profile.t_rise_us[j] == driver.t_rise_us[j]);
        }
    }
    return true;
}

// ===========================================================================
// 1.73 r2 (F1): Paired 1.0 m/s slow-putt Schmitt-duration envelope regression
// (g_path_mm = 39.9, stock thresholds thr_high=+180 / thr_low=+90, 100-code
// baseline):
//   1. 2,100-code nonsaturating peak @ stock blocked_max_us = 80,000 us ->
//      passes (~79,360 us transit <= 80 ms, 6 putter pulses, 0 blockage discards).
//   2. 3,100-code nonsaturating peak @ stock blocked_max_us = 80,000 us ->
//      exceeds 80 ms ceiling -> stays SHOT_ARMED, 1 blockage discard, no shot.
//   3. 3,100-code nonsaturating peak @ tuned blocked_max_us = 100,000 us ->
//      passes (~85,048 us transit <= 100 ms, 6 putter pulses, 0 blockage discards).
//   4. Genuine sustained blockage (> 100,000 us) @ blocked_max_us = 100,000 us ->
//      still rejected as 1 blockage discard, stays SHOT_ARMED, recovers cleanly.
// ===========================================================================
static bool v173_f1_slow_putt_1p0mps_blocked_ceiling_envelope(void) {
    g_legacy_1frame = true;
    // 1. 2,100-code ADC5 peak (100 baseline + 2,000 amp) @ stock 80,000 us:
    //    passes with ~79,360 us transit & 6 putter pulses, 0 blockage discards.
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(g_idle_ch5_code == 100u && shot_proto()->blocked_max_us == 80000u);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    CHECK(shot_state() == SHOT_ARMED && shot_adc_blocked_discarded() == 0u);
    inject_ball_pass_ex(1.0f, 2000.0);
    pitrac_service();
    CHECK(shot_adc_blocked_discarded() == 0u);
    CHECK(shot_state() == SHOT_ANALYSING || shot_state() == SHOT_CAM_WAIT);
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_putter_from_cam_wait(STROBE_PUTTER_WIDTH_US));
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
    CHECK(r->det_ev.cmp_transit_us >= 79000u && r->det_ev.cmp_transit_us <= 80000u);
    CHECK(r->used_fallback && r->pulses_fired == 6u && r->profile.count == 6u);
    CHECK(r->profile.width_us[0] == STROBE_PUTTER_WIDTH_US && r->profile.t_rise_us[5] == 145000u);

    // 2. 3,100-code nonsaturating ADC5 peak (100 baseline + 3,000 amp) @ stock 80,000 us:
    //    exceeds 80 ms -> 1 blockage discard, stays SHOT_ARMED, no shot report!
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(g_idle_ch5_code == 100u && shot_proto()->blocked_max_us == 80000u);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    CHECK(shot_state() == SHOT_ARMED && shot_adc_blocked_discarded() == 0u);
    inject_ball_pass_ex(1.0f, 3000.0);
    pitrac_service();
    CHECK(shot_state() == SHOT_ARMED && shot_adc_blocked_discarded() == 1u && shot_last_ref() == NULL);
    CHECK(shot_arm(false));

    // 3. 3,100-code nonsaturating ADC5 peak (100 baseline + 3,000 amp) @ blocked_max_us = 100,000 us:
    //    passes (~85,048 us) & fires 6 putter pulses with 0 blockage discards!
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(shot_param_set_u32(shot_param_find("blocked_max_us"), 100000u) == SHOT_PARAM_OK);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    CHECK(shot_state() == SHOT_ARMED && shot_adc_blocked_discarded() == 0u);
    inject_ball_pass_ex(1.0f, 3000.0);
    pitrac_service();
    CHECK(shot_adc_blocked_discarded() == 0u);
    CHECK(shot_state() == SHOT_ANALYSING || shot_state() == SHOT_CAM_WAIT);
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_putter_from_cam_wait(STROBE_PUTTER_WIDTH_US));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
    CHECK(r->det_ev.cmp_transit_us >= 84500u && r->det_ev.cmp_transit_us <= 85500u);
    CHECK(r->used_fallback && r->pulses_fired == 6u && r->profile.count == 6u);
    CHECK(r->profile.width_us[0] == STROBE_PUTTER_WIDTH_US && r->profile.t_rise_us[5] == 145000u);

    // 4. Genuine sustained blockage (> 100,000 us) @ blocked_max_us = 100,000 us:
    //    rejected as 1 blockage discard, stays SHOT_ARMED, clears on quiet!
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(shot_param_set_u32(shot_param_find("blocked_max_us"), 100000u) == SHOT_PARAM_OK);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    CHECK(shot_state() == SHOT_ARMED && shot_adc_blocked_discarded() == 0u);
    g_v173_box_t0_us  = g_now_us + 100u;
    g_v173_box_dur_us = 105000u; // 105 ms > 100 ms max ceiling
    g_armed_ch5_fn    = synth_v173_box_ch5;
    for (int i = 0; i < 550; i++) { // 110 ms
        sim_advance_us(200u);
        pitrac_service();
    }
    g_armed_ch5_fn = NULL;
    CHECK(shot_state() == SHOT_ARMED && shot_adc_blocked_discarded() == 1u && shot_last_ref() == NULL);
    // Recovers cleanly on quiet and fires a subsequent 20.5 m/s ball!
    sim_advance_us(200u);
    pitrac_service();
    inject_ball_pass(20.5f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_pattern_cfg_t lcfg; strobe_pattern_cfg_default(&lcfg, STROBE_PAT_LUT);
    strobe_pattern_result_t lres;
    CHECK(strobe_build_pattern(&lcfg, 20.5f, &lres) == STROBE_PLAN_OK);
    CHECK(complete_live_short_burst_from_cam_wait(&lres.profile));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->lut_bin == 20u);
    return true;
}

// ---------------------------------------------------------------------------
// 1.74 Tests: Scope A (Rev 06 & 07), Scope B (Supervised One-Shot), Scope C (MIC_ONLY + T1-A)
// ---------------------------------------------------------------------------

static uint16_t u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void put32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static bool solve_real_strobe_cal_9a_ex(bool wait_interval) {
    if (strobe_live_arm() != STROBE_OK) return false;
    memset(&g_wave_prof, 0, sizeof g_wave_prof);
    g_wave_prof.count = 1u;
    g_wave_prof.width_us[0] = STROBE_CAL_WIDTH_US;
    g_wave_fault = WAVE_HEALTHY;
    g_wave_cal_linear = true;
    g_wave_active = true;
    g_auto_tick_burst_ring = true;
    g_staircase_auto_irq0 = true;
    strobe_cal_t c = strobe_cal(9.0f, NULL);
    g_auto_tick_burst_ring = false;
    g_staircase_auto_irq0 = false;
    g_wave_active = false;
    g_wave_cal_linear = false;
    if (wait_interval) sim_advance_us((uint64_t)(STROBE_LIVE_MIN_INTERVAL_MS + 10u) * 1000u);
    return c.valid && c.res == STROBE_CAL_RES_SOLVED && c.confirm_ok &&
           c.solved_level > 0u && strobe_gate_level() == c.solved_level &&
           strobe_live_session_cap() > 0u;
}
static bool solve_real_strobe_cal_9a(void) { return solve_real_strobe_cal_9a_ex(true); }

static void build_t1a_profile(strobe_profile_t *out) {
    static const uint32_t k_rise_iv[12] = {
        820u, 810u, 1060u, 1200u, 2010u, 2530u, 1820u, 2350u, 4640u, 3420u, 6960u, 7240u
    };
    memset(out, 0, sizeof *out);
    out->count = 13u;
    for (uint32_t i = 0u; i < 13u; i++) {
        out->width_us[i] = 10u;
        out->gap_us[i]   = (i < 12u) ? (k_rise_iv[i] - 10u) : 0u;
    }
    strobe_profile_finalize(out);
}

static bool complete_live_t1a_from_cam_wait(const strobe_profile_t *t1a) {
    uint64_t t_fire = 0u;
    CHECK(trigger_cam_ready_and_open_gate(t1a, WAVE_HEALTHY, &t_fire));
    // Phase A: 12 watched pulses end at 27630 us; hardware stop freezes at 28000 us.
    sim_advance_us(27700u);
    g_irq[0][0] = true;
    pitrac_service();
    sim_advance_us(2500u);
    pitrac_service();
    // Phase B: 13th pulse (unwatched tail) launches at t_fire + 34860 us.
    const uint64_t t_tail_launch = t_fire + 34860u;
    while (g_now_us + 200u < t_tail_launch) {
        sim_advance_us(200u);
        pitrac_service();
    }
    sim_advance_us((t_tail_launch > g_now_us) ? (t_tail_launch - g_now_us + 2u) : 2u);
    pitrac_service();
    sim_advance_us(50u);
    g_irq[0][0] = true;
    pitrac_service();
    cam_rx_push(CAM_WORD_END);
    for (int i = 0; i < 16 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(50u);
        pitrac_service();
    }
    g_wave_active = false;
    return shot_state() == SHOT_IDLE;
}

// 1.74 (Rev 06 E2E): Clipped slow 1.2 m/s putt whose peak ages out of the 30.72 ms
// snapshot preserves event-bound OBSERVED_CLIPPED + sat_samples == 1159 + DQ_SATURATED
// across all 3 clip policies and takes the conservative 8-pulse driver fallback (NOT
// the 6-pulse 145 ms putter), while a genuinely unsaturated 1.2 m/s putt stays KNOWN_CLEAN
// and routes to the 6-pulse putter, and disarm/rearm has zero generation leakage.
static bool v174_rev06_e2e_aged_out_clipped_clean_and_unknown(void) {
    g_legacy_1frame = true;
    const shot_clip_mode_t policies[3] = { SHOT_CLIP_FALLBACK, SHOT_CLIP_HYBRID, SHOT_CLIP_ESTIMATE };
    strobe_profile_t drv;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &drv) == STROBE_BURST_OK);

    // 1. Aged-out clipped 1.2 m/s 39.9 mm 4200-code putt across ALL 3 clip policies!
    for (size_t pi = 0u; pi < 3u; pi++) {
        reset_all(true);
        g_path_mm = 39.9f;
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.clip_mode = policies[pi];
        shot_set_runtime_cfg(&rt);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(arm_live_and_settle());
        sim_advance_us(200u);
        pitrac_service();
        inject_ball_pass_ex(1.2f, 4200.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(complete_live_short_burst_from_cam_wait(&drv));

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK((r->refined.quality & DQ_WINDOW_CLIP) != 0u);
        CHECK((r->refined.quality & DQ_SATURATED) != 0u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED);
        CHECK(r->refined.adc_sat_samples >= 1100u && r->refined.adc_sat_samples <= 1200u);
        CHECK(r->interval_rejected && r->used_fallback);
        CHECK(r->pulses_fired == 8u && r->profile.count == 8u && r->profile.t_rise_us[1] == 700u);
        CHECK(r->profile_requested == SHOT_PROF_REQ_LUT &&
              r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              r->fallback_reason == SHOT_FB_SATURATED_CLIP);

        // Verify LINK_SHOT_EXT (0x0A) wire encoding matches exact truthful count & history!
        uint8_t rsp[LINK_MAX_PAYLOAD];
        CHECK(link_proto_handle(LINK_SHOT_EXT, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_EXT_BYTES);
        CHECK(rsp[0] == 0u && rsp[1] == SHOT_SUP_EXT_VERSION);
        CHECK(rsp[25] == DETECT_SAT_HIST_OBSERVED_CLIPPED);
        CHECK(u16_le(&rsp[26]) == r->refined.adc_sat_samples);
        CHECK(rsp[28] == SHOT_PROF_REQ_LUT && rsp[29] == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              rsp[30] == SHOT_FB_SATURATED_CLIP);
    }

    // 2. Real clean unsaturated 1.2 m/s 39.9 mm 2000-code putt (> 30.72 ms):
    //    KNOWN_CLEAN survives wrap and routes to 6-pulse 145 ms putter!
    reset_all(true);
    g_path_mm = 39.9f;
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    inject_ball_pass_ex(1.2f, 2000.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_putter_from_cam_wait(STROBE_PUTTER_WIDTH_US));
    const shot_result_t *rc = shot_last_ref();
    CHECK(rc && rc->end == SHOT_END_FIRED && rc->strobe.live_fired);
    CHECK((rc->refined.quality & DQ_WINDOW_CLIP) != 0u && (rc->refined.quality & DQ_SATURATED) == 0u);
    CHECK(rc->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN && rc->refined.adc_sat_samples == 0u);
    CHECK(rc->pulses_fired == 6u && rc->profile.t_rise_us[5] == 145000u);
    CHECK(rc->profile_executed == SHOT_PROF_EXEC_UPSTREAM_PUTTER &&
          rc->fallback_reason == SHOT_FB_WINDOW_CLIP_PUTTER);

    // 3. No generation leakage: clipped pass followed by re-arm and clean 20 m/s pass!
    sim_advance_us(200000u);
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    inject_ball_pass_ex(1.2f, 4200.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_short_burst_from_cam_wait(&drv));
    CHECK(shot_last_ref()->refined.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED);
    sim_advance_us(200000u);
    CHECK(arm_live_and_settle());
    sim_advance_us(200u);
    pitrac_service();
    inject_ball_pass(20.5f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_pattern_cfg_t lcfg; strobe_pattern_cfg_default(&lcfg, STROBE_PAT_LUT);
    strobe_pattern_result_t lres;
    CHECK(strobe_build_pattern(&lcfg, 20.5f, &lres) == STROBE_PLAN_OK);
    CHECK(complete_live_short_burst_from_cam_wait(&lres.profile));
    const shot_result_t *r2 = shot_last_ref();
    CHECK(r2 && r2->end == SHOT_END_FIRED && r2->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN &&
          r2->refined.adc_sat_samples == 0u && (r2->refined.quality & DQ_SATURATED) == 0u &&
          r2->profile_executed == SHOT_PROF_EXEC_LUT && r2->fallback_reason == SHOT_FB_NONE);
    return true;
}

// 1.74 (Rev 07 E2E): Optical CUSTOM validated at selection, clear, replacement,
// reboot restore, DRY/LIVE arm, and final use; mic backup dependencies preserved;
// distinct requested vs executed profile & fallback reason on deliberate fallback.
static bool v174_rev07_e2e_custom_validation_restore_and_provenance(void) {
    g_legacy_1frame = false; // CUSTOM must remain single-frame with PIV on, including safety fallback.
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));

    // 1. Empty optical CUSTOM refused at public API selection (leaves mode=LUT).
    shot_cfg_t bad = *shot_cfg();
    bad.pattern_mode = STROBE_PAT_CUSTOM;
    memset(&bad.custom, 0, sizeof bad.custom);
    CHECK(!shot_set_cfg_checked(&bad) && shot_cfg()->pattern_mode == STROBE_PAT_LUT);

    // 2. Corrupted custom (gap < 150 us) refused atomically.
    strobe_profile_t corrupt;
    memset(&corrupt, 0, sizeof corrupt);
    corrupt.count = 2u;
    corrupt.width_us[0] = 10u; corrupt.gap_us[0] = 50u;
    corrupt.width_us[1] = 10u;
    CHECK(shot_set_custom_profile(&corrupt) == STROBE_BURST_GAP && !shot_custom_valid());

    // 3. Simulated reboot flash restore with CUSTOM + empty RAM vector:
    //    marks custom_restore_blocked, refuses LIVE and DRY arm!
    shot_restore_cfg(&bad);
    CHECK(shot_custom_restore_blocked() && shot_cfg()->pattern_mode == STROBE_PAT_CUSTOM);
    CHECK(!shot_arm_live() && shot_state() == SHOT_IDLE);
    // Check AF_CUST_RBLK bit in LINK_SUP_STATUS!
    {
        uint8_t rsp[LINK_MAX_PAYLOAD];
        CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
        CHECK((rsp[18] & SHOT_SUP_AF_CUSTOM_RBLK) != 0u && (rsp[18] & SHOT_SUP_AF_CUSTOM_VALID) == 0u);
    }

    // 4. Loading a valid 2-pulse custom profile clears restore block & arms/fires exact CUSTOM!
    strobe_profile_t valid2;
    memset(&valid2, 0, sizeof valid2);
    valid2.count = 2u;
    valid2.width_us[0] = 10u; valid2.gap_us[0] = 990u;
    valid2.width_us[1] = 20u; valid2.gap_us[1] = 0u;
    CHECK(shot_set_custom_profile(&valid2) == STROBE_BURST_OK);
    CHECK(!shot_custom_restore_blocked() && shot_custom_valid());
    // Clear MUST be refused while optical mode=CUSTOM!
    CHECK(!shot_clear_custom_profile() && shot_custom_valid());
    // Partial/corrupted replacement MUST NOT disturb valid2!
    CHECK(shot_set_custom_profile(&corrupt) != STROBE_BURST_OK);
    CHECK(shot_cfg()->custom.count == 2u && shot_cfg()->custom.t_rise_us[1] == 1000u);

    CHECK(arm_live_and_settle());
    inject_ball_pass(30.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_short_burst_from_cam_wait(&shot_cfg()->custom));
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && !r->used_fallback);
    CHECK(r->pulses_fired == 2u && r->profile.t_rise_us[1] == 1000u);
    CHECK(r->frame_plan.frame_count == 1u && r->frame_plan.bg_frame_index == 0xFFu);
    CHECK(r->profile_requested == SHOT_PROF_REQ_CUSTOM &&
          r->profile_executed == SHOT_PROF_EXEC_CUSTOM &&
          r->fallback_reason == SHOT_FB_NONE);

    // 5. Deliberate safety fallback (valid optical CUSTOM + saturated pass under clip=fallback):
    //    requested=CUSTOM stays DISTINCT from executed=UPSTREAM_DRIVER + fb=SATURATED_CLIP!
    sim_advance_us(200000u);
    CHECK(arm_live_and_settle());
    inject_ball_pass_ex(20.0f, 5000.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(camera_last()->plan.frame_count == 1u);
    strobe_profile_t drv;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &drv) == STROBE_BURST_OK);
    CHECK(complete_live_short_burst_from_cam_wait(&drv));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback && r->interval_rejected);
    CHECK(r->profile_requested == SHOT_PROF_REQ_CUSTOM &&
          r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
          r->fallback_reason == SHOT_FB_SATURATED_CLIP);

    // 6. Preserves mic backup dependency when optical mode leaves CUSTOM!
    shot_runtime_cfg_t rt;
    shot_get_runtime_cfg(&rt);
    rt.mic_mode = SHOT_MIC_BACKUP;
    rt.mic_diag = true;
    rt.mic_backup_pat = SHOT_MIC_PAT_CUSTOM;
    shot_set_runtime_cfg(&rt);
    shot_cfg_t back = *shot_cfg();
    back.pattern_mode = STROBE_PAT_LUT;
    CHECK(shot_set_cfg_checked(&back));
    CHECK(!shot_clear_custom_profile()); // mic backup still depends on custom!
    rt.mic_mode = SHOT_MIC_LOG;
    shot_set_runtime_cfg(&rt);
    CHECK(shot_clear_custom_profile() && !shot_custom_valid());
    return true;
}

// 1.74 (Scope B): Firmware-owned supervised one-shot lifecycle & stateful fault injection
// over real link_proto_handle(0x07..0x0A): calibration != authorization, single-use nonce,
// autonomous safe-off on completion/silence/disconnect/cancel/timeout/fault, legacy preserved.
static bool v174_scope_b_supervised_oneshot_fault_injection(void) {
    reset_all(true);
    g_pi_uart_connected = true;
    shot_set_boot_session(0x5A17C001u);
    uint8_t req[64], rsp[LINK_MAX_PAYLOAD];

    // 1. Discovery: LINK_PING keeps proto=5 (zero OTA break); LINK_CAPS returns 32 B v1 contract!
    CHECK(link_proto_handle(LINK_PING, NULL, 0u, rsp, sizeof rsp) == 6u && rsp[0] == 0u && rsp[1] == 5u);
    CHECK(link_proto_handle(LINK_CAPS, NULL, 0u, rsp, sizeof rsp) == LINK_CAPS_BYTES);
    CHECK(rsp[0] == 0u && u16_le(&rsp[1]) == 1u && u32_le(&rsp[3]) == LINK_CAPS_V180_ALL &&
          u32_le(&rsp[7]) == 0x5A17C001u && rsp[15] == 16u);

    // 2. Fail closed on incompatible ext_version=2 and unsupported trigger_mode=9!
    memset(req, 0, sizeof req);
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 2u; req[2] = SHOT_SUP_KIND_LIVE_ONCE; req[3] = 0u; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 5000u); put32_le(&req[14], 20000u);
    put32_le(&req[18], 15000u); put32_le(&req[22], 45000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_UNSUPPORTED_VERSION && rsp[1] == SHOT_SUP_OUT_REFUSED);

    req[1] = 1u; req[3] = 9u; // unsupported trigger mode -> NEVER silently becomes backup!
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_UNSUPPORTED_MODE && rsp[1] == SHOT_SUP_OUT_REFUSED);

    // 3. Full supervised LIVE_ONCE optical success -> autonomous teardown WITHOUT any host stop!
    g_beam_duty = 0.15f;
    g_beam_level = 300u;
    req[3] = (uint8_t)SHOT_MIC_OFF;
    req[5] = 1u;
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_PARAM_RANGE);
    req[5] = 0u;
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK && rsp[1] == SHOT_SUP_OUT_ACCEPTED);
    const uint32_t sup1 = u32_le(&rsp[7]);
    const uint32_t gen1 = u32_le(&rsp[11]);
    CHECK(sup1 >= 1u && gen1 == 1u && rsp[15] == SHOT_SUP_CALIBRATING && u32_le(&rsp[55]) == 0u);
    // Calibration NOT done: shot_arm_live() and CAL_DONE both refused!
    CHECK(!shot_arm_live());
    req[0] = LINK_SUP_OP_CAL_DONE; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup1);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_CAL_NOT_PROVEN);

    // Run real strobe_cal(9.0f) -> now CAL_DONE succeeds & mints single-use auth_nonce (still NOT armed!)
    CHECK(solve_real_strobe_cal_9a());
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK && rsp[15] == SHOT_SUP_WAIT_CONFIRM);
    const uint32_t nonce1 = u32_le(&rsp[55]);
    CHECK(nonce1 != 0u && (rsp[19] & SHOT_SUP_AF_CAL_PROVEN) != 0u && (rsp[19] & SHOT_SUP_AF_CONFIRM_PENDING) != 0u);
    CHECK(!shot_arm_live()); // calibration success is STILL NOT authorization to capture!
    CHECK(!shot_probe_start(10u, NULL, NULL));

    // Wrong expected beam duty (250 pm vs actual 150 pm) -> refused SUP_E_DUTY_MISMATCH!
    uint8_t creq[LINK_SUP_CONFIRM_REQ_BYTES];
    creq[0] = LINK_SUP_OP_CONFIRM; creq[1] = 1u; creq[2] = (uint8_t)SHOT_MIC_OFF; creq[3] = 1u;
    put32_le(&creq[4], 0x5A17C001u); put32_le(&creq[8], sup1); put32_le(&creq[12], nonce1);
    put16_le(&creq[16], 250u); creq[18] = (uint8_t)STROBE_PAT_LUT; creq[19] = 0xFFu;
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_DUTY_MISMATCH && rsp[15] == SHOT_SUP_WAIT_CONFIRM);
    put16_le(&creq[16], UINT16_MAX); // missing attestation must never authorize LIVE
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_DUTY_MISMATCH && !beam_enabled() && u32_le(&rsp[55]) == nonce1);

    // Correct expected duty (150 pm) -> AUTHORIZED & arms ONE shot!
    put16_le(&creq[16], 150u);
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK && rsp[15] == SHOT_SUP_AUTHORIZED && u32_le(&rsp[55]) == 0u);
    CHECK(shot_state() == SHOT_SETTLING);

    // Duplicate CONFIRM replay -> refused SUP_E_DUPLICATE_AUTH!
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_DUPLICATE_AUTH && rsp[1] == SHOT_SUP_OUT_REFUSED);

    // Settle (in 5 ms ring-safe steps, sending heartbeats so lease stays fresh) & fire 1 shot:
    for (int i = 0; i < 200 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u);
        pitrac_service();
        if ((i % 20) == 0) {
            req[0] = LINK_SUP_OP_HEARTBEAT; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup1);
            CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
            CHECK(rsp[0] == SHOT_SUP_OK);
        }
    }
    CHECK(shot_state() == SHOT_ARMED);
    const uint32_t before_completion = g_panel_trig_clear_count;
    inject_ball_pass(30.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_pattern_cfg_t lcfg; strobe_pattern_cfg_default(&lcfg, STROBE_PAT_LUT);
    strobe_pattern_result_t lres;
    CHECK(strobe_build_pattern(&lcfg, 30.0f, &lres) == STROBE_PLAN_OK);
    CHECK(complete_live_short_burst_from_cam_wait(&lres.profile));

    // ZERO host teardown sent -> firmware MUST ALREADY BE TERMINAL + manual LIVE OFF + beam OFF!
    // Immediately at t=0 after strobe_live_disarm(), the hardware gate RC filter is still
    // discharging (DAC_SETTLE_MS), so SAFE_OFF_PROVEN truthfully stays 0
    // until physical RC settle completes, then flips to 1!
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u && !beam_enabled() &&
          shot_state() == SHOT_IDLE && !gpio_get_out_level(PIN_SYSTEM_READY));
    CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
    CHECK(rsp[14] == SHOT_SUP_TERMINAL && rsp[17] == SHOT_SUP_TERM_SHOT_COMPLETED);
    CHECK(g_panel_trig_clear_count == before_completion && ring_pwm() == 0u);
    CHECK((rsp[18] & SHOT_SUP_AF_AUTH_ACTIVE) == 0u && (rsp[18] & SHOT_SUP_AF_SAFE_OFF_PROVEN) == 0u);
    CHECK((u16_le(&rsp[19]) & SHOT_SUP_HW_STROBE_GATE_NZ) != 0u); // honest RC discharge!
    sim_advance_us((uint64_t)DAC_SETTLE_MS * 1000u + 1000u);
    pitrac_service();
    CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
    CHECK((rsp[18] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u && (rsp[18] & SHOT_SUP_AF_AUTH_ACTIVE) == 0u);
    CHECK((u16_le(&rsp[19]) & (SHOT_SUP_HW_STROBE_LIVE | SHOT_SUP_HW_STROBE_GATE_NZ |
                               SHOT_SUP_HW_BEAM_ENABLED | SHOT_SUP_HW_READY_PIN)) == 0u);
    CHECK(u32_le(&rsp[50]) == shot_last_ref()->seq);

    // 4. Owner silence with active ordinary LINK_STATUS & LINK_SUP_STATUS polls:
    //    polls MUST NOT extend owner_lease_ms -> autonomous TERM_OWNER_SILENT + manual LIVE OFF!
    for (int i = 0; i < 20; i++) { sim_advance_us(10000u); pitrac_service(); }
    memset(req, 0, sizeof req);
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_LIVE_ONCE; req[3] = (uint8_t)SHOT_MIC_OFF; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 5000u); put32_le(&req[14], 15000u);
    put32_le(&req[18], 15000u); put32_le(&req[22], 30000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK);
    const uint32_t sup2 = u32_le(&rsp[7]);
    CHECK(solve_real_strobe_cal_9a());
    // Send heartbeat once, enter WAIT_CONFIRM, then ONLY poll LINK_STATUS / LINK_SUP_STATUS (NO heartbeat!) for 5.6 s:
    req[0] = LINK_SUP_OP_HEARTBEAT; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup2);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    req[0] = LINK_SUP_OP_CAL_DONE;
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t nonce2 = u32_le(&rsp[55]);
    for (int i = 0; i < 14; i++) {
        sim_advance_us(400000u); // 5.6 s > 5.0 s owner_lease_ms
        pitrac_service();
        CHECK(link_proto_handle(LINK_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_STATUS_BYTES);
        CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
    }
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    CHECK(rsp[14] == SHOT_SUP_TERMINAL && rsp[17] == SHOT_SUP_TERM_OWNER_SILENT &&
          (rsp[18] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u);
    // Expired CONFIRM with old nonce2 -> SUP_E_EXPIRED!
    put32_le(&creq[8], sup2); put32_le(&creq[12], nonce2); put16_le(&creq[16], 150u);
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_EXPIRED && rsp[1] == SHOT_SUP_OUT_REFUSED);

    // 5. Transport disconnect tears down immediately; reconnect cannot resume!
    for (int i = 0; i < 20; i++) { sim_advance_us(10000u); pitrac_service(); }
    memset(req, 0, sizeof req);
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_LIVE_ONCE; req[3] = (uint8_t)SHOT_MIC_OFF; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 5000u); put32_le(&req[14], 15000u);
    put32_le(&req[18], 15000u); put32_le(&req[22], 30000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    CHECK(solve_real_strobe_cal_9a());
    CHECK(strobe_live_armed());
    safe_state_pi_uart_lines(false);
    shot_sup_on_transport_disconnect();
    pitrac_service();
    CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
    sim_advance_us((uint64_t)DAC_SETTLE_MS * 1000u + 1000u);
    pitrac_service();
    safe_state_pi_uart_lines(true); // reconnect!
    CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
    CHECK(rsp[14] == SHOT_SUP_TERMINAL && rsp[17] == SHOT_SUP_TERM_TRANSPORT_DISCONNECTED &&
          (rsp[18] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u);

    // 6. Hard unextendable session_ttl_ms (heartbeats cannot extend past 4000 ms TTL) + idempotent CANCEL!
    for (int i = 0; i < 20; i++) { sim_advance_us(10000u); pitrac_service(); }
    memset(req, 0, sizeof req);
    g_beam_on = true; // supervised DRY optical uses the already-enabled beam
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_DRY_ONCE; req[3] = (uint8_t)SHOT_MIC_OFF; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 2000u); put32_le(&req[14], 0u);
    put32_le(&req[18], 10000u); put32_le(&req[22], 4000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t sup4 = u32_le(&rsp[7]);
    for (int i = 0; i < 5; i++) {
        sim_advance_us(1000000u); // 5 x 1 s > 4 s hard TTL
        pitrac_service();
        req[0] = LINK_SUP_OP_HEARTBEAT; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup4);
        (void)link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp);
    }
    CHECK(rsp[0] == SHOT_SUP_E_EXPIRED && rsp[15] == SHOT_SUP_TERMINAL &&
          rsp[18] == SHOT_SUP_TERM_SESSION_TTL_EXPIRED);

    // Idempotent CANCEL during active session (ACCEPTED) then repeated (COMPLETED_IDEMPOTENT):
    memset(req, 0, sizeof req);
    g_beam_on = true;
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_DRY_ONCE; req[3] = (uint8_t)SHOT_MIC_OFF; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 5000u); put32_le(&req[14], 0u);
    put32_le(&req[18], 10000u); put32_le(&req[22], 20000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t sup5 = u32_le(&rsp[7]);
    req[0] = LINK_SUP_OP_CANCEL; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup5);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK && rsp[1] == SHOT_SUP_OUT_ACCEPTED && rsp[18] == SHOT_SUP_TERM_CANCELLED_BY_OWNER &&
          (rsp[19] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK && rsp[1] == SHOT_SUP_OUT_COMPLETED_IDEMPOTENT &&
          (rsp[19] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u);

    // 7. Post-reboot stale boot_session_id refused with SUP_E_BOOT_MISMATCH!
    shot_set_boot_session(0x9F22D102u);
    put32_le(&creq[4], 0x5A17C001u);
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_BOOT_MISMATCH && rsp[1] == SHOT_SUP_OUT_REFUSED);

    // 7b. Paired-guard check (owner_lease_ms > session_ttl_ms -> SUP_E_PARAM_RANGE) +
    //     in-flight SUP_OP_CANCEL while shot_busy() (mid SHOT_CAM_WAIT) +
    //     FAULT_CAM_TIMEOUT autonomous termination -> TERM_CAM_TIMEOUT + SAFE_OFF_PROVEN!
    shot_set_boot_session(0x5A17C001u);
    for (int i = 0; i < 20; i++) { sim_advance_us(10000u); pitrac_service(); }
    memset(req, 0, sizeof req);
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_DRY_ONCE; req[3] = (uint8_t)SHOT_MIC_OFF; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 8000u); put32_le(&req[14], 0u);
    put32_le(&req[18], 10000u); put32_le(&req[22], 5000u); // lease 8000 > ttl 5000!
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_PARAM_RANGE && rsp[1] == SHOT_SUP_OUT_REFUSED);

    // In-flight SUP_OP_CANCEL while shot_busy() in SHOT_CAM_WAIT (LIVE_ONCE):
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_LIVE_ONCE; req[3] = (uint8_t)SHOT_MIC_OFF; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 8000u); put32_le(&req[14], 20000u);
    put32_le(&req[18], 15000u); put32_le(&req[22], 45000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t sup6 = u32_le(&rsp[7]);
    CHECK(solve_real_strobe_cal_9a());
    req[0] = LINK_SUP_OP_CAL_DONE; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup6);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t nonce6 = u32_le(&rsp[55]);
    g_beam_duty = 0.15f;
    creq[0] = LINK_SUP_OP_CONFIRM; creq[1] = 1u; creq[2] = (uint8_t)SHOT_MIC_OFF; creq[3] = 1u;
    put32_le(&creq[4], 0x5A17C001u); put32_le(&creq[8], sup6); put32_le(&creq[12], nonce6);
    put16_le(&creq[16], 150u); creq[18] = (uint8_t)STROBE_PAT_LUT; creq[19] = 0xFFu;
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    for (int i = 0; i < 200 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u); pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    g_refine_delay_us = 37u;
    inject_ball_pass(30.0f); pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(shot_state() == SHOT_CAM_WAIT && shot_busy());
    const uint32_t before_cancel = g_panel_trig_clear_count;
    req[0] = LINK_SUP_OP_CANCEL; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup6);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK && rsp[1] == SHOT_SUP_OUT_ACCEPTED &&
          rsp[15] == SHOT_SUP_TERMINAL && rsp[18] == SHOT_SUP_TERM_CANCELLED_BY_OWNER);
    CHECK(shot_state() == SHOT_IDLE && !shot_busy() && !strobe_live_armed() && !beam_enabled());
    CHECK(g_panel_trig_clear_count == before_cancel + 1u);
    CHECK(shot_last_ref() && shot_last_ref()->profile_executed == SHOT_PROF_EXEC_NONE);
    CHECK(shot_last_stage_timing() && shot_last_stage_timing()->seq == shot_last_ref()->seq &&
          shot_last_stage_timing()->refine_us == 37u);
    for (int i = 0; i < 5; i++) { sim_advance_us(5000u); pitrac_service(); }
    CHECK(ring_is_breathing());
    CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
    CHECK((rsp[18] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u);

    // Supervised LIVE_ONCE camera timeout -> FAULT_CAM_TIMEOUT + TERM_CAM_TIMEOUT + manual LIVE OFF!
    for (int i = 0; i < 20; i++) { sim_advance_us(10000u); pitrac_service(); }
    memset(req, 0, sizeof req);
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_LIVE_ONCE; req[3] = (uint8_t)SHOT_MIC_OFF; req[4] = 0xFFu;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 8000u); put32_le(&req[14], 20000u);
    put32_le(&req[18], 15000u); put32_le(&req[22], 45000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t sup7 = u32_le(&rsp[7]);
    CHECK(solve_real_strobe_cal_9a());
    req[0] = LINK_SUP_OP_CAL_DONE; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup7);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t nonce7 = u32_le(&rsp[55]);
    g_beam_duty = 0.15f;
    put32_le(&creq[8], sup7); put32_le(&creq[12], nonce7);
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    for (int i = 0; i < 200 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(5000u); pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    inject_ball_pass(30.0f); pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    cam_rx_push(CAM_WORD_TIMEOUT);
    for (int i = 0; i < 16 && shot_state() != SHOT_IDLE; i++) { sim_advance_us(200u); pitrac_service(); }
    for (int i = 0; i < 5; i++) { sim_advance_us(5000u); pitrac_service(); }
    CHECK(!strobe_live_armed() && !beam_enabled() && fault_current() == FAULT_CAM_TIMEOUT);
    CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
    CHECK(rsp[14] == SHOT_SUP_TERMINAL && rsp[17] == SHOT_SUP_TERM_SHOT_CAM_TIMEOUT &&
          rsp[22] == FAULT_CAM_TIMEOUT && (rsp[18] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u);
    CHECK(shot_last_ref() && shot_last_ref()->end == SHOT_END_CAM_TIMEOUT &&
          shot_last_ref()->ended_in == SHOT_CAM_WAIT && shot_last_ref()->profile_executed == SHOT_PROF_EXEC_NONE);
    g_fault = FAULT_NONE;

    // 8. Legacy unsupervised client path STILL works identically after terminal session!
    g_beam_on = true;
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);
    return true;
}

// 1.74 (Scope C): Genuine opt-in beam-off MIC_ONLY triggering for supervised DRY & LIVE
// with T1-A 13-pulse 10 us CUSTOM fixture (last rise 34860 us, 12 watched + 1 unwatched),
// zero transient beam-on or optical contamination, A9 ch7 ring preservation before BURST,
// warmup/railed-amp timeout, soft/loud/clipped/poison/double-impulse/tap/mode-change matrix.
static uint64_t g_v174_mic_t0_us;
static uint16_t g_v174_mic_amp;
static bool     g_v174_mic_poison_one;
static uint16_t synth_v174_mic_ch7(uint64_t t_us) {
    if (g_v174_mic_poison_one && t_us >= g_v174_mic_t0_us - 40u && t_us < g_v174_mic_t0_us - 32u) {
        return (uint16_t)(0x8000u | 2048u);
    }
    if (t_us >= g_v174_mic_t0_us && t_us < g_v174_mic_t0_us + 200u) {
        uint32_t v = 2048u + (uint32_t)g_v174_mic_amp;
        return (v > 4095u) ? 4095u : (uint16_t)v;
    }
    // Second reverberant impulse 400 us later (double-impulse test, only on loud hit)
    if (g_v174_mic_amp >= 500u && t_us >= g_v174_mic_t0_us + 400u && t_us < g_v174_mic_t0_us + 520u) {
        return 3500u;
    }
    return g_idle_mic_code;
}
static uint16_t synth_v174_opt_decoy_ch5(uint64_t t_us) {
    (void)t_us;
    return 4095u; // massive optical rail signal that MIC_ONLY MUST completely ignore!
}

static unsigned v174_cal_reports;
static uint8_t v174_cancel_req[LINK_SUP_SIMPLE_REQ_BYTES], v174_cancel_rsp[LINK_MAX_PAYLOAD];
static size_t v174_cancel_n;
static void cancel_real_cal(const strobe_cal_point_t *pt, bool confirm) {
    (void)pt; (void)confirm;
    ++v174_cal_reports;
}
static bool poll_cancel_in_cal(void) {
    if (v174_cal_reports != 1u || v174_cancel_n) return false;
    v174_cancel_n = link_sup_during_cli(LINK_SUP_CTL, v174_cancel_req,
                                         sizeof v174_cancel_req, v174_cancel_rsp);
    return v174_cancel_n != 0u && !v174_cancel_rsp[0];
}

static bool v174_owner_boundaries_and_pre_ready_queue(void) {
    reset_all(true);
    shot_sup_begin_req_t b = {0};
    b.ext_version = 1u; b.boot_session_id = shot_boot_session();
    b.sup_kind = SHOT_SUP_KIND_LIVE_ONCE; b.req_trigger_mode = SHOT_MIC_ONLY;
    b.req_mic_pat = SHOT_MIC_PAT_DRIVER; b.owner_lease_ms = 15000u;
    b.cal_timeout_ms = 20000u; b.confirm_timeout_ms = 2000u; b.session_ttl_ms = 60000u;
    shot_sup_status_t st;
    CHECK(shot_sup_begin(&b, NULL, &st) == SHOT_SUP_OK);
    CHECK(strobe_live_arm() == STROBE_OK);
    v174_cancel_req[0] = LINK_SUP_OP_CANCEL; v174_cancel_req[1] = 1u;
    put32_le(v174_cancel_req + 2, b.boot_session_id);
    put32_le(v174_cancel_req + 6, st.sup_session_id);
    memset(&g_wave_prof, 0, sizeof g_wave_prof);
    g_wave_prof.count = 1u; g_wave_prof.width_us[0] = STROBE_CAL_WIDTH_US;
    g_wave_fault = WAVE_HEALTHY;
    g_wave_cal_linear = g_wave_active = g_auto_tick_burst_ring = g_staircase_auto_irq0 = true;
    v174_cal_reports = 0u; v174_cancel_n = 0u;
    pitrac_abort_clear(); pitrac_abort_source(poll_cancel_in_cal);
    strobe_cal_t cal = strobe_cal(9.0f, cancel_real_cal);
    pitrac_abort_source(NULL); pitrac_abort_clear();
    g_wave_cal_linear = g_wave_active = g_auto_tick_burst_ring = g_staircase_auto_irq0 = false;
    CHECK(v174_cancel_n == LINK_SUP_CTL_RSP_BYTES && !v174_cancel_rsp[0] && v174_cal_reports == 1u);
    CHECK(cal.res != STROBE_CAL_RES_SOLVED && !strobe_live_armed() && strobe_gate_level() == 0u);
    shot_sup_get_status(&st);
    CHECK(st.terminal_reason == SHOT_SUP_TERM_CANCELLED_BY_OWNER && st.auth_nonce == 0u);
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_LOG); // BEGIN/CANCEL did not change the next legacy arm

    // Cancel just AFTER the first witnessed LIVE edge but BEFORE the ADC0
    // watch. The previous successful calibration is not this shot's readback.
    reset_all(true);
    b.req_trigger_mode = SHOT_MIC_OFF;
    CHECK(shot_sup_begin(&b, NULL, &st) == SHOT_SUP_OK);
    CHECK(solve_real_strobe_cal_9a());
    CHECK(shot_sup_cal_done(1u, b.boot_session_id, st.sup_session_id, NULL, &st) == SHOT_SUP_OK);
    shot_sup_confirm_req_t c = {0};
    c.ext_version = 1u; c.req_live = 1u; c.boot_session_id = b.boot_session_id;
    c.sup_session_id = st.sup_session_id; c.auth_nonce = st.auth_nonce;
    c.expected_beam_duty_pm = 50u; c.req_pattern_mode = c.req_mic_pat = UINT8_MAX;
    CHECK(shot_sup_confirm(&c, NULL, &st) == SHOT_SUP_OK);
    for (unsigned i = 0; i < 180u && shot_state() == SHOT_SETTLING; ++i) {
        sim_advance_us(5000u); pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    inject_ball_pass(30.0f); pitrac_service(); CHECK(pump_ring_wait_to_cam_wait());
    strobe_pattern_cfg_t pc; strobe_pattern_result_t plan;
    strobe_pattern_cfg_default(&pc, STROBE_PAT_LUT);
    CHECK(strobe_build_pattern(&pc, 30.0f, &plan) == STROBE_PLAN_OK);
    CHECK(trigger_cam_ready_and_open_gate(&plan.profile, WAVE_HEALTHY, NULL));
    CHECK(shot_sup_cancel(1u, b.boot_session_id, c.sup_session_id, NULL, &st) == SHOT_SUP_OK);
    const shot_result_t *cut = shot_last_ref();
    CHECK(cut && cut->strobe.live_fired && cut->seq == st.bound_shot_seq);
    CHECK(!(cut->evidence_flags & (SHOT_EV_READBACK_COVERED | SHOT_EV_LOAD_MATCHED)) &&
          !cut->watched_pulse_mask && !cut->unwatched_pulse_mask);

    reset_all(true);
    // Let milliseconds wrap in WAIT_CONFIRM. Never advance the DMA simulator
    // across 49 days: set the epoch, exercise only actual status/control calls.
    g_now_us = ((uint64_t)UINT32_MAX - 500u) * 1000u;
    b.boot_session_id = shot_boot_session(); b.sup_kind = SHOT_SUP_KIND_DRY_ONCE;
    b.req_trigger_mode = SHOT_MIC_ONLY;
    b.cal_timeout_ms = 0u; b.owner_lease_ms = 1000u;
    CHECK(shot_sup_begin(&b, NULL, &st) == SHOT_SUP_OK);
    const uint32_t first = st.sup_session_id, nonce = st.auth_nonce;
    g_now_us += 999000u;
    shot_sup_get_status(&st);
    CHECK(st.sup_state == SHOT_SUP_WAIT_CONFIRM && st.lease_rem_ms == 1u && st.auth_nonce == nonce);
    g_now_us += 1000u;
    CHECK(shot_sup_heartbeat(1u, b.boot_session_id, first, NULL, &st) == SHOT_SUP_E_EXPIRED);
    CHECK(st.terminal_reason == SHOT_SUP_TERM_OWNER_SILENT && !st.auth_nonce);
    CHECK(shot_sup_begin(&b, NULL, &st) == SHOT_SUP_OK);
    CHECK(st.sup_session_id != first && st.auth_nonce != 0u);
    CHECK(shot_sup_cancel(1u, b.boot_session_id, first, NULL, &st) == SHOT_SUP_E_SESSION_MISMATCH);
    CHECK(shot_sup_cancel(1u, b.boot_session_id, st.sup_session_id, NULL, &st) == SHOT_SUP_OK);

    reset_all(true);
    shot_runtime_cfg_t rt; shot_get_runtime_cfg(&rt); rt.mic_mode = SHOT_MIC_ONLY;
    shot_set_runtime_cfg(&rt);
    CHECK(shot_arm(true));
    // 10 ms of samples is ~5 DMA batches. Warmup can finish while older
    // unprocessed groups, including a loud pre-READY edge, are queued.
    for (unsigned i = 0; i < 10 && shot_state() == SHOT_SETTLING; ++i) {
        g_v174_mic_t0_us = g_now_us + 9200u; g_v174_mic_amp = 1500u;
        g_armed_ch7_fn = synth_v174_mic_ch7;
        sim_advance_us(10000u); pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    g_armed_ch7_fn = NULL;
    for (int i = 0; i < 10; ++i) { sim_advance_us(400u); pitrac_service(); }
    CHECK(shot_state() == SHOT_ARMED && !shot_last_ref() && !beam_enabled());
    return true;
}

static bool v174_scope_c_mic_only_beam_off_t1a_and_matrix(void) {
    reset_all(true);
    const unsigned beam_on_before = g_beam_enable_requests;
    g_pi_uart_connected = true;
    shot_set_boot_session(0x5A17C001u);
    g_beam_duty = 0.25f; // configured duty 25%, applied duty MUST stay 0 throughout MIC_ONLY!
    g_beam_on   = false;
    g_idle_mic_code = 2048u;

    // 1. Load validated T1-A 13-pulse 10 us CUSTOM profile (last rise 34860 us).
    strobe_profile_t t1a;
    build_t1a_profile(&t1a);
    CHECK(t1a.count == 13u && t1a.t_rise_us[12] == 34860u);
    CHECK(shot_set_custom_profile(&t1a) == STROBE_BURST_OK);

    // 2. Beam ON while attempting MIC_ONLY MUST fail closed (zero transient beam-on)!
    shot_runtime_cfg_t rt;
    shot_get_runtime_cfg(&rt);
    rt.mic_mode       = SHOT_MIC_ONLY;
    rt.mic_diag       = true;
    rt.mic_backup_pat = SHOT_MIC_PAT_CUSTOM;
    shot_set_runtime_cfg(&rt);
    g_beam_on = true;
    CHECK(!shot_arm(true) && shot_state() == SHOT_IDLE);
    g_beam_on = false;

    // 3. Railed ch7 mic amp (bias 4050) fails bounded warmup with SHOT_DISARM_MIC_WARMUP_TIMEOUT!
    g_idle_mic_code = 4050u;
    CHECK(shot_arm(true) && shot_state() == SHOT_SETTLING && !beam_enabled());
    for (int i = 0; i < 210 && shot_state() != SHOT_IDLE; i++) {
        sim_advance_us(10000u); // 2.1 s > 2.0 s SHOT_MIC_WARMUP_MAX_US
        pitrac_service();
        CHECK(!beam_enabled());
    }
    CHECK(shot_state() == SHOT_IDLE && shot_last_disarm()->reason == SHOT_DISARM_MIC_WARMUP_TIMEOUT);
    g_idle_mic_code = 2048u;

    // 4. Supervised LIVE_ONCE genuine beam-off MIC_ONLY with T1-A + massive optical ch5 decoy +
    //    clipped 4095 loud hit + double impulse!
    uint8_t req[64], rsp[LINK_MAX_PAYLOAD];
    memset(req, 0, sizeof req);
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_LIVE_ONCE;
    req[3] = (uint8_t)SHOT_MIC_ONLY; req[4] = (uint8_t)SHOT_MIC_PAT_CUSTOM;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 8000u); put32_le(&req[14], 20000u);
    put32_le(&req[18], 15000u); put32_le(&req[22], 45000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK);
    const uint32_t sup_id = u32_le(&rsp[7]);

    CHECK(solve_real_strobe_cal_9a_ex(false));
    strobe_info_t pacing; strobe_info(&pacing);
    CHECK(!pacing.live_in.interval_ok && !beam_enabled());
    req[0] = LINK_SUP_OP_CAL_DONE; req[1] = 1u; put32_le(&req[2], 0x5A17C001u); put32_le(&req[6], sup_id);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_SIMPLE_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK);
    const uint32_t nonce = u32_le(&rsp[55]);

    // Confirm with expected_beam_duty_pm = 0 (non-zero must fail!).
    uint8_t creq[LINK_SUP_CONFIRM_REQ_BYTES];
    creq[0] = LINK_SUP_OP_CONFIRM; creq[1] = 1u; creq[2] = (uint8_t)SHOT_MIC_ONLY; creq[3] = 1u;
    put32_le(&creq[4], 0x5A17C001u); put32_le(&creq[8], sup_id); put32_le(&creq[12], nonce);
    put16_le(&creq[16], 250u); creq[18] = 0xFFu; creq[19] = (uint8_t)SHOT_MIC_PAT_CUSTOM;
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_E_DUTY_MISMATCH);

    put16_le(&creq[16], 0u);
    // A public config write between BEGIN and CONFIRM may not turn a beam-off
    // session into optical LIVE while its nonce still attests MIC_ONLY.
    shot_runtime_cfg_t drift = rt;
    drift.mic_mode = SHOT_MIC_OFF;
    drift.mic_diag = false;
    shot_set_runtime_cfg(&drift);
    CHECK(shot_cfg()->mic_mode == SHOT_MIC_ONLY && !beam_enabled());
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES);
    CHECK(rsp[0] == SHOT_SUP_OK && rsp[15] == SHOT_SUP_AUTHORIZED);
    CHECK(shot_state() == SHOT_SETTLING && !beam_enabled() && !gpio_get_out_level(PIN_SYSTEM_READY));

    // Inject continuous optical ch5 rail decoy during warmup AND armed!
    // In LIVE MIC_ONLY, READY stays 0 until BOTH mic warmup AND post-cal
    // STROBE_LIVE_MIN_INTERVAL_MS (100 ms) pacing cooldown complete!
    g_armed_ch5_fn = synth_v174_opt_decoy_ch5;
    for (int i = 0; i < 150 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(1000u);
        pitrac_service();
        CHECK(!beam_enabled()); // ZERO transient beam-on!
        strobe_info(&pacing);
        CHECK(pacing.live_in.interval_ok || !gpio_get_out_level(PIN_SYSTEM_READY));
    }
    CHECK(shot_state() == SHOT_ARMED && gpio_get_out_level(PIN_SYSTEM_READY) && !beam_enabled());

    // Soft sub-threshold noise (+40 codes < 120 default min_dev) MUST NOT trigger!
    // (Use 8 us-aligned advances when g_v161_hw_2us_ring == false so mock DMA phase stays exact.)
    g_v174_mic_t0_us = g_ring_sim_us + 96u;
    g_v174_mic_amp   = 40u;
    g_v174_mic_poison_one = false;
    g_armed_ch7_fn   = synth_v174_mic_ch7;
    for (int i = 0; i < 10; i++) {
        sim_advance_us(104u);
        pitrac_service();
        CHECK(!beam_enabled());
    }
    CHECK(shot_state() == SHOT_ARMED && shot_last_ref() == NULL);

    // Real loud clipped hit (4095) with double impulse -> triggers ONCE immediately, preserves ch7 pre-BURST!
    g_armed_ch7_fn = NULL;
    for (int i = 0; i < 10; i++) { sim_advance_us(504u); pitrac_service(); }
    g_v174_mic_t0_us = g_ring_sim_us + 80u;
    g_v174_mic_amp   = 2100u; // clips to 4095!
    g_v174_mic_poison_one = false;
    g_armed_ch7_fn   = synth_v174_mic_ch7;
    for (int i = 0; i < 10 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(104u);
        pitrac_service();
        CHECK(!beam_enabled());
    }
    g_armed_ch5_fn = NULL;
    g_armed_ch7_fn = NULL;
    CHECK(shot_state() == SHOT_ANALYSING || shot_state() == SHOT_CAM_WAIT);
    CHECK(!beam_enabled());
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(complete_live_t1a_from_cam_wait(&t1a));
    CHECK(!beam_enabled() && !strobe_live_armed() && shot_state() == SHOT_IDLE);

    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
    CHECK(r->mic_only_triggered && !r->mic_backup_triggered && !r->used_fallback);
    CHECK(r->refined.quality == DQ_MIC_ONLY && !r->refined.speed_valid &&
          r->det_ev.cmp_transit_us == 0u && r->refined.sat_history == DETECT_SAT_HIST_NOT_APPLICABLE);
    CHECK(r->pulses_fired == 13u && r->profile.count == 13u && r->profile.t_rise_us[12] == 34860u);
    static const uint32_t midpoint_us[13] = {
        5,825,1635,2695,3895,5905,8435,10255,12605,17245,20665,27625,34865
    };
    for (unsigned i = 0u; i < 13u; i++)
        CHECK(r->profile.width_us[i] == 10u && r->profile.t_rise_us[i] + 5u == midpoint_us[i]);
    CHECK(r->watched_pulse_mask == 0x0FFFu && r->unwatched_pulse_mask == 0x1000u);
    CHECK(r->n_pulses_watched == 12u && r->n_pulses_unwatched == 1u);
    CHECK(r->pulse_peak_ma[0] >= 8500u && r->pulse_peak_ma[11] >= 8500u &&
          r->pulse_peak_ma[12] == LINK_SHOT_PEAK_UNWATCHED);
    CHECK(r->arm_beam_cfg_pm == 250u && r->arm_beam_applied_pm == 0u && r->trig_beam_applied_pm == 0u);
    CHECK((r->evidence_flags & (SHOT_EV_ARM_BEAM_EN | SHOT_EV_TRIG_BEAM_EN | SHOT_EV_BEAM_EVER_ON_ARMED)) == 0u);
    CHECK((r->evidence_flags & SHOT_EV_MIC_RING_PRESERVED) != 0u);
    CHECK((r->evidence_flags & SHOT_EV_MIC_CLIPPED) != 0u);
    CHECK((r->evidence_flags & SHOT_EV_SUPERVISED) != 0u);
    CHECK(r->warmup_ms <= STROBE_LIVE_MIN_INTERVAL_MS + 2u && r->trigger_latency_us < 2000u);
    CHECK(r->analysis_us >= r->trigger_latency_us && r->analysis_us != UINT32_MAX);

    // Verify Protocol 5 LINK_SHOT_REPORT, LINK_SHOT_MIC, and 1.74 LINK_SHOT_EXT wire outputs!
    CHECK(link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_HEADER_BYTES + 13u * LINK_SHOT_PULSE_BYTES);
    CHECK((rsp[9] & LINK_SHOT_F_LIVE) != 0u && (rsp[9] & LINK_SHOT_F_MIC_BACKUP) == 0u &&
          (rsp[9] & LINK_SHOT_F_FALLBACK) == 0u && (rsp[9] & LINK_SHOT_F_SPEED_VALID) == 0u);
    CHECK(u16_le(&rsp[14]) == DQ_MIC_ONLY && rsp[46] == 13u);
    CHECK(link_proto_handle(LINK_SHOT_MIC, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_MIC_BYTES);
    CHECK((rsp[5] & LINK_MIC_F_ONLY) != 0u && (rsp[5] & LINK_MIC_F_BACKUP) == 0u && rsp[6] == SHOT_MIC_PAT_CUSTOM);
    CHECK(link_proto_handle(LINK_SHOT_EXT, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_EXT_BYTES);
    CHECK(rsp[22] == SHOT_MIC_ONLY && rsp[23] == SHOT_TRIG_SRC_MIC_ONLY && rsp[24] == SHOT_MIC_DEC_MIC_ONLY_TRIGGERED);
    CHECK(rsp[25] == DETECT_SAT_HIST_NOT_APPLICABLE && u16_le(&rsp[26]) == DETECT_SAT_COUNT_UNKNOWN);
    CHECK(rsp[28] == SHOT_PROF_REQ_MIC_CUSTOM && rsp[29] == SHOT_PROF_EXEC_CUSTOM && rsp[30] == SHOT_FB_NONE);
    CHECK(u16_le(&rsp[34]) == 250u && u16_le(&rsp[36]) == 0u && u16_le(&rsp[38]) == 0u);
    CHECK(u16_le(&rsp[62]) == 0x0FFFu && u16_le(&rsp[64]) == 0x1000u && rsp[66] == 13u && rsp[67] == 12u && rsp[68] == 1u);

    // 5. Supervised DRY_ONCE beam-off MIC_ONLY with bit-15 poisoned ch7 sample skipped cleanly!
    for (int i = 0; i < 20; i++) { sim_advance_us(10000u); pitrac_service(); }
    memset(req, 0, sizeof req);
    req[0] = LINK_SUP_OP_BEGIN; req[1] = 1u; req[2] = SHOT_SUP_KIND_DRY_ONCE;
    req[3] = (uint8_t)SHOT_MIC_ONLY; req[4] = (uint8_t)SHOT_MIC_PAT_CUSTOM;
    put32_le(&req[6], 0x5A17C001u); put32_le(&req[10], 8000u); put32_le(&req[14], 0u);
    put32_le(&req[18], 15000u); put32_le(&req[22], 30000u);
    CHECK(link_proto_handle(LINK_SUP_CTL, req, LINK_SUP_BEGIN_REQ_BYTES, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    const uint32_t sup_dry = u32_le(&rsp[7]);
    const uint32_t nonce_dry = u32_le(&rsp[55]);
    creq[0] = LINK_SUP_OP_CONFIRM; creq[1] = 1u; creq[2] = (uint8_t)SHOT_MIC_ONLY; creq[3] = 0u;
    put32_le(&creq[4], 0x5A17C001u); put32_le(&creq[8], sup_dry); put32_le(&creq[12], nonce_dry);
    put16_le(&creq[16], 0u); creq[18] = 0xFFu; creq[19] = (uint8_t)SHOT_MIC_PAT_CUSTOM;
    CHECK(link_proto_handle(LINK_SUP_CTL, creq, sizeof creq, rsp, sizeof rsp) == LINK_SUP_CTL_RSP_BYTES && rsp[0] == SHOT_SUP_OK);
    // Tracker mode: a clipped warmup transient must not become the measured
    // peak or the clip flag of the subsequent 800-code shot.
    g_v174_mic_t0_us = g_ring_sim_us + 3000u;
    g_v174_mic_amp = 2100u;
    g_armed_ch7_fn = synth_v174_mic_ch7;
    for (int i = 0; i < 40 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(1000u); pitrac_service(); CHECK(!beam_enabled());
    }
    CHECK(shot_state() == SHOT_ARMED && !beam_enabled() && !strobe_live_armed());
    // Inject a single bit-15 poisoned ch7 sample (40 us before a loud 800-code hit):
    // bit-15 poison is skipped non-fatally and loud hit STILL triggers DRY T1-A!
    g_v174_mic_t0_us = g_ring_sim_us + 96u;
    g_v174_mic_amp   = 800u;
    g_v174_mic_poison_one = true;
    g_armed_ch7_fn   = synth_v174_mic_ch7;
    for (int i = 0; i < 12 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(104u); pitrac_service(); CHECK(!beam_enabled());
    }
    g_armed_ch7_fn = NULL;
    g_v174_mic_poison_one = false;
    CHECK(shot_state() == SHOT_CAM_WAIT && !beam_enabled() && !strobe_live_armed());
    // Complete DRY handshake
    {
        const cam_run_t *cr = camera_last();
        CHECK(cr && cr->state == CAM_RUN_WAITING);
        cam_rx_push(cr->plan.d);
        sim_advance_us(200u); pitrac_service();
        g_irq[0][0] = true; pitrac_service();
        sim_advance_us(40000u); cam_rx_push(CAM_WORD_END);
        for (int i = 0; i < 10 && shot_state() != SHOT_IDLE; i++) { sim_advance_us(200u); pitrac_service(); }
    }
    CHECK(shot_state() == SHOT_IDLE && !beam_enabled() && !strobe_live_armed());
    CHECK(shot_last_ref()->end == SHOT_END_FIRED && !shot_last_ref()->strobe.live &&
          shot_last_ref()->mic_only_triggered && shot_last_ref()->profile.count == 13u &&
          shot_last_ref()->profile.t_rise_us[12] == 34860u);
    CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
    CHECK(u16_le(&rsp[39]) >= 780u && u16_le(&rsp[39]) <= 820u);
    CHECK((rsp[45] & DETECT_MIC_STALTA_F_CLIPPED) == 0u);
    CHECK(link_proto_handle(LINK_SUP_STATUS, NULL, 0u, rsp, sizeof rsp) == LINK_SUP_STATUS_BYTES);
    CHECK(rsp[14] == SHOT_SUP_TERMINAL && rsp[17] == SHOT_SUP_TERM_SHOT_COMPLETED &&
          (rsp[18] & SHOT_SUP_AF_SAFE_OFF_PROVEN) != 0u);

    // 6. Idle tap in SHOT_IDLE is NOT shot consent, and mode switch back to OPTICAL works cleanly!
    const uint32_t seq_before = shot_last_ref()->seq;
    for (int i = 0; i < 20; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_idle_mic_code = 2600u;
    sim_advance_us(1000u); pitrac_service();
    g_idle_mic_code = 2048u;
    sim_advance_us(1000u); pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && shot_last_ref()->seq == seq_before && !strobe_live_armed());

    // Repeated mode switch: MIC_ONLY -> OPTICAL_ONLY DRY -> arm/disarm cleanly!
    CHECK(g_beam_enable_requests == beam_on_before); // includes events between service polls
    rt.mic_mode = SHOT_MIC_OFF; rt.mic_diag = false;
    shot_set_runtime_cfg(&rt);
    g_beam_on = true;
    CHECK(shot_arm(true) && shot_state() == SHOT_ARMED);
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);
    return true;
}

// ===========================================================================
// 1.75 FW-1: Lower STROBE_LIVE_WATCH_MAX_US 30000 -> 28000 us (28 ms) while
//            keeping all safety limits unchanged. Verify clean firing with
//            500 us TOTAL to readiness and separately 500 us switch alone
//            (720 us to readiness), with default cam_margin_us = 1000 us:
//            (0) worst-case boundary straddling (100 us at 27,999 us ->
//                freeze_rel_us = 28,303 us -> max_cam = 1,697 us at 500 us total),
//            (1) SHORT [64, 72, 108, 68] mm (5x20 us, path=38 mm) at 7.0 & 8.15 m/s,
//            (2) MIC_ONLY T1-A custom profile (12 watched + 1 tail, 6,864 us slack),
//            (3) UPSTREAM_PUTTER (2 watched + 4 tail, 7,004 us slack).
// ===========================================================================
static bool check_switch_and_cam_budget(uint32_t switch_us, uint32_t freeze_us) {
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(shot_proto()->cam_margin_us == 1000u && g_burst_switch_delay_us == 0u);
    const uint64_t t_loss = s_ch1_loss_deadline_us - STROBE_LIVE_BURST_HARD_STOP_US;
    CHECK(s_ring_t0_us == t_loss + switch_us);
    // 200 us to fill, then one 20 us service tick for the enable snapshot.
    CHECK(camera_last()->t_start_us == t_loss + switch_us + 220u);
    const uint32_t max_cam = 31500u - switch_us - 220u - freeze_us - 1000u;
    const cam_plan_t *plan = &camera_last()->plan;
    const uint32_t want = cam_us_to_cycles(max_cam, plan->sys_hz);
    const uint32_t got = cam_timeout_release_cycles(plan);
    CHECK((got >= want ? got - want : want - got) <= CAM_PIO_LOOP_CYCLES / 2u);
    return true;
}

static bool v175_fw1_live_cases(uint32_t switch_us) {
    // 0. Worst-case boundary straddling: 100 us pulse rising at 27,999 us + tail at 35 ms.
    //    freeze_rel_us = 27,999 + 4 + 100 + 200 = 28,303 us.
    //    With 500 us switch+baseline overhead and default cam_margin_us = 1000 us,
    //    max_cam = 31,500 - 500 - 28,303 - 1,000 = 1,697 us >> CAM_TIMEOUT_MIN_US!
    {
        strobe_profile_t edge_prof;
        memset(&edge_prof, 0, sizeof edge_prof);
        edge_prof.count = 3u;
        edge_prof.width_us[0] = 10u;  edge_prof.gap_us[0] = 27989u;
        edge_prof.width_us[1] = 100u; edge_prof.gap_us[1] = 6901u;
        edge_prof.width_us[2] = 20u;  edge_prof.gap_us[2] = 0u;
        strobe_profile_finalize(&edge_prof);
        CHECK(edge_prof.t_rise_us[1] == 27999u && edge_prof.t_rise_us[2] == 35000u);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(edge_prof.t_rise_us, edge_prof.width_us, edge_prof.gap_us,
                                     edge_prof.count, strobe_profile_duration_us(&edge_prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 2u && wp.freeze_rel_us == 28303u);
        CHECK(wp.next_unwatched_rise_us == 35004u);
        CHECK((uint32_t)STROBE_LIVE_BURST_HARD_STOP_US - 500u - wp.freeze_rel_us -
              (uint32_t)SHOT_LIVE_CAM_BUDGET_MARGIN_US == 1697u);

        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_proto()->cam_margin_us == 1000u);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_CUSTOM;
        cfg.custom         = edge_prof;
        cfg.cam_timeout_us = 4000u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        g_burst_switch_delay_us = switch_us;
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(check_switch_and_cam_budget(switch_us, wp.freeze_rel_us));
        CHECK(complete_live_profile_from_cam_wait(&edge_prof, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && r->pulses_fired == 3u);
        CHECK(r->strobe.ring_ready_us == switch_us + 220u);
        CHECK(r->cam_req.timeout_us == (switch_us == 280u ? 1697u : 1477u));
        CHECK(r->pulse_peak_ma[1] >= 8500u && r->pulse_peak_ma[2] == LINK_SHOT_PEAK_UNWATCHED);
    }

    // 1. Batch 3 SHORT [64, 72, 108, 68] mm (5x20 us, path=38.0 mm) at 7.0 and 8.15 m/s
    //    with ~500 us ARMED->BURST latency + default cam_margin_us = 1000 us:
    //    MUST fire cleanly (never SHOT_END_REFUSED / STROBE_REFUSE_ADC)!
    static const uint32_t k_wide_gaps_um[4] = { 64000u, 72000u, 108000u, 68000u };
    const float short_speeds[2] = { 7.0f, 8.15f };
    for (size_t si = 0u; si < 2u; si++) {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_proto()->cam_margin_us == 1000u);
        CHECK(strobe_nonuniform_gaps_set(k_wide_gaps_um, 4u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_SHORT;
        cfg.cam_timeout_us = 4000u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_burst_switch_delay_us = switch_us;
        inject_ball_pass(short_speeds[si]);
        pitrac_service();
        CHECK(check_switch_and_cam_budget(switch_us, 28000u));

        // Generate the synthetic current waveform at the injected speed.
        strobe_pattern_cfg_t pcfg;
        strobe_pattern_result_t pres;
        shot_fill_pattern_cfg(&pcfg, STROBE_PAT_SHORT);
        CHECK(strobe_build_pattern(&pcfg, short_speeds[si], &pres) == STROBE_PLAN_OK);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(pres.profile.t_rise_us, pres.profile.width_us,
                                     pres.profile.gap_us, pres.profile.count,
                                     strobe_profile_duration_us(&pres.profile),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 3u && wp.freeze_rel_us == 28000u);

        CHECK(complete_live_profile_from_cam_wait(&pres.profile, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && !r->used_fallback);
        CHECK(r->strobe.ring_ready_us == switch_us + 220u);
        CHECK(r->pulses_fired == 5u && r->profile.count == 5u);
        CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - short_speeds[si]) < 0.01f);
        CHECK(strobe_build_pattern(&pcfg, r->refined.speed_mps, &pres) == STROBE_PLAN_OK);
        for (uint32_t i = 0u; i < 5u; ++i) {
            CHECK(r->profile.t_rise_us[i] == pres.profile.t_rise_us[i] && r->profile.width_us[i] == 20u);
        }
        if (si == 1u) CHECK(r->profile.t_rise_us[3] == 33996u); // exact 6 ms slack (v1.76)
        CHECK(r->profile_executed == SHOT_PROF_EXEC_SHORT && r->fallback_reason == SHOT_FB_NONE);
        CHECK(r->watched_pulse_mask == 0x0007u && r->unwatched_pulse_mask == 0x0018u);
        CHECK(r->pulse_peak_ma[0] >= 8500u && r->pulse_peak_ma[2] >= 8500u &&
              r->pulse_peak_ma[3] == LINK_SHOT_PEAK_UNWATCHED &&
              r->pulse_peak_ma[4] == LINK_SHOT_PEAK_UNWATCHED);
        strobe_nonuniform_gaps_reset();
    }

    // 2. MIC_ONLY T1-A custom profile (12 watched + 1 tail, 6,864 us slack) with
    //    ~500 us ARMED->BURST switch latency + default cam_margin_us = 1000 us!
    {
        reset_all(true);
        strobe_profile_t t1a;
        build_t1a_profile(&t1a);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(t1a.t_rise_us, t1a.width_us, t1a.gap_us, t1a.count,
                                     strobe_profile_duration_us(&t1a),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 12u && wp.freeze_rel_us == 28000u);
        CHECK(wp.next_unwatched_rise_us == 34864u &&
              wp.next_unwatched_rise_us - wp.freeze_rel_us == 6864u);

        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_set_custom_profile(&t1a) == STROBE_BURST_OK);
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_ONLY;
        rt.mic_backup_pat = SHOT_MIC_PAT_CUSTOM;
        shot_set_runtime_cfg(&rt);
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
        for (int i = 0; i < 150 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(1000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED && !beam_enabled());

        g_burst_switch_delay_us = switch_us;
        g_v174_mic_t0_us = g_ring_sim_us + 80u;
        g_v174_mic_amp   = 1500u;
        g_v174_mic_poison_one = false;
        g_armed_ch7_fn   = synth_v174_mic_ch7;
        for (int i = 0; i < 10 && shot_state() == SHOT_ARMED; i++) {
            sim_advance_us(104u);
            pitrac_service();
        }
        g_armed_ch7_fn = NULL;
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(check_switch_and_cam_budget(switch_us, wp.freeze_rel_us));
        CHECK(complete_live_profile_from_cam_wait(&t1a, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && r->mic_only_triggered);
        CHECK(r->strobe.ring_ready_us == switch_us + 220u);
        CHECK(r->pulses_fired == 13u && r->watched_pulse_mask == 0x0FFFu &&
              r->unwatched_pulse_mask == 0x1000u);
        CHECK(r->pulse_peak_ma[11] >= 8500u && r->pulse_peak_ma[12] == LINK_SHOT_PEAK_UNWATCHED);
    }

    // 3. UPSTREAM_PUTTER (2 watched + 4 tail, 7,004 us slack) with ~500 us
    //    ARMED->BURST switch latency + default cam_margin_us = 1000 us!
    {
        reset_all(true);
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_PUTTER_WIDTH_US, &putter)
              == STROBE_BURST_OK);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(putter.t_rise_us, putter.width_us, putter.gap_us,
                                     putter.count, strobe_profile_duration_us(&putter),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 2u && wp.freeze_rel_us == 28000u);
        CHECK(wp.next_unwatched_rise_us == 35004u &&
              wp.next_unwatched_rise_us - wp.freeze_rel_us == 7004u);

        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("upstream_kind"), STROBE_UPSTREAM_PUTTER) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_UPSTREAM;
        cfg.cam_timeout_us = 4000u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_burst_switch_delay_us = switch_us;
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(check_switch_and_cam_budget(switch_us, wp.freeze_rel_us));
        CHECK(complete_live_profile_from_cam_wait(&putter, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && r->pulses_fired == 6u);
        CHECK(r->strobe.ring_ready_us == switch_us + 220u);
        CHECK(r->watched_pulse_mask == 0x0003u && r->unwatched_pulse_mask == 0x003Cu);
        CHECK(r->pulse_peak_ma[0] >= 8500u && r->pulse_peak_ma[1] >= 8500u &&
              r->pulse_peak_ma[2] == LINK_SHOT_PEAK_UNWATCHED &&
              r->pulse_peak_ma[5] == LINK_SHOT_PEAK_UNWATCHED);
    }
    return true;
}

static bool v175_fw1_watch_28ms_500us_switch_latency_live_e2e(void) {
    g_legacy_1frame = true;
    CHECK(v175_fw1_live_cases(280u)); // 500 us total to readiness
    CHECK(v175_fw1_live_cases(500u)); // 500 us for switch alone, 720 us total
    return true;
}

// ===========================================================================
// 1.75 FW-2 (updated 1.81): Slow-chip & slow-putt fallback routing in STROBE_PAT_SHORT
//            (while preserving Review 06 saturation, strict CUSTOM, and LUT):
//   1. SHORT + KNOWN_CLEAN + DQ_NO_CROSSING + cmp_transit_us = 7500 (v_cmp ~= 5.07 m/s >= putter_vmax) ->
//      SHORT @ 10.0 m/s (wide gaps: 4 watched + 1 tail, 6.0 ms slack;
//      default gaps: all 5 pulses < 28 ms), used_fallback=true,
//      profile_executed=SHORT, fallback_reason=SPEED_INVALID.
//   2. SHORT + KNOWN_CLEAN + DQ_NO_CROSSING + cmp_transit_us = 317 (fast whiff) ->
//      UPSTREAM_DRIVER (used_fallback=true, fallback_reason=SPEED_INVALID).
//   3. SHORT + OBSERVED_CLIPPED or UNKNOWN + cmp_transit_us = 13079 ->
//      conservative UPSTREAM_DRIVER (Review 06 preserved).
//   4. SHORT + KNOWN_CLEAN + DQ_WINDOW_CLIP + slow putt ->
//      UPSTREAM_PUTTER (fallback_reason=WINDOW_CLIP_PUTTER).
// ===========================================================================
static uint64_t g_v175_bimodal_t0_us  = 0u;
static uint32_t g_v175_bimodal_dur_us = 0u;
static uint32_t g_v175_bimodal_amp    = 1200u;
static bool     g_v175_bimodal_poison = false;

// Synthesizes a bimodal ball + trailing wedge clubhead optical pass on ch5:
// stays continuously above thr_low across [t0, t0 + dur) so the software Schmitt
// measures cmp_transit_us ~= dur, while two distinct equal peaks separated by a
// valley below 50% peak trigger DQ_NO_CROSSING in detect_shot_refine().
static uint16_t synth_v175_bimodal_ch5(uint64_t t_us) {
    if (t_us < g_v175_bimodal_t0_us || t_us >= g_v175_bimodal_t0_us + (uint64_t)g_v175_bimodal_dur_us) {
        return g_idle_ch5_code;
    }
    const uint64_t rel = t_us - g_v175_bimodal_t0_us;
    const uint64_t dur = (uint64_t)g_v175_bimodal_dur_us;
    if (g_v175_bimodal_poison && rel >= dur / 2u && rel < dur / 2u + 16u) {
        return (uint16_t)((g_idle_ch5_code + 250u) | 0x8000u); // ADC conv_err -> SAT_HIST_UNKNOWN
    }
    const double u  = (double)rel / (double)dur;
    const double d1 = (u - 0.20) / 0.08;
    const double d2 = (u - 0.80) / 0.08;
    const double bump = (double)g_v175_bimodal_amp * (exp(-0.5 * d1 * d1) + exp(-0.5 * d2 * d2));
    double v = (double)g_idle_ch5_code + 220.0 + bump;
    if (v > 4095.0) v = 4095.0;
    return (uint16_t)llround(v);
}

static void inject_bimodal_pass(uint32_t dur_us, uint32_t amp, bool poison) {
    uint16_t (*saved_fn)(uint64_t) = g_armed_ch5_fn;
    g_v175_bimodal_dur_us = dur_us;
    g_v175_bimodal_amp    = amp;
    g_v175_bimodal_poison = poison;
    g_v175_bimodal_t0_us  = g_ring_sim_us + 240u;
    g_armed_ch5_fn        = synth_v175_bimodal_ch5;

    const uint64_t end_us = g_v175_bimodal_t0_us + (uint64_t)dur_us + 400u;
    while (g_now_us < end_us && shot_state() == SHOT_ARMED) {
        sim_advance_us(160u);
        pitrac_service();
    }
    g_armed_ch5_fn = saved_fn;
}

static bool v175_fw2_short_slow_chip_and_slow_putt_fallback(void) {
    g_legacy_1frame = true;
    static const uint32_t k_wide_gaps_um[4] = { 64000u, 72000u, 108000u, 68000u };
    strobe_profile_t drv;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &drv) == STROBE_BURST_OK);

    // 1a. SHORT (wide gaps [64, 72, 108, 68] mm, 5x20 us) + KNOWN_CLEAN +
    //     DQ_NO_CROSSING + cmp_transit_us ~= 7500 us (v_cmp ~= 5.07 m/s >= putter_vmax) -> SHORT @ 10.0 m/s!
    {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(strobe_nonuniform_gaps_set(k_wide_gaps_um, 4u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(7500u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        shot_fill_pattern_cfg(&pcfg, STROBE_PAT_SHORT);
        CHECK(strobe_build_pattern(&pcfg, 10.0f, &pres) == STROBE_PLAN_OK);
        // v1.76: STROBE_LIVE_TAIL_MIN_SLACK_US = 6000 us -> nominal 31,200 us shifted to 33,996 us
        CHECK(pres.profile.count == 5u &&
              pres.profile.t_rise_us[0] == 0u && pres.profile.t_rise_us[1] == 6400u &&
              pres.profile.t_rise_us[2] == 13600u && pres.profile.t_rise_us[3] == 24400u &&
              pres.profile.t_rise_us[4] == 33996u);

        CHECK(complete_live_profile_from_cam_wait(&pres.profile, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(!r->refined.speed_valid && (r->refined.quality & DQ_NO_CROSSING) != 0u &&
              (r->refined.quality & (DQ_WINDOW_CLIP | DQ_SATURATED | DQ_NO_ADC | DQ_RING_LAPPED)) == 0u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN && r->refined.adc_sat_samples == 0u);
        CHECK(r->det_ev.cmp_transit_us >= 7400u && r->det_ev.cmp_transit_us <= 7600u);
        CHECK(r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK(r->profile_requested == SHOT_PROF_REQ_SHORT &&
              r->profile_executed == SHOT_PROF_EXEC_SHORT &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID);
        CHECK(r->pulses_fired == 5u && r->profile.width_us[0] == 20u &&
              r->profile.t_rise_us[4] == 33996u);
        CHECK(r->watched_pulse_mask == 0x000Fu && r->unwatched_pulse_mask == 0x0010u);
        CHECK(r->pulse_peak_ma[3] >= 8500u && r->pulse_peak_ma[4] == LINK_SHOT_PEAK_UNWATCHED);
        strobe_nonuniform_gaps_reset();
    }

    // 1b. SHORT (default gaps [54, 60, 96, 58] mm, 5x20 us) + KNOWN_CLEAN +
    //     DQ_NO_CROSSING + cmp_transit_us ~= 7500 us (v_cmp ~= 5.07 m/s >= putter_vmax) -> all 5 pulses fit < 28 ms!
    {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(7500u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        shot_fill_pattern_cfg(&pcfg, STROBE_PAT_SHORT);
        CHECK(strobe_build_pattern(&pcfg, 10.0f, &pres) == STROBE_PLAN_OK);
        CHECK(pres.profile.count == 5u && pres.profile.t_rise_us[4] == 26800u &&
              pres.profile.span_us < STROBE_LIVE_WATCH_MAX_US);
        CHECK(complete_live_profile_from_cam_wait(&pres.profile, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback);
        CHECK(r->profile_executed == SHOT_PROF_EXEC_SHORT &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID &&
              r->watched_pulse_mask == 0x001Fu && r->unwatched_pulse_mask == 0u);
    }

    // 2. SHORT + KNOWN_CLEAN + DQ_NO_CROSSING + cmp_transit_us ~= 317 us (fast whiff) ->
    //    MUST still take STROBE_UPSTREAM_DRIVER!
    {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(strobe_nonuniform_gaps_set(k_wide_gaps_um, 4u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(317u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(complete_live_profile_from_cam_wait(&drv, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(!r->refined.speed_valid && (r->refined.quality & DQ_NO_CROSSING) != 0u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);
        CHECK(r->det_ev.cmp_transit_us >= 280u && r->det_ev.cmp_transit_us < 5000u);
        CHECK(r->used_fallback && r->pulses_fired == 8u && r->profile.t_rise_us[1] == 700u);
        CHECK(r->profile_requested == SHOT_PROF_REQ_SHORT &&
              r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID);
        strobe_nonuniform_gaps_reset();
    }

    // 3a. SHORT + OBSERVED_CLIPPED + cmp_transit_us ~= 13079 us ->
    //     MUST still take conservative STROBE_UPSTREAM_DRIVER (Review 06 preserved)!
    {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(strobe_nonuniform_gaps_set(k_wide_gaps_um, 4u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(13079u, 4500u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(complete_live_profile_from_cam_wait(&drv, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED &&
              (r->refined.quality & DQ_SATURATED) != 0u);
        CHECK(r->det_ev.cmp_transit_us >= 13000u);
        CHECK(r->used_fallback && r->interval_rejected && r->pulses_fired == 8u &&
              r->profile.t_rise_us[1] == 700u);
        CHECK(r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              r->fallback_reason == SHOT_FB_SATURATED_CLIP);
        strobe_nonuniform_gaps_reset();
    }

    // 3b. SHORT + DETECT_SAT_HIST_UNKNOWN + cmp_transit_us ~= 13079 us ->
    //     MUST still take conservative STROBE_UPSTREAM_DRIVER (Review 06 preserved)!
    {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(strobe_nonuniform_gaps_set(k_wide_gaps_um, 4u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_slow_copy_reads = 3u;
        g_slow_copy_advance_us = 2600u; // > 2048 us ring margin -> DQ_RING_LAPPED -> SAT_HIST_UNKNOWN
        inject_bimodal_pass(13079u, 1200u, false);
        pitrac_service();
        CHECK(g_slow_copy_reads == 0u);
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(complete_live_profile_from_cam_wait(&drv, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK((r->refined.quality & DQ_RING_LAPPED) != 0u &&
              r->refined.sat_history == DETECT_SAT_HIST_UNKNOWN);
        CHECK(r->det_ev.cmp_transit_us >= 13000u);
        CHECK(r->used_fallback && r->interval_rejected && r->pulses_fired == 8u &&
              r->profile.t_rise_us[1] == 700u);
        CHECK(r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              r->fallback_reason == SHOT_FB_SAT_HISTORY_UNKNOWN);
        strobe_nonuniform_gaps_reset();
    }

    // 4. SHORT + KNOWN_CLEAN + DQ_WINDOW_CLIP + slow putt (1.2 m/s, > 30.72 ms ring) ->
    //    routes to STROBE_UPSTREAM_PUTTER (SHOT_FB_WINDOW_CLIP_PUTTER)!
    {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(strobe_nonuniform_gaps_set(k_wide_gaps_um, 4u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_us(200u);
        pitrac_service();

        inject_ball_pass_ex(1.2f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_PUTTER_WIDTH_US, &putter)
              == STROBE_BURST_OK);
        CHECK(complete_live_profile_from_cam_wait(&putter, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK((r->refined.quality & DQ_WINDOW_CLIP) != 0u &&
              (r->refined.quality & DQ_SATURATED) == 0u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN &&
              r->refined.adc_sat_samples == 0u);
        CHECK(r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK(r->pulses_fired == 6u && r->profile.t_rise_us[5] == 145000u);
        CHECK(r->profile_requested == SHOT_PROF_REQ_SHORT &&
              r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_PUTTER &&
              r->fallback_reason == SHOT_FB_WINDOW_CLIP_PUTTER);
        strobe_nonuniform_gaps_reset();
    }
    return true;
}

// ===========================================================================
// 1.76 Silicon-Realistic Phase B Verification:
//   Runs REAL shot.c + strobe.c + adc_engine.c + camera.c + power_fsm.c under
//   an injected 3,500 us copy+analyse budget AND 45/150 us tail superloop
//   cadence, then feeds the EXACT production-encoded
//   Phase B word stream (direct TX + DMA) into real pio_sim executing assembled
//   strobe_tail.pio (19 insns at PIO0 0..18, clkdiv = 150). Exact times
//   below are SM-model times (zero register latency, pull on tick 0), NOT
//   silicon edge measurements. Test nonzero TX latency separately below.
//     1. SHORT @ 10.0 m/s (wide_halfball, cmp_us=7,500 chip-speed, q=DQ_NO_CROSSING) ->
//        Pulse 4 fires at EXACT t_fire + 34,000 us (+/- 0 us), 20 us width,
//        SHOT_END_FIRED, tail_cut=0.
//     2. MIC_ONLY T1-A (12+1, 13x10 us) under 150 us worst-case superloop ->
//        Pulse 13 fires at EXACT t_fire + 34,864 us (+/- 0 us), 10 us width,
//        SHOT_END_FIRED, tail_cut=0 (Board 5 q10:g11 fix).
//     3. UPSTREAM_PUTTER (2+4, 10 words = 8 direct + 2 DMA) -> ALL 4 Phase B
//        pulses fire at EXACT t_fire + {35004, 65004, 95004, 145004} us,
//        20 us widths, SHOT_END_FIRED, tail_cut=0.
//     4a. CAM_WORD_END / PIO1_IRQ_0 mid-pre_wait -> SM0 cut immediately,
//         SHOT_END_ABORTED, STROBE_RUN_GATE_CUT, tail_cut=6 (IRQ_END).
//     4b. Deferred-ISR GPIO10 drop mid-pre_wait -> real pio_sim emits 0 rising
//         edges and lands at CUT_OFFSET (18); foreground reports tail_cut=7
//         (HW_VETO); subsequent strobe_live_arm() clears tail_cut back to 0.
// ===========================================================================
static bool v176_verify_phase_b_pio_sim(const uint32_t *words, size_t n_words,
                                        uint64_t t_enable_us,
                                        const uint64_t *exp_rises_abs,
                                        const uint32_t *exp_widths_us,
                                        size_t n_exp,
                                        uint32_t drop_gpio10_after_us,
                                        uint64_t *stop_us) {
    CHECK(n_words >= 4u && n_words <= 34u);
    const unsigned tail_off = 19u - (unsigned)count_of(strobe_tail_program_instructions);
    CHECK(tail_off == 0u);

    bool tirq[8] = { false };
    live_tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
    pio_sim_t tsm;
    pio_sim_init(&tsm, tirq);
    pio_sim_load(&tsm, strobe_tail_program_instructions,
                 (unsigned)count_of(strobe_tail_program_instructions), tail_off);
    tsm.set_base = PIN_STROBE_PULSE; tsm.set_count = 1u;
    tsm.sideset_base = PIN_STROBE_PULSE; tsm.sideset_count = 1u; tsm.sideset_opt = true;
    tsm.in_base = g_strobe_jmp_pin; tsm.in_count = 1u;
    tsm.out_base = g_strobe_out_pin; tsm.out_count = 1u;
    tsm.jmp_pin = g_strobe_jmp_pin;
    tsm.input_sync_bypass = 1u << g_strobe_jmp_pin;
    tsm.out_shift_right = false;
    tsm.clkdiv = 150u;
    tsm.pins = live_tail_pins_cb; tsm.pins_ctx = &pctx;
    pio_sim_set_pc(&tsm, tail_off);
    tsm.enabled = true;

    size_t next_w = 0u;
    while (next_w < n_words && tsm.tx.count < 4u) CHECK(pio_sim_tx_push(&tsm, words[next_w++]));

    const uint64_t max_cyc = (drop_gpio10_after_us > 0u)
                           ? ((uint64_t)words[0] + 64u) * 150u
                           : 160000u * 150u;
    const uint64_t drop_cyc = (uint64_t)drop_gpio10_after_us * 150u;
    uint32_t prev = 0u;
    uint64_t rise_cyc[16];
    uint64_t fall_cyc[16];
    size_t n_rises = 0u, n_falls = 0u;

    for (uint64_t cyc = 0u; cyc < max_cyc; cyc++) {
        if (drop_gpio10_after_us > 0u && cyc == drop_cyc) pctx.level = 0u;
        while (next_w < n_words && tsm.tx.count < 4u) CHECK(pio_sim_tx_push(&tsm, words[next_w++]));
        pio_sim_step(&tsm);
        CHECK(!tsm.error);
        const uint32_t cur = (tsm.out_level >> PIN_STROBE_PULSE) & 1u;
        if (!prev && cur) {
            CHECK(n_rises < count_of(rise_cyc));
            rise_cyc[n_rises++] = cyc;
        } else if (prev && !cur) {
            CHECK(n_falls < count_of(fall_cyc));
            fall_cyc[n_falls++] = cyc;
        }
        prev = cur;
        if (tirq[0] || tsm.pc == tail_off + strobe_tail_CUT_OFFSET) {
            CHECK(cyc % 150u == 0u);
            *stop_us = t_enable_us + cyc / 150u;
            break;
        }
    }

    if (drop_gpio10_after_us > 0u) {
        CHECK(n_rises == 0u && n_falls == 0u);
        CHECK(!tirq[0] && !tirq[1]);
        CHECK(tsm.pc == tail_off + strobe_tail_CUT_OFFSET);
        return true;
    }

    CHECK(next_w == n_words && tirq[0] && tirq[1]);
    CHECK(n_rises == n_exp && n_falls == n_exp);
    for (size_t i = 0u; i < n_exp; i++) {
        CHECK(rise_cyc[i] % 150u == 0u);
        CHECK(t_enable_us + (rise_cyc[i] / 150u) == exp_rises_abs[i]);
        CHECK(fall_cyc[i] - rise_cyc[i] == (uint64_t)exp_widths_us[i] * 150u);
    }
    return true;
}

static bool v176_launch_after_work(uint64_t fire) {
    g_irq[0][0] = true;
    sim_advance_us(fire + STROBE_LIVE_WATCH_MAX_US + 150u - g_now_us);
    CHECK(s_idle_handoff_active);
    g_v161_hw_2us_ring = true;
    g_v161_last_snap_us = 0u;
    sim_advance_us(450u);
    g_phase_a_analysis_us = 3050u; // judgement + wrapper/IRQ; no synthetic supply observations
    g_pio0_clkdiv_restarts = 0u;
    g_pio0_tx_puts = 0u;
    pitrac_service();
    CHECK(g_phase_a_analysis_us == 0u && !g_sm[0][0].enabled && !g_pio0_tx_puts);
    CHECK(strobe_live_armed() && shot_state() == SHOT_FIRING);
    sim_advance_us(150u); // confirm ch1 on the next superloop pass
    pitrac_service();
    CHECK(g_sm[0][0].enabled && g_sm[0][0].pc == 0u && g_pio0_clkdiv_restarts == 1u);
    CHECK(g_pio0_tx_puts == (g_pio0_words_n < 8u ? g_pio0_words_n : 8u));
    return true;
}

// Deliver both hardware events in order, including when END beats the
// foreground poll of IRQ0. Do not extend exposure to make a late tail pass.
static bool v176_finish_at_cadence(uint64_t irq_us, bool worst_150us) {
    const cam_run_t *cr = camera_last();
    const uint32_t cycles = cam_release_after_fire_cycles(&cr->plan, cr->res.fire_cycles);
    const uint64_t end_us = cr->t_start_us + (uint32_t)cam_cycles_to_us(cycles, cr->plan.sys_hz);
    CHECK(g_now_us < irq_us && irq_us < end_us);
    bool done = false, ended = false;
    for (unsigned iter = 0; iter < 4000u && shot_state() != SHOT_IDLE; iter++) {
        const uint64_t next = g_now_us + ((worst_150us || iter % 4u == 3u) ? 150u : 45u);
        if (!done && irq_us <= next) {
            CHECK(g_sm[0][0].enabled && !g_irq[0][0]);
            if (irq_us > g_now_us) sim_advance_us(irq_us - g_now_us);
            g_irq[0][0] = true;
            done = true;
        }
        if (!ended && end_us <= next) {
            if (end_us > g_now_us) sim_advance_us(end_us - g_now_us);
            cam_rx_push(CAM_WORD_END);
            ended = true;
        }
        if (next > g_now_us) sim_advance_us(next - g_now_us);
        pitrac_service();
    }
    g_v161_hw_2us_ring = false;
    CHECK(done && ended && shot_state() == SHOT_IDLE);
    return true;
}

static bool v176_silicon_realistic_phase_b_pre_wait_and_tail_cut(void) {
    g_legacy_1frame = true;
    static const uint32_t k_wide_gaps_um[4] = { 64000u, 72000u, 108000u, 68000u };

    // 1. Wide-gap SHORT @ 10.0 m/s (chip-speed cmp_us=7500 -> v_cmp=5.07 m/s >= putter_vmax,
    //    DQ_NO_CROSSING, KNOWN_CLEAN) under 3,500 us copy+analyse + 45/150 us superloop!
    {
        reset_all(true);
        g_path_mm = 38.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(strobe_nonuniform_gaps_set(k_wide_gaps_um, 4u));
        CHECK(shot_param_set_u32(shot_param_find("short_w"), 20u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("short_count"), 5u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(7500u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        shot_fill_pattern_cfg(&pcfg, STROBE_PAT_SHORT);
        CHECK(strobe_build_pattern(&pcfg, 10.0f, &pres) == STROBE_PLAN_OK);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(pres.profile.t_rise_us, pres.profile.width_us,
                                     pres.profile.gap_us, pres.profile.count,
                                     strobe_profile_duration_us(&pres.profile),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 4u && wp.freeze_rel_us == 28000u &&
              wp.next_unwatched_rise_us == 34000u);

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        CHECK(v176_launch_after_work(t_fire));
        CHECK(g_pio0_words_n == 4u && g_pio0_words[0] > 2000u);

        // Verify EXACT Phase B waveform with real assembled strobe_tail.pio!
        const uint64_t exp_r[1] = { t_fire + 34000u };
        const uint32_t exp_w[1] = { 20u };
        uint64_t irq_us = 0u;
        CHECK(v176_verify_phase_b_pio_sim(g_pio0_words, g_pio0_words_n, g_pio0_enable_us,
                                          exp_r, exp_w, 1u, 0u, &irq_us));

        CHECK(v176_finish_at_cadence(irq_us, false));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(r->watched_pulse_mask == 0x000Fu && r->unwatched_pulse_mask == 0x0010u);
        CHECK(r->strobe.tail_cut_reason == STROBE_TAIL_CUT_NONE && strobe_tail_cut_reason() == 0u);
        strobe_nonuniform_gaps_reset();
    }

    // 2. Exact Board 5 q10:g11: MIC_ONLY T1-A (12 watched + 1 tail @ 34,860 us,
    //    6.86 ms slack) under 3,500 us copy+analyse + 150 us worst-case superloop!
    {
        reset_all(true);
        strobe_profile_t t1a;
        build_t1a_profile(&t1a);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_set_custom_profile(&t1a) == STROBE_BURST_OK);
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_ONLY;
        rt.mic_backup_pat = SHOT_MIC_PAT_CUSTOM;
        shot_set_runtime_cfg(&rt);
        CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
        for (int i = 0; i < 150 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(1000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED && !beam_enabled());

        g_v174_mic_t0_us = g_ring_sim_us + 80u;
        g_v174_mic_amp   = 1500u;
        g_v174_mic_poison_one = false;
        g_armed_ch7_fn   = synth_v174_mic_ch7;
        for (int i = 0; i < 10 && shot_state() == SHOT_ARMED; i++) {
            sim_advance_us(104u);
            pitrac_service();
        }
        g_armed_ch7_fn = NULL;
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&t1a, WAVE_HEALTHY, &t_fire));
        CHECK(v176_launch_after_work(t_fire));
        CHECK(g_pio0_words_n == 4u && g_pio0_words[0] > 3000u);

        const uint64_t exp_r[1] = { t_fire + 34864u };
        const uint32_t exp_w[1] = { 10u };
        uint64_t irq_us = 0u;
        CHECK(v176_verify_phase_b_pio_sim(g_pio0_words, g_pio0_words_n, g_pio0_enable_us,
                                          exp_r, exp_w, 1u, 0u, &irq_us));

        CHECK(v176_finish_at_cadence(irq_us, true));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && r->mic_only_triggered);
        CHECK(r->watched_pulse_mask == 0x0FFFu && r->unwatched_pulse_mask == 0x1000u);
        CHECK(r->strobe.tail_cut_reason == STROBE_TAIL_CUT_NONE);
    }

    // 3. UPSTREAM_PUTTER (2 watched + 4 tail -> 10 words = 8 direct + 2 DMA!)
    //    under 3,500 us copy+analyse + 45/150 us superloop!
    {
        reset_all(true);
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_PUTTER_WIDTH_US, &putter)
              == STROBE_BURST_OK);
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("upstream_kind"), STROBE_UPSTREAM_PUTTER) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_UPSTREAM;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        CHECK(v176_launch_after_work(t_fire));
        CHECK(g_pio0_words_n == 10u && g_pio0_words[0] > 3000u); // 8 direct + 2 DMA!

        const uint64_t exp_r[4] = {
            t_fire + 35004u, t_fire + 65004u, t_fire + 95004u, t_fire + 145004u
        };
        const uint32_t exp_w[4] = {
            putter.width_us[2], putter.width_us[3], putter.width_us[4], putter.width_us[5]
        };
        uint64_t irq_us = 0u;
        CHECK(v176_verify_phase_b_pio_sim(g_pio0_words, g_pio0_words_n, g_pio0_enable_us,
                                          exp_r, exp_w, 4u, 0u, &irq_us));

        CHECK(v176_finish_at_cadence(irq_us, false));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(r->strobe.irq_seen && r->strobe.words == 5u + 10u);
        CHECK(r->watched_pulse_mask == 0x0003u && r->unwatched_pulse_mask == 0x003Cu);
        CHECK(r->strobe.tail_cut_reason == STROBE_TAIL_CUT_NONE);
    }

    // 4a & 4b. Mid-pre_wait hardware interlocks (PIO1_IRQ_0 END -> tail_cut=6;
    //          deferred-ISR GPIO10 drop -> 0 rises in pio_sim + tail_cut=7 HW_VETO;
    //          subsequent strobe_live_arm() clears tail_cut back to 0).
    for (int mode = 0; mode < 2; mode++) {
        reset_all(true);
        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_PUTTER_WIDTH_US, &putter)
              == STROBE_BURST_OK);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass(20.0f);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, &t_fire));
        g_irq[0][0] = true;
        sim_advance_us(28150u);
        sim_advance_us(2000u);
        pitrac_service(); // launches Phase B early into pre_wait with D > 4,500 us!
        CHECK(g_sm[0][0].enabled && g_sm[0][0].pc == 0u && g_pio0_words[0] > 4500u);

        if (mode == 0) {
            // (4a) PIO1_IRQ_0 fires 1,000 us into pre_wait -> immediate cut, tail_cut=6!
            sim_advance_us(1000u);
            cam_rx_push(CAM_WORD_END);
            CHECK(!g_sm[0][0].enabled); // cut by ISR before foreground even runs!
            pitrac_service();
            pitrac_service();
            const shot_result_t *r = shot_last_ref();
            CHECK(r && r->end == SHOT_END_ABORTED && r->strobe.outcome == STROBE_RUN_GATE_CUT);
            CHECK(r->unwatched_pulse_mask == 0u);
            CHECK(r->strobe.tail_cut_reason == STROBE_TAIL_CUT_IRQ_END &&
                  strobe_tail_cut_reason() == STROBE_TAIL_CUT_IRQ_END);
            strobe_info_t ss; strobe_info(&ss);
            CHECK(ss.live_exit == STROBE_LIVE_EXIT_RUN);
        } else {
            // (4b) Deferred-ISR GPIO10 drop 1,000 us into pre_wait -> real pio_sim
            //      emits 0 rising edges and parks at CUT_OFFSET (18); foreground
            //      observes PC == CUT_OFFSET and reports tail_cut=7 (HW_VETO)!
            uint64_t cut_us = 0u;
            CHECK(v176_verify_phase_b_pio_sim(g_pio0_words, g_pio0_words_n, g_pio0_enable_us,
                                              NULL, NULL, 0u, 1000u, &cut_us));
            g_defer_pio1_irq0 = true;
            CHECK(cut_us > g_pio0_enable_us + 4500u);
            sim_advance_serviced_until(cut_us);
            g_sm[0][0].pc = strobe_tail_CUT_OFFSET;
            pitrac_service();
            pitrac_service();
            g_defer_pio1_irq0 = false;
            const shot_result_t *r = shot_last_ref();
            CHECK(r && r->end == SHOT_END_ABORTED && r->strobe.outcome == STROBE_RUN_GATE_CUT);
            CHECK(r->unwatched_pulse_mask == 0u);
            CHECK(r->strobe.tail_cut_reason == STROBE_TAIL_CUT_HW_VETO &&
                  strobe_tail_cut_reason() == STROBE_TAIL_CUT_HW_VETO);
            // Re-arming live mode clears the sticky tail_cut_reason back to 0!
            sim_advance_us(5000000u);
            CHECK(strobe_live_arm() == STROBE_OK);
            CHECK(strobe_tail_cut_reason() == STROBE_TAIL_CUT_NONE);
        }
    }
    return true;
}

// Stop before the first foreground observation of the frozen Phase A. Use the
// putter to exercise both the joined FIFO and the two-word DMA remainder.
static bool v176_prepare_tail(uint64_t *fire, bool fail_retarget) {
    reset_all(true);
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, 20u, &putter) == STROBE_BURST_OK);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_CUSTOM; cfg.custom = putter;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    inject_ball_pass(20.0f);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    g_fail_alarm_alloc = fail_retarget;
    CHECK(trigger_cam_ready_and_open_gate(&putter, WAVE_HEALTHY, fire));
    g_fail_alarm_alloc = false;
    g_irq[0][0] = true;
    sim_advance_us((*fire + (fail_retarget ? 31700u : 28500u)) - g_now_us);
    CHECK(s_idle_handoff_active);
    g_pio0_tx_puts = 0u;
    g_pio0_enable_us = 0u;
    return true;
}

static bool v176_tail_feed_deadline(void) {
    // After sampling now_launch, DMA setup can cross the deadline even
    // with D=0. With D>0, test the projected rise, not just enable time.
    static const struct { uint32_t start, feed; bool late; } cases[] = {
        {35026u, 3u, true}, {32000u, 31u, true}, {35028u, 0u, true},
        {35004u, 1u, false}, {35024u, 1u, false}
    };
    for (size_t i = 0u; i < count_of(cases); i++) {
        uint64_t fire;
        CHECK(v176_prepare_tail(&fire, false));
        g_auto_tick_4ch_ring = false;
        while (g_now_us < fire + cases[i].start) {
            const uint64_t left = fire + cases[i].start - g_now_us;
            sim_advance_us(left > 1800u ? 1800u : left);
            CHECK(adc_ring_supply_healthy());
        }
        g_pio0_feed_delay_us = cases[i].feed;
        strobe_result_t sr;
        const strobe_gated_t st = strobe_gated_poll(&sr);
        g_auto_tick_4ch_ring = true;
        CHECK(g_now_us >= fire + cases[i].start + cases[i].feed);
        if (cases[i].late) {
            CHECK(st == STROBE_GATED_FINISHED && g_pio0_enable_us == 0u);
            CHECK(sr.outcome == STROBE_RUN_GATE_CUT && sr.pin_low_after && !sr.irq_seen);
            CHECK(sr.tail_cut_reason == STROBE_TAIL_CUT_LATE &&
                  strobe_tail_cut_reason() == STROBE_TAIL_CUT_LATE);
            CHECK(!g_sm[0][0].enabled && !g_pio1_irq0_en && !g_pio1_rx_irq_src_en);
            CHECK(!strobe_live_armed() && strobe_gate_level() == 0u);
        } else {
            CHECK(st == STROBE_GATED_RUNNING && g_sm[0][0].enabled);
            CHECK(g_pio0_tx_puts == 8u && g_pio0_words_n == 10u && g_pio0_words[0] == 0u);
            CHECK(g_pio0_enable_us + 6u <= fire + 35004u + STROBE_LIVE_TAIL_MAX_LATE_US);
            CHECK(sr.tail_cut_reason == STROBE_TAIL_CUT_NONE);
        }
    }
    return true;
}

static bool v176_tail_cancel_witness(void) {
    // Stop/cancel can take precedence over the next poll (e.g. owner lease
    // loss). Preserve the frozen reason, even if camera_safe_off clears RX.
    for (unsigned mode = 0; mode < 5u; mode++) {
        uint64_t fire;
        CHECK(v176_prepare_tail(&fire, mode == 4u));
        g_pio0_stop_pending = (mode == 0u) ? 1u : 0u;
        g_end_at_clkdiv_restart = (mode == 2u);
        strobe_result_t sr;
        if (mode == 4u) {
            CHECK(strobe_gated_poll(&sr) == STROBE_GATED_FINISHED);
            CHECK(sr.tail_cut_reason == STROBE_TAIL_CUT_RETARGET && !g_pio0_tx_puts);
        } else {
            CHECK(strobe_gated_poll(&sr) == STROBE_GATED_RUNNING);
            CHECK((g_pio0_enable_us != 0u) == (mode != 0u));
            if (mode == 0u) CHECK(!g_pio0_tx_puts && !g_sm[0][0].enabled); // TAIL_WAIT
            if (mode == 2u) CHECK(!g_sm[0][0].enabled && !g_irq_masked); // pending END ran on unmask
            if (mode == 3u) {
                sim_advance_serviced_until(fire + 35010u);
                g_sm[0][0].pc = strobe_tail_CUT_OFFSET;
            }
            camera_safe_off();
            CHECK(strobe_gated_cancel(&sr) == STROBE_GATE_OPENED);
            const uint8_t reason = mode == 2u ? STROBE_TAIL_CUT_IRQ_END :
                                   mode == 3u ? STROBE_TAIL_CUT_HW_VETO : STROBE_TAIL_CUT_CAM_DONE;
            CHECK(sr.tail_cut_reason == reason);
        }
        CHECK(sr.tail_cut_reason == strobe_tail_cut_reason());
        CHECK(sr.outcome == STROBE_RUN_GATE_CUT && sr.live_fired && !sr.irq_seen);
        CHECK(sr.pin_low_after && sr.observed_us >= STROBE_LIVE_WATCH_MAX_US);
        CHECK(!g_sm[0][0].enabled && !g_pio1_irq0_en && !g_pio1_rx_irq_src_en);
        strobe_info_t si; strobe_info(&si);
        CHECK(si.last.tail_cut_reason == sr.tail_cut_reason && si.last.pin_low_after);
    }

    // The converse ordering must not invent a cut. IRQ0 occurs before END,
    // but both hardware events land during the same foreground poll.
    uint64_t fire;
    CHECK(v176_prepare_tail(&fire, false));
    CHECK(strobe_gated_poll(NULL) == STROBE_GATED_RUNNING && g_pio0_words_n == 10u);
    const uint64_t done = g_pio0_enable_us + g_pio0_words[0] + 6u + 110000u + 20u + 8u;
    const cam_run_t *cr = camera_last();
    const uint32_t cycles = cam_release_after_fire_cycles(&cr->plan, cr->res.fire_cycles);
    const uint64_t end = cr->t_start_us + (uint32_t)cam_cycles_to_us(cycles, cr->plan.sys_hz);
    CHECK(done < end && done > fire + 145000u);
    sim_advance_serviced_until(done - 1000u);
    CHECK(g_now_us < done && g_sm[0][0].enabled);
    sim_advance_us(done - 1u - g_now_us);
    g_auto_tick_4ch_ring = false;
    g_sm[0][0].pc = 17u; // about to execute irq set 0
    g_end_after_irq0_read_us = end;
    (void)strobe_gated_poll(NULL);
    g_auto_tick_4ch_ring = true;
    CHECK(!g_end_after_irq0_read_us && !g_sm[0][0].enabled);
    for (unsigned i = 0u; i < 4u && shot_state() != SHOT_IDLE; i++) pitrac_service();
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->strobe.outcome == STROBE_RUN_OK);
    CHECK(r->strobe.irq_seen && r->unwatched_pulse_mask == 0x003cu);
    CHECK(!r->strobe.tail_cut_reason && !strobe_tail_cut_reason());
    return true;
}

static uint64_t g_v177_sub_t0_us = 0u;
static uint16_t g_v177_sub_amp   = 0u;

static uint16_t synth_v177_sub_ch7(uint64_t t_us) {
    if (g_v177_sub_amp > 0u && t_us >= g_v177_sub_t0_us && t_us < g_v177_sub_t0_us + 24u) {
        return (uint16_t)(2048u + g_v177_sub_amp);
    }
    return 2048u;
}

// 1.77 FW-2: shot_mic_diag_status().max_dev tracks subthreshold, slow-rejected,
// and accepted pulses in SHOT_MIC_BACKUP and SHOT_MIC_ONLY, is retained across
// shot completion, manual disarm, and automatic disarm (ARMED_HOLD_LOST), and is
// reset at the start of every new arm attempt (including SHOT_SETTLING entry so
// an aborted settling attempt never leaks a stale max_dev from the prior session).
static bool v177_fw2_mic_max_dev_lifecycle(void) {
    shot_mic_diag_t md;

    // 1. SHOT_MIC_BACKUP live armed session: subthreshold + slow-rejected -> manual disarm retains!
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_BACKUP;
        rt.mic_diag       = true;
        rt.mic_grace_us   = SHOT_MIC_GRACE_DRIVER_US;
        rt.mic_backup_pat = SHOT_MIC_PAT_DRIVER;
        shot_set_runtime_cfg(&rt);
    }
    g_v177_sub_amp = 0u;
    g_armed_ch7_fn = synth_v177_sub_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_diag_status(&md);
    CHECK(md.ready && md.max_dev == 0u && md.onsets == 0u && md.slow_rejected == 0u);

    // Subthreshold +75 codes (< min_dev 120): updates max_dev without triggering or slow-rejecting!
    g_v177_sub_t0_us = g_now_us + 100u;
    g_v177_sub_amp   = 75u;
    for (int i = 0; i < 4; i++) { sim_advance_us(200u); pitrac_service(); }
    shot_mic_diag_status(&md);
    CHECK(shot_state() == SHOT_ARMED && md.max_dev == 75u &&
          md.last_peak_dev == 0u && md.onsets == 0u && md.slow_rejected == 0u);

    // Slow club whoosh (~750 codes, slow-rejected): updates max_dev!
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 2u;
    g_armed_ch7_fn      = synth_v172_ch7;
    for (int i = 0; i < 32; i++) { sim_advance_us(1000u); pitrac_service(); }
    shot_mic_diag_status(&md);
    CHECK(shot_state() == SHOT_ARMED && md.slow_rejected >= 1u && md.onsets == 0u &&
          md.last_peak_dev == 0u && md.max_dev >= 700u);
    const uint16_t saved_whoosh_max = md.max_dev;

    // Manual disarm MUST retain max_dev!
    CHECK(shot_arm(false));
    CHECK(shot_state() == SHOT_IDLE);
    shot_mic_diag_status(&md);
    CHECK(md.max_dev == saved_whoosh_max);

    // 2. Starting a new shot_arm_live() enters SHOT_SETTLING and MUST clear stale max_dev
    //    immediately so an aborted SHOT_SETTLING never carries over the previous session!
    CHECK(shot_arm_live());
    CHECK(shot_state() == SHOT_SETTLING);
    shot_mic_diag_status(&md);
    CHECK(!md.ready && md.max_dev == 0u && md.onsets == 0u && md.slow_rejected == 0u);
    // Abort SHOT_SETTLING via SETTLE_HOLD_LOST (beam off) -> max_dev MUST stay 0!
    beam_enable(false);
    sim_advance_us(1000u);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE);
    shot_mic_diag_status(&md);
    CHECK(md.max_dev == 0u);

    // 3. Automatic disarm (ARMED_HOLD_LOST) MUST retain max_dev!
    g_v177_sub_amp = 0u;
    g_armed_ch7_fn = synth_v177_sub_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v177_sub_t0_us = g_now_us + 100u;
    g_v177_sub_amp   = 90u;
    for (int i = 0; i < 4; i++) { sim_advance_us(200u); pitrac_service(); }
    shot_mic_diag_status(&md);
    CHECK(shot_state() == SHOT_ARMED && md.max_dev == 90u);
    beam_enable(false); // triggers SHOT_DISARM_ARMED_HOLD_LOST
    sim_advance_us(1000u);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && shot_last_disarm()->reason == SHOT_DISARM_ARMED_HOLD_LOST);
    shot_mic_diag_status(&md);
    CHECK(md.max_dev == 90u);

    // 4. Shot completion retains max_dev; next arm in SHOT_MIC_ONLY resets it and tracks
    //    its own max_dev; switching to SHOT_MIC_LOG and arming clears it to 0!
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn      = synth_v172_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v172_mic_t0_us    = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 35 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_profile_t drv;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &drv) == STROBE_BURST_OK);
    CHECK(complete_live_short_burst_from_cam_wait(&drv));
    CHECK(shot_state() == SHOT_IDLE);
    shot_mic_diag_status(&md);
    CHECK(md.max_dev >= 700u && md.onsets == 1u);

    // Next arm in SHOT_MIC_ONLY (dry, beam off): resets max_dev on entry to SHOT_SETTLING!
    strobe_live_disarm();
    beam_enable(false);
    sim_advance_us(25000u); // allow DAC_SETTLE_MS (20 ms) before dry arm
    pitrac_service();
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_ONLY;
        rt.mic_backup_pat = SHOT_MIC_PAT_DRIVER;
        shot_set_runtime_cfg(&rt);
    }
    g_v177_sub_amp = 0u;
    g_armed_ch7_fn = synth_v177_sub_ch7;
    CHECK(shot_arm(true));
    CHECK(shot_state() == SHOT_SETTLING);
    shot_mic_diag_status(&md);
    CHECK(md.max_dev == 0u);
    for (int i = 0; i < 30 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    g_v177_sub_t0_us = g_now_us + 100u;
    g_v177_sub_amp   = 60u;
    for (int i = 0; i < 4; i++) { sim_advance_us(200u); pitrac_service(); }
    shot_mic_diag_status(&md);
    CHECK(md.max_dev == 60u);
    CHECK(shot_arm(false));
    shot_mic_diag_status(&md);
    CHECK(md.max_dev == 60u);

    // Switch to SHOT_MIC_LOG and arm -> clears s_mic_tracker so max_dev == 0!
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode = SHOT_MIC_LOG;
        shot_set_runtime_cfg(&rt);
    }
    beam_enable(true);
    sim_advance_us(3000u); // populate IDLE ch5 baseline window
    pitrac_service();
    CHECK(shot_arm(true));
    shot_mic_diag_status(&md);
    CHECK(md.max_dev == 0u && !md.ready);
    CHECK(shot_arm(false));
    g_armed_ch7_fn = NULL;
    return true;
}

// ===========================================================================
// 1.78 Task 1: plan_interval_consistent() float vs reference double parity
//              including skipped slot 0 + negative travel_coeff (x_exit < x_ref)
//              interior-speed envelope on both sides of iv_tdiff_us, plus
//              clipped derated v_plan.
// ===========================================================================
static bool v178_task1_plan_interval_float_double_parity(void) {
    g_legacy_1frame = true;
    // 1. Skipped-slot LUT with travel_coeff < 0 (x_exit=36.3 < x_ref=90.0 -> -53,700 um,
    //    slot 2 = +114,000 um -> comb = +60,300 um > 0): verify acceptance when
    //    exact double spread <= iv_tdiff_us and rejection when > iv_tdiff_us!
    static const strobe_lut_bin_t skip2 = {
        .width_us = { 0u, 0u, 15u, 15u, 15u, 0u, 0u, 0u, 0u, 0u },
        .flags    = STROBE_LUT_F_NO_SLOT0,
    };
    static const strobe_lut_bin_t skip1 = {
        .width_us = { 0u, 15u, 15u, 15u, 0u, 0u, 0u, 0u, 0u, 0u },
        .flags    = STROBE_LUT_F_NO_SLOT0,
    };
    const uint32_t bin = 20u;
    // At slot 2 the rounded endpoints differ by 29 us, but the envelope is
    // 30 us. Slot 1 tests cancellation: exact maximum 4.0000378 us rounds
    // inward to 3.999939 us if only the final sum is widened by four ULPs.
    const struct { unsigned slot; float x_exit; uint32_t limit; } cases[] = {
        { 2u, STROBE_EXIT_CENTER_MM, 200u },
        { 2u, STROBE_EXIT_CENTER_MM,   5u },
        { 2u, STROBE_EXIT_CENTER_MM,  29u },
        { 1u, 30.93131447f,            3u },
    };

    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        reset_all(true);
        // The shim holds exactly one override. Prove the whole interval is
        // inside this bin, and the actual built profile starts after slot 0.
        lut_test_override_set(STROBE_HAND_RH, bin, cases[i].slot == 2u ? &skip2 : &skip1);
        CHECK(shot_param_set_f32(shot_param_find("x_exit_mm"), cases[i].x_exit) == SHOT_PARAM_OK);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_LUT;
        cfg.x_ref_mm     = 90.0f;
        shot_set_cfg(&cfg);
        CHECK(shot_cfg()->x_ref_mm == 90.0f);
        const uint32_t tdiff_lim = cases[i].limit;
        CHECK(shot_param_set_u32(shot_param_find("iv_tdiff_us"), tdiff_lim) == SHOT_PARAM_OK);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(20.5f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        shot_fill_pattern_cfg(&pcfg, STROBE_PAT_LUT);
        CHECK(strobe_build_pattern(&pcfg, 20.5f, &pres) == STROBE_PLAN_OK);
        CHECK(pres.lut_bin == bin && pres.profile.count == 3u &&
              pres.first_slot_offset_us == (uint32_t)llround(strobe_nonuniform_slot_pos_um(cases[i].slot) / 20.5));
        strobe_profile_t active_prof;
        if (i == 0u) {
            active_prof = pres.profile;
        } else {
            CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, shot_proto()->driver_w, &active_prof) == STROBE_BURST_OK);
        }
        CHECK(complete_live_profile_from_cam_wait(&active_prof, WAVE_HEALTHY));

        const shot_result_t *cur = shot_last_ref();
        CHECK(cur && cur->end == SHOT_END_FIRED && cur->refined.speed_valid);
        CHECK(cur->refined.speed_lo_mps >= 20.0f && cur->refined.speed_hi_mps < 21.0f);
        CHECK(strobe_lut_get(STROBE_HAND_RH, bin)->flags == STROBE_LUT_F_NO_SLOT0);
        // Compute reference double interior-speed bound on the ACTUAL refined [v_lo, v_hi]!
        const double travel = ((double)shot_proto()->x_exit_mm - (double)cfg.x_ref_mm) * 1000.0;
        const double slot = (double)strobe_nonuniform_slot_pos_um(cases[i].slot);
        const double comb = travel + slot;
        const double base_d = (double)STROBE_LUT_READINESS_US;
        const double c1_d = base_d + comb / (double)cur->refined.speed_lo_mps;
        const double c2_d = base_d + comb / (double)cur->refined.speed_hi_mps;
        const double cmin = (c1_d < c2_d) ? c1_d : c2_d;
        const double cmax = (c1_d > c2_d) ? c1_d : c2_d;
        const int64_t ref_spread = (int64_t)floor(cmax + 1.0) - (int64_t)ceil(cmin - 1.0);
        if (i >= 2u) {
            const double lo = cur->refined.speed_lo_mps, hi = cur->refined.speed_hi_mps;
            const int64_t t_lo = llround(base_d + travel / lo + (double)llround(slot / lo));
            const int64_t t_hi = llround(base_d + travel / hi + (double)llround(slot / hi));
            CHECK(llabs(t_hi - t_lo) <= (int64_t)tdiff_lim);
            CHECK(ref_spread == (int64_t)tdiff_lim + 1);
        }
        if (i == 0u) {
            CHECK(ref_spread <= (int64_t)tdiff_lim);
            CHECK(!cur->used_fallback && !cur->interval_rejected && cur->lut_bin == bin);
        } else {
            CHECK(ref_spread > (int64_t)tdiff_lim);
            CHECK(cur->used_fallback && cur->interval_rejected &&
                  cur->fallback_reason == (uint8_t)SHOT_FB_INTERVAL_UNCERTAIN);
        }
    }
    lut_test_override_clear();

    // 2. Clipped SHOT_CLIP_HYBRID derated float v_plan matches reference double!
    {
        reset_all(true);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode    = STROBE_PAT_MIXED;
        cfg.clip_mode       = SHOT_CLIP_HYBRID;
        cfg.clip_max_pct    = 150u;
        cfg.clip_derate_pct = 8u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(28.0f, 6500.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&pcfg, 25.76f, &pres) == STROBE_PLAN_OK);
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 20u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->clip_plan_used && r->interval_rejected);
        const double ref_v_plan = (double)r->refined.speed_mps * 0.92;
        CHECK(fabs((double)r->clip_plan_speed_mps - ref_v_plan) < 1e-4);
    }
    return true;
}

// ===========================================================================
// 1.78 Task 2 & Task 3: Fast-shot BURST-overlap threshold raised 1500 -> 2500 us
//   (a) cmp ~2400 us (<= 2500): immediate BURST overlap before refine + stage timing
//   (b) cmp ~2600 us (> 2500): deferred BURST, stays in ARMED (+5V_IN fresh)
//   (c,d) cmp ~2400 us, separately force camera and budget dwell; healthy
//         re-entry vs faulty IDLE +5V_IN -> fail-closed abort
// ===========================================================================
static bool v178_task2_burst_overlap_2500_dwell_and_stage_timing(void) {
    _Static_assert(SHOT_LIVE_BURST_OVERLAP_MAX_CMP_US == 2500u,
                   "1.78 Task 2 D2(A) BURST-overlap threshold must be 2500 us");

    // Exact inclusive boundary through the ADC FSM: 313 high samples give
    // 312 * 8 us + interpolated edges of 4.000 or 5.332 us (floor to us).
    for (uint32_t edge = 0u; edge < 2u; edge++) {
        reset_all(true);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.thr_high_delta = 210u;
        cfg.thr_low_delta = 150u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        sim_advance_us(240u); // synchronize on quiet samples after READY
        pitrac_service();
        CHECK(shot_state() == SHOT_ARMED);
        g_idle_ch5_code = edge ? 370u : 340u;
        sim_advance_us(313u * 8u);
        g_idle_ch5_code = 100u;
        sim_advance_us(112u);
        g_probe_refine = true;
        for (int pass = 0; pass < 4 && shot_state() == SHOT_ARMED; pass++) pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(pump_ring_wait_to_cam_wait());
        g_probe_refine = false;
        cam_rx_push(CAM_WORD_TIMEOUT);
        pitrac_service(); pitrac_service();
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_CAM_TIMEOUT && r->det_ev.cmp_transit_us == 2500u + edge);
        CHECK(g_refine_calls == 1u && g_refine_mode == (edge ? ADC_MODE_ARMED : ADC_MODE_BURST));
    }

    // (a) cmp ~2400 us (1500 < cmp <= 2500): immediate BURST overlap in step_triggered!
    {
        reset_all(true);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_MIXED;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_delay_dma_stop_polls = 2u;
        g_blocking_wait_calls  = 0u;
        // 33.16 m/s @ 40 mm, 2000-code Gaussian -> cmp_transit_us ~= 2400 us!
        inject_ball_pass_ex(33.16f, 2000.0);
        g_probe_refine = true;
        g_refine_delay_us = 37u;
        g_burst_switch_delay_us = 7u;
        pitrac_service();
        const uint64_t first_exit = g_now_us;
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(g_refine_calls == 0u);
        CHECK(adc_ring_nb_stop_pending());
        CHECK(adc_engine_mode() != ADC_MODE_BURST);

        sim_advance_us(15u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_running());

        sim_advance_us(10u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(g_refine_calls == 1u && g_refine_mode == ADC_MODE_BURST &&
              g_refine_written > 0u && g_refine_written < STROBE_LIVE_RING_READY_SAMPLES);
        g_probe_refine = false;

        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(g_blocking_wait_calls == 0u);
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&pcfg, 33.16f, &pres) == STROBE_PLAN_OK);
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 20u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 5u);
        CHECK(r->det_ev.cmp_transit_us >= 2300u && r->det_ev.cmp_transit_us <= 2490u);
        CHECK(r->strobe.ring_first_us <= 50u);
        const shot_stage_timing_t *st = shot_last_stage_timing();
        CHECK(st && st->seq == r->seq);
        // Superloop gap includes at least the 15 + 10 us stop/first-sample waits + RING_WAIT!
        CHECK(st->loop_gap_us >= 25u && r->analysis_us != UINT32_MAX);
        // The first service pass includes ARMED delivery + snapshot. After
        // it exits, the only modeled costs inside analysis are switch + refine.
        CHECK(st->snap_us > 0u && st->burst_us == 7u && st->refine_us == 37u);
        CHECK(st->loop_gap_us + st->burst_us + st->refine_us == r->cam.t_start_us - first_exit);
        CHECK(r->analysis_us == r->cam.t_start_us - r->det_ev.t_last_fall_est_us);
    }

    // (b) cmp ~2600 us (> 2500): BURST deferred; stays in continuous 4-ch ARMED!
    {
        reset_all(true);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_MIXED;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        // 30.60 m/s @ 40 mm, 2000-code Gaussian -> cmp_transit_us ~= 2600 us!
        inject_ball_pass_ex(30.60f, 2000.0);
        g_probe_refine = true;
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING);
        // Deferred BURST ran refine_interval while still in ADC_MODE_ARMED (+5V_IN fresh)!
        CHECK(g_refine_calls == 1u && g_refine_mode == ADC_MODE_ARMED);
        g_probe_refine = false;

        CHECK(pump_ring_wait_to_cam_wait());
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        strobe_pattern_cfg_default(&pcfg, STROBE_PAT_MIXED);
        CHECK(strobe_build_pattern(&pcfg, 30.60f, &pres) == STROBE_PLAN_OK);
        uint64_t t_fire = 0u;
        CHECK(trigger_cam_ready_and_open_gate(&pres.profile, WAVE_HEALTHY, &t_fire));
        sim_advance_us(strobe_profile_duration_us(&pres.profile) + STROBE_LIVE_POST_US + CAM_HOLD_MARGIN_US + 20u);
        g_irq[0][0] = true; cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 5u);
        CHECK(r->det_ev.cmp_transit_us >= 2520u && r->det_ev.cmp_transit_us <= 2700u);
        const shot_stage_timing_t *st = shot_last_stage_timing();
        CHECK(st && st->seq == r->seq && st->loop_gap_us >= 150u);
    }

    // ~4,800 us target. MIXED fits the ADC budget, but not the 4 ms camera
    // window. With a 20 ms camera window and a fully watched 27 ms CUSTOM
    // pair, only the 31.5 ms budget can force the speculative BURST to abort.
    // Also exercise camera dwell on the fast SHORT path (no snapshot/FWHM).
    for (unsigned scenario = 0u; scenario < 6u; scenario++) {
        const bool budget_only = (scenario & 2u) != 0u;
        const bool bad_supply = (scenario & 1u) != 0u;
        const bool fast = scenario >= 4u;
        if (fast) g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("lut_delay_us"), 3500u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.x_ref_mm = 1.0f;
        strobe_profile_t expected;
        if (budget_only) {
            cfg.pattern_mode = STROBE_PAT_CUSTOM;
            cfg.cam_timeout_us = 20000u;
            cfg.custom.count = 2u;
            cfg.custom.width_us[0] = cfg.custom.width_us[1] = 10u;
            cfg.custom.gap_us[0] = 26990u;
            strobe_profile_finalize(&cfg.custom);
            expected = cfg.custom;
        } else if (fast) {
            cfg.pattern_mode = STROBE_PAT_SHORT;
            strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
            strobe_frame_plan_t fp;
            // 1.584 * 40 mm / 2.4 ms -> 26.4 m/s, nearest bin 26.
            CHECK(strobe_plan_multiframe(26.0f, &mf, &expected, &fp) == STROBE_PLAN_OK);
        } else {
            cfg.pattern_mode = STROBE_PAT_MIXED;
            strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
            strobe_pattern_cfg_default(&pcfg, STROBE_PAT_MIXED);
            CHECK(strobe_build_pattern(&pcfg, 33.16f, &pres) == STROBE_PLAN_OK);
            expected = pres.profile;
        }
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(expected.t_rise_us, expected.width_us, expected.gap_us,
                                     expected.count, strobe_profile_duration_us(&expected),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK((wp.freeze_rel_us + 4500u + shot_proto()->cam_margin_us >
               STROBE_LIVE_BURST_HARD_STOP_US) == budget_only);
        shot_set_cfg(&cfg);
        CHECK(shot_cfg()->cam_timeout_us == cfg.cam_timeout_us && shot_cfg()->pattern_mode == cfg.pattern_mode);
        CHECK(arm_live_and_settle());
        g_v161_hw_2us_ring = !bad_supply;

        strobe_info_t si0; strobe_info(&si0);
        g_cam_sm_enable_count = 0u;
        const uint32_t stops0 = g_dma_stop_safely_calls;
        inject_ball_pass_ex(33.16f, 2000.0);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_BURST);
        const uint32_t gen_speculative = adc_ring_generation();

        // (c) Abort into IDLE dwell without booking charge.
        sim_advance_us(20u);
        pitrac_service();
        CHECK(shot_state() == SHOT_ANALYSING && adc_engine_mode() == ADC_MODE_IDLE);
        CHECK(!shot_fast_poll_active());
        CHECK(g_dma_stop_safely_calls == stops0 && g_cam_sm_enable_count == 0u);
        strobe_info_t si_mid; strobe_info(&si_mid);
        CHECK(fabsf(si_mid.budget_used_mc - si0.budget_used_mc) < 1e-4f);

        // (d) Same dwell, but force the IDLE re-entry witness into the USB-only band.
        if (bad_supply) {
            s_5vin_scale = V5IN_SCALE_MAX;
            g_v5_code    = 2851u;
            for (int i = 0; i < 400 && shot_state() == SHOT_ANALYSING; i++) {
                sim_advance_us(20u);
                adc_engine_service();
                (void)adc_ring_supply_health();
                shot_step();
            }
            CHECK(shot_state() == SHOT_LOGGING);
            shot_step();
            const shot_result_t *aborted = shot_last_ref();
            CHECK(aborted && shot_state() == SHOT_IDLE && aborted->end == SHOT_END_ABORTED);
            CHECK(g_cam_sm_enable_count == 0u && !aborted->pulses_fired && !aborted->strobe.booked);
            CHECK(aborted->analysis_us == UINT32_MAX && shot_last_stage_timing() &&
                  shot_last_stage_timing()->seq == aborted->seq && !shot_last_stage_timing()->arm_cam_us);
            strobe_info_t after; strobe_info(&after);
            CHECK(fabsf(after.budget_used_mc - si0.budget_used_mc) < 1e-4f);
            continue;
        }

        // Dwell in IDLE -> adc_5vin_reentry_poll() proves fresh +5V_IN -> fresh BURST -> CAM_WAIT!
        uint32_t outside_passes_us = 20u; // first wait before the abort
        for (int i = 0; i < 400 && shot_state() == SHOT_ANALYSING; i++) {
            sim_advance_us(20u);
            outside_passes_us += 20u;
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_CAM_WAIT);
        CHECK(adc_engine_mode() == ADC_MODE_BURST && adc_ring_generation() != gen_speculative);
        CHECK(g_dma_stop_safely_calls == stops0);

        CHECK(complete_live_profile_from_cam_wait(&expected, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == expected.count && !r->late);
        CHECK(!r->used_fallback && r->analysis_us + r->first_delay_us > 4500u);
        if (fast) {
            CHECK(!r->snap_meta.t_snap_us && r->refined.speed_valid && r->interval_rejected);
            CHECK(r->profile.t_rise_us[1] == expected.t_rise_us[1]);
            const uint32_t target = 3500u + STROBE_LUT_READINESS_US +
                (uint32_t)((shot_proto()->x_exit_mm - cfg.x_ref_mm) * 1000.0f / r->refined.speed_mps + 0.5f);
            CHECK(r->analysis_us + r->first_delay_us == target);
        }
        // All explicit waits count; ADC simulation can also advance time in
        // service, including inside re-entry checks (not a superloop gap).
        const shot_stage_timing_t *st = shot_last_stage_timing();
        CHECK(st && st->loop_gap_us >= outside_passes_us &&
              st->loop_gap_us + r->trigger_latency_us <= r->analysis_us);
        CHECK(r->det_ev.cmp_transit_us >= 2300u && r->det_ev.cmp_transit_us <= 2490u);
        strobe_info_t si1; strobe_info(&si1);
        CHECK(fabsf((si1.budget_used_mc - si0.budget_used_mc) - strobe_profile_charge_mc(&r->profile)) < 1e-3f);
    }
    return true;
}

static bool v180_tx_pairs_and_stall(void) {
    g_legacy_1frame = false;
    reset_all(true);
    shot_test_req_t q = {0};
    q.timeout_us = 4000u;
    q.multi = (cam_multi_t){ 16u, 50u, 60u, 11140u };
    CHECK(shot_test_start(&q, NULL));
    CHECK(g_pio1_words_n == 4u);
    // Only D drained, then T, then h0. Even if the CPU stops for many
    // frames after ANY refill, the last queued segment must drive LOW.
    const unsigned levels[] = {3u, 2u, 1u, 0u};
    for (unsigned i = 0; i < count_of(levels); ++i) {
        g_sm[1][0].tx = levels[i];
        const size_t before = g_pio1_words_n;
        camera_service_tx();
        CHECK(g_pio1_words_n == before + ((4u - levels[i]) / 2u) * 2u);
        CHECK((g_pio1_words[g_pio1_words_n - 1u] & 1u) == 0u);
        CHECK(g_sm[1][0].tx <= 4u);
    }
    // An empty pull in a dark gap invalidates every subsequent timestamp.
    // Never resume the delayed sequence or report a successful capture.
    const size_t before = g_pio1_words_n;
    g_sm[1][0].tx = 0u;
    pio1->fdebug |= 1u << PIO_FDEBUG_TXSTALL_LSB;
    pitrac_service(); pitrac_service();
    CHECK(!camera_busy() && !camera_trigger_is_high() && g_pio1_words_n == before);
    CHECK(shot_last_ref() && shot_last_ref()->end == SHOT_END_ABORTED);
    CHECK(shot_test_start(&q, NULL));
    g_sm[1][0].tx = 2u;
    camera_service_tx();
    CHECK(camera_busy() && g_pio1_words_n == before + 6u);
    return true;
}

static bool v180_dry_invalid_frames(void) {
    g_legacy_1frame = false;
    reset_all(true);
    shot_test_req_t q = {0};
    q.timeout_us = 4000u;
    q.multi = (cam_multi_t){ 2u, 1000u, 100u, 65500u }; // period not representable on wire
    CHECK(!shot_test_start(&q, NULL));
    q.multi = (cam_multi_t){ 17u, 1000u, 100u, 11400u };
    CHECK(!shot_test_start(&q, NULL));
    uint8_t rsp[LINK_MAX_PAYLOAD];
    CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == 48u);
    CHECK(rsp[10] == 0u && rsp[11] == 0u && rsp[34] == 0xFFu);
    q.multi = (cam_multi_t){ 3u, 100u, 500u, 11000u };
    q.strobe = true;
    q.burst = (strobe_burst_t){ 10u, 200u, 2u }; // second edge in the gap
    CHECK(!shot_test_start(&q, NULL));
    CHECK(!camera_busy() && g_pio1_words_n == 0u && !g_sm[0][0].enabled);
    return true;
}

static bool v180_piv_interval_and_launch(void) {
    g_legacy_1frame = false;
    for (unsigned i = 0u; i < 3u; ++i) {
        reset_all(true);
        g_path_mm = 25.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        if (i == 2u) cfg.cam_timeout_us = 79u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        strobe_info_t before, after;
        strobe_info(&before);
        if (i == 0u) inject_ball_pass_ex(7.0f, 2000.0); // 3000 vs 700 us PIV straddle across the interval
        else inject_ball_pass_ex(20.0f, 5000.0); // fixed-time saturation fallback
        pitrac_service();
        if (i == 2u) {
            CHECK(!pump_ring_wait_to_cam_wait());
            pitrac_service();
            strobe_info(&after);
            CHECK(shot_last_ref() && shot_last_ref()->end == SHOT_END_REFUSED);
            CHECK(g_pio1_words_n == 0u && after.budget_used_mc == before.budget_used_mc);
            continue;
        }
        CHECK(pump_ring_wait_to_cam_wait());
        cam_rx_push(CAM_WORD_TIMEOUT);
        pitrac_service(); pitrac_service();
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_CAM_TIMEOUT);
        if (i == 0u) {
            CHECK(r->refined.speed_lo_mps < 7.0f && r->refined.speed_hi_mps >= 7.0f);
            CHECK(r->interval_rejected && r->fallback_reason == SHOT_FB_INTERVAL_UNCERTAIN);
            CHECK((r->evidence_flags & SHOT_EV_SPEED_CERTIFIED) == 0u);
        } else {
            CHECK(r->fallback_reason == SHOT_FB_SATURATED_CLIP);
        }
        CHECK(r->frame_plan.frame_count == 3u && r->profile.count == 5u);
        CHECK(r->first_delay_us >= 80u);
    }
    return true;
}

static bool mic_backup_fixed(bool outdoor) {
    g_legacy_1frame = false;
    reset_all(true);
    strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
    if (outdoor) {
        mf.exposure_mode = STROBE_PIV_EXP_OUTDOOR;
        CHECK(shot_param_set_u32(shot_param_find("piv_exposure_mode"), mf.exposure_mode) == SHOT_PARAM_OK);
    }
    CHECK(arm_and_prove_live_gate(93u));
    shot_runtime_cfg_t rt;
    shot_get_runtime_cfg(&rt);
    rt.mic_mode = SHOT_MIC_BACKUP;
    rt.mic_backup_pat = SHOT_MIC_PAT_IRON;
    shot_set_runtime_cfg(&rt);
    g_v172_mic_mode_sig = 0u;
    g_armed_ch7_fn = synth_v172_ch7;
    CHECK(arm_live_and_settle());
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v172_mic_t0_us = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    for (int i = 0; i < 40 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(200u);
        pitrac_service();
    }
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(camera_last()->plan.frame_count == (outdoor ? 4u : 3u));
    strobe_profile_t prof;
    strobe_frame_plan_t fp;
    CHECK(strobe_plan_multiframe_fixed(&mf, &prof, &fp) == STROBE_PLAN_OK);
    g_sm[1][0].tx = 0u;
    CHECK(complete_live_profile_from_cam_wait(&prof, WAVE_HEALTHY));
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->mic_backup_triggered && r->first_delay_us >= 80u);
    CHECK(r->profile_requested == SHOT_PROF_REQ_MIC_IRON);
    CHECK(r->pulses_fired == (outdoor ? 4u : 5u) && r->frame_plan.bg_frame_index == (outdoor ? 3u : 2u));
    CHECK(r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER);
    return true;
}

static bool v180_mic_backup_fixed(void) {
    return mic_backup_fixed(false);
}

static bool v186_outdoor_mic_backup_fixed(void) {
    return mic_backup_fixed(true);
}

// Drive the register model with the actual four-deep PIO1 FIFO. Step the
// assembled camera and Phase B programs together, including the time charged
// for Phase A judgement. Phase A current and IRQ are still synthesized.
static bool v180_movie_from_cam_wait(const strobe_profile_t *prof, const strobe_frame_plan_t *fp,
                                     const strobe_watch_plan_t *wp) {
    const cam_run_t *cr = camera_last();
    const uint64_t start = cr->t_start_us;
    const uint64_t fire = start + cam_fire_early_cycles(&cr->plan) / 150u;
    const unsigned last = wp->n_watched - 1u;
    const uint64_t a_done = fire + prof->t_rise_us[last] + prof->width_us[last] + 13u;
    bool ci[8] = {false}, ti[8] = {false};
    pio_sim_t cam, tail;
    live_tail_pin_ctx_t ack = { (1u << PIN_CAM_STROBE_0) | (1u << PIN_CAM_STROBE_1) };
    live_tail_pin_ctx_t trigger = {0};
    pio_sim_init(&cam, ci);
    pio_sim_load(&cam, cam_handshake_program_instructions, 32u, 0u);
    cam.wrap_bottom = cam_handshake_wrap_target; cam.wrap_top = cam_handshake_wrap;
    cam.set_base = cam.out_base = PIN_CAM_TRIGGER; cam.set_count = cam.out_count = 1u;
    cam.in_base = PIN_CAM_STROBE_0; cam.in_count = 2u;
    cam.out_shift_right = true; cam.in_shift_right = false; cam.pull_thresh = 32u;
    cam.irq_prev = ti; cam.pins = live_tail_pins_cb; cam.pins_ctx = &ack;
    cam.enabled = true;
    pio_sim_init(&tail, ti);
    pio_sim_load(&tail, strobe_tail_program_instructions, (unsigned)count_of(strobe_tail_program_instructions), 0u);
    tail.set_base = tail.out_base = tail.sideset_base = g_strobe_out_pin;
    tail.set_count = tail.out_count = tail.sideset_count = 1u; tail.sideset_opt = true;
    tail.in_base = tail.jmp_pin = g_strobe_jmp_pin; tail.in_count = 1u;
    tail.input_sync_bypass = 1u << g_strobe_jmp_pin;
    tail.clkdiv = 150u; tail.pins = live_tail_pins_cb; tail.pins_ctx = &trigger;
    tail.enabled = true;
    g_wave_prof = *prof; g_wave_fire_us = fire; g_wave_fault = WAVE_HEALTHY; g_wave_active = true;
    g_phase_a_analysis_us = 3500u;
    bool phase_a = true, tail_started = false;
    size_t cwords = 0u, twords = 0u;
    unsigned frames = 0u, pulse = wp->n_watched;
    uint64_t opened = 0u, tail_start = UINT64_MAX;
    for (int step = 0; step < 1000 && shot_state() != SHOT_IDLE; ++step) {
        if (!phase_a && !tail_started && g_sm[0][0].enabled && g_sm[0][0].pc == 0u) {
            tail_started = true;
            tail_start = (g_pio0_enable_us - start) * 150u;
            CHECK(g_phase_a_analysis_us == 0u && g_pio0_words_n > 8u);
        }
        while (cwords < g_pio1_words_n) CHECK(pio_sim_tx_push(&cam, g_pio1_words[cwords++]));
        sim_advance_us(150u);
        const uint64_t until = (g_now_us - start) * 150u;
        while (cam.cycle < until) {
            const uint32_t old = trigger.level;
            CHECK(cam.pc != 21u || cam.tx.count != 0u); // no stalled segment pull
            pio_sim_step(&cam);
            trigger.level = cam.out_level & (1u << PIN_CAM_TRIGGER);
            if (trigger.level && !old) { frames++; opened = cam.cycle; }
            if (cam.cycle - 1u >= tail_start && !ti[0]) {
                while (twords < g_pio0_words_n && tail.tx.count < 4u)
                    CHECK(pio_sim_tx_push(&tail, g_pio0_words[twords++]));
                const uint32_t prev = tail.out_level;
                pio_sim_step(&tail);
                if (tail.out_level) {
                    const uint64_t min_open =
                        (shot_proto()->piv_exposure_mode == (uint8_t)STROBE_PIV_EXP_OUTDOOR)
                        ? (uint64_t)STROBE_PIV_OUTDOOR_OPEN_PAD_US : 80u;
                    CHECK(trigger.level && cam.cycle >= opened + min_open * 150u);
                    if (!prev) {
                        CHECK(pulse < prof->count && frames == fp->pulse_frame_idx[pulse] + 1u);
                        pulse++;
                    }
                }
            }
        }
        CHECK(!cam.error && !tail.error);
        g_sm[1][0].tx = cam.tx.count;
        if (phase_a && ti[4]) {
            g_sm[0][0].pc = strobe_info_pc_past_gate();
            g_irq[0][1] = true;
            if (g_now_us >= a_done) { g_irq[0][0] = true; phase_a = false; }
        }
        if (tail_started && ti[0]) g_irq[0][0] = true;
        uint32_t word;
        while (pio_sim_rx_pop(&cam, &word)) cam_rx_push(word);
        pitrac_service();
    }
    g_wave_active = false;
    CHECK(shot_state() == SHOT_IDLE && frames == fp->frame_count && cam.pc == 29u);
    CHECK(tail_started && ti[0] && ti[1] && pulse == prof->count);
    CHECK(strobe_live_last()->covered && strobe_live_last()->meas.verdict == STROBE_VERDICT_OK);
    return true;
}

// 1.80: Unified multi-frame 87 fps PIV + +1 BG frame E2E live verification:
//   - LINK_CAPS (0x07) reports LINK_CAPS_V180_ALL (0x7F), LINK_PING stays proto 5,
//     LINK_SHOT_EXT (0x0A) stays 72 B v1;
//   - LINK_SHOT_FRAMES (0x0B) 48 B no-shot defaults & exact nibble/frame wire codec;
//   - Fast 45 m/s SHORT live shot (3 frames: 2 strobe + 1 BG, Phase A watched);
//   - Slow 3.0 m/s SHORT putt live shot (12 frames: 11 movie + 1 BG, Phase A -> Phase B
//     with PIO1 TX FIFO draining & camera_service_tx() topping up all 26 words!);
//   - Fixed-time SHOT_MIC_ONLY (3 frames: 2-frame PIV straddle + BG);
//   - CUSTOM optical & mic strictly stay 1-frame even with piv_mode=1;
//   - piv_mode=0 reproduces legacy 1-frame;
//   - Multi-frame DRY shot_test_start() (zero strobe).
static bool v180_multiframe_piv_movie_live_and_wire_0x0b(void) {
    g_legacy_1frame = false;
    reset_all(true);
    shot_set_boot_session(0x180B0001u);

    uint8_t rsp[LINK_MAX_PAYLOAD];
    // 0. Protocol backward compatibility + LINK_CAP_MULTI_FRAME + 0x0B no-shot defaults
    CHECK(link_proto_handle(LINK_PING, NULL, 0u, rsp, sizeof rsp) == 6u && rsp[0] == 0u && rsp[1] == 5u);
    CHECK(link_proto_handle(LINK_CAPS, NULL, 0u, rsp, sizeof rsp) == LINK_CAPS_BYTES);
    CHECK(rsp[0] == 0u && u16_le(&rsp[1]) == 1u && u32_le(&rsp[3]) == LINK_CAPS_V180_ALL &&
          (u32_le(&rsp[3]) & LINK_CAP_MULTI_FRAME) != 0u);
    CHECK(link_proto_handle(LINK_SHOT_EXT, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_EXT_BYTES);
    CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
    CHECK(rsp[0] == 0u && rsp[1] == 1u && u32_le(&rsp[2]) == 0x180B0001u &&
          u32_le(&rsp[6]) == 0u && rsp[10] == 0u && rsp[11] == 0u && rsp[12] == 0u &&
          rsp[13] == 0u && u16_le(&rsp[14]) == 0u && u16_le(&rsp[16]) == 0u &&
          u32_le(&rsp[26]) == 0u && u32_le(&rsp[30]) == 0u && rsp[34] == 0xFFu);
    for (size_t i = 35u; i < LINK_SHOT_FRAMES_BYTES; i++) CHECK(rsp[i] == 0u);
    // Non-zero request payload rejected with LINK_E_LENGTH
    uint8_t bad[1] = { 0 };
    CHECK(link_proto_handle(LINK_SHOT_FRAMES, bad, 1u, rsp, sizeof rsp) == 1u && rsp[0] == LINK_E_LENGTH);

    // 1. Multi-frame DRY test shot (3 frames, zero strobe)
    {
        shot_test_req_t q;
        memset(&q, 0, sizeof q);
        q.first_delay_us     = 200u;
        q.timeout_us         = 4000u;
        q.strobe             = false;
        q.hold_us            = 1000u;
        q.multi.frame_count  = 3u;
        q.multi.hold0_us     = 1000u;
        q.multi.gap_us       = 100u;
        q.multi.hold_rest_us = 11400u;
        CHECK(shot_test_start(&q, NULL));
        CHECK(g_pio1_words_n == 4u); // preloaded [D, T, h0|1, g|0]
        // Simulate PIO1 draining TX FIFO as segments play out
        g_sm[1][0].tx = 0u;
        cam_rx_push(camera_last()->plan.d); // early ready
        pitrac_service();
        CHECK(shot_state() == SHOT_FIRING);
        // camera_service_tx() delivered remaining 4 segment words [hr|1, g|0, hr|1, 0] -> 8 total!
        CHECK(g_pio1_words_n == 8u && g_pio1_words[7] == 0u);
        cam_rx_push(CAM_WORD_END);
        pitrac_service(); pitrac_service();
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_HANDSHAKE && r->frame_plan.frame_count == 3u &&
              r->frame_plan.strobe_frames == 0u);
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        CHECK(u32_le(&rsp[6]) == r->seq && rsp[10] == 3u && rsp[11] == 0u && rsp[13] == 0u &&
              u16_le(&rsp[14]) == 100u && u16_le(&rsp[16]) == 11500u &&
              u32_le(&rsp[26]) == 1000u && u32_le(&rsp[30]) == 11400u && rsp[34] == 0xFFu);
    }

    // 2. Fast 45 m/s LIVE optical SHORT (5-pulse PIV straddle: 2 strobe + 1 BG = 3 frames!)
    {
        reset_all(true);
        shot_set_boot_session(0x180B0002u);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.fast_trigger = false; // Normal-Path exact FWHM speed refinement test
        shot_set_cfg(&cfg);
        CHECK(shot_proto()->piv_mode == 1u);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(45.0f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(45.0f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        CHECK(exp_prof.count == 5u && exp_fp.frame_count == 3u && exp_fp.bg_frame_index == 2u);
        CHECK(g_pio1_words_n == 4u);
        g_sm[1][0].tx = 0u; // simulate PIO1 popping D, T, seg0, seg1
        CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));
        CHECK(g_pio1_words_n == 8u && (g_pio1_words[2] & 1u) == 1u &&
              (g_pio1_words[3] & 1u) == 0u && g_pio1_words[7] == 0u);

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && r->pulses_fired == 5u);
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        CHECK(rsp[0] == 0u && rsp[1] == 1u && u32_le(&rsp[2]) == 0x180B0002u &&
              u32_le(&rsp[6]) == r->seq && rsp[10] == 3u && rsp[11] == 2u &&
              rsp[12] == (SHOT_FRAME_F_HAS_BG_FRAME | SHOT_FRAME_F_PIV_STRADDLE) &&
              rsp[13] == 5u && u16_le(&rsp[14]) == 100u && u16_le(&rsp[16]) == 11500u &&
              u32_le(&rsp[30]) == 11400u && rsp[34] == 2u);
        // Nibbles for [0, 0, 1, 1, 1]: byte 0 = 0x00, byte 1 = 0x11, byte 2 = 0x01
        CHECK(rsp[18] == 0x00u && rsp[19] == 0x11u && rsp[20] == 0x01u && rsp[21] == 0x00u);
    }

    // 3. Slow 3.0 m/s LIVE optical SHORT putt (Phase A + Phase B 87 fps movie + BG = 12 frames!)
    //    Run PIO1 across Phase A -> strobe_live_measure_window() -> Phase B.
    {
        reset_all(true);
        shot_set_boot_session(0x180B0003u);
        g_path_mm = 25.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(3.0f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(camera_last()->plan.frame_count == 12u);

        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(3.0f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        CHECK(exp_fp.frame_count == 12u && exp_fp.strobe_frames == 11u && exp_fp.bg_frame_index == 11u);
        CHECK(exp_prof.count == 11u);

        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(exp_prof.t_rise_us, exp_prof.width_us, exp_prof.gap_us,
                                     exp_prof.count, strobe_profile_duration_us(&exp_prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 4u && wp.next_unwatched_rise_us >= 34000u);

        CHECK(v180_movie_from_cam_wait(&exp_prof, &exp_fp, &wp));

        // All 2 + 2*12 = 26 PIO1 words delivered cleanly, ending with DONE sentinel 0!
        CHECK(g_pio1_words_n == 26u && g_pio1_words[25] == 0u);
        for (size_t k = 0u; k < 12u; k++) {
            CHECK((g_pio1_words[2u + 2u * k] & 1u) == 1u); // HIGH hold
            if (k + 1u < 12u) CHECK((g_pio1_words[3u + 2u * k] & 1u) == 0u); // LOW gap
        }
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired && r->pulses_fired == 11u);
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        CHECK(u32_le(&rsp[6]) == r->seq && rsp[10] == 12u && rsp[11] == 11u &&
              rsp[12] == (SHOT_FRAME_F_HAS_BG_FRAME | SHOT_FRAME_F_PIV_STRADDLE | SHOT_FRAME_F_MOVIE_MODE) &&
              rsp[13] == 11u && rsp[34] == 11u);
        for (uint8_t k = 0u; k < 11u; k++) {
            const uint8_t nib = (uint8_t)((rsp[18u + (k >> 1)] >> ((k & 1u) * 4u)) & 0x0Fu);
            CHECK(nib == k);
        }
    }

    // 4. Fixed-time SHOT_MIC_ONLY (driver) -> 3 frames (2 strobe PIV + 1 BG);
    //    SHOT_MIC_PAT_CUSTOM stays strictly 1-frame even with piv_mode=1!
    {
        reset_all(true);
        CHECK(arm_and_prove_live_gate(93u));
        shot_runtime_cfg_t rt; shot_get_runtime_cfg(&rt);
        rt.mic_mode = SHOT_MIC_ONLY;
        rt.mic_backup_pat = SHOT_MIC_PAT_DRIVER;
        shot_set_runtime_cfg(&rt);
        CHECK(shot_arm_live());
        for (int i = 0; i < 60 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(2000u); pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED && !beam_enabled());
        g_v174_mic_t0_us = g_now_us + 200u; g_v174_mic_amp = 1500u;
        g_armed_ch7_fn = synth_v174_mic_ch7;
        for (int i = 0; i < 20 && shot_state() == SHOT_ARMED; i++) {
            sim_advance_us(200u); pitrac_service();
        }
        g_armed_ch7_fn = NULL;
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe_fixed(&mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 5u &&
              r->frame_plan.frame_count == 3u && r->frame_plan.bg_frame_index == 2u);
        CHECK(r->first_delay_us >= 80u && r->cam.plan.d > 0u);

        // Now verify acoustic CUSTOM stays 1-frame even with piv_mode=1!
        strobe_profile_t cprof;
        memset(&cprof, 0, sizeof cprof);
        cprof.count = 2u; cprof.width_us[0] = 10u; cprof.gap_us[0] = 990u; cprof.width_us[1] = 10u;
        strobe_profile_finalize(&cprof);
        CHECK(shot_set_custom_profile(&cprof) == STROBE_BURST_OK);
        rt.mic_backup_pat = SHOT_MIC_PAT_CUSTOM;
        shot_set_runtime_cfg(&rt);
        sim_advance_us(200000u);
        CHECK(shot_arm_live());
        for (int i = 0; i < 60 && shot_state() == SHOT_SETTLING; i++) {
            sim_advance_us(2000u); pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED);
        g_v174_mic_t0_us = g_now_us + 200u; g_v174_mic_amp = 1500u;
        g_armed_ch7_fn = synth_v174_mic_ch7;
        for (int i = 0; i < 20 && shot_state() == SHOT_ARMED; i++) {
            sim_advance_us(200u); pitrac_service();
        }
        g_armed_ch7_fn = NULL;
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(complete_live_profile_from_cam_wait(&cprof, WAVE_HEALTHY));
        r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 2u &&
              r->frame_plan.frame_count == 1u && r->frame_plan.bg_frame_index == 0xFFu);
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        CHECK(rsp[10] == 1u && rsp[11] == 1u && rsp[12] == 0u && rsp[13] == 2u &&
              u16_le(&rsp[14]) == 0u && u16_le(&rsp[16]) == 0u && u32_le(&rsp[30]) == 0u &&
              rsp[34] == 0xFFu && rsp[18] == 0x00u);
    }

    // 5. piv_mode=0 reproduces exact legacy 1-frame SHORT output
    {
        reset_all(true);
        g_path_mm = 40.0f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("piv_mode"), 0u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(45.0f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_pattern_cfg_t pcfg; strobe_pattern_result_t pres;
        shot_fill_pattern_cfg(&pcfg, STROBE_PAT_SHORT);
        CHECK(strobe_build_pattern(&pcfg, 45.0f, &pres) == STROBE_PLAN_OK);
        CHECK(pres.profile.count == 10u);
        CHECK(complete_live_profile_from_cam_wait(&pres.profile, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->pulses_fired == 10u &&
              r->frame_plan.frame_count == 1u && r->frame_plan.strobe_frames == 1u &&
              r->frame_plan.flags == 0u && r->frame_plan.bg_frame_index == 0xFFu);
    }
    return true;
}

// 1.81: Non-clipped slow putts in SHORT fallback route to putter movie (keeping
//       SHOT_FB_SPEED_INVALID distinct from WINDOW_CLIP_PUTTER) with 15 us pulses;
//       ultra-slow drift (< 0.4 * putter_vmin), genuine chips (>= putter_vmax),
//       and path <= 0 keep SHORT @ 10.0 m/s; narrow 4.0 m/s intervals plan cleanly.
static bool v181_short_nonclipped_putt_and_15us_width(void) {
    strobe_multiframe_cfg_t mf;
    strobe_multiframe_cfg_default(&mf);

    // 1. Board 5 q9_g9 reproduction: SHORT, piv_mode=1, path=37 mm, KNOWN_CLEAN,
    //    DQ_NO_CROSSING without DQ_WINDOW_CLIP, cmp=27,488 us (v_cmp ~= 1.35 m/s) ->
    //    12-frame 87 fps PIV putter movie (11 x 15 us, dt_piv=3000 us, 1.485 mC).
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(27488u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(camera_last()->plan.frame_count == 12u);

        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(37000.0f / 27488.0f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        CHECK(exp_prof.count == 11u && exp_prof.width_us[0] == 15u &&
              exp_prof.t_rise_us[1] == 3000u && exp_fp.frame_count == 12u &&
              exp_fp.strobe_frames == 11u && exp_fp.bg_frame_index == 11u);
        CHECK(exp_prof.count * exp_prof.width_us[0] * 9u == 1485u);

        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(exp_prof.t_rise_us, exp_prof.width_us, exp_prof.gap_us,
                                     exp_prof.count, strobe_profile_duration_us(&exp_prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.n_watched == 4u && wp.next_unwatched_rise_us >= 34000u);
        CHECK(v180_movie_from_cam_wait(&exp_prof, &exp_fp, &wp));

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(!r->refined.speed_valid && (r->refined.quality & DQ_NO_CROSSING) != 0u &&
              (r->refined.quality & (DQ_WINDOW_CLIP | DQ_SATURATED | DQ_NO_ADC | DQ_RING_LAPPED)) == 0u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);
        CHECK(r->det_ev.cmp_transit_us >= 27400u && r->det_ev.cmp_transit_us <= 27600u);
        CHECK(r->used_fallback && r->lut_bin == STROBE_LUT_NO_BIN);
        CHECK(r->profile_requested == SHOT_PROF_REQ_SHORT &&
              r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_PUTTER &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID);
        CHECK(r->pulses_fired == 11u && r->profile.t_rise_us[1] == 3000u);
        for (uint32_t k = 0u; k < 11u; k++) CHECK(r->profile.width_us[k] == 15u);
        CHECK(r->frame_plan.frame_count == 12u && r->frame_plan.strobe_frames == 11u &&
              r->frame_plan.bg_frame_index == 11u);
    }

    // 2. Same non-clipped slow putt with piv_mode=0 -> legacy 6-pulse 35 us UPSTREAM_PUTTER.
    {
        g_legacy_1frame = true;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(27488u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_profile_t putter;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_PUTTER_WIDTH_US, &putter)
              == STROBE_BURST_OK);
        CHECK(complete_live_profile_from_cam_wait(&putter, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback);
        CHECK((r->refined.quality & DQ_WINDOW_CLIP) == 0u &&
              r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_PUTTER &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID);
        CHECK(r->pulses_fired == 6u && r->profile.width_us[0] == 35u &&
              r->frame_plan.frame_count == 1u);
    }

    // 3. Ultra-slow drift (v_cmp = 0.20 m/s < 0.4 * putter_vmin), genuine chip
    //    (v_cmp = 5.0 m/s >= putter_vmax), and path <= 0 MUST NOT trigger a 12-frame
    //    putter movie: all three stay on SHORT @ 10.0 m/s (4 x 10 us, 5 frames, dt_piv=700 us).
    {
        const struct { float path_mm; uint32_t dur_us; } chip_cases[3] = {
            {  5.0f, 25000u }, // v_cmp = 0.20 m/s < 0.4 m/s (ultra-slow hand/club drift)
            { 37.0f,  7400u }, // v_cmp = 5.00 m/s >= 4.0 m/s (genuine slow chip)
            {  0.0f, 25000u }, // path_mm <= 0.0f guard
        };
        strobe_profile_t chip_prof; strobe_frame_plan_t chip_fp;
        CHECK(strobe_plan_multiframe(10.0f, &mf, &chip_prof, &chip_fp) == STROBE_PLAN_OK);
        CHECK(chip_prof.count == 4u && chip_prof.width_us[0] == 10u &&
              chip_prof.t_rise_us[1] == 700u && chip_fp.frame_count == 5u);

        for (unsigned ci = 0u; ci < 3u; ci++) {
            g_legacy_1frame = false;
            reset_all(true);
            g_path_mm = chip_cases[ci].path_mm;
            CHECK(arm_and_prove_live_gate(93u));
            shot_cfg_t cfg; shot_cfg_default(&cfg);
            cfg.pattern_mode = STROBE_PAT_SHORT;
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());

            inject_bimodal_pass(chip_cases[ci].dur_us, 1200u, false);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            g_sm[1][0].tx = 0u;
            CHECK(complete_live_profile_from_cam_wait(&chip_prof, WAVE_HEALTHY));

            const shot_result_t *r = shot_last_ref();
            CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback);
            CHECK((r->refined.quality & DQ_WINDOW_CLIP) == 0u &&
                  (r->refined.quality & DQ_NO_CROSSING) != 0u);
            CHECK(r->profile_requested == SHOT_PROF_REQ_SHORT &&
                  r->profile_executed == SHOT_PROF_EXEC_SHORT &&
                  r->fallback_reason == SHOT_FB_SPEED_INVALID);
            CHECK(r->pulses_fired == 4u && r->profile.width_us[0] == 10u &&
                  r->profile.t_rise_us[1] == 700u && r->frame_plan.frame_count == 5u);
        }
    }

    // 4. v_cmp in [0.4 * putter_vmin, STROBE_PIV_V_MIN_MPS) clamps cleanly to 0.5 m/s.
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 11.0f; // 11 mm / 25 ms = 0.44 m/s -> clamped to STROBE_PIV_V_MIN_MPS (0.5)
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(25000u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(STROBE_PIV_V_MIN_MPS, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(exp_prof.t_rise_us, exp_prof.width_us, exp_prof.gap_us,
                                     exp_prof.count, strobe_profile_duration_us(&exp_prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(v180_movie_from_cam_wait(&exp_prof, &exp_fp, &wp));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback &&
              r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_PUTTER &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID &&
              r->pulses_fired == 11u && r->profile.width_us[0] == 15u &&
              r->frame_plan.frame_count == 12u);
    }

    // 5. Narrow interval crossing 4.0 m/s now plans cleanly (|15 - 10| = 5 <= iv_wdiff_us=10).
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 25.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(4.0f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        cam_rx_push(CAM_WORD_TIMEOUT);
        pitrac_service(); pitrac_service();

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_CAM_TIMEOUT);
        CHECK(r->refined.speed_valid &&
              r->refined.speed_lo_mps < 4.0f && r->refined.speed_hi_mps >= 4.0f);
        CHECK(!r->interval_rejected && !r->used_fallback &&
              r->fallback_reason == SHOT_FB_NONE &&
              r->profile_executed == SHOT_PROF_EXEC_NONE);
        CHECK((r->evidence_flags & SHOT_EV_SPEED_CERTIFIED) != 0u);
        CHECK(r->frame_plan.frame_count == 10u && r->profile.count == 9u &&
              r->profile.t_rise_us[1] == 3000u &&
              r->profile.width_us[0] == (r->refined.speed_mps < 4.0f ? 15u : 10u));
    }
    return true;
}

// 1.82 / 1.87: ROI-ready piv_period_us parameter bounds (2500..25000), scaled crossovers in
//              plan_interval_consistent_piv(), live 7550 us 20 m/s movie PIV + 2 m/s slow putt
//              past ADC0 dead zone, and > 30.72 ms slow transit keeping quiet adc_baseline +
//              SHOT_FB_WINDOW_CLIP_PUTTER routing.
static bool v182_roi_piv_period_cli_interval_and_slow_putt(void) {
    // 1. Parameter floor bounds: 8350 / 7550 / 4500 / 3300 / 2500 accepted; 2499 / 25001 rejected.
    {
        g_legacy_1frame = false;
        reset_all(true);
        const shot_param_desc_t *dp = shot_param_find("piv_period_us");
        CHECK(dp != NULL);
        CHECK(shot_param_set_u32(dp, 2499u) == SHOT_PARAM_ERR_RANGE);
        CHECK(shot_param_set_u32(dp, 25001u) == SHOT_PARAM_ERR_RANGE);
        CHECK(shot_proto()->piv_period_us == STROBE_PIV_PERIOD_DEFAULT_US);
        CHECK(shot_param_set_u32(dp, 8350u) == SHOT_PARAM_OK && shot_proto()->piv_period_us == 8350u);
        CHECK(shot_param_set_u32(dp, 7550u) == SHOT_PARAM_OK && shot_proto()->piv_period_us == 7550u);
        CHECK(shot_param_set_u32(dp, 4500u) == SHOT_PARAM_OK && shot_proto()->piv_period_us == 4500u);
        CHECK(shot_param_set_u32(dp, 3300u) == SHOT_PARAM_OK && shot_proto()->piv_period_us == 3300u);
        CHECK(shot_param_set_u32(dp, 2500u) == SHOT_PARAM_OK && shot_proto()->piv_period_us == 2500u);
    }

    // 2. plan_interval_consistent_piv() at 7550 us (v_extra_f1=18.28, v_fast=27.42 m/s):
    //    - 18.0 m/s straddles old 18.0 boundary -> NOW ACCEPTED (no regime change at 7550 us)!
    //    - 20.0 m/s -> fires live multi-frame MOVIE PIV (4 strobe + 1 BG = 5 frames)!
    //    - 18.28 m/s (v_extra_f1) and 27.42 m/s (v_fast) -> REJECTED as interval-uncertain!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 25.0f;
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 7550u) == SHOT_PARAM_OK);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.fast_trigger = false; // Normal-Path FWHM interval check
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(18.0f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        cam_rx_push(CAM_WORD_TIMEOUT);
        pitrac_service(); pitrac_service();
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_CAM_TIMEOUT);
        CHECK(r->refined.speed_valid &&
              r->refined.speed_lo_mps < 18.0f && r->refined.speed_hi_mps >= 18.0f);
        CHECK(!r->interval_rejected && !r->used_fallback &&
              (r->evidence_flags & SHOT_EV_SPEED_CERTIFIED) != 0u);
        CHECK((r->frame_plan.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u &&
              r->frame_plan.frame_period_us == 7550u);
    }

    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 25.0f;
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 7550u) == SHOT_PARAM_OK);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.fast_trigger = false; // Normal-Path FWHM refinement check
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(20.0f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        mf.period_us = 7550u;
        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(20.0f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        CHECK((exp_fp.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u && exp_fp.strobe_frames >= 3u);
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && !r->used_fallback && !r->interval_rejected);
        CHECK((r->frame_plan.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u &&
              r->frame_plan.frame_period_us == 7550u &&
              r->frame_plan.strobe_frames >= 3u &&
              r->pulses_fired == exp_prof.count);
    }

    {
        float vf1 = 0.0f, vfast = 0.0f;
        strobe_multiframe_crossovers(7550u, &vf1, &vfast);
        const float crossings[2] = { vf1, vfast };
        for (unsigned ci = 0u; ci < 2u; ci++) {
            g_legacy_1frame = false;
            reset_all(true);
            g_path_mm = 25.0f;
            CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 7550u) == SHOT_PARAM_OK);
            CHECK(arm_and_prove_live_gate(93u));
            shot_cfg_t cfg; shot_cfg_default(&cfg);
            cfg.pattern_mode = STROBE_PAT_SHORT;
            cfg.fast_trigger = false; // Normal-Path FWHM crossover rejection check
            shot_set_cfg(&cfg);
            CHECK(arm_live_and_settle());

            inject_ball_pass_ex(crossings[ci], 2000.0);
            pitrac_service();
            CHECK(pump_ring_wait_to_cam_wait());
            cam_rx_push(CAM_WORD_TIMEOUT);
            pitrac_service(); pitrac_service();
            const shot_result_t *r = shot_last_ref();
            CHECK(r && r->end == SHOT_END_CAM_TIMEOUT);
            CHECK(r->refined.speed_lo_mps < crossings[ci] &&
                  r->refined.speed_hi_mps >= crossings[ci]);
            CHECK(r->interval_rejected && r->fallback_reason == SHOT_FB_INTERVAL_UNCERTAIN);
            CHECK((r->evidence_flags & SHOT_EV_SPEED_CERTIFIED) == 0u);
        }
    }

    // 3. Live 7550 us slow putt (2.0 m/s) executes past ADC0 28-34 ms dead zone cleanly!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.1f;
        g_idle_ch5_code = 9u;
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 7550u) == SHOT_PARAM_OK);
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        for (int i = 0; i < 6; i++) { sim_advance_us(2000u); pitrac_service(); }

        inject_ball_pass_ex(2.0f, 1200.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        mf.period_us = 7550u;
        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(2.0f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(exp_prof.t_rise_us, exp_prof.width_us, exp_prof.gap_us,
                                     exp_prof.count, strobe_profile_duration_us(&exp_prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        CHECK(!wp.full_burst && wp.next_unwatched_rise_us >= 34000u);
        CHECK(v180_movie_from_cam_wait(&exp_prof, &exp_fp, &wp));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(r->refined.adc_baseline == 9u);
        CHECK(r->frame_plan.frame_period_us == 7550u && r->pulses_fired == exp_prof.count);
    }

    // 4. Live > 30.72 ms very slow transit (1.0 m/s, HPF_TRACK, quiet floor = 9):
    //    preserves SHOT_FB_WINDOW_CLIP_PUTTER routing AND reports true quiet adc_baseline == 9!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.1f;
        g_idle_ch5_code = 9u;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        for (int i = 0; i < 6; i++) { sim_advance_us(2000u); pitrac_service(); }

        inject_ball_pass_ex(1.0f, 1200.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        cam_rx_push(CAM_WORD_TIMEOUT);
        pitrac_service(); pitrac_service();
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_CAM_TIMEOUT);
        CHECK((r->refined.quality & (DQ_WINDOW_CLIP | DQ_NO_CROSSING)) ==
              (DQ_WINDOW_CLIP | DQ_NO_CROSSING));
        CHECK(r->refined.adc_baseline == 9u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);
        CHECK(r->used_fallback && r->fallback_reason == SHOT_FB_WINDOW_CLIP_PUTTER &&
              r->profile_executed == SHOT_PROF_EXEC_NONE); // CAM_TIMEOUT -> none executed
    }
    return true;
}

static uint64_t g_v183_click_t0_us = 0u;
static uint16_t synth_v183_soft_click_ch7(uint64_t t_us) {
    const uint64_t idx = t_us / 8u;
    const uint16_t quiet = (uint16_t)(2048u + ((idx & 1u) ? 1u : 0u) - ((idx & 1u) ? 0u : 1u));
    if (g_v183_click_t0_us != 0u &&
        t_us >= g_v183_click_t0_us && t_us < g_v183_click_t0_us + 512u) {
        return (uint16_t)(2048u + ((idx & 1u) ? 11u : 0u) - ((idx & 1u) ? 0u : 11u));
    }
    return quiet;
}

// One actual pre-fall sample; a much louder rail during quiet confirmation
// must not replace it, even when emission comes in a different batch.
static unsigned g_v183_post_fall_samples;
static uint16_t synth_v183_fall_ch7(uint64_t t_us) {
    const uint64_t fall = g_v175_bimodal_t0_us + g_v175_bimodal_dur_us;
    if (t_us >= fall + 8u) {
        g_v183_post_fall_samples++;
        return 4095u;
    }
    return (t_us < fall && t_us + 8u >= fall) ? 2176u : 2048u;
}

// 1.83: Calibrated Schmitt-speed PIV fallback (750 <= cmp_transit_us < 5000 us),
//       boundary retention (< 750 us fast whiff -> UPSTREAM_DRIVER, OBSERVED_CLIPPED &
//       piv_mode=0 unchanged), refine_reject_mask + reject_peak_dev + passive SHOT_MIC_LOG
//       ~224 ms STA/LTA packed into LINK_SHOT_FRAMES[35..47] without firing mic backup.
static bool v183_schmitt_cmp_piv_fallback_and_passive_stalta_wire(void) {
    uint8_t rsp[LINK_MAX_PAYLOAD];

    // 1. piv_mode=1 + SHORT + KNOWN_CLEAN + DQ_NO_CROSSING at cmp_transit_us ~= 4064 us (~14.4 m/s):
    //    schedules multi-frame PIV (SHOT_PROF_EXEC_SHORT, used_fallback=true, SPEED_INVALID,
    //    frame_count >= 4) instead of 2-frame UPSTREAM_DRIVER; LINK_SHOT_FRAMES[35..36, 46..47]
    //    carry NOT_UNIMODAL and reject_peak_dev > 0 while adc_peak == 0.
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(shot_proto()->piv_mode == 1u);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(4064u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());

        const shot_result_t *r0 = NULL;
        // Complete the planned multi-frame PIV schedule cleanly (Phase A + optional Phase B)
        const uint32_t cmp_est = 4064u;
        const float v_exp = (1.584f * 37.0f * 1000.0f) / (float)cmp_est;
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(v_exp, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        CHECK(exp_fp.frame_count >= 4u);
        strobe_watch_plan_t wp;
        CHECK(strobe_live_watch_plan(exp_prof.t_rise_us, exp_prof.width_us, exp_prof.gap_us,
                                     exp_prof.count, strobe_profile_duration_us(&exp_prof),
                                     STROBE_LIVE_WATCH_MAX_US, &wp));
        if (wp.full_burst) {
            g_sm[1][0].tx = 0u;
            CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));
        } else {
            CHECK(v180_movie_from_cam_wait(&exp_prof, &exp_fp, &wp));
        }
        r0 = shot_last_ref();
        CHECK(r0 && r0->end == SHOT_END_FIRED && r0->strobe.live_fired);
        CHECK(!r0->refined.speed_valid && (r0->refined.quality & DQ_NO_CROSSING) != 0u);
        CHECK(r0->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);
        CHECK(r0->refined.adc_peak == 0u);
        CHECK((r0->refined.refine_reject_mask & DETECT_REJ_NOT_UNIMODAL) != 0u);
        CHECK(r0->refined.reject_peak_dev >= 1100u);
        CHECK(r0->det_ev.cmp_transit_us >= 3950u && r0->det_ev.cmp_transit_us <= 4150u);
        CHECK(r0->used_fallback && r0->lut_bin == STROBE_LUT_NO_BIN);
        CHECK(r0->profile_requested == SHOT_PROF_REQ_SHORT &&
              r0->profile_executed == SHOT_PROF_EXEC_SHORT &&
              r0->fallback_reason == SHOT_FB_SPEED_INVALID);
        CHECK(r0->frame_plan.frame_count >= 4u);
        CHECK((r0->frame_plan.flags & SHOT_FRAME_F_MOVIE_MODE) != 0u);

        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        CHECK(u16_le(&rsp[35]) == r0->refined.refine_reject_mask &&
              (u16_le(&rsp[35]) & DETECT_REJ_NOT_UNIMODAL) != 0u);
        CHECK(u16_le(&rsp[46]) == r0->refined.reject_peak_dev && u16_le(&rsp[46]) >= 1100u);
    }

    // 2. Boundary: cmp_transit_us ~= 317 us (< 750 us fast whiff) with piv_mode=1
    //    MUST still route to SHOT_PROF_EXEC_UPSTREAM_DRIVER (fixed 2-frame PIV + BG = 3 frames)!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(317u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t fixed_prof; strobe_frame_plan_t fixed_fp;
        CHECK(strobe_plan_multiframe_fixed(&mf, &fixed_prof, &fixed_fp) == STROBE_PLAN_OK);
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&fixed_prof, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback);
        CHECK(r->det_ev.cmp_transit_us >= 250u && r->det_ev.cmp_transit_us < 750u);
        CHECK(r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID &&
              r->frame_plan.frame_count == 3u && r->frame_plan.strobe_frames == 2u);
    }

    // 2b. Split confirmation (256 us vs 160 us service steps), exact 8 us
    // lead on the sample grid, 128 * 16 * 256 / 512 = 1024 Q8.
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.mic_mode = SHOT_MIC_LOG;
        cfg.mic_diag = true;
        cfg.quiet_us = 256u;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        for (int i = 0; i < 40; i++) {
            sim_advance_us(1000u);
            pitrac_service();
        }
        g_v183_post_fall_samples = 0u;
        g_armed_ch7_fn = synth_v183_fall_ch7;
        inject_bimodal_pass(317u, 1200u, false);
        g_armed_ch7_fn = NULL;
        CHECK(g_v183_post_fall_samples >= 32u);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t prof; strobe_frame_plan_t fp;
        CHECK(strobe_plan_multiframe_fixed(&mf, &prof, &fp) == STROBE_PLAN_OK);
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&prof, WAVE_HEALTHY));
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        CHECK(u16_le(&rsp[37]) == 1024u && u16_le(&rsp[39]) == 128u);
        CHECK(u32_le(&rsp[41]) == 8u);
        CHECK(rsp[45] == (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT));
    }

    // 3. Passive SHOT_MIC_LOG with soft 11-count 0.5 ms click at ~120 ms pre-t_fall:
    //    populates LINK_SHOT_FRAMES[37..45] (WARMED|HIT, stalta_q8 >= 768, peak_dev >= 10,
    //    lead_us ~= 120 ms) WITHOUT firing any acoustic backup trigger!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.mic_mode     = SHOT_MIC_LOG;
        cfg.mic_diag     = true;
        cfg.fast_trigger = false; // Normal-Path exact 25.0 m/s FWHM profile check
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_v183_click_t0_us = 0u;
        g_armed_ch7_fn     = synth_v183_soft_click_ch7;
        // Warm up STA/LTA for > 40 ms (> 4096 groups @ 125 ksps) while armed
        for (int i = 0; i < 45; i++) {
            sim_advance_us(1000u);
            pitrac_service();
        }
        CHECK(shot_state() == SHOT_ARMED);
        // Inject soft 11-count 0.5 ms click, wait ~120 ms -> MUST stay SHOT_ARMED (passive only!)
        g_v183_click_t0_us = g_ring_sim_us + 200u;
        for (int i = 0; i < 118; i++) {
            sim_advance_us(1000u);
            pitrac_service();
            CHECK(shot_state() == SHOT_ARMED);
        }
        // Now trigger a clean optical ball pass (~120 ms after the click)
        inject_ball_pass_ex(25.0f, 1800.0);
        g_armed_ch7_fn     = NULL;
        g_v183_click_t0_us = 0u;
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t exp_prof; strobe_frame_plan_t exp_fp;
        CHECK(strobe_plan_multiframe(25.0f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && !r->mic_backup_triggered && !r->mic_only_triggered);
        CHECK(r->trigger_source == SHOT_TRIG_SRC_OPTICAL &&
              r->mic_decision == SHOT_MIC_DEC_DIAG_LOG_ONLY);
        CHECK(r->refined.refine_reject_mask == 0u && r->refined.reject_peak_dev == 0u);
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        const uint16_t rej_m  = u16_le(&rsp[35]);
        const uint16_t q8     = u16_le(&rsp[37]);
        const uint16_t pdev   = u16_le(&rsp[39]);
        const int32_t  lead   = (int32_t)u32_le(&rsp[41]);
        const uint8_t  mflags = rsp[45];
        const uint16_t rpk    = u16_le(&rsp[46]);
        CHECK(rej_m == 0u && rpk == 0u);
        CHECK(q8 >= DETECT_MIC_STALTA_HIT_Q8);
        CHECK(pdev >= 10u && pdev <= 12u);
        CHECK(lead >= 115000 && lead <= 126000);
        CHECK((mflags & (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT)) ==
              (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT));
    }

    // 4. OBSERVED_CLIPPED at cmp_transit_us ~= 4064 us still uses UPSTREAM_DRIVER (Review 06),
    //    and piv_mode=0 at cmp_transit_us ~= 4064 us still uses legacy 1-frame UPSTREAM_DRIVER.
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.mic_mode     = SHOT_MIC_OFF;
        cfg.mic_diag     = false;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(4064u, 4500u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_multiframe_cfg_t mf; strobe_multiframe_cfg_default(&mf);
        strobe_profile_t fixed_prof; strobe_frame_plan_t fixed_fp;
        CHECK(strobe_plan_multiframe_fixed(&mf, &fixed_prof, &fixed_fp) == STROBE_PLAN_OK);
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&fixed_prof, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback);
        CHECK(r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              r->fallback_reason == SHOT_FB_SATURATED_CLIP);
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        // SHOT_MIC_OFF leaves STA/LTA bytes [37..45] all zero
        for (size_t i = 37u; i <= 45u; i++) CHECK(rsp[i] == 0u);
    }

    {
        g_legacy_1frame = true;
        reset_all(true);
        g_path_mm = 37.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(shot_proto()->piv_mode == 0u);
        CHECK(arm_live_and_settle());

        inject_bimodal_pass(4064u, 1200u, false);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        strobe_profile_t drv;
        CHECK(strobe_build_upstream(STROBE_UPSTREAM_DRIVER, STROBE_D8_PULSE0_US, &drv) == STROBE_BURST_OK);
        CHECK(complete_live_profile_from_cam_wait(&drv, WAVE_HEALTHY));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->used_fallback && r->pulses_fired == 8u);
        CHECK(r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER &&
              r->fallback_reason == SHOT_FB_SPEED_INVALID);
    }

    return true;
}

static uint64_t g_v185_click_t0_us = 0u;
static uint16_t g_v185_click_amp   = 0u;
static uint16_t synth_v185_stalta_ch7(uint64_t t_us) {
    const int16_t floor = ((t_us >> 3) & 1u) ? 4 : -4;
    if (g_v185_click_amp > 0u && t_us >= g_v185_click_t0_us && t_us < g_v185_click_t0_us + 600u) {
        const uint64_t k = (t_us - g_v185_click_t0_us) / 8u;
        const int16_t sgn = ((k / 3u) & 1u) ? 1 : -1;
        return (uint16_t)(2048 + sgn * (int16_t)g_v185_click_amp);
    }
    return (uint16_t)(2048 + floor);
}

// 1.85 (FW-1): Full end-to-end LIVE beam-off MIC_ONLY putt mode:
//   - Strict beam-off enforcement (refuses arm with beam ON; disarms if beam turned ON)
//   - Live STA/LTA warmup (~197 ms / 6 epochs), noise rejection (pk=15 < 20), soft putt
//     trigger (pk=76, ratio>=3.0x)
//   - 12-frame (11 strobe x 15 us + 1 BG) slow-movie PIV at 8350 us with Phase A/B tail
//   - Populates LINK_SHOT_FRAMES (0x0B) mic_stalta telemetry cleanly on MIC_ONLY
static bool v185_run_putter_movie(uint32_t period_us, uint32_t watched) {
    g_legacy_1frame = false;
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), period_us) == SHOT_PARAM_OK);

    shot_runtime_cfg_t rt;
    shot_get_runtime_cfg(&rt);
    rt.mic_mode       = SHOT_MIC_ONLY;
    rt.mic_backup_pat = SHOT_MIC_PAT_PUTTER;
    shot_set_runtime_cfg(&rt);
    CHECK(shot_mic_det_effective() == SHOT_MIC_DET_STALTA);

    // 1. Beam ON refuses arm cleanly.
    beam_enable(true);
    CHECK(!shot_arm_live() && shot_state() == SHOT_IDLE);
    beam_enable(false);

    // 2. Arm LIVE beam-off; verify beam turned ON mid-settling disarms immediately.
    g_v185_click_amp = 0u;
    g_armed_ch7_fn   = synth_v185_stalta_ch7;
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING && !beam_enabled());
    beam_enable(true);
    sim_advance_us(1000u);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE &&
          shot_last_disarm()->reason == SHOT_DISARM_SETTLE_HOLD_LOST);
    CHECK(!beam_enabled() && !strobe_live_armed());
    sim_advance_us(25000u);
    pitrac_service();
    CHECK(arm_and_prove_live_gate(93u));

    // 3. Clean LIVE arm -> wait >= 6 epochs (~200 ms) quiet STA/LTA warmup.
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING && !beam_enabled());
    for (int i = 0; i < 120 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_SETTLING); // still warming at 120 ms (< 6 epochs)!
    for (int i = 0; i < 150 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED && shot_armed_live() && !beam_enabled());

    // 4. Noise below min_dev (pk=15 < 20) does NOT trigger (8 us-aligned steps!).
    g_v185_click_t0_us = g_ring_sim_us + 200u;
    g_v185_click_amp   = 15u;
    for (int i = 0; i < 15; i++) { sim_advance_us(504u); pitrac_service(); }
    CHECK(shot_state() == SHOT_ARMED);

    // 5. Soft putt click (pk=76, ratio >> 3.0x) triggers LIVE 12-frame 15 us slow-movie PIV!
    g_v185_click_t0_us = g_ring_sim_us + 200u;
    g_v185_click_amp   = 76u;
    for (int i = 0; i < 20 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(504u);
        pitrac_service();
    }
    CHECK(shot_state() != SHOT_ARMED);
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(!beam_enabled());

    strobe_multiframe_cfg_t mf;
    strobe_multiframe_cfg_default(&mf);
    mf.period_us = period_us;
    strobe_profile_t prof;
    strobe_frame_plan_t fp;
    CHECK(strobe_plan_multiframe_putter(&mf, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(prof.count == 11u && fp.frame_count == 12u && fp.bg_frame_index == 11u);
    CHECK(camera_last()->plan.frame_count == 12u);

    strobe_watch_plan_t wp;
    CHECK(strobe_live_watch_plan(prof.t_rise_us, prof.width_us, prof.gap_us,
                                 prof.count, strobe_profile_duration_us(&prof),
                                 STROBE_LIVE_WATCH_MAX_US, &wp));
    CHECK(!wp.full_burst && wp.n_watched == watched);
    CHECK(v180_movie_from_cam_wait(&prof, &fp, &wp));

    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->mic_only_triggered);
    CHECK(r->arm_beam_applied_pm == 0u && r->trig_beam_applied_pm == 0u);
    CHECK(r->profile_requested == SHOT_PROF_REQ_MIC_PUTTER &&
          r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_PUTTER);
    CHECK(r->pulses_fired == 11u && r->frame_plan.frame_count == 12u &&
          r->frame_plan.strobe_frames == 11u && r->frame_plan.bg_frame_index == 11u);

    // 6. Verify LINK_SHOT_FRAMES (0x0B) carries populated mic_stalta telemetry on MIC_ONLY!
    uint8_t rsp[LINK_MAX_PAYLOAD];
    const size_t n = link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp);
    CHECK(n == LINK_SHOT_FRAMES_BYTES);
    CHECK(rsp[10] == 12u && rsp[11] == 11u && rsp[13] == 11u && rsp[34] == 11u);
    const uint16_t m_q8  = (uint16_t)((uint16_t)rsp[37] | ((uint16_t)rsp[38] << 8));
    const uint16_t m_pk  = (uint16_t)((uint16_t)rsp[39] | ((uint16_t)rsp[40] << 8));
    const uint8_t  m_flg = rsp[45];
    CHECK(m_q8 >= 768u && m_pk >= 76u);
    CHECK((m_flg & (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT)) ==
          (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT));

    g_armed_ch7_fn = NULL;
    return true;
}

static bool v185_fw1_mic_only_stalta_putter_movie(void) {
    CHECK(v185_run_putter_movie(8350u, 5u));
    CHECK(v185_run_putter_movie(5600u, 6u)); // adjusted hold0; first tail precisely at 34 ms
    return true;
}

static bool v185_fw1_mic_capture_beam_loss(void) {
    g_legacy_1frame = false;
    reset_all(true);
    shot_runtime_cfg_t rt;
    shot_get_runtime_cfg(&rt);
    rt.mic_mode = SHOT_MIC_ONLY;
    rt.mic_backup_pat = SHOT_MIC_PAT_PUTTER;
    shot_set_runtime_cfg(&rt);
    CHECK(shot_param_set_u32(shot_param_find("mic_stalta_q8"), 384u) == SHOT_PARAM_OK);
    g_v185_click_amp = 0u;
    g_armed_ch7_fn = synth_v185_stalta_ch7;
    CHECK(shot_arm(true));
    for (int i = 0; i < 270 && shot_state() == SHOT_SETTLING; ++i) {
        sim_advance_us(1000u); pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED && !beam_enabled());
    // Trigger in the first 256-sample batch of a 4.5 ms backlog. Only
    // the first ~18 impact samples contribute to the causal measurement.
    g_v185_click_t0_us = g_ring_sim_us + 1904u;
    g_v185_click_amp = 21u;
    sim_advance_us(4504u); pitrac_service();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    beam_enable(true);
    pitrac_service();
    CHECK(!beam_enabled() && !camera_trigger_is_high());
    pitrac_service();
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_ABORTED && (r->evidence_flags & SHOT_EV_BEAM_EVER_ON_ARMED));
    uint8_t rsp[LINK_MAX_PAYLOAD];
    CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
    CHECK(u16_le(&rsp[37]) >= 384u && u16_le(&rsp[37]) < DETECT_MIC_STALTA_HIT_Q8);
    CHECK((rsp[45] & DETECT_MIC_STALTA_F_HIT) == 0u); // passive HIT is always >= 3x
    // Count the service pass itself as well as the scheduled DMA backlog.
    // The ratio grows through the last sample of the first batch, roughly
    // 120 us after the click starts (within one group of the ADC timestamp).
    const uint64_t click_age = r->det_ev.t_ref_us - g_v185_click_t0_us;
    const uint32_t lead = u32_le(&rsp[41]);
    CHECK(lead >= 2400u && click_age >= lead + 112u && click_age <= lead + 128u);
    return true;
}

// 1.85 (FW-2): LIVE optical shot with piv_pair2_us = 3000 at 35 mph (15.6 m/s)
// verifies LINK_SHOT_REPORT t_rise_us = [0, 700, 3700, ...] and LINK_SHOT_FRAMES
// pulse_frame_idx = [0, 1, 1, 2, ...], plus no false interval rejection across
// old v_fast = 24.79 m/s when pair2_us > 0.
static bool v185_fw2_piv_pair2_wire_and_interval(void) {
    g_legacy_1frame = false;
    reset_all(true);
    g_path_mm = 37.0f;
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 8350u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("piv_pair2_us"), 3000u) == SHOT_PARAM_OK);

    shot_cfg_t cfg;
    shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_SHORT;
    cfg.fast_trigger = false; // Normal-Path FWHM interval check across v_fast & 9 m/s
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());

    // 1. 15.6 m/s (~34.9 mph) optical pass.
    inject_ball_pass_ex(15.6f, 1800.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    strobe_multiframe_cfg_t mf;
    strobe_multiframe_cfg_default(&mf);
    mf.period_us = 8350u;
    mf.pair2_us  = 3000u;
    strobe_profile_t exp_prof;
    strobe_frame_plan_t exp_fp;
    CHECK(strobe_plan_multiframe(15.6f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
    g_sm[1][0].tx = 0u;
    CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));

    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && !r->interval_rejected);
    CHECK(r->profile.count >= 4u);
    CHECK(r->profile.t_rise_us[0] == 0u && r->profile.t_rise_us[1] == 700u &&
          r->profile.t_rise_us[2] == 3700u);

    // Check LINK_SHOT_REPORT (0x04) t_rise_us & LINK_SHOT_FRAMES (0x0B) pulse_frame_idx!
    uint8_t rsp[LINK_MAX_PAYLOAD];
    const size_t n_rep = link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp);
    CHECK(n_rep >= 47u + 8u * 4u && rsp[46] >= 4u);
    CHECK(u32_le(&rsp[47u + 0u * 8u]) == 0u &&
          u32_le(&rsp[47u + 1u * 8u]) == 700u &&
          u32_le(&rsp[47u + 2u * 8u]) == 3700u);

    const size_t n_fr = link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp);
    CHECK(n_fr == LINK_SHOT_FRAMES_BYTES);
    // Packed 4-bit nibbles at rsp[18..25]: [0]=0, [1]=1, [2]=1, [3]=2
    CHECK((rsp[18] & 0x0Fu) == 0u && ((rsp[18] >> 4) & 0x0Fu) == 1u);
    CHECK((rsp[19] & 0x0Fu) == 1u && ((rsp[19] >> 4) & 0x0Fu) == 2u);

    // 2. 24.8 m/s (~55.5 mph) straddling old v_fast = 24.79 m/s: MUST NOT be falsely
    //    interval-rejected when piv_pair2_us = 3000!
    sim_advance_us(150000u);
    CHECK(arm_live_and_settle());
    inject_ball_pass_ex(24.8f, 1800.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(strobe_plan_multiframe(24.8f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
    g_sm[1][0].tx = 0u;
    CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && !r->interval_rejected);
    CHECK(r->profile.t_rise_us[0] == 0u && r->profile.t_rise_us[1] == 700u &&
          r->profile.t_rise_us[2] == 3700u);
    CHECK(r->frame_plan.pulse_frame_idx[0] == 0u && r->frame_plan.pulse_frame_idx[1] == 1u &&
          r->frame_plan.pulse_frame_idx[2] == 1u);

    // 3. 5000 us crosses the overlap threshold at 9 m/s. A 4500 us
    // frame cannot contain p2 at ANY speed, so both endpoints match.
    // At 8350 us the same interval really does straddle two schedules.
    for (unsigned fits = 0u; fits < 2u; ++fits) {
        reset_all(true);
        g_path_mm = 25.0f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_set_cfg(&cfg);
        CHECK(shot_param_set_u32(shot_param_find("piv_max_frames"), 3u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), fits ? 8350u : 4500u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("piv_pair2_us"), 5000u) == SHOT_PARAM_OK);
        CHECK(arm_live_and_settle());
        inject_ball_pass_ex(9.0f, 2000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        cam_rx_push(CAM_WORD_TIMEOUT);
        pitrac_service(); pitrac_service();
        r = shot_last_ref();
        CHECK(r && r->refined.speed_lo_mps < 9.0f && r->refined.speed_hi_mps >= 9.0f);
        CHECK(r->interval_rejected == (fits != 0u));
        if (!fits) CHECK(r->profile.count == 2u && r->profile.t_rise_us[1] == 700u);
    }
    return true;
}

// 1.86: Outdoor Shutter Mode end-to-end live sequencer checks:
//   - STROBE_PAT_LUT + piv_mode=1 + outdoor NEVER emits a 42-45 ms 1-frame LUT
//     burst (routes to multi-frame Outdoor with hold_rest_us == 120 and exact
//     LINK_SHOT_FRAMES 0x0B wire values);
//   - STROBE_PAT_LUT + piv_mode=1 + indoor preserves 1-frame compiled LUT bin;
//   - piv_outdoor_max_hold0_us < piv_outdoor_hold_us returns SHOT_PARAM_ERR_PAIRED;
//   - shot_probe_start(15) clamps hold0_us to 120 us in Outdoor Mode (1500 us Indoor);
//   - Outdoor MIC_ONLY putt_12f at 7550 us widens to 8350 us (11+1 frames, zero dark holes).
static bool v186_outdoor_lut_guard_probe_clamp_and_wire(void) {
    reset_all(true);
    g_path_mm = 37.0f;
    CHECK(arm_and_prove_live_gate(93u));

    // 1. Paired invariant: piv_outdoor_max_hold0_us < piv_outdoor_hold_us -> SHOT_PARAM_ERR_PAIRED.
    CHECK(shot_param_set_u32(shot_param_find("piv_outdoor_hold_us"), 200u) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("piv_outdoor_max_hold0_us"), 199u) == SHOT_PARAM_ERR_PAIRED);
    CHECK(shot_proto()->piv_outdoor_max_hold0_us == STROBE_PIV_OUTDOOR_MAX_HOLD0_DEF_US);
    CHECK(shot_param_set_u32(shot_param_find("piv_outdoor_hold_us"), 120u) == SHOT_PARAM_OK);

    // 2. shot_probe_start(15) in Indoor Mode -> hold0_us == 1500 us.
    shot_probe_err_t perr = SHOT_PROBE_OK;
    CHECK(shot_probe_start(15u, &perr, NULL) && perr == SHOT_PROBE_OK);
    CHECK(pump_ring_wait_to_cam_wait());
    {
        strobe_profile_t p1;
        memset(&p1, 0, sizeof p1);
        p1.count = 1u; p1.width_us[0] = 15u; strobe_profile_finalize(&p1);
        CHECK(complete_live_short_burst_from_cam_wait(&p1));
    }
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->probe);
    CHECK(r->frame_plan.hold0_us == 1500u && r->cam_req.hold_us == 1500u);

    // 3. shot_probe_start(15) in Outdoor Mode -> clamped to piv_outdoor_hold_us (120 us)!
    CHECK(shot_param_set_u32(shot_param_find("piv_exposure_mode"), STROBE_PIV_EXP_OUTDOOR) == SHOT_PARAM_OK);
    sim_advance_us(1600000u);
    CHECK(shot_probe_start(15u, &perr, NULL) && perr == SHOT_PROBE_OK);
    CHECK(pump_ring_wait_to_cam_wait());
    {
        strobe_profile_t p1;
        memset(&p1, 0, sizeof p1);
        p1.count = 1u; p1.width_us[0] = 15u; strobe_profile_finalize(&p1);
        CHECK(complete_live_short_burst_from_cam_wait(&p1));
    }
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->probe);
    CHECK(r->frame_plan.hold0_us == 120u && r->cam_req.hold_us == 120u);

    // Explicit probe_hold_us = 100 us (< outdoor_hold_us) stays 100 us in Outdoor Mode.
    CHECK(shot_param_set_u32(shot_param_find("probe_hold_us"), 100u) == SHOT_PARAM_OK);
    sim_advance_us(1600000u);
    CHECK(shot_probe_start(15u, &perr, NULL) && perr == SHOT_PROBE_OK);
    CHECK(pump_ring_wait_to_cam_wait());
    {
        strobe_profile_t p1;
        memset(&p1, 0, sizeof p1);
        p1.count = 1u; p1.width_us[0] = 15u; strobe_profile_finalize(&p1);
        CHECK(complete_live_short_burst_from_cam_wait(&p1));
    }
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->probe && r->frame_plan.hold0_us == 100u);
    CHECK(shot_param_set_u32(shot_param_find("probe_hold_us"), SHOT_PROBE_CAM_HOLD_US) == SHOT_PARAM_OK);

    // 4. Outdoor LUT guard (D005): mode == STROBE_PAT_LUT + piv_mode=1 + outdoor at 40 m/s
    //    MUST route to multi-frame Outdoor (3 frames, hold_rest_us == 120, gap == 8230),
    //    NEVER 1-frame 45 ms LUT! Also verify shot.c panel trigger/disarm hooks.
    CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 8350u) == SHOT_PARAM_OK);
    shot_cfg_t cfg = *shot_cfg();
    cfg.pattern_mode = STROBE_PAT_LUT;
    shot_set_cfg(&cfg);
    sim_advance_us(150000u);
    CHECK(arm_live_and_settle());
    const uint32_t trig_before = g_panel_trig_notify_count;
    inject_ball_pass_ex(40.0f, 1800.0);
    pitrac_service();
    CHECK(g_panel_trig_notify_count == trig_before + 1u);
    CHECK(pump_ring_wait_to_cam_wait());

    strobe_multiframe_cfg_t mf;
    strobe_multiframe_cfg_default(&mf);
    mf.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    mf.period_us     = 8350u;
    strobe_profile_t exp_prof;
    strobe_frame_plan_t exp_fp;
    CHECK(strobe_plan_multiframe(40.0f, &mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
    g_sm[1][0].tx = 0u;
    CHECK(complete_live_profile_from_cam_wait(&exp_prof, WAVE_HEALTHY));

    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && !r->interval_rejected);
    CHECK(r->frame_plan.frame_count == 3u && r->frame_plan.strobe_frames == 2u &&
          r->frame_plan.bg_frame_index == 2u);
    CHECK(r->frame_plan.hold_rest_us == 120u && r->frame_plan.frame_gap_us == 8230u &&
          r->frame_plan.frame_period_us == 8350u && r->frame_plan.hold0_us <= 1500u);
    CHECK(r->profile.count == 3u && r->frame_plan.pulse_frame_idx[0] == 0u &&
          r->frame_plan.pulse_frame_idx[1] == 0u && r->frame_plan.pulse_frame_idx[2] == 1u);

    // Check LINK_SHOT_FRAMES (0x0B) wire encoding for Outdoor Mode!
    uint8_t rsp[LINK_MAX_PAYLOAD];
    const size_t n_fr = link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp);
    CHECK(n_fr == LINK_SHOT_FRAMES_BYTES);
    CHECK(rsp[10] == 3u && rsp[11] == 2u && rsp[13] == 3u);
    CHECK((uint16_t)(rsp[14] | ((uint16_t)rsp[15] << 8)) == 8230u);
    CHECK((uint16_t)(rsp[16] | ((uint16_t)rsp[17] << 8)) == 8350u);
    CHECK(u32_le(&rsp[26]) == r->frame_plan.hold0_us);
    CHECK(u32_le(&rsp[30]) == 120u);
    CHECK(rsp[34] == 2u);

    // 5. Indoor regression check: same STROBE_PAT_LUT + piv_mode=1 + indoor at 40 m/s
    //    still executes compiled 1-frame LUT bin 40 (5 pulses, frame_count == 1).
    CHECK(shot_param_set_u32(shot_param_find("piv_exposure_mode"), STROBE_PIV_EXP_INDOOR) == SHOT_PARAM_OK);
    sim_advance_us(150000u);
    CHECK(arm_live_and_settle());
    inject_ball_pass_ex(40.0f, 1800.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    {
        strobe_pattern_cfg_t lcfg;
        strobe_pattern_result_t lres;
        shot_fill_pattern_cfg(&lcfg, STROBE_PAT_LUT);
        CHECK(strobe_build_pattern(&lcfg, 40.0f, &lres) == STROBE_PLAN_OK);
        CHECK(complete_live_profile_from_cam_wait(&lres.profile, WAVE_HEALTHY));
    }
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && !r->used_fallback && r->lut_bin == 40u);
    CHECK(r->frame_plan.frame_count == 1u && r->profile.count == 5u);

    // 6. Outdoor MIC_ONLY putt_12f at 7550 us widens cleanly to 8350 us (11+1 frames,
    //    hold0 = 666 us, hold_rest = 120 us, gap = 8230 us, zero dark holes!).
    reset_all(true);
    beam_enable(false);
    CHECK(shot_param_set_u32(shot_param_find("piv_exposure_mode"), STROBE_PIV_EXP_OUTDOOR) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 7550u) == SHOT_PARAM_OK);
    {
        shot_runtime_cfg_t rt;
        shot_get_runtime_cfg(&rt);
        rt.mic_mode       = SHOT_MIC_ONLY;
        rt.mic_backup_pat = SHOT_MIC_PAT_PUTTER;
        shot_set_runtime_cfg(&rt);
    }
    g_v185_click_amp = 0u;
    g_armed_ch7_fn   = synth_v185_stalta_ch7;
    sim_advance_us(150000u);
    pitrac_service();
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    for (int i = 0; i < 270 && shot_state() == SHOT_SETTLING; i++) {
        sim_advance_us(1000u);
        pitrac_service();
    }
    CHECK(shot_state() == SHOT_ARMED);
    g_v185_click_t0_us = g_ring_sim_us + 200u;
    g_v185_click_amp   = 76u;
    for (int i = 0; i < 20 && shot_state() == SHOT_ARMED; i++) {
        sim_advance_us(504u);
        pitrac_service();
    }
    CHECK(shot_state() != SHOT_ARMED);
    CHECK(pump_ring_wait_to_cam_wait());

    strobe_multiframe_cfg_default(&mf);
    mf.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    mf.period_us     = 7550u;
    CHECK(strobe_plan_multiframe_putter(&mf, &exp_prof, &exp_fp) == STROBE_PLAN_OK);
    CHECK(exp_fp.frame_period_us == 8350u && exp_fp.hold0_us == 666u &&
          exp_fp.hold_rest_us == 120u && exp_fp.frame_gap_us == 8230u);
    strobe_watch_plan_t wp;
    CHECK(strobe_live_watch_plan(exp_prof.t_rise_us, exp_prof.width_us, exp_prof.gap_us,
                                 exp_prof.count, strobe_profile_duration_us(&exp_prof),
                                 STROBE_LIVE_WATCH_MAX_US, &wp));
    CHECK(!wp.full_burst && wp.n_watched == 4u);
    CHECK(v180_movie_from_cam_wait(&exp_prof, &exp_fp, &wp));
    r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_FIRED && r->mic_only_triggered);
    CHECK(r->pulses_fired == 11u && r->frame_plan.frame_count == 12u &&
          r->frame_plan.strobe_frames == 11u && r->frame_plan.bg_frame_index == 11u);
    CHECK(r->frame_plan.frame_period_us == 8350u && r->frame_plan.frame_gap_us == 8230u &&
          r->frame_plan.hold0_us == 666u && r->frame_plan.hold_rest_us == 120u);

    // Verify shot_arm(false) from SHOT_IDLE does NOT clear panel trigger latch
    // (preserves wake-rearm confirmation), while disarm from SHOT_SETTLING/ARMED DOES.
    const uint32_t clr0 = g_panel_trig_clear_count;
    CHECK(shot_state() == SHOT_IDLE && shot_arm(false));
    CHECK(g_panel_trig_clear_count == clr0);
    sim_advance_us(150000u);
    CHECK(shot_arm_live() && shot_state() == SHOT_SETTLING);
    CHECK(shot_arm(false) && shot_state() == SHOT_IDLE);
    CHECK(g_panel_trig_clear_count == clr0 + 1u);

    g_armed_ch7_fn = NULL;
    return true;
}

// Inspect the actual detected-shot decision and report, not an expected
// profile fed back into the simulation. Stop before emission on timeout.
static bool outdoor_lut_interval_case(float path, float v, uint32_t period,
                                     uint32_t fov, uint32_t pw, bool reject) {
    reset_all(true);
    g_path_mm = path;
    CHECK(arm_and_prove_live_gate(93u));
    CHECK(shot_cfg()->pattern_mode == STROBE_PAT_LUT && shot_proto()->piv_mode);
    CHECK(shot_param_set_u32(shot_param_find("piv_exposure_mode"), STROBE_PIV_EXP_OUTDOOR) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), period) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("piv_fov_mm"), fov) == SHOT_PARAM_OK);
    CHECK(shot_param_set_u32(shot_param_find("piv_pulse_us"), pw) == SHOT_PARAM_OK);
    CHECK(arm_live_and_settle());
    inject_ball_pass_ex(v, 2000.0);
    pitrac_service();
    CHECK(pump_ring_wait_to_cam_wait());
    cam_rx_push(CAM_WORD_TIMEOUT);
    pitrac_service(); pitrac_service();
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_CAM_TIMEOUT && r->refined.speed_valid);
    CHECK(r->frame_plan.hold_rest_us == 120u && r->lut_bin == STROBE_LUT_NO_BIN);
    CHECK(r->interval_rejected == reject);
    CHECK(((r->evidence_flags & SHOT_EV_SPEED_CERTIFIED) != 0u) == !reject);
    CHECK(r->used_fallback == reject);
    CHECK(r->fallback_reason == (reject ? SHOT_FB_INTERVAL_UNCERTAIN : SHOT_FB_NONE));
    if (reject) CHECK(r->frame_plan.strobe_frames == 3u && r->profile.t_rise_us[1] == 850u);
    uint8_t rsp[LINK_MAX_PAYLOAD];
    CHECK(link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp) >= LINK_SHOT_HEADER_BYTES);
    CHECK(((rsp[9] & LINK_SHOT_F_UNCERTAIN) != 0u) == reject);
    return true;
}

static bool v186_outdoor_lut_putt_interval(void) {
    // At 3 m/s f10 is just outside the 340 mm FOV for a period of 11328 us
    // (t=113334 us). The measured interval straddles the frame-count change.
    // 8350 us is the control: the full interval fits the same movie.
    CHECK(outdoor_lut_interval_case(25.0f, 3.0f, 11328u, 340u, 10u, true));
    const shot_result_t *r = shot_last_ref();
    CHECK(r->refined.speed_lo_mps * 113334.0f < 340000.0f &&
          r->refined.speed_hi_mps * 113334.0f >= 340000.0f);
    CHECK(outdoor_lut_interval_case(25.0f, 3.0f, 8350u, 340u, 10u, false));
    CHECK(shot_last_ref()->frame_plan.strobe_frames == 11u);
    return true;
}

static bool v186_outdoor_lut_width_crossover(void) {
    // f2 shifts from 37502 to 37492 us at 4 m/s. Both endpoints and
    // nominal keep f2, but just below 4 m/s the 15 us pulse misses it.
    CHECK(outdoor_lut_interval_case(25.0f, 3.9805f, 18724u, 150u, 25u, true));
    const detect_shot_refined_t *r = &shot_last_ref()->refined;
    CHECK(r->speed_lo_mps <= r->speed_mps && r->speed_mps * 37502.0f < 150000.0f);
    CHECK(r->speed_hi_mps >= 4.0f && r->speed_hi_mps * 37492.0f < 150000.0f);
    CHECK(outdoor_lut_interval_case(25.0f, 3.9805f, 18700u, 150u, 25u, false));
    return true;
}

static bool v186_outdoor_lut_out_of_range(void) {
    // A clean optical estimate can still lie outside the planner's domain.
    CHECK(outdoor_lut_interval_case(37.0f, 105.0f, 8350u, 340u, 10u, true));
    CHECK(shot_last_ref()->refined.speed_lo_mps > STROBE_V_MAX_MPS);
    return true;
}

static bool v186_panel_bench_handshake(void) {
    // A bench camera handshake visits CAM_WAIT without a detected pass.
    // Choose an unambiguous 50% point on the normal idle breath.
    reset_all(true);
    sim_advance_serviced_until((g_now_us / 2500000u + 1u) * 2500000u + 625000u);
    shot_test_req_t q = {0};
    q.timeout_us = 4000u;
    q.hold_us = 1500u;
    CHECK(shot_test_start(&q, NULL));
    pitrac_service();
    CHECK(shot_state() == SHOT_CAM_WAIT);
    CHECK(ring_pwm() == 500u);
    return true;
}

static bool v186_panel_putt_probe(void) {
    // A Putt Mode resting-ball probe during a real shot's first ON half
    // must neither start another dark flash nor extend the 4500 ms cap.
    CHECK(wp5_live_short_burst_e2e());
    CHECK(shot_state() == SHOT_IDLE && ring_pwm() == 0u);
    const uint64_t t0_us = (uint64_t)shot_last_ref()->t_ms * 1000u;
    CHECK(shot_arm(false)); // wake-rearm no-op
    sim_advance_serviced_until(t0_us + 499000u);
    pitrac_service();
    CHECK(ring_pwm() == 0u);
    sim_advance_serviced_until(t0_us + 500000u);
    pitrac_service();
    CHECK(ring_pwm() == 1000u);
    sim_advance_serviced_until(t0_us + 600000u);
    pitrac_service();
    CHECK(ring_pwm() == 1000u);
    CHECK(shot_probe_start(10u, NULL, NULL));
    CHECK(pump_ring_wait_to_cam_wait());
    CHECK(ring_pwm() == 1000u);
    strobe_profile_t p10 = {0};
    p10.count = 1u; p10.width_us[0] = 10u; p10.span_us = 10u;
    CHECK(complete_live_short_burst_from_cam_wait(&p10));
    sim_advance_serviced_until(t0_us + 1000000u);
    pitrac_service();
    CHECK(shot_state() == SHOT_IDLE && ring_pwm() == 0u);
    sim_advance_serviced_until(t0_us + 4500000u);
    pitrac_service();
    CHECK(ring_is_breathing());
    CHECK(gpio_get_function(PIN_READY_LED) == GPIO_FUNC_SIO &&
          gpio_is_dir_out(PIN_READY_LED) && !gpio_get_out_level(PIN_READY_LED));
    return true;
}

static uint16_t synth_v187_poison_ch7(uint64_t t_us) {
    (void)t_us;
    return 0x8800u; // bit 15 ADC conversion-error poison on ch7
}

// Reconstruct the Phase-A strobe_profile_t actually armed into PIO0 TX FIFO/DMA
// (words = w0-2, g0-8, ..., w_{N-1}-2, 0, 0).
static bool decode_pio0_armed_profile(strobe_profile_t *out) {
    if (!out || g_pio0_words_n < 3u) return false;
    memset(out, 0, sizeof(*out));
    uint32_t n = 0u;
    for (size_t i = 0u; i + 1u < g_pio0_words_n && n < STROBE_PROFILE_MAX_PULSES; i += 2u) {
        if (g_pio0_words[i] == 0u) break;
        out->width_us[n] = g_pio0_words[i] + 2u;
        const bool last  = (i + 2u >= g_pio0_words_n) || (g_pio0_words[i + 2u] == 0u);
        out->gap_us[n]   = last ? 0u : (g_pio0_words[i + 1u] + 8u);
        n++;
        if (last) break;
    }
    if (n == 0u) return false;
    out->count = n;
    strobe_profile_finalize(out);
    return true;
}

// 1.87 (FW-4): Fast-Path optical SHORT bypass live E2E checks:
//   - KNOWN_CLEAN across [10..80] m/s in Indoor (8350 us) & Outdoor (3300 us, 120 us hold):
//     skips adc_armed_snapshot() & refine (snap=0, refine=0, t_snap_us=0), starts
//     ADC_MODE_BURST immediately, preserves truthful ev.sat_history + passive mic_stalta,
//     uses O(1) precomputed LUT, and enforces 100% of live-strobe watch/charge/open-load checks.
//   - OBSERVED_CLIPPED on Fast-Path: zero snapshot/refine, truthful sat_history
//     & adc_sat_samples, conservative fixed multi-frame PIV driver fallback.
//   - Live safety refusals (open-load waveform veto & cam_timeout < 80) still enforced.
static bool v187_fw4_fast_path_live_sat_stage_and_safety(void) {
    uint8_t rsp[LINK_MAX_PAYLOAD];
    strobe_profile_t armed_prof;

    // 1. Fast-Path KNOWN_CLEAN Indoor (8350 us, 45 m/s) + passive STA/LTA preservation.
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 8350u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        CHECK(cfg.fast_trigger); // default ON
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        CHECK(shot_fast_lut_valid());
        const uint32_t lut_builds_at_arm = shot_fast_lut_rebuild_count();
        CHECK(lut_builds_at_arm >= 1u);

        // Warm passive STA/LTA and inject a soft pre-impact click.
        g_v183_click_t0_us = 0u;
        g_armed_ch7_fn     = synth_v183_soft_click_ch7;
        for (int i = 0; i < 45; i++) { sim_advance_us(1000u); pitrac_service(); }
        g_v183_click_t0_us = g_ring_sim_us + 200u;
        for (int i = 0; i < 40; i++) { sim_advance_us(1000u); pitrac_service(); }

        inject_ball_pass_ex(45.0f, 1800.0);
        g_armed_ch7_fn     = NULL;
        g_v183_click_t0_us = 0u;
        pitrac_service();
        // Immediate BURST start right from step_triggered() (no snapshot delay!).
        CHECK(shot_state() == SHOT_ANALYSING);
        CHECK(shot_fast_poll_active());
        CHECK(adc_engine_mode() == ADC_MODE_BURST || adc_ring_nb_stop_pending());
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(!shot_fast_poll_active());
        // Pre-warmed LUT served O(1) with ZERO rebuild during shot!
        CHECK(shot_fast_lut_rebuild_count() == lut_builds_at_arm);

        CHECK(decode_pio0_armed_profile(&armed_prof));
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&armed_prof, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        const shot_stage_timing_t *st = shot_last_stage_timing();
        CHECK(r && st && st->seq == r->seq);
        CHECK(r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(r->det_ev.cmp_transit_us >= SHOT_FAST_CMP_MIN_US &&
              r->det_ev.cmp_transit_us <= SHOT_FAST_CMP_MAX_US);
        // Zero snapshot & zero refine!
        CHECK(st->snap_us == 0u && st->refine_us == 0u);
        CHECK(r->snap_meta.t_snap_us == 0u && r->snap_meta.valid_samples == 0u);
        // Truthful generation-bound sat_history & clean fast speed provenance!
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN &&
              r->refined.adc_sat_samples == 0u);
        CHECK((r->evidence_flags & SHOT_EV_RING_GEN_BOUND_SAT) != 0u);
        CHECK(r->refined.speed_valid && !r->used_fallback &&
              r->fallback_reason == SHOT_FB_NONE && r->interval_rejected);
        CHECK(r->profile_requested == SHOT_PROF_REQ_SHORT &&
              r->profile_executed == SHOT_PROF_EXEC_SHORT);
        // The Schmitt estimate is useful for scheduling but not a measured
        // FWHM or a certified zero-width interval. Check both wire records.
        CHECK(!r->refined.adc_transit_ns && r->refined.speed_lo_mps == 0.0f &&
              r->refined.speed_hi_mps == 0.0f);
        CHECK(link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp) >= LINK_SHOT_HEADER_BYTES);
        CHECK((rsp[9] & (LINK_SHOT_F_SPEED_VALID | LINK_SHOT_F_UNCERTAIN)) ==
              (LINK_SHOT_F_SPEED_VALID | LINK_SHOT_F_UNCERTAIN));
        CHECK(link_proto_handle(LINK_SHOT_EXT, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_EXT_BYTES);
        CHECK(!(u16_le(&rsp[32]) & SHOT_EV_SPEED_CERTIFIED) && rsp[70] == SHOT_SPEED_Q_UNCERTAIN_INTERVAL);
        const float exp_v = (SHOT_CMP_K_SCHMITT * g_path_mm * 1000.0f) / (float)r->det_ev.cmp_transit_us;
        CHECK(fabsf(r->refined.speed_mps - exp_v) < 0.01f);
        // Passive mic_stalta still intact in LINK_SHOT_FRAMES!
        CHECK(link_proto_handle(LINK_SHOT_FRAMES, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_FRAMES_BYTES);
        CHECK(u16_le(&rsp[37]) >= DETECT_MIC_STALTA_HIT_Q8 &&
              (rsp[45] & (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT)) ==
              (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT));
    }

    // 2. Fast-Path KNOWN_CLEAN Outdoor High-FPS Driver ROI (p = 3300 us, 120 us hold, 67 m/s = 150 mph)!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 3300u) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("piv_exposure_mode"), STROBE_PIV_EXP_OUTDOOR) == SHOT_PARAM_OK);
        CHECK(shot_param_set_u32(shot_param_find("piv_outdoor_hold_us"), 120u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(67.0f, 1800.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(decode_pio0_armed_profile(&armed_prof));
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&armed_prof, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        const shot_stage_timing_t *st = shot_last_stage_timing();
        CHECK(r && st && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(st->snap_us == 0u && st->refine_us == 0u && r->snap_meta.t_snap_us == 0u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN && r->refined.speed_valid);
        CHECK(r->frame_plan.frame_period_us == 3300u && r->frame_plan.hold_rest_us == 120u &&
              r->frame_plan.frame_gap_us == 3180u && r->frame_plan.frame_count == 3u &&
              r->profile.count == 3u);
    }

    // 3. Fast-Path OBSERVED_CLIPPED (saturated ball in [350, 3000] us):
    //    skips snapshot/refine (snap=0, refine=0), preserves truthful sat_history &
    //    adc_sat_samples >= 2, sets DQ_SATURATED + SHOT_FB_SATURATED_CLIP + fixed PIV driver!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(93u));
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 8350u) == SHOT_PARAM_OK);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        inject_ball_pass_ex(45.0f, 5000.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(decode_pio0_armed_profile(&armed_prof));
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&armed_prof, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        const shot_stage_timing_t *st = shot_last_stage_timing();
        CHECK(r && st && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        CHECK(st->snap_us == 0u && st->refine_us == 0u && r->snap_meta.t_snap_us == 0u);
        CHECK(r->refined.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED &&
              r->refined.adc_sat_samples >= 2u);
        CHECK((r->refined.quality & DQ_SATURATED) != 0u);
        CHECK((r->evidence_flags & SHOT_EV_RING_GEN_BOUND_SAT) != 0u);
        CHECK(!r->refined.speed_valid && r->used_fallback && r->interval_rejected);
        CHECK(r->fallback_reason == SHOT_FB_SATURATED_CLIP &&
              r->profile_executed == SHOT_PROF_EXEC_UPSTREAM_DRIVER);
        CHECK(r->profile.count == 5u && r->profile.t_rise_us[1] == 850u);
        // LINK_SHOT_EXT reports exact truthful sat_history & sat_samples!
        CHECK(link_proto_handle(LINK_SHOT_EXT, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_EXT_BYTES);
        CHECK(rsp[25] == DETECT_SAT_HIST_OBSERVED_CLIPPED &&
              u16_le(&rsp[26]) == r->refined.adc_sat_samples);
    }

    // 4. Fast-Path live safety enforcement: cam_timeout < 80 refused unbooked, and
    //    open-load waveform at >= 30% gate trips STROBE_LIVE_EXIT_OPEN_LOAD identically!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode   = STROBE_PAT_SHORT;
        cfg.cam_timeout_us = 79u; // < CAM_PIV_MIN_FIRST_US (80)
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        strobe_info_t b0, b1;
        strobe_info(&b0);
        inject_ball_pass_ex(45.0f, 1800.0);
        pitrac_service();
        CHECK(!pump_ring_wait_to_cam_wait());
        pitrac_service();
        strobe_info(&b1);
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_REFUSED && r->pulses_fired == 0u &&
              !r->strobe.booked && b1.budget_used_mc == b0.budget_used_mc);
    }
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(320u)); // > STROBE_LIVE_OPEN_LOAD_GATE_MAX (307)
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());
        inject_ball_pass_ex(45.0f, 1800.0);
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(decode_pio0_armed_profile(&armed_prof));
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&armed_prof, WAVE_OPEN_LOAD));
        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_ABORTED &&
              r->strobe.outcome == STROBE_RUN_OPEN_LOAD && !strobe_live_armed());
    }
    return true;
}

// 1.87 (FW-4): Normal-Path fallback (`fast=off` and `cmp > 3000 us`), ch7 snapshot skip
//              when `mic_mode == OFF`, post-burst deferred `refine_shot_mic()` preserving
//              `LINK_SHOT_MIC`, and LUT cache invalidation on every config knob change.
static bool v187_fw4_normal_fallback_deferred_mic_and_lut_invalidation(void) {
    uint8_t rsp[LINK_MAX_PAYLOAD];
    strobe_profile_t armed_prof;

    // 1. Normal-Path (`fast=off` on fast shot): snapshot runs strictly BEFORE BURST,
    //    deferred `refine_shot_mic()` runs post-burst in SHOT_LOGGING and populates LINK_SHOT_MIC!
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.mic_mode     = SHOT_MIC_LOG;
        cfg.mic_diag     = true;
        cfg.fast_trigger = false;
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_v172_mic_t0_us    = g_ring_sim_us + 200u;
        g_v172_mic_mode_sig = 1u;
        g_armed_ch7_fn      = synth_v172_ch7;
        sim_advance_us(600u);
        pitrac_service();
        inject_ball_pass_ex(40.0f, 1800.0);
        g_armed_ch7_fn = NULL;
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(decode_pio0_armed_profile(&armed_prof));
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&armed_prof, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->strobe.live_fired);
        // Snapshot ran before BURST!
        CHECK(r->snap_meta.t_snap_us > 0u && r->snap_meta.valid_samples > 0u);
        // Deferred post-burst refine_shot_mic() populated full LINK_SHOT_MIC telemetry!
        CHECK(r->mic.valid && r->mic.onset_valid && r->mic.peak_dev >= 200u);
        CHECK(link_proto_handle(LINK_SHOT_MIC, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_MIC_BYTES);
        CHECK(u32_le(&rsp[1]) == r->seq &&
              (rsp[5] & (LINK_MIC_F_VALID | LINK_MIC_F_ONSET_VALID)) ==
              (LINK_MIC_F_VALID | LINK_MIC_F_ONSET_VALID));
    }

    // 2. Normal-Path slow shot (`fast=on`, `cmp > 3000 us`) with `mic_mode == OFF`:
    //    skips copying ch7 in adc_armed_snapshot() (proved by poisoning s_ring ch7 with
    //    0x8000 conversion error bit: snapshot MUST succeed with conv_err == false!).
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        cfg.mic_mode     = SHOT_MIC_OFF;
        cfg.mic_diag     = false;
        cfg.fast_trigger = true; // still takes Normal Path because 10 m/s @ 35.12 mm -> cmp > 3000 us!
        shot_set_cfg(&cfg);
        CHECK(arm_live_and_settle());

        g_armed_ch7_fn = synth_v187_poison_ch7;
        inject_ball_pass_ex(10.0f, 1800.0);
        g_armed_ch7_fn = NULL;
        pitrac_service();
        CHECK(pump_ring_wait_to_cam_wait());
        CHECK(decode_pio0_armed_profile(&armed_prof));
        g_sm[1][0].tx = 0u;
        CHECK(complete_live_profile_from_cam_wait(&armed_prof, WAVE_HEALTHY));

        const shot_result_t *r = shot_last_ref();
        CHECK(r && r->end == SHOT_END_FIRED && r->det_ev.cmp_transit_us > SHOT_FAST_CMP_MAX_US);
        CHECK(r->snap_meta.t_snap_us > 0u && r->snap_meta.valid_samples > 0u && !r->snap_meta.conv_err);
        CHECK(r->refined.speed_valid && fabsf(r->refined.speed_mps - 10.0f) < 0.3f);
        CHECK(!r->mic.valid);
    }

    // 3. LUT cache invalidation across piv_period_us, piv_exposure_mode, piv_outdoor_hold_us,
    //    pattern_mode, and beam_path_mm (g_path_mm).
    {
        g_legacy_1frame = false;
        reset_all(true);
        g_path_mm = 35.12f;
        CHECK(arm_and_prove_live_gate(93u));
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);

        CHECK(arm_live_and_settle());
        const uint32_t b1 = shot_fast_lut_rebuild_count();
        CHECK(b1 == 1u && shot_fast_lut_valid());
        CHECK(shot_arm(false));

        // Re-arming with unchanged config MUST NOT rebuild LUT!
        CHECK(arm_live_and_settle());
        CHECK(shot_fast_lut_rebuild_count() == b1);
        CHECK(shot_arm(false));

        // Changing piv_period_us invalidates & rebuilds on next arm.
        CHECK(shot_param_set_u32(shot_param_find("piv_period_us"), 3300u) == SHOT_PARAM_OK);
        CHECK(!shot_fast_lut_valid());
        CHECK(arm_live_and_settle());
        CHECK(shot_fast_lut_rebuild_count() == b1 + 1u);
        CHECK(shot_arm(false));

        // Changing piv_exposure_mode invalidates & rebuilds on next arm.
        CHECK(shot_param_set_u32(shot_param_find("piv_exposure_mode"), STROBE_PIV_EXP_OUTDOOR) == SHOT_PARAM_OK);
        CHECK(!shot_fast_lut_valid());
        CHECK(arm_live_and_settle());
        CHECK(shot_fast_lut_rebuild_count() == b1 + 2u);
        CHECK(shot_arm(false));

        // Changing piv_outdoor_hold_us invalidates & rebuilds on next arm.
        CHECK(shot_param_set_u32(shot_param_find("piv_outdoor_hold_us"), 150u) == SHOT_PARAM_OK);
        CHECK(!shot_fast_lut_valid());
        CHECK(arm_live_and_settle());
        CHECK(shot_fast_lut_rebuild_count() == b1 + 3u);
        CHECK(shot_arm(false));

        // Changing beam_path_mm directly (without shot_param_set) MUST still mismatch key & rebuild!
        g_path_mm = 42.0f;
        CHECK(arm_live_and_settle());
        CHECK(shot_fast_lut_rebuild_count() == b1 + 4u);
        CHECK(shot_arm(false));

        // Changing pattern_mode invalidates LUT.
        cfg.pattern_mode = STROBE_PAT_MIXED;
        shot_set_cfg(&cfg);
        CHECK(!shot_fast_lut_valid());
    }
    return true;
}

// One service decision per pass, as in main(). Keep ADC moving for longer
// than a full 2048-byte UART1 ring at 921600 baud (~22.2 ms).
static bool v187_fast_poll_deadband_and_glitches(void) {
    for (unsigned chatter = 0u; chatter < 2u; chatter++) {
        g_legacy_1frame = false;
        reset_all(true);
        shot_cfg_t cfg; shot_cfg_default(&cfg);
        cfg.pattern_mode = STROBE_PAT_SHORT;
        shot_set_cfg(&cfg);
        g_beam_on = true;
        CHECK(shot_arm(true));
        sim_advance_us(240u); pitrac_service();
        CHECK(!shot_fast_poll_active()); // last non-urgent I/O opportunity
        if (!chatter) {
            g_idle_ch5_code = 800u;
            sim_advance_us(800u); pitrac_service();
            CHECK(shot_fast_poll_active());
            g_idle_ch5_code = 100u;
            sim_advance_us(40u); // fall but not enough quiet for confirmation
            g_idle_ch5_code = 230u; // thr_low=190 < 230 < thr_high=280
        }
        uint64_t last_io = g_now_us;
        uint64_t max_gap = 0u;
        unsigned skips = 0u;
        for (unsigned i = 0u; i < 150u; ++i) {
            if (chatter) {
                // Each previous 40 us glitch expires and a fresh one starts
                // inside this batch, so every poll can see IN_PULSE.
                g_idle_ch5_code = 100u; sim_advance_us(160u);
                g_idle_ch5_code = 800u; sim_advance_us(40u);
            } else {
                sim_advance_us(200u);
            }
            pitrac_service();
            CHECK(shot_state() == SHOT_ARMED && !shot_adc_blocked_discarded());
            if (g_now_us - last_io > max_gap) max_gap = g_now_us - last_io;
            if (shot_fast_poll_active()) skips++;
            else last_io = g_now_us;
        }
        printf("chatter=%u skips=%u max_io_gap_us=%llu\n", chatter, skips, (unsigned long long)max_gap);
        CHECK(max_gap <= 3250u); // 3 ms plus one modeled service pass
        CHECK(!chatter || skips > 0u);
        CHECK(shot_arm(false));
    }
    return true;
}

static bool v187_fast_abort_preserves_clipping(void) {
    g_legacy_1frame = false;
    reset_all(true);
    CHECK(arm_and_prove_live_gate(93u));
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_SHORT;
    shot_set_cfg(&cfg);
    CHECK(arm_live_and_settle());
    sim_advance_us(240u); pitrac_service();
    g_idle_ch5_code = 4095u; sim_advance_us(1000u);
    g_idle_ch5_code = 100u; sim_advance_us(112u);
    g_fail_alarm_alloc = true; // pre-BURST alarm: abort BEFORE planning
    pitrac_service(); pitrac_service();
    g_fail_alarm_alloc = false;
    const shot_result_t *r = shot_last_ref();
    CHECK(r && r->end == SHOT_END_ABORTED && !r->strobe.booked && !r->pulses_fired);
    CHECK(r->det_ev.adc_sat_samples == 125u && r->det_ev.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED);
    uint8_t rsp[LINK_MAX_PAYLOAD];
    CHECK(link_proto_handle(LINK_SHOT_EXT, NULL, 0u, rsp, sizeof rsp) == LINK_SHOT_EXT_BYTES);
    CHECK(rsp[25] == DETECT_SAT_HIST_OBSERVED_CLIPPED && u16_le(&rsp[26]) == 125u);
    CHECK((u16_le(&rsp[32]) & SHOT_EV_RING_GEN_BOUND_SAT) && rsp[28] == SHOT_PROF_REQ_SHORT &&
          rsp[29] == SHOT_PROF_EXEC_NONE);
    CHECK(link_proto_handle(LINK_SHOT_REPORT, NULL, 0u, rsp, sizeof rsp) >= LINK_SHOT_HEADER_BYTES);
    CHECK((u16_le(&rsp[14]) & DQ_SATURATED) && u16_le(&rsp[28]) == 125u);
    return true;
}

static bool v187_fast_unbound_generation(void) {
    g_legacy_1frame = false;
    reset_all(true);
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_SHORT;
    shot_set_cfg(&cfg);
    g_beam_on = true;
    s_ring_gen = UINT32_MAX - 1u; // stop + start wrap to zero (no binding)
    CHECK(shot_arm(true) && adc_ring_generation() == 0u);
    inject_ball_pass_ex(45.0f, 1800.0); pitrac_service();
    CHECK(shot_state() == SHOT_CAM_WAIT && !shot_fast_poll_active());
    cam_rx_push(CAM_WORD_TIMEOUT); pitrac_service(); pitrac_service();
    const shot_result_t *r = shot_last_ref();
    CHECK(r && !r->snap_meta.t_snap_us && !r->det_ev.sat_ring_gen);
    CHECK(r->refined.sat_history == DETECT_SAT_HIST_UNKNOWN &&
          r->refined.adc_sat_samples == DETECT_SAT_COUNT_UNKNOWN);
    CHECK(!(r->evidence_flags & SHOT_EV_RING_GEN_BOUND_SAT) && !r->refined.speed_valid);
    CHECK(r->interval_rejected && r->used_fallback && r->fallback_reason == SHOT_FB_SAT_HISTORY_UNKNOWN);
    CHECK(r->profile.count == 5u && r->profile.t_rise_us[1] == 850u);
    return true;
}

static bool v187_fast_trigger_clock_and_speed_clamp(void) {
    g_legacy_1frame = false;
    reset_all(true);
    g_path_mm = 35.12f;
    shot_cfg_t cfg; shot_cfg_default(&cfg);
    cfg.pattern_mode = STROBE_PAT_SHORT;
    cfg.mic_mode = SHOT_MIC_BACKUP;
    cfg.mic_grace_us = SHOT_MIC_GRACE_IRON_US;
    shot_set_cfg(&cfg);
    g_beam_on = true;
    CHECK(shot_arm(true));
    // An earlier mic onset must remain attached to the winning optical
    // event even though its ch7 snapshot will not be available.
    for (int i = 0; i < 25; i++) { sim_advance_us(1000u); pitrac_service(); }
    g_v172_mic_t0_us = g_now_us + 100u;
    g_v172_mic_mode_sig = 1u;
    g_armed_ch7_fn = synth_v172_ch7;
    for (int i = 0; i < 4; i++) { sim_advance_us(200u); pitrac_service(); }
    g_armed_ch7_fn = NULL;
    shot_mic_diag_t md;
    shot_mic_diag_status(&md);
    CHECK(shot_state() == SHOT_ARMED && md.grace_active);
    g_idle_ch5_code = 800u; sim_advance_us(400u);
    g_idle_ch5_code = 100u; sim_advance_us(112u);
    g_beam_read_delay_us = 37u; // time spent collecting beam telemetry after ADC emission
    pitrac_service();
    CHECK(shot_state() == SHOT_CAM_WAIT && !g_beam_read_delay_us);
    cam_rx_push(CAM_WORD_TIMEOUT); pitrac_service(); pitrac_service();
    const shot_result_t *r = shot_last_ref();
    CHECK(r && !r->snap_meta.t_snap_us && r->det_ev.cmp_transit_us >= 350u);
    CHECK(r->trigger_source == SHOT_TRIG_SRC_OPTICAL && r->mic_decision == SHOT_MIC_DEC_OPTICAL_IN_GRACE);
    CHECK(!r->mic_backup_triggered && r->mic.onset_valid && r->mic_onset_lead_us > 0);
    CHECK(r->trigger_latency_us == g_triggered_us - r->det_ev.t_last_fall_est_us);
    CHECK(r->analysis_us == r->cam.t_start_us - r->det_ev.t_last_fall_est_us);
    CHECK(r->analysis_us >= r->trigger_latency_us + 37u);
    // The 80 m/s bin is a scheduling clamp, not a valid 80 m/s observation.
    CHECK(SHOT_CMP_K_SCHMITT * g_path_mm * 1000.0f / (float)r->det_ev.cmp_transit_us > 80.0f);
    CHECK(r->profile.t_rise_us[1] == 750u && !r->refined.speed_valid &&
          r->interval_rejected && !(r->evidence_flags & SHOT_EV_SPEED_CERTIFIED));
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(wp5_live_short_burst_e2e),
        TEST(wp5_live_long_bin4_and_putter_e2e),
        TEST(wp5_live_early_cut_faults_on_145ms_burst),
        TEST(wp5_live_boundary_straddling_pulse),
        TEST(wp5_live_ring_wait_timeout_and_dma_stop_fail_power_fsm),
        TEST(wp5_live_cam_timeout_proves_gate_closed),
        TEST(wp5_live_guards_staircase_cap_pacing_pi_gpio27),
        TEST(wp5_f8_settling_phase_and_unwind),
        TEST(wp5_f2_f3_delayed_cam_full_30ms_and_hw_stop_vs_37ms_stall),
        TEST(wp5_f4_inflight_supervision_and_pi_manual_wdog),
        TEST(wp5_f5_pacing_and_budget_fire_anchored),
        TEST(wp5_f6_late_ring_recovery_refused),
        TEST(wp5_f7_missing_pulse0_slot_and_pre_edge_abort),
        TEST(wp5_v148_f1_phase_a_gate_and_irq_required),
        TEST(wp5_v148_f2_tail_late_and_cam_end_interlock),
        TEST(wp5_v148_f3_pre_observation_37ms_stall_preserves_oc),
        TEST(wp5_v148_f4_aborted_pacing_and_budget_conservatively_extended),
        TEST(wp5_v148_f5_strict_post_set_witness),
        TEST(wp5_v148_f6_nonblocking_shot_step_and_32ms_burst_cap),
        TEST(wp5_v148_f7_monitored_baseline_settling),
        TEST(wp5_v149_f1_short_capture_and_pre_cam_pause_refused),
        TEST(wp5_v149_f2_atomic_retarget_preserves_concurrent_stop),
        TEST(wp5_v149_f3_hw_idle_handoff_resumes_5vin_during_37ms_stall),
        TEST(wp5_v149_f4_stuck_ready_and_busy_dma_never_hang),
        TEST(wp5_v149_f5_cancel_mid_idle_to_burst_stop_restores_5vin),
        TEST(wp5_v149_f6_realtime_cam_end_at_phase_b_and_tail_run_cut),
        TEST(wp5_v150_f1_pre_enable_irq_bracket_veto),
        TEST(wp5_v150_f2_pending_due_callback_and_retarget_alloc_fail),
        TEST(wp5_v150_f3_production_cb_ready_fifo_dma_err_and_5vin),
        TEST(wp5_v150_f4_ring_wait_hard_stop_32ms_and_cli_defer),
        TEST(wp5_v150_f5_zero_dma_stop_safely_in_shot_step),
        TEST(wp5_v150_f6_phase_b_post_push_end_veto_and_hw_irq_tail_cut),
        TEST(wp5_v150_f7_safe_off_disables_sm0_before_pad_disconnect),
        TEST(wp5_v150_f8_coherent_active_ring_readers_after_handoff),
        TEST(wp5_v151_f1_not_ready_late_fifo_never_reports_fresh),
        TEST(wp5_v151_f2_pre_burst_recovery_alarm_covers_nb_stop),
        TEST(wp5_v151_f3_hw_tail_interlock_vetoes_with_deferred_isr),
        TEST(wp5_v151_f4_unprimed_prefix_and_full_wrap_expiry),
        TEST(wp5_v152_f1_zero_gap_tail_cycle_sweep),
        TEST(wp5_v152_f2_slow_shot_pre_fire_dwell_5vin_fresh),
        TEST(wp5_v152_f3_nb_stop_poll_isr_takeover_ownership),
        TEST(wp5_v152_f4_stall_partial_progress_and_inflight_word),
        TEST(wp5_v152_f5_post_shot_idle_restore_and_threshold_sweep),
        TEST(wp5_v153_f1_idle_fcs_over_preserves_frozen_12a_oc),
        TEST(wp5_v153_f2_quarantined_adc_blocks_phase_b_and_healthy_keeps_idle_ring),
        TEST(wp5_v153_f3_cancel_preserves_absolute_32ms_ch1_deadline),
        TEST(wp5_v153_f4_retired_pre_stop_alarm_never_hijacks_new_mode),
        TEST(wp5_v153_f5_multi_word_inflight_dma_guard_rejects_w4_stale),
        TEST(wp5_v153_f6_discarded_frozen_shot_restores_main_ring_and_sweep),
        TEST(wp5_v153_n1_burst_freeze_flags_preserved_after_idle_restore),
        TEST(wp5_v154_f1_halted_dma_bus_err_stalled_blocks_phase_b),
        TEST(wp5_v154_f2_handoff_restart_not_ready_quarantines_preserves_12a_oc),
        TEST(wp5_v154_f3_5vin_read_8_word_inflight_guard_rejects_4v909_stale),
        TEST(wp5_v154_f4_auto_pi_loss_preserves_recovery_alarm_on_alloc_fail),
        TEST(wp5_v154_f5_atomic_convert_and_stop_survives_boundary_irq),
        TEST(wp5_v155_f1_stalled_converter_and_invalid_5vin_block_phase_b),
        TEST(wp5_v155_f2_primary_ring_restore_not_ready_quarantines),
        TEST(wp5_v155_f3_5vin_read_closing_bracket_rejects_sum_wrap_and_fcs_over),
        TEST(wp5_v155_f4_disarm_at_release_unmask_never_recreates_frozen_held),
        TEST(wp5_v156_f1_post_priming_stall_blocks_and_cuts_phase_b),
        TEST(wp5_v156_f2_sync_arm_proves_ready_before_rephase_and_protects_pi),
        TEST(wp5_v157_n1_long_unobserved_gap_stalled_writer_blocks_phase_b),
        TEST(wp5_v158_f1_power_stops_park_strobe_before_usb_ack),
        TEST(wp5_v158_f3_healthy_3015us_analysis_confirms_and_launches_tail),
        TEST(wp5_v159_f1_bin4_and_putter_upper_bound_timing),
        TEST(wp5_v159_n1_enter_tail_wait_in_window_needs_confirm),
        TEST(wp5_v160_f2_supply_check_across_tail_launch_window),
        TEST(wp5_v161_f2_standby_usb_only_and_unobserved_stall_rejected),
        TEST(wp5_v165_armed_fast_5vin_no_1ms_stall_and_drop_fault),
        TEST(wp5_v165_open_load_30pct_guard_manual_cal_and_detected),
        TEST(wp5_v165_f1_standby_logging_overlap_uses_fresh_read),
        TEST(wp5_v165_r2_f1_adcmode_burst_refused_while_latched),
        TEST(wp5_v165_r3_f1_real_adc_latched_fault_and_powering_on),
        TEST(w1_3_dark_gap_transient_vetoes_open_load_and_phase_b),
        TEST(w1_5_manual_run_live_budget_extended_to_burst_end),
        TEST(w1_6_and_w1_15_honest_readback_lost_and_partial_tail_marks),
        TEST(f1_near_edge_40us_transient_vetoes_staircase_and_phase_b),
        TEST(option_b_live_clipped_ball_and_drift_and_blocked),
        TEST(option_b_f1_seq24_gain_invariance_sequencer),
        TEST(option_b_identical_clipped_peaks_fallback),
        TEST(v168_upgrade_a_live_hpf_track_hold_and_drift_fault),
        TEST(v168_upgrade_b_clip_fallback_hybrid_estimate_live_and_proto5),
        TEST(v168_upgrade_c_live_mic_scoring_and_proto5_invariance),
        TEST(v169_item1_board5_decay_bounce_and_disarm_reasons),
        TEST(v169_item2_cam_timeout_default_max_cam_and_post_launch_budget),
        TEST(v169_item3_fast_shot_burst_overlap_before_analysis_and_slow_dwell),
        TEST(v169_item4_watch_plan_sweep_2_to_100_mps),
        TEST(v169_f1_skipped_slot_lut_default_4ms_dry_and_live),
        TEST(v169_f1_prefire_supply_reentry_and_slow_short_timeout),
        TEST(v169_r2_f1_short_mode_tight_restart_window_and_refusals),
        TEST(v169_staged_burst_short_camera_windows),
        TEST(v172_a_settling_4095_rail_flat_guard),
        TEST(v172_b_mic_backup_live_and_optical_priority),
        TEST(v172_grace_retired_optical_boundary),
        TEST(v172_c_putter_3p55_live_e2e),
        TEST(v172_d_shot_probe_and_idle_tap_to_wake),
        TEST(v173_slow_putter_1p2mps_custom_backup_geometry_and_tap_live_e2e),
        TEST(v173_saturated_window_clip_keeps_driver_fallback),
        TEST(v173_f1_slow_putt_1p0mps_blocked_ceiling_envelope),
        TEST(v174_rev06_e2e_aged_out_clipped_clean_and_unknown),
        TEST(v174_rev07_e2e_custom_validation_restore_and_provenance),
        TEST(v174_scope_b_supervised_oneshot_fault_injection),
        TEST(v174_owner_boundaries_and_pre_ready_queue),
        TEST(v174_scope_c_mic_only_beam_off_t1a_and_matrix),
        TEST(v175_fw1_watch_28ms_500us_switch_latency_live_e2e),
        TEST(v175_fw2_short_slow_chip_and_slow_putt_fallback),
        TEST(v176_silicon_realistic_phase_b_pre_wait_and_tail_cut),
        TEST(v176_tail_feed_deadline),
        TEST(v176_tail_cancel_witness),
        TEST(v177_fw2_mic_max_dev_lifecycle),
        TEST(v178_task1_plan_interval_float_double_parity),
        TEST(v178_task2_burst_overlap_2500_dwell_and_stage_timing),
        TEST(v180_multiframe_piv_movie_live_and_wire_0x0b),
        TEST(v180_tx_pairs_and_stall),
        TEST(v180_dry_invalid_frames),
        TEST(v180_piv_interval_and_launch),
        TEST(v180_mic_backup_fixed),
        TEST(v181_short_nonclipped_putt_and_15us_width),
        TEST(v182_roi_piv_period_cli_interval_and_slow_putt),
        TEST(v183_schmitt_cmp_piv_fallback_and_passive_stalta_wire),
        TEST(v185_fw1_mic_only_stalta_putter_movie),
        TEST(v185_fw1_mic_capture_beam_loss),
        TEST(v185_fw2_piv_pair2_wire_and_interval),
        TEST(v186_outdoor_lut_guard_probe_clamp_and_wire),
        TEST(v186_outdoor_lut_putt_interval),
        TEST(v186_outdoor_lut_width_crossover),
        TEST(v186_outdoor_lut_out_of_range),
        TEST(v186_outdoor_mic_backup_fixed),
        TEST(v186_panel_bench_handshake),
        TEST(v186_panel_putt_probe),
        TEST(v187_fw4_fast_path_live_sat_stage_and_safety),
        TEST(v187_fw4_normal_fallback_deferred_mic_and_lut_invalidation),
        TEST(v187_fast_poll_deadband_and_glitches),
        TEST(v187_fast_abort_preserves_clipping),
        TEST(v187_fast_unbound_generation),
        TEST(v187_fast_trigger_clock_and_speed_clamp),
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

