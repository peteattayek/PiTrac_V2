// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Host tests for real src/panel.c (v1.65 P12 Ready LED UX + ARCHITECTURE.md A7
// SIO-only GPIO12 invariant).

#include "sdk_standin.h"
#include "board.h"
#include "panel.h"
#include "power_fsm.h"
#include "safe_state.h"
#include "shot.h"
#include "strobe.h"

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

#define NPINS 48u
static struct { gpio_function_t fn; bool out, dir_out; } g_pin[NPINS];
static uint64_t     g_now_us    = 0u;
static fault_t      g_fault     = FAULT_NONE;
static pstate_t     g_pstate    = PS_RUNNING;
static uint32_t     g_pelap     = 0u;
static shot_state_t g_sstate    = SHOT_IDLE;
static bool         g_armed_live = false;
static uint16_t     g_beam_pm   = 0u;
static bool         g_cal_act   = false;
static pwm_hw_t     g_pwm;
pwm_hw_t           *pwm_hw      = &g_pwm;

absolute_time_t get_absolute_time(void) { return g_now_us; }
uint32_t        to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }

void gpio_put(uint p, bool v) { if (p < NPINS) g_pin[p].out = v; }
void gpio_set_dir(uint p, bool out) { if (p < NPINS) g_pin[p].dir_out = out; }
void gpio_set_function(uint p, gpio_function_t fn) { if (p < NPINS) g_pin[p].fn = fn; }
bool gpio_get(uint p) { return p < NPINS ? g_pin[p].out : false; }
bool gpio_get_out_level(uint p) { return p < NPINS ? g_pin[p].out : false; }
bool gpio_is_dir_out(uint p) { return p < NPINS ? g_pin[p].dir_out : false; }
gpio_function_t gpio_get_function(uint p) { return p < NPINS ? g_pin[p].fn : GPIO_FUNC_NULL; }

uint pwm_gpio_to_slice_num(uint pin) { return (pin >> 1) & 7u; }
uint pwm_gpio_to_channel(uint pin)   { return pin & 1u; }
pwm_config pwm_get_default_config(void) { pwm_config c = {0u, 0u, 0u}; return c; }
void pwm_config_set_wrap(pwm_config *c, uint16_t wrap) { c->top = wrap; }
void pwm_config_set_clkdiv(pwm_config *c, float div) { c->div = (uint32_t)div; }
void pwm_config_set_clkdiv_int(pwm_config *c, uint div) { c->div = div; }
void pwm_init(uint slice, const pwm_config *c, bool start) {
    g_pwm.slice[slice].top = c->top;
    g_pwm.slice[slice].div = c->div;
    (void)start;
}
void pwm_set_chan_level(uint slice, uint chan, uint16_t level) {
    uint32_t cc = g_pwm.slice[slice].cc;
    if (chan) cc = (cc & 0x0000FFFFu) | ((uint32_t)level << 16);
    else      cc = (cc & 0xFFFF0000u) | level;
    g_pwm.slice[slice].cc = cc;
}

fault_t      fault_current(void) { return g_fault; }
pstate_t     power_fsm_state(void) { return g_pstate; }
uint32_t     power_state_elapsed_ms(void) { return g_pelap; }
shot_state_t shot_state(void) { return g_sstate; }
bool         shot_armed_live(void) { return g_armed_live; }
uint16_t     shot_beam_applied_duty_permille(void) { return g_beam_pm; }
bool         strobe_cal_active(void) { return g_cal_act; }

static uint16_t pwr_pwm_level(void) {
    const uint slice = pwm_gpio_to_slice_num(PIN_PWR_BTN_LED);
    const uint chan  = pwm_gpio_to_channel(PIN_PWR_BTN_LED);
    const uint32_t cc = g_pwm.slice[slice].cc;
    return (uint16_t)(chan ? (cc >> 16) : (cc & 0xFFFFu));
}

static bool ready_led_states_and_a7(void) {
    memset(g_pin, 0, sizeof g_pin);
    memset(&g_pwm, 0, sizeof g_pwm);
    g_now_us     = 0u;
    g_fault      = FAULT_NONE;
    g_pstate     = PS_RUNNING;
    g_pelap      = 0u;
    g_sstate     = SHOT_IDLE;
    g_armed_live = false;
    g_beam_pm    = 0u;
    g_cal_act    = false;

    panel_init();
    panel_override(-1, -1);
    panel_force_pattern(-1);

    // A7: GPIO12 MUST stay SIO output OFF (never PWM slice 6A shared with GPIO28).
    CHECK(gpio_get_function(PIN_READY_LED) == GPIO_FUNC_SIO);
    CHECK(gpio_is_dir_out(PIN_READY_LED));
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    CHECK(gpio_get_function(PIN_PWR_BTN_LED) == GPIO_FUNC_PWM);
    CHECK(pwm_gpio_to_slice_num(PIN_PWR_BTN_LED) == 5u &&
          pwm_gpio_to_channel(PIN_PWR_BTN_LED) == 1u);

    // 1. PS_STANDBY -> OFF (0%) even if fault or armed flags are set.
    g_pstate = PS_STANDBY;
    g_fault  = FAULT_SUPPLY_LOST;
    g_sstate = SHOT_ARMED;
    g_armed_live = true;
    g_now_us = 50000u;
    panel_update();
    CHECK(pwr_pwm_level() == 0u && !gpio_get_out_level(PIN_READY_LED));
    g_fault = FAULT_NONE;
    g_sstate = SHOT_IDLE;
    g_armed_live = false;

    // 2. PS_POWERING_ON / PS_PI_BOOTING / PS_SHUTTING_DOWN -> fast blink (300 ms, 50%).
    const pstate_t trans[3] = { PS_POWERING_ON, PS_PI_BOOTING, PS_SHUTTING_DOWN };
    for (int i = 0; i < 3; i++) {
        g_pstate = trans[i];
        g_now_us = 0u;       panel_update(); CHECK(pwr_pwm_level() == 1000u);
        g_now_us = 149000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
        g_now_us = 150000u;  panel_update(); CHECK(pwr_pwm_level() == 0u);
        g_now_us = 299000u;  panel_update(); CHECK(pwr_pwm_level() == 0u);
        g_now_us = 300000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
        CHECK(!gpio_get_out_level(PIN_READY_LED));
    }

    // 3. PS_RUNNING / PS_BENCH_RUNNING + SHOT_IDLE -> smooth breathing (2500 ms).
    g_pstate = PS_RUNNING;
    g_sstate = SHOT_IDLE;
    g_armed_live = false;
    g_beam_pm = 0u;
    g_cal_act = false;
    g_now_us = 0u;        panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 625000u;   panel_update(); CHECK(pwr_pwm_level() == 500u);
    g_now_us = 1250000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 1875000u;  panel_update(); CHECK(pwr_pwm_level() == 500u);
    g_now_us = 2500000u;  panel_update(); CHECK(pwr_pwm_level() == 0u);
    CHECK(!gpio_get_out_level(PIN_READY_LED));

    // 4. 5% DRY wake standby (SHOT_ARMED, !live, duty <= 100 pm) -> breathing (2500 ms).
    g_sstate = SHOT_ARMED;
    g_armed_live = false;
    g_beam_pm = 50u;
    g_now_us = 0u;        panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 625000u;   panel_update(); CHECK(pwr_pwm_level() == 500u);
    g_now_us = 1250000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
    // Exact 10% boundary (100 pm) still breathes; 101 pm (> 10%) goes solid.
    g_beam_pm = 100u;
    g_now_us = 0u;        panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_beam_pm = 101u;
    g_now_us = 0u;        panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_beam_pm = 250u;     // explicit 25% DRY bench session -> solid ON
    g_now_us = 0u;        panel_update(); CHECK(pwr_pwm_level() == 1000u);
    CHECK(!gpio_get_out_level(PIN_READY_LED));

    // 5. SHOT_SETTLING -> slow blink (800 ms, 50% = 1.25 Hz).
    g_sstate = SHOT_SETTLING;
    g_armed_live = true;
    g_beam_pm = 250u;
    g_cal_act = false;
    g_now_us = 0u;       panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 399000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 400000u;  panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 799000u;  panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 800000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
    CHECK(!gpio_get_out_level(PIN_READY_LED));

    // 6. strobe_cal_active() while SHOT_IDLE -> slow blink (800 ms, 50%).
    g_sstate = SHOT_IDLE;
    g_armed_live = false;
    g_beam_pm = 0u;
    g_cal_act = true;
    g_now_us = 0u;       panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 400000u;  panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 800000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_cal_act = false;

    // 7. Optical LIVE armed -> solid ON (100%).
    g_pstate = PS_RUNNING;
    g_sstate = SHOT_ARMED;
    g_armed_live = true;
    g_beam_pm = 250u;
    for (uint32_t ms = 0u; ms < 1200u; ms += 150u) {
        g_now_us = (uint64_t)ms * 1000u;
        panel_update();
        CHECK(pwr_pwm_level() == 1000u && !gpio_get_out_level(PIN_READY_LED));
    }

    // 8. MIC_ONLY beam-off LIVE putt mode (shot_armed_live()==true, beam=0) -> solid ON (100%).
    g_pstate = PS_BENCH_RUNNING;
    g_sstate = SHOT_ARMED;
    g_armed_live = true;
    g_beam_pm = 0u;
    for (uint32_t ms = 0u; ms < 1200u; ms += 150u) {
        g_now_us = (uint64_t)ms * 1000u;
        panel_update();
        CHECK(pwr_pwm_level() == 1000u && !gpio_get_out_level(PIN_READY_LED));
    }

    // 9. FAULT (highest active priority over ARMED/SETTLING/cal) -> double-pulse
    //    (0-120 ms, 240-360 ms per 1200 ms).
    g_pstate = PS_RUNNING;
    g_fault  = FAULT_SUPPLY_LOST;
    g_sstate = SHOT_ARMED;
    g_armed_live = true;
    g_cal_act = true;
    g_now_us = 0u;        panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 119000u;   panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 120000u;   panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 239000u;   panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 240000u;   panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 359000u;   panel_update(); CHECK(pwr_pwm_level() == 1000u);
    g_now_us = 360000u;   panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 1199000u;  panel_update(); CHECK(pwr_pwm_level() == 0u);
    g_now_us = 1200000u;  panel_update(); CHECK(pwr_pwm_level() == 1000u);
    CHECK(!gpio_get_out_level(PIN_READY_LED));

    // 10. GPIO12 stays strictly SIO OFF even under panel_set_ready(true) & panel_override.
    g_fault = FAULT_NONE;
    g_cal_act = false;
    panel_set_ready(true);
    panel_override(-2, 100);
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    CHECK(gpio_get_function(PIN_READY_LED) == GPIO_FUNC_SIO);

    // Explicit PWR brightness override still works and -1 returns to auto.
    panel_override(42, -1);
    panel_update();
    CHECK(pwr_pwm_level() == 420u && !gpio_get_out_level(PIN_READY_LED));
    // A forgotten bench override must not hide standby or a latched fault.
    g_pstate = PS_STANDBY;
    panel_update();
    CHECK(pwr_pwm_level() == 0u);
    g_pstate = PS_BENCH_RUNNING;
    g_fault = FAULT_SUPPLY_LOST;
    panel_update();
    CHECK(pwr_pwm_level() == 1000u);
    panel_force_pattern(PANEL_PAT_RUNNING);
    g_now_us = 1350000u;
    panel_update();
    CHECK(pwr_pwm_level() == 0u);
    panel_force_pattern(-1);
    g_fault = FAULT_NONE;
    panel_override(-1, -1);
    panel_update();
    CHECK(pwr_pwm_level() == 1000u && !gpio_get_out_level(PIN_READY_LED));
    CHECK(gpio_get_function(PIN_READY_LED) == GPIO_FUNC_SIO);
    return true;
}

static bool check_ready_off(void) {
    CHECK(gpio_get_function(PIN_READY_LED) == GPIO_FUNC_SIO);
    CHECK(gpio_is_dir_out(PIN_READY_LED));
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    return true;
}

static bool post_trigger_ring_led_timeline(void) {
    memset(g_pin, 0, sizeof g_pin);
    memset(&g_pwm, 0, sizeof g_pwm);
    g_now_us     = 0u;
    g_fault      = FAULT_NONE;
    g_pstate     = PS_RUNNING;
    g_pelap      = 0u;
    g_sstate     = SHOT_ARMED;
    g_armed_live = true;
    g_beam_pm    = 250u;
    g_cal_act    = false;

    panel_init();
    panel_override(-1, -1);
    panel_force_pattern(-1);
    CHECK(check_ready_off());

    // 1. LIVE armed -> solid ON, then trigger -> 0..499 ms OFF, 500..899 ms ON,
    //    900..1299 ms OFF (phase-aligned 1.25 Hz slow blink, no breathing),
    //    seamlessly through SHOT_SETTLING, snapping solid on SHOT_ARMED (LIVE).
    g_now_us = 1234000ull; // t0 = 1234 ms (deliberately non-aligned to 800 ms / 2500 ms)
    panel_update();
    CHECK(pwr_pwm_level() == 1000u && check_ready_off());

    panel_notify_shot_triggered();
    g_sstate     = SHOT_IDLE;
    g_armed_live = false;
    g_now_us = 1234000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 1484000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 1733000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());

    // At t0+500..899 ms: clean 100% ON (first half of 1.25 Hz slow blink).
    g_now_us = 1734000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 1934000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 2133000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());

    // At t0+900..1299 ms: 0% OFF (second half of slow blink, never breathing).
    g_now_us = 2134000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 2533000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());

    // Cycle 2 ON at t0+1300 ms, continuing seamlessly into SHOT_SETTLING at t0+1500 ms.
    g_now_us = 2534000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_sstate     = SHOT_SETTLING;
    g_armed_live = true;
    g_now_us = 2734000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 2933000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 2934000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());

    // Re-entering SHOT_ARMED (LIVE) during a blink-OFF half immediately snaps solid ON
    // and clears the trigger latch (verified by subsequent SHOT_IDLE breathing).
    g_sstate     = SHOT_ARMED;
    g_armed_live = true;
    g_now_us = 3034000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_sstate     = SHOT_IDLE;
    g_armed_live = false;
    g_now_us = 3125000ull; // 3125 % 2500 = 625 -> breathe = 50% (500 PWM)
    panel_update();
    CHECK(pwr_pwm_level() == 500u && check_ready_off());

    // 2. Fallback to breathing if Pi never re-arms past t0 + 4500 ms.
    g_now_us = 1000000ull;
    panel_notify_shot_triggered();
    g_sstate = SHOT_IDLE;
    g_now_us = 5499000ull; // elapsed = 4499 ms (last ms of blink cycle 4 OFF)
    panel_update();
    CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 5500000ull; // elapsed = 4500 ms -> clears latch, breathe(5500, 2500) = 40%
    panel_update();
    CHECK(pwr_pwm_level() == 400u && check_ready_off());
    g_now_us = 6250000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 6875000ull; panel_update(); CHECK(pwr_pwm_level() == 500u && check_ready_off());
    g_now_us = 7500000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());

    // 3. Early SHOT_SETTLING at t0 + 200 ms STILL holds 0% OFF through t0 + 499 ms,
    //    blinks ON cleanly at t0 + 500 ms, and continues slow blink past t0 + 4500 ms.
    g_now_us = 2000000ull;
    panel_notify_shot_triggered();
    g_sstate = SHOT_SETTLING;
    g_now_us = 2200000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 2499000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 2500000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 2899000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 2900000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    // Past 4500 ms while still in SHOT_SETTLING: latch clears, normal (t % 800) < 400 blinks.
    g_now_us = 6500000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 6800000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 7200000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_sstate = SHOT_IDLE;
    g_now_us = 7500000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());

    // 4. Standalone panel_update() polling catches SHOT_TRIGGERED..SHOT_LOGGING
    //    without panel_notify_shot_triggered(), keeping t0 pinned at initial trigger.
    g_sstate = SHOT_TRIGGERED;
    g_now_us = 3000000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_sstate = SHOT_ANALYSING;
    g_now_us = 3020000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_sstate = SHOT_FIRING;
    g_now_us = 3100000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_sstate = SHOT_LOGGING;
    g_now_us = 3150000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_sstate = SHOT_IDLE;
    g_now_us = 3499000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 3500000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());

    // 5. 5% DRY wake-standby trigger gets OFF->blink, and panel_clear_shot_trigger()
    //    immediately restores breathing.
    panel_clear_shot_trigger();
    g_sstate     = SHOT_ARMED;
    g_armed_live = false;
    g_beam_pm    = 50u;
    g_now_us = 625000ull; panel_update(); CHECK(pwr_pwm_level() == 500u && check_ready_off());
    panel_notify_shot_triggered();
    g_sstate = SHOT_IDLE;
    g_now_us = 1124000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 1125000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    panel_clear_shot_trigger();
    g_now_us = 1325000ull; // breathe(1325, 2500) = 94% -> 940 PWM
    panel_update();
    CHECK(pwr_pwm_level() == 940u && check_ready_off());

    // 6. PS_STANDBY and FAULT override the post-trigger timer AND clear the latch.
    g_now_us = 10000000ull;
    panel_notify_shot_triggered();
    g_sstate = SHOT_IDLE;
    g_pstate = PS_STANDBY;
    g_now_us = 10600000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_pstate = PS_RUNNING;
    g_now_us = 10700000ull; // breathe(10700, 2500) = 56% -> 560 PWM (NOT slow-blink 1000!)
    panel_update();
    CHECK(pwr_pwm_level() == 560u && check_ready_off());

    g_now_us = 20000000ull;
    panel_notify_shot_triggered();
    g_fault  = FAULT_SUPPLY_LOST;
    g_now_us = 20400000ull; // elapsed=400<500 (would be OFF), 20400%1200=0 -> FAULT pulse ON!
    panel_update();
    CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_fault  = FAULT_NONE;
    g_now_us = 20600000ull; // breathe(20600, 2500) = 48% -> 480 PWM (latch cleared by FAULT!)
    panel_update();
    CHECK(pwr_pwm_level() == 480u && check_ready_off());

    // 7. Wrap-safe uint32_t millisecond subtraction across 0xFFFFFFFF -> 0x00000000.
    const uint64_t wrap_t0 = (uint64_t)0xFFFFFF00u;
    g_now_us = wrap_t0 * 1000ull;
    panel_notify_shot_triggered();
    g_sstate = SHOT_IDLE;
    g_now_us = (wrap_t0 + 499ull) * 1000ull;  panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = (wrap_t0 + 500ull) * 1000ull;  panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = (wrap_t0 + 900ull) * 1000ull;  panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = (wrap_t0 + 4500ull) * 1000ull; panel_update(); CHECK(pwr_pwm_level() == 600u && check_ready_off());

    // 8. Delayed first poll and bench masks must not move the real trigger.
    // Choose t0 so the boot-relative calibration blink is opposite at 500/900 ms.
    g_now_us = 1000000ull;
    panel_notify_shot_triggered();
    g_sstate = SHOT_ANALYSING;
    g_now_us = 1100000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    panel_override(42, -1);
    g_sstate = SHOT_LOGGING;
    g_now_us = 1200000ull; panel_update(); CHECK(pwr_pwm_level() == 420u && check_ready_off());
    panel_force_pattern(PANEL_PAT_RUNNING);
    g_sstate = SHOT_IDLE;
    g_cal_act = true;
    g_now_us = 1499000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    panel_force_pattern(-1);
    g_now_us = 1500000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_now_us = 1900000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 5500000ull; panel_update(); CHECK(pwr_pwm_level() == 0u && check_ready_off());
    g_now_us = 5600000ull; panel_update(); CHECK(pwr_pwm_level() == 1000u && check_ready_off());
    g_cal_act = false;

    // Releasing an override during a bench shot must not manufacture a new edge.
    panel_override(42, -1);
    panel_note_test_or_probe();
    g_sstate = SHOT_CAM_WAIT;
    g_now_us = 5624000ull; panel_update(); CHECK(pwr_pwm_level() == 420u && check_ready_off());
    panel_override(-1, -1);
    g_now_us = 5625000ull; panel_update(); CHECK(pwr_pwm_level() == 500u && check_ready_off());

    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
        { "ready_led_states_and_a7", ready_led_states_and_a7 },
        { "post_trigger_ring_led_timeline", post_trigger_ring_led_timeline },
    };
    if (argc == 2) {
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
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
