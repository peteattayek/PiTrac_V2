// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
#include "panel.h"
#include "board.h"
#include "safe_state.h"
#include "power_fsm.h"
#include "shot.h"
#include "strobe.h"

#include "hardware/pwm.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"

#include <string.h>

// ~1 kHz PWM. Fast enough that no one perceives flicker, slow enough that the
// 47R/220R sink resistors and the FETs do not care about edge rate.
//   150 MHz / (150 * 1000) = 1000 Hz
#define PANEL_PWM_WRAP   999u
#define PANEL_PWM_DIV    150.0f

// 1.86: Post-trigger ring LED confirmation (500 ms dark flash + 4000 ms
// phase-aligned 1.25 Hz slow-blink bridge before falling back to breathing).
#define PANEL_TRIG_OFF_MS        500u
#define PANEL_TRIG_BLINK_END_MS  4500u

static uint s_slice_pwr, s_chan_pwr;

// The ready LED (GPIO12) is deprecated in FW 1.85 (FW-LED) and kept strictly
// SIO OFF. GPIO12 is slice 6 channel A, the SAME channel as GPIO28 Gate_PWM,
// so NEVER attach GPIO12 to PWM (ARCHITECTURE.md A7; strobe.c hard-asserts).
static int      s_ovr_pwr        = -1;   // -1 = automatic
static int      s_force_pat      = -1;   // -1 = follow the FSM
static bool     s_trig_active    = false;
static bool     s_prev_shot_busy = false;
static uint32_t s_trig_t0_ms     = 0u;

static const char *const k_pat_names[PANEL_PAT__COUNT] = {
    [PANEL_PAT_OFF]      = "off",
    [PANEL_PAT_POWERING] = "powering",
    [PANEL_PAT_BOOTING]  = "booting",
    [PANEL_PAT_RUNNING]  = "running",
    [PANEL_PAT_SHUTDOWN] = "shutdown",
    [PANEL_PAT_FAULT]    = "fault",
};

const char *panel_pattern_name(panel_pattern_t p) {
    if (p >= PANEL_PAT__COUNT) return "?";
    const char *n = k_pat_names[p];
    return n ? n : "?";
}

int panel_pattern_from_name(const char *s) {
    for (int i = 0; i < PANEL_PAT__COUNT; i++)
        if (k_pat_names[i] && !strcmp(s, k_pat_names[i])) return i;
    // A few forgiving aliases for typing at 1am.
    if (!strcmp(s, "poweron") || !strcmp(s, "power")) return PANEL_PAT_POWERING;
    if (!strcmp(s, "boot"))                          return PANEL_PAT_BOOTING;
    if (!strcmp(s, "run")  || !strcmp(s, "solid"))   return PANEL_PAT_RUNNING;
    if (!strcmp(s, "shut") || !strcmp(s, "down"))    return PANEL_PAT_SHUTDOWN;
    return -1;
}

static void set_pct(uint slice, uint chan, int pct) {
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    pwm_set_chan_level(slice, chan, (uint16_t)((PANEL_PWM_WRAP + 1) * pct / 100));
}

void panel_init(void) {
    gpio_set_function(PIN_PWR_BTN_LED, GPIO_FUNC_PWM);

    // Ready LED: SIO, output, off. Level and direction before the function, so
    // the pad never leaves low.
    gpio_put(PIN_READY_LED, 0);
    gpio_set_dir(PIN_READY_LED, GPIO_OUT);
    gpio_set_function(PIN_READY_LED, GPIO_FUNC_SIO);

    s_slice_pwr = pwm_gpio_to_slice_num(PIN_PWR_BTN_LED);
    s_chan_pwr  = pwm_gpio_to_channel(PIN_PWR_BTN_LED);

    pwm_config c = pwm_get_default_config();
    pwm_config_set_wrap(&c, PANEL_PWM_WRAP);
    pwm_config_set_clkdiv(&c, PANEL_PWM_DIV);

    set_pct(s_slice_pwr, s_chan_pwr, 0);
    pwm_init(s_slice_pwr, &c, true);
    set_pct(s_slice_pwr, s_chan_pwr, 0);
    panel_clear_shot_trigger();
    s_trig_t0_ms = 0u;
}

void panel_notify_shot_triggered(void) {
    s_trig_active    = true;
    s_prev_shot_busy = true;
    s_trig_t0_ms     = to_ms_since_boot(get_absolute_time());
}

void panel_note_test_or_probe(void) {
    // Consume this busy edge before the poll sees ANALYSING or CAM_WAIT.
    // Leave any preceding detected shot's t0 and expiry alone.
    s_prev_shot_busy = true;
}

void panel_clear_shot_trigger(void) {
    s_trig_active    = false;
    s_prev_shot_busy = false;
}

// Triangle wave 0..100..0 over period_ms. Cheap, and reads as a breath without a
// gamma table -- the eye is forgiving at these levels.
static int breathe(uint32_t t, uint32_t period_ms) {
    uint32_t p = t % period_ms;
    uint32_t half = period_ms / 2;
    return (p < half) ? (int)(100 * p / half)
                      : (int)(100 * (period_ms - p) / half);
}

static int pattern_pct(panel_pattern_t pat, uint32_t t) {
    switch (pat) {
        case PANEL_PAT_POWERING:
        case PANEL_PAT_BOOTING:
        case PANEL_PAT_SHUTDOWN: return ((t % 300u) < 150u) ? 100 : 0;
        case PANEL_PAT_RUNNING:  return 100;
        case PANEL_PAT_FAULT: {
            // Two quick pulses then a pause -- distinct at a glance from the
            // steady blink of a normal transition.
            uint32_t p = t % 1200u;
            return (p < 120u || (p >= 240u && p < 360u)) ? 100 : 0;
        }
        case PANEL_PAT_OFF:
        default:                 return 0;
    }
}

panel_pattern_t panel_pattern_for_state(void) {
    const pstate_t ps = power_fsm_state();
    // 1. PS_STANDBY: dark (switched +5 V rail is open).
    if (ps == PS_STANDBY) return PANEL_PAT_OFF;
    // 2. FAULT: highest active priority.
    if (fault_current() != FAULT_NONE) return PANEL_PAT_FAULT;

    switch (ps) {
        case PS_POWERING_ON:    return PANEL_PAT_POWERING;
        case PS_PI_BOOTING:     return PANEL_PAT_BOOTING;
        case PS_RUNNING:
        case PS_BENCH_RUNNING:  return PANEL_PAT_RUNNING;
        case PS_SHUTTING_DOWN:  return PANEL_PAT_SHUTDOWN;
        default:                return PANEL_PAT_FAULT;
    }
}

void panel_update(void) {
    const uint32_t t = to_ms_since_boot(get_absolute_time());
    const panel_pattern_t pat = panel_pattern_for_state();

    int pwr;
    if (pat != PANEL_PAT_RUNNING) {
        // Bench overrides must never mask a fault, standby or a rail transition.
        panel_clear_shot_trigger();
        pwr = pattern_pct(pat, t);
    } else if (s_ovr_pwr >= 0) {
        const shot_state_t st = shot_state();
        s_prev_shot_busy = (st >= SHOT_TRIGGERED && st <= SHOT_LOGGING);
        if (s_trig_active && (uint32_t)(t - s_trig_t0_ms) >= PANEL_TRIG_BLINK_END_MS) {
            s_trig_active = false;
        }
        pwr = s_ovr_pwr;
    } else if (s_force_pat >= 0) {
        const shot_state_t st = shot_state();
        s_prev_shot_busy = (st >= SHOT_TRIGGERED && st <= SHOT_LOGGING);
        if (s_trig_active && (uint32_t)(t - s_trig_t0_ms) >= PANEL_TRIG_BLINK_END_MS) {
            s_trig_active = false;
        }
        pwr = pattern_pct((panel_pattern_t)s_force_pat, t); // forced pattern
    } else {
        // 1.85/1.86 (FW-LED): Single power-button ring LED (GPIO11, PWM slice 5B).
        const shot_state_t st = shot_state();
        const bool shot_in_flight = (st >= SHOT_TRIGGERED && st <= SHOT_LOGGING);
        if (shot_in_flight && !s_prev_shot_busy) {
            s_trig_active = true;
            s_trig_t0_ms  = t;
        }
        s_prev_shot_busy = shot_in_flight;

        if (st == SHOT_ARMED &&
            (shot_armed_live() || shot_beam_applied_duty_permille() > 100u)) {
            s_trig_active = false;
            pwr = 100;                                 // solid ON (LIVE or >10% DRY armed)
        } else {
            if (s_trig_active && (uint32_t)(t - s_trig_t0_ms) >= PANEL_TRIG_BLINK_END_MS) {
                s_trig_active = false;
            }
            if (s_trig_active && (uint32_t)(t - s_trig_t0_ms) < PANEL_TRIG_OFF_MS) {
                pwr = 0;                               // 500 ms post-trigger dark confirmation
            } else if (s_trig_active) {
                const uint32_t blink_ms = (uint32_t)(t - (s_trig_t0_ms + PANEL_TRIG_OFF_MS));
                pwr = ((blink_ms % 800u) < 400u) ? 100 : 0; // phase-aligned 1.25 Hz slow blink
            } else if (st == SHOT_SETTLING || strobe_cal_active()) {
                pwr = ((t % 800u) < 400u) ? 100 : 0;   // slow blink (1.25 Hz)
            } else {
                pwr = breathe(t, 2500u);               // smooth breathing (idle / 5% sleep)
            }
        }
    }

    set_pct(s_slice_pwr, s_chan_pwr, pwr);
    // FW-LED: PIN_READY_LED (GPIO12) deprecated -> strictly SIO OFF always.
    gpio_put(PIN_READY_LED, false);
}

// Sentinels: >=0 sets a fixed brightness, -1 hands the LED back to the state
// machine, anything lower leaves that LED alone. The third case matters so the
// CLI can set one LED without silently resetting the other to automatic.
static int apply_ovr(int cur, int req) {
    if (req < -1) return cur;
    if (req < 0)  return -1;
    return req > 100 ? 100 : req;
}

void panel_override(int pwr_pct, int rdy_pct) {
    s_ovr_pwr = apply_ovr(s_ovr_pwr, pwr_pct);
    (void)rdy_pct;
}

bool panel_override_active(void) { return s_ovr_pwr >= 0; }

void panel_force_pattern(int pattern) {
    s_force_pat = (pattern < 0 || pattern >= PANEL_PAT__COUNT) ? -1 : pattern;
    // A forced pattern is meaningless while a fixed brightness is pinned on top
    // of it, so release the brightness override at the same time.
    if (s_force_pat >= 0) s_ovr_pwr = -1;
}

int panel_forced_pattern(void) { return s_force_pat; }

void panel_set_ready(bool ready) { (void)ready; }

// ---------------------------------------------------------------------------
// On-board D5/D6. See the note in panel.h for why these are not the J7 LEDs.
// Moved here from main() on 2026-08-28 so pitrac_service() can drive them and a
// long-running command cannot freeze the indicators mid-blink.
// ---------------------------------------------------------------------------
void panel_onboard_update(void) {
    uint32_t t = to_ms_since_boot(get_absolute_time());
    bool slow = (t % 2000) < 100;
    bool fast = (t % 300)  < 150;

    if (fault_current() != FAULT_NONE) {
        gpio_put(PIN_LED_RED, fast);
        gpio_put(PIN_LED_YELLOW, 0);
        return;
    }
    gpio_put(PIN_LED_RED, 0);

    switch (power_fsm_state()) {
        case PS_STANDBY:        gpio_put(PIN_LED_YELLOW, slow); break;
        case PS_SHUTTING_DOWN:  gpio_put(PIN_LED_YELLOW, fast); break;
        case PS_RUNNING:
        case PS_BENCH_RUNNING:  gpio_put(PIN_LED_YELLOW, 1);    break;
        default:                gpio_put(PIN_LED_YELLOW, (t % 1000) < 500); break;
    }
}
