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

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "ready_led_states_and_a7") == 0) {
        test_name = argv[1];
        if (!ready_led_states_and_a7()) return 1;
        printf("PASS %s\n", test_name);
        return 0;
    }
    fprintf(stderr, "Expected one registered test name\n");
    return 2;
}
