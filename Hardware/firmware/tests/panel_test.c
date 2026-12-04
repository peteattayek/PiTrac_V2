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
static uint64_t     g_now_us = 0u;
static fault_t      g_fault  = FAULT_NONE;
static pstate_t     g_pstate = PS_RUNNING;
static uint32_t     g_pelap  = 0u;
static shot_state_t g_sstate = SHOT_IDLE;
static pwm_hw_t     g_pwm;
pwm_hw_t           *pwm_hw   = &g_pwm;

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

static bool ready_led_states_and_a7(void) {
    memset(g_pin, 0, sizeof g_pin);
    memset(&g_pwm, 0, sizeof g_pwm);
    g_now_us = 0u;
    g_fault  = FAULT_NONE;
    g_pstate = PS_RUNNING;
    g_pelap  = 0u;
    g_sstate = SHOT_IDLE;

    panel_init();
    // A7: GPIO12 MUST stay SIO output (never PWM slice 6A shared with GPIO28).
    CHECK(gpio_get_function(PIN_READY_LED) == GPIO_FUNC_SIO);
    CHECK(gpio_is_dir_out(PIN_READY_LED));
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    CHECK(gpio_get_function(PIN_PWR_BTN_LED) == GPIO_FUNC_PWM);

    // 1. SHOT_IDLE: dark by default; follows panel_set_ready().
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    panel_set_ready(true);
    panel_update();
    CHECK(gpio_get_out_level(PIN_READY_LED));
    panel_set_ready(false);
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));

    // 2. SHOT_SETTLING: 2 Hz blink (500 ms period, 250 ms ON / 250 ms OFF).
    g_sstate = SHOT_SETTLING;
    g_now_us = 0u;
    panel_update();
    CHECK(gpio_get_out_level(PIN_READY_LED));
    g_now_us = 249000u;
    panel_update();
    CHECK(gpio_get_out_level(PIN_READY_LED));
    g_now_us = 250000u;
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    g_now_us = 499000u;
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    g_now_us = 500000u;
    panel_update();
    CHECK(gpio_get_out_level(PIN_READY_LED));

    // 3. SHOT_ARMED: solid ON across all timestamps.
    g_sstate = SHOT_ARMED;
    for (uint32_t ms = 0u; ms < 1000u; ms += 125u) {
        g_now_us = (uint64_t)ms * 1000u;
        panel_update();
        CHECK(gpio_get_out_level(PIN_READY_LED));
    }

    // 4. Triggered/in-flight states turn Ready LED off when s_ready == false.
    g_sstate = SHOT_TRIGGERED;
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    g_sstate = SHOT_FIRING;
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));

    // 5. Any latched fault forces automatic Ready LED OFF even in ARMED/SETTLING/s_ready.
    g_fault = FAULT_SUPPLY_LOST;
    g_sstate = SHOT_ARMED;
    panel_set_ready(true);
    g_now_us = 0u;
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    g_sstate = SHOT_SETTLING;
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));

    // 6. Explicit panel_override() wins over automatic/fault and -1 restores automatic.
    panel_override(-2, 100);
    panel_update();
    CHECK(gpio_get_out_level(PIN_READY_LED));
    g_fault = FAULT_NONE;
    g_sstate = SHOT_ARMED;
    panel_override(-2, 0);
    panel_update();
    CHECK(!gpio_get_out_level(PIN_READY_LED));
    panel_override(-2, -1);
    panel_set_ready(false);
    panel_update();
    CHECK(gpio_get_out_level(PIN_READY_LED));

    // A7 invariant still intact after all transitions.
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
