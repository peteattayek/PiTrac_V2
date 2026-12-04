// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
#include "panel.h"
#include "board.h"
#include "safe_state.h"
#include "power_fsm.h"
#include "shot.h"

#include "hardware/pwm.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"

#include <string.h>

// ~1 kHz PWM. Fast enough that no one perceives flicker, slow enough that the
// 47R/220R sink resistors and the FETs do not care about edge rate.
//   150 MHz / (150 * 1000) = 1000 Hz
#define PANEL_PWM_WRAP   999u
#define PANEL_PWM_DIV    150.0f

static uint s_slice_pwr, s_chan_pwr;

// The ready LED is plain SIO on/off, not PWM (ARCHITECTURE.md A7, 2026-10-02).
// GPIO12 is slice 6 channel A, the SAME channel as GPIO28 Gate_PWM, so a PWM
// ready LED would share its compare register with the strobe current setpoint.
// strobe.c owns slice 6; strobe_init() panics if GPIO12 is ever found on PWM.
// Percent requests map to on at >= READY_ON_PCT.
#define READY_ON_PCT 50

static int  s_ovr_pwr   = -1;   // -1 = automatic
static int  s_ovr_rdy   = -1;
static int  s_force_pat = -1;   // -1 = follow the FSM
static bool s_ready     = false;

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
        case PANEL_PAT_POWERING: return breathe(t, 600);
        case PANEL_PAT_BOOTING:  return breathe(t, 2000);
        case PANEL_PAT_RUNNING:  return 100;
        case PANEL_PAT_SHUTDOWN: return ((t % 300) < 150) ? 100 : 0;
        case PANEL_PAT_FAULT: {
            // Two quick pulses then a pause -- distinct at a glance from the
            // steady blink of a normal transition.
            uint32_t p = t % 1200;
            return (p < 120 || (p >= 240 && p < 360)) ? 100 : 0;
        }
        case PANEL_PAT_OFF:
        default:                 return 0;
    }
}

panel_pattern_t panel_pattern_for_state(void) {
    if (fault_current() != FAULT_NONE) return PANEL_PAT_FAULT;

    switch (power_fsm_state()) {
        // Dark, and it cannot be otherwise -- the rail feeding it is open.
        case PS_STANDBY:        return PANEL_PAT_OFF;
        case PS_POWERING_ON:    return PANEL_PAT_POWERING;
        case PS_PI_BOOTING:     return PANEL_PAT_BOOTING;
        case PS_RUNNING:
        case PS_BENCH_RUNNING:  return PANEL_PAT_RUNNING;
        case PS_SHUTTING_DOWN:  return PANEL_PAT_SHUTDOWN;
        default:                return PANEL_PAT_FAULT;
    }
}

void panel_update(void) {
    uint32_t t = to_ms_since_boot(get_absolute_time());

    int pwr;
    if (s_ovr_pwr >= 0) {
        pwr = s_ovr_pwr;                                   // explicit brightness wins
    } else if (s_force_pat >= 0) {
        pwr = pattern_pct((panel_pattern_t)s_force_pat, t); // forced pattern
    } else {
        // Automatic patterns run on time-since-state-entry, NOT free-running
        // time, so every state starts its pattern at the beginning. Without
        // this, a short-lived state shows an arbitrary slice of the waveform --
        // POWERING_ON could be caught near zero brightness and look like
        // nothing happened at all.
        pwr = pattern_pct(panel_pattern_for_state(), power_state_elapsed_ms());
    }

    int rdy;
    if (s_ovr_rdy >= 0) {
        rdy = s_ovr_rdy;
    } else if (fault_current() != FAULT_NONE) {
        rdy = 0;
    } else {
        const shot_state_t st = shot_state();
        if (st == SHOT_ARMED) {
            rdy = 100;
        } else if (st == SHOT_SETTLING) {
            rdy = ((t % 500u) < 250u) ? 100 : 0;   // 2 Hz blink while settling
        } else {
            rdy = s_ready ? 100 : 0;
        }
    }

    set_pct(s_slice_pwr, s_chan_pwr, pwr);
    gpio_put(PIN_READY_LED, rdy >= READY_ON_PCT);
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
    s_ovr_rdy = apply_ovr(s_ovr_rdy, rdy_pct);
}

bool panel_override_active(void) { return s_ovr_pwr >= 0 || s_ovr_rdy >= 0; }

void panel_force_pattern(int pattern) {
    s_force_pat = (pattern < 0 || pattern >= PANEL_PAT__COUNT) ? -1 : pattern;
    // A forced pattern is meaningless while a fixed brightness is pinned on top
    // of it, so release the brightness override at the same time.
    if (s_force_pat >= 0) s_ovr_pwr = -1;
}

int panel_forced_pattern(void) { return s_force_pat; }

void panel_set_ready(bool ready) { s_ready = ready; }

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
