// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// cam_plan.c -- see cam_plan.h. Pure arithmetic: host-tested, and checked
// against the assembled PIO program in tests/cam_pio_test.c.

#include "cam_plan.h"
#include "board.h"

#include <stddef.h>
#include <string.h>

uint32_t cam_us_to_cycles(uint32_t us, uint32_t sys_hz) {
    uint64_t c = (uint64_t)us * (uint64_t)sys_hz / 1000000u;
    return c > UINT32_MAX ? UINT32_MAX : (uint32_t)c;
}

float cam_cycles_to_us(uint32_t cycles, uint32_t sys_hz) {
    if (sys_hz == 0u) return 0.0f;
    return (float)((double)cycles * 1e6 / (double)sys_hz);
}

// Loops for a span of `cycles` that the program spends `fixed` cycles of on top
// of the loops, rounded to the nearest loop and never below zero.
static uint32_t loops_for(uint32_t cycles, uint32_t fixed) {
    if (cycles <= fixed) return 0u;
    return (cycles - fixed + CAM_PIO_LOOP_CYCLES / 2u) / CAM_PIO_LOOP_CYCLES;
}

// Segment counts must be >= 1 because count == 0 is cam_handshake.pio's DONE sentinel.
static uint32_t loops_for_seg(uint32_t cycles, uint32_t fixed) {
    uint32_t n = loops_for(cycles, fixed);
    return n < 1u ? 1u : n;
}

cam_plan_err_t cam_plan_make_multi(const cam_req_t *r, const cam_multi_t *m,
                                   uint32_t sys_hz, cam_plan_t *out) {
    if (!r || !out) return CAM_PLAN_TIMEOUT;
    if (sys_hz < CAM_SYS_HZ_MIN || sys_hz > CAM_SYS_HZ_MAX) return CAM_PLAN_BAD_CLOCK;
    if (r->first_delay_us > CAM_FIRST_DELAY_MAX_US) return CAM_PLAN_FIRST_DELAY;
    if (r->timeout_us < CAM_TIMEOUT_MIN_US || r->timeout_us > CAM_TIMEOUT_MAX_US ||
        r->timeout_us < r->first_delay_us) return CAM_PLAN_TIMEOUT;

    uint8_t  fc = 1u;
    uint32_t h0_us = r->hold_us;
    uint32_t g_us  = 0u;
    uint32_t hr_us = 0u;

    if (m) {
        if (m->frame_count == 0u || m->frame_count > CAM_MAX_FRAMES) return CAM_PLAN_HOLD;
        fc    = m->frame_count;
        h0_us = m->hold0_us;
        if (fc > 1u) {
            g_us  = m->gap_us;
            hr_us = m->hold_rest_us;
            if (g_us < CAM_HOLD_MIN_US || g_us > CAM_HOLD_MAX_US ||
                hr_us < CAM_HOLD_MIN_US || hr_us > CAM_HOLD_MAX_US) return CAM_PLAN_HOLD;
        }
    }
    if (h0_us < CAM_HOLD_MIN_US || h0_us > CAM_HOLD_MAX_US) return CAM_PLAN_HOLD;

    // Max possible value: 250000 + 15 * 500000 = 7.75e6 << UINT32_MAX.
    const uint32_t total_us = h0_us + (uint32_t)(fc - 1u) * (g_us + hr_us);
    if (total_us < CAM_HOLD_MIN_US || total_us > CAM_HOLD_MAX_US) return CAM_PLAN_HOLD;

    cam_plan_t p;
    memset(&p, 0, sizeof p);
    p.sys_hz      = sys_hz;
    p.frame_count = fc;

    // FIRE = 5D + 14: the first delay.
    p.d = loops_for(cam_us_to_cycles(r->first_delay_us, sys_hz), CAM_PIO_FIRE_EARLY_CYCLES);
    // Trigger released at 5D + 5T + 18 when nothing answers: the timeout.
    uint32_t to_cycles = cam_us_to_cycles(r->timeout_us, sys_hz);
    uint32_t used      = CAM_PIO_LOOP_CYCLES * p.d + CAM_PIO_TIMEOUT_RELEASE_CYCLES;
    p.t = to_cycles > used ? loops_for(to_cycles - used, 0u) : 0u;
    // Frame 0 falls at FIRE + 5H + 11.
    p.h = loops_for_seg(cam_us_to_cycles(h0_us, sys_hz), CAM_PIO_HOLD_RELEASE_CYCLES);
    if (fc > 1u) {
        p.g      = loops_for_seg(cam_us_to_cycles(g_us,  sys_hz), CAM_PIO_SEG_OVERHEAD_CYCLES);
        p.h_rest = loops_for_seg(cam_us_to_cycles(hr_us, sys_hz), CAM_PIO_SEG_OVERHEAD_CYCLES);
    }

    if (p.d > CAM_COUNT_MAX) return CAM_PLAN_FIRST_DELAY;
    if (p.t > CAM_COUNT_MAX) return CAM_PLAN_TIMEOUT;
    if (p.h > CAM_COUNT_MAX || p.g > CAM_COUNT_MAX || p.h_rest > CAM_COUNT_MAX)
        return CAM_PLAN_HOLD;
    *out = p;
    return CAM_PLAN_OK;
}

cam_plan_err_t cam_plan_make(const cam_req_t *r, uint32_t sys_hz, cam_plan_t *out) {
    return cam_plan_make_multi(r, NULL, sys_hz, out);
}

const char *cam_plan_err_text(cam_plan_err_t e) {
    switch (e) {
        case CAM_PLAN_OK:          return "ok";
        case CAM_PLAN_BAD_CLOCK:   return "the system clock is outside the range the handshake is written for";
        case CAM_PLAN_FIRST_DELAY: return "first delay over the maximum";
        case CAM_PLAN_TIMEOUT:     return "timeout out of range, or shorter than the first delay";
        case CAM_PLAN_HOLD:        return "trigger hold out of range";
    }
    return "?";
}

uint32_t cam_fire_early_cycles(const cam_plan_t *p) {
    return CAM_PIO_LOOP_CYCLES * p->d + CAM_PIO_FIRE_EARLY_CYCLES;
}

uint32_t cam_timeout_release_cycles(const cam_plan_t *p) {
    return CAM_PIO_LOOP_CYCLES * (p->d + p->t) + CAM_PIO_TIMEOUT_RELEASE_CYCLES;
}

uint32_t cam_release_after_fire_cycles(const cam_plan_t *p, uint32_t fire_cycles) {
    if (!p) return fire_cycles;
    uint64_t total = (uint64_t)fire_cycles
                   + (uint64_t)CAM_PIO_LOOP_CYCLES * p->h
                   + (uint64_t)CAM_PIO_HOLD_RELEASE_CYCLES;
    if (p->frame_count > 1u) {
        const uint64_t per_extra =
            (uint64_t)CAM_PIO_LOOP_CYCLES * p->g      + (uint64_t)CAM_PIO_SEG_OVERHEAD_CYCLES +
            (uint64_t)CAM_PIO_LOOP_CYCLES * p->h_rest + (uint64_t)CAM_PIO_SEG_OVERHEAD_CYCLES;
        total += (uint64_t)(p->frame_count - 1u) * per_extra;
    }
    return total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
}

cam_decoded_t cam_decode(uint32_t word, const cam_plan_t *p) {
    cam_decoded_t d = { CAM_OUT_BAD_WORD, 0u, 0u, 0u, false };
    if (!p) return d;

    if (word == CAM_WORD_TIMEOUT) {
        d.outcome = CAM_OUT_TIMEOUT;
        return d;
    }

    if ((word & 0x80000000u) == 0u) {
        // Early: poll k = D - X saw both strobes; FIRE waits out the first delay.
        if (word > p->d) return d;
        uint32_t k = p->d - word;
        d.outcome       = CAM_OUT_EARLY;
        d.x             = word;
        d.detect_cycles = CAM_PIO_EARLY_POLL0_CYCLES + CAM_PIO_LOOP_CYCLES * k;
        d.fire_cycles   = cam_fire_early_cycles(p);
        return d;
    }

    // Late: poll j = T - X of the late window saw them; FIRE at once.
    uint32_t x = ~word;
    if (x > p->t) return d;
    uint32_t j = p->t - x;
    d.outcome       = CAM_OUT_LATE;
    d.x             = x;
    d.detect_cycles = CAM_PIO_LOOP_CYCLES * p->d + CAM_PIO_LATE_POLL0_CYCLES
                    + CAM_PIO_LOOP_CYCLES * j;
    d.fire_cycles   = d.detect_cycles + CAM_PIO_FIRE_LATE_CYCLES;
    d.delay_clamped = true;
    return d;
}

const char *cam_outcome_text(cam_outcome_t o) {
    switch (o) {
        case CAM_OUT_EARLY:    return "both strobes within the first delay: fired at the first delay";
        case CAM_OUT_LATE:     return "both strobes after the first delay: fired at once (delay clamped to 0)";
        case CAM_OUT_TIMEOUT:  return "TIMEOUT: both strobes not seen; trigger dropped, nothing fired";
        case CAM_OUT_BAD_WORD: return "BAD WORD from the handshake engine";
    }
    return "?";
}
