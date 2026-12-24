// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// cam_pio_test.c -- runs the ASSEMBLED cam_handshake.pio, strobe_gate.pio and
// strobe_burst.pio (the words pioasm generates for the firmware build) in
// tests/pio_sim.c, and checks every cycle count cam_plan.h claims against them.
//
// The camera is modelled at the pads: each strobe rises a set number of system
// clocks after the trigger's pad rises (the 7a loopback is 0) and falls when the
// trigger falls. The PIO sees every input 2 clocks late (the synchroniser).

#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PICO_NO_HARDWARE 1
#include "cam_handshake.pio.h"
#include "strobe_gate.pio.h"
#include "strobe_burst.pio.h"
#include "strobe_tail.pio.h"
#include "detect.pio.h"

#include "pio_sim.h"
#include "cam_plan.h"
#include "strobe_plan.h"
#include "strobe_profile.h"
#include "detect_shot.h"
#include "board.h"

#ifndef count_of
#define count_of(a) (sizeof(a) / sizeof((a)[0]))
#endif

static const char *test_name;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #c); \
    return false; } } while (0)

#define SYS_HZ 150000000u
#define NEVER  UINT64_MAX

// Where the firmware loads them (camera.c, strobe.c): the camera program at the
// top of PIO1, the burst at the top of PIO0 with the gate immediately below it.
#define CAM_OFFSET    (32u - (unsigned)count_of_cam())
#define BURST_OFFSET  (32u - (unsigned)(sizeof strobe_burst_program_instructions / 2u))
#define GATE_OFFSET   (BURST_OFFSET - 1u)

static size_t count_of_cam(void) { return sizeof cam_handshake_program_instructions / 2u; }

// ---------------------------------------------------------------------------
// The rig: the camera state machine and a model camera.
// ---------------------------------------------------------------------------
typedef struct {
    uint64_t lat0, lat1;      // trigger pad rise -> strobe pad high, cycles (NEVER: no strobe)
    uint64_t s0_width;        // strobe 0 falls again this long after it rose (0: stays up)
    uint64_t s1_width;        // strobe 1 likewise
} cam_model_t;

typedef struct {
    pio_sim_t   cam;
    bool        irq_pio1[8];
    bool        irq_pio0[8];  // the strobe engine's block: the camera's `irq prev`
    cam_model_t model;
    bool        trig_prev;
    int64_t     rise_pad, fall_pad;
    uint64_t    trig_rises[CAM_MAX_FRAMES + 2u];
    uint64_t    trig_falls[CAM_MAX_FRAMES + 2u];
    unsigned    n_trig_rise, n_trig_fall;
    uint32_t    cam_feed[2u * CAM_MAX_FRAMES];
    size_t      cam_feed_n, cam_feed_i;
    uint32_t    words[8];
    uint64_t    word_cycle[8];
    unsigned    nwords;
    // Optional: the strobe engine on PIO0, sharing irq_pio0.
    bool        with_strobe;
    pio_sim_t   str;
    uint32_t    feed[2u * STROBE_BURST_MAX_PULSES + 1u];
    size_t      feed_n, feed_i;
    bool        pulse_prev;
    uint64_t    pulse_rise[STROBE_BURST_MAX_PULSES + 2u];
    uint64_t    pulse_fall[STROBE_BURST_MAX_PULSES + 2u];
    unsigned    n_rise, n_fall;
    bool        gate_left;    // the strobe SM's PC ever left the gate
} rig_t;

static uint32_t rig_pins(uint64_t cycle, void *ctx) {
    rig_t *r = (rig_t *)ctx;
    bool trig = ((r->cam.out_level >> 10) & 1u) != 0u;
    if (trig && !r->trig_prev) {
        if (r->rise_pad < 0) r->rise_pad = (int64_t)cycle;
        if (r->n_trig_rise < count_of(r->trig_rises)) r->trig_rises[r->n_trig_rise++] = cycle;
    }
    if (!trig && r->trig_prev) {
        r->fall_pad = (int64_t)cycle;
        if (r->n_trig_fall < count_of(r->trig_falls)) r->trig_falls[r->n_trig_fall++] = cycle;
    }
    r->trig_prev = trig;

    uint32_t v = trig ? 1u << 10 : 0u;
    if (r->rise_pad >= 0 && trig) {
        uint64_t t = cycle - (uint64_t)r->rise_pad;
        if (r->model.lat0 != NEVER && t >= r->model.lat0 &&
            !(r->model.s0_width && t >= r->model.lat0 + r->model.s0_width)) v |= 1u << 8;
        if (r->model.lat1 != NEVER && t >= r->model.lat1 &&
            !(r->model.s1_width && t >= r->model.lat1 + r->model.s1_width)) v |= 1u << 9;
    }
    return v;
}

static void rig_init(rig_t *r, cam_model_t m) {
    memset(r, 0, sizeof(*r));
    r->model = m;
    r->rise_pad = r->fall_pad = -1;

    pio_sim_t *s = &r->cam;
    pio_sim_init(s, r->irq_pio1);
    s->irq_prev = r->irq_pio0;
    pio_sim_load(s, cam_handshake_program_instructions, (unsigned)count_of_cam(), CAM_OFFSET);
    // As cam_handshake_program_init() configures it.
    s->wrap_bottom = CAM_OFFSET + cam_handshake_wrap_target;
    s->wrap_top    = CAM_OFFSET + cam_handshake_wrap;
    s->set_base = PIN_CAM_TRIGGER;  s->set_count = 1;
    s->out_base = PIN_CAM_TRIGGER;  s->out_count = 1;
    s->in_base  = PIN_CAM_STROBE_0; s->in_count = 2;      // both strobes, one read
    s->in_shift_right = false;                            // `in null, 30` keeps the low bits
    s->out_shift_right = true;      s->pull_thresh = 32;
    s->clkdiv = 1;
    s->pins = rig_pins;
    s->pins_ctx = r;
    pio_sim_set_pc(s, CAM_OFFSET);
}

// The strobe engine as strobe.c sets up a camera-gated burst: PC on the gate.
static bool rig_add_strobe(rig_t *r, const strobe_burst_t *b, uint32_t phase) {
    r->with_strobe = true;
    pio_sim_t *s = &r->str;
    pio_sim_init(s, r->irq_pio0);
    pio_sim_load(s, strobe_burst_program_instructions,
                 (unsigned)(sizeof strobe_burst_program_instructions / 2u), BURST_OFFSET);
    pio_sim_load(s, strobe_gate_program_instructions, 1u, GATE_OFFSET);
    s->wrap_bottom = BURST_OFFSET + strobe_burst_wrap_target;
    s->wrap_top    = BURST_OFFSET + strobe_burst_wrap;
    s->set_base = PIN_STROBE_PULSE; s->set_count = 1;
    s->sideset_base = PIN_STROBE_PULSE; s->sideset_count = 1; s->sideset_opt = true;
    s->out_shift_right = false;
    s->clkdiv = SYS_HZ / 1000000u;  // strobe_burst_program_init(): 1 MHz
    s->clk_phase = phase;
    r->feed_n = strobe_encode(b, r->feed, count_of(r->feed));
    if (r->feed_n == 0u) return false;
    pio_sim_set_pc(s, GATE_OFFSET);
    s->enabled = true;
    return true;
}

static void rig_step(rig_t *r) {
    if (r->with_strobe) {
        pio_sim_t *s = &r->str;
        // The feed DMA keeps the TX FIFO topped up.
        while (r->feed_i < r->feed_n && pio_sim_tx_push(s, r->feed[r->feed_i])) r->feed_i++;
        pio_sim_step(s);   // first: a flag the camera sets this cycle is seen next cycle
        if (s->pc != GATE_OFFSET) r->gate_left = true;
        bool p = ((s->out_level >> PIN_STROBE_PULSE) & 1u) != 0u;
        if (p && !r->pulse_prev && r->n_rise < count_of(r->pulse_rise)) r->pulse_rise[r->n_rise++] = s->cycle;
        if (!p && r->pulse_prev && r->n_fall < count_of(r->pulse_fall)) r->pulse_fall[r->n_fall++] = s->cycle;
        r->pulse_prev = p;
    }
    while (r->cam_feed_i < r->cam_feed_n && pio_sim_tx_push(&r->cam, r->cam_feed[r->cam_feed_i]))
        r->cam_feed_i++;
    pio_sim_step(&r->cam);
    uint32_t w;
    while (pio_sim_rx_pop(&r->cam, &w))
        if (r->nwords < count_of(r->words)) { r->word_cycle[r->nwords] = r->cam.cycle; r->words[r->nwords++] = w; }
}

// The cycle the `set pins, 1` ran: the pad shows it one clock later.
static int64_t set_cycle(const rig_t *r) { return r->rise_pad - 1; }
static int64_t release_cycle(const rig_t *r) { return r->fall_pad < 0 ? -1 : r->fall_pad - 1 - set_cycle(r); }
static int64_t fire_cycle(const rig_t *r) {
    return r->cam.irq_set_count[8u + 4u] ? (int64_t)r->cam.irq_set_cycle[8u + 4u] - set_cycle(r) : -1;
}

// One handshake: push the plan, run until END/TIMEOUT (and a little after).
static void rig_run(rig_t *r, const cam_plan_t *p, uint64_t max_cycles) {
    pio_sim_tx_push(&r->cam, p->d);
    pio_sim_tx_push(&r->cam, p->t);
    if (p->frame_count <= 1u) {
        r->cam_feed_n = r->cam_feed_i = 0u;
        pio_sim_tx_push(&r->cam, cam_seg_word(p->h, true));
        pio_sim_tx_push(&r->cam, 0u);
    } else {
        size_t n = 0u;
        r->cam_feed[n++] = cam_seg_word(p->h, true);
        for (uint8_t f = 1u; f < p->frame_count; f++) {
            r->cam_feed[n++] = cam_seg_word(p->g, false);
            r->cam_feed[n++] = cam_seg_word(p->h_rest, true);
        }
        r->cam_feed[n++] = 0u;
        r->cam_feed_n = n;
        r->cam_feed_i = 2u;
        pio_sim_tx_push(&r->cam, r->cam_feed[0]);
        pio_sim_tx_push(&r->cam, r->cam_feed[1]);
    }
    r->cam.enabled = true;
    uint64_t end = r->cam.cycle + max_cycles;
    while (r->cam.cycle < end) {
        rig_step(r);
        bool done_rx = (r->nwords >= 2u) ||
                       (r->nwords == 1u && r->words[0] == CAM_WORD_TIMEOUT);
        if (done_rx && r->fall_pad >= 0 && r->cam.cycle > (uint64_t)r->fall_pad + 16u &&
            (!r->with_strobe || r->str.irq[0] || !r->gate_left)) break;
    }
}

static cam_plan_t plan_us(uint32_t first, uint32_t timeout, uint32_t hold) {
    cam_req_t q = { first, timeout, hold };
    cam_plan_t p;
    memset(&p, 0, sizeof p);
    if (cam_plan_make(&q, SYS_HZ, &p) != CAM_PLAN_OK) { fprintf(stderr, "bad plan\n"); exit(2); }
    return p;
}

// The first cycle at which the PIO sees BOTH strobes high: pad rise is set+1,
// the strobes follow by their latency, and the synchroniser adds 2.
static uint64_t seen_both(const cam_model_t *m) {
    uint64_t lat = m->lat0 > m->lat1 ? m->lat0 : m->lat1;
    return 1u + lat + PIO_SIM_SYNC_CYCLES;
}

// A complete fired handshake, checked end to end against cam_plan.
static bool check_fired(const rig_t *r, const cam_plan_t *p, cam_outcome_t want) {
    CHECK(!r->cam.error);
    CHECK(r->nwords == 2u);
    cam_decoded_t d = cam_decode(r->words[0], p);
    CHECK(d.outcome == want);
    CHECK(r->words[1] == CAM_WORD_END);
    CHECK(r->cam.irq_set_count[8u + 4u] == 1u);         // FIRE exactly once
    CHECK(fire_cycle(r) == (int64_t)d.fire_cycles);    // where cam_decode says
    uint64_t s = seen_both(&r->model);
    CHECK(d.detect_cycles >= s);                        // never before the strobes
    // Within one loop of the first poll that could see them. There are no polls
    // between the last early one (4D + 1) and the first late one (4D + 8/9), and
    // the late polls carry the +-1 cycle of the path that left the early phase.
    uint64_t first_late = CAM_PIO_LOOP_CYCLES * (uint64_t)p->d + CAM_PIO_LATE_POLL0_CYCLES;
    uint64_t can_see = (want == CAM_OUT_LATE && s < first_late) ? first_late : s;
    CHECK(d.detect_cycles <= can_see + CAM_PIO_LOOP_CYCLES);
    CHECK(release_cycle(r) == (int64_t)cam_release_after_fire_cycles(p, d.fire_cycles));
    if (want == CAM_OUT_EARLY) CHECK(d.fire_cycles == cam_fire_early_cycles(p));
    CHECK(d.delay_clamped == (want == CAM_OUT_LATE));
    // The .md's max(first delay, t_cam): FIRE never before either, never long after.
    uint32_t floor_c = cam_fire_early_cycles(p) > s ? cam_fire_early_cycles(p) : (uint32_t)s;
    CHECK(d.fire_cycles >= floor_c);
    CHECK(d.fire_cycles <= floor_c + 4u * CAM_PIO_LOOP_CYCLES);
    return true;
}

// ---------------------------------------------------------------------------

// The program the firmware ships: its size and wrap (compile-time, so a changed
// program fails the build of this test), and the RP2350-only encodings the
// simulator decodes (cross-checked against pioasm's own disassembly).
_Static_assert(cam_handshake_pio_version == 1, "the camera program needs RP2350 PIO (irq prev)");
_Static_assert(sizeof strobe_gate_program_instructions == 2u, "the gate is one instruction");
// The burst where it has always been (offset 20, the top of PIO0), the gate below.
_Static_assert(32u - sizeof strobe_burst_program_instructions / 2u == 20u, "burst offset");

static bool encodings(void) {
    // Read through volatiles: MSVC rejects a check on a compile-time constant (C4127).
    volatile int wrap_target = cam_handshake_wrap_target, wrap = cam_handshake_wrap;
    CHECK(count_of_cam() == 32u);
    CHECK(wrap_target == 21 && wrap == 25);
    CHECK(cam_handshake_program_instructions[3]  == 0xe001);  // set pins, 1
    CHECK(cam_handshake_program_instructions[4]  == 0xa0c8);  // mov isr, ~pins (one sample)
    CHECK(cam_handshake_program_instructions[5]  == 0x407e);  // in null, 30
    CHECK(cam_handshake_program_instructions[11] == 0xa0d1);  // mov isr, ::x
    CHECK(cam_handshake_program_instructions[13] == 0x6020);  // out x, 32
    CHECK(cam_handshake_program_instructions[20] == 0xc00c);  // irq prev nowait 4
    CHECK(cam_handshake_program_instructions[21] == 0x80a0);  // pull block (seg)
    CHECK(cam_handshake_program_instructions[22] == 0x6001);  // out pins, 1
    CHECK(cam_handshake_program_instructions[23] == 0x603f);  // out x, 31
    CHECK(cam_handshake_program_instructions[27] == 0xe000);  // set pins, 0 (release)
    CHECK(cam_handshake_program_instructions[29] == 0x001d);  // jmp halt (29)
    CHECK(strobe_gate_program_instructions[0] == 0x20c4);     // wait 1 irq, 4
    return true;
}

// 7a: J4.3 jumpered to J4.7 and J4.8. The strobes follow the trigger.
static bool loopback(void) {
    rig_t r;
    rig_init(&r, (cam_model_t){ 0u, 0u, 0u });
    cam_plan_t p = plan_us(CAM_SHOT_FIRST_DELAY_US, CAM_TIMEOUT_US, 100u);
    rig_run(&r, &p, 2000000u);
    if (!check_fired(&r, &p, CAM_OUT_EARLY)) return false;
    cam_decoded_t d = cam_decode(r.words[0], &p);
    // Seen at the second poll: the first samples before the synchroniser catches up.
    CHECK(d.detect_cycles == 6u);
    CHECK(cam_cycles_to_us(d.detect_cycles, SYS_HZ) < 0.05f);
    CHECK(fire_cycle(&r) == 29999);    // 199.993 us: 5 x 5997 + 14, the nearest to 200 us
    return true;
}

// 7b: the strobes answer 50 / 150 us after the trigger, within the first delay.
static bool delayed_early(void) {
    const uint32_t lat_us[2] = { 50u, 150u };
    for (int i = 0; i < 2; i++) {
        uint64_t lat = (uint64_t)lat_us[i] * (SYS_HZ / 1000000u);
        rig_t r;
        rig_init(&r, (cam_model_t){ lat, lat, 0u });
        cam_plan_t p = plan_us(200u, CAM_TIMEOUT_US, 100u);
        rig_run(&r, &p, 2000000u);
        if (!check_fired(&r, &p, CAM_OUT_EARLY)) return false;
        float t = cam_cycles_to_us(cam_decode(r.words[0], &p).detect_cycles, SYS_HZ);
        CHECK(t >= (float)lat_us[i] && t < (float)lat_us[i] + 0.05f);
    }
    return true;
}

// 7b: 300 us, past the 200 us first delay: FIRE at once, the delay clamped to 0.
static bool delayed_late(void) {
    uint64_t lat = 300u * (SYS_HZ / 1000000u);
    rig_t r;
    rig_init(&r, (cam_model_t){ lat, lat, 0u });
    cam_plan_t p = plan_us(200u, CAM_TIMEOUT_US, 100u);
    rig_run(&r, &p, 2000000u);
    if (!check_fired(&r, &p, CAM_OUT_LATE)) return false;
    cam_decoded_t d = cam_decode(r.words[0], &p);
    CHECK(d.fire_cycles == d.detect_cycles + CAM_PIO_FIRE_LATE_CYCLES);
    float t = cam_cycles_to_us(d.detect_cycles, SYS_HZ);
    CHECK(t >= 300.0f && t < 300.05f);
    return true;
}

// The boundary, one cycle at a time: t_cam from well inside the first delay to
// well past it. Every case FIREs at max(first delay, t_cam) + a few cycles, the
// phase flips exactly once, and nothing underflows.
static bool boundary_sweep(void) {
    cam_plan_t p = plan_us(20u, 200u, 2u);
    uint32_t fe = cam_fire_early_cycles(&p);
    int flips = 0;
    cam_outcome_t prev = CAM_OUT_EARLY;
    for (uint64_t lat = fe - 40u; lat < fe + 40u; lat++) {
        rig_t r;
        rig_init(&r, (cam_model_t){ lat, lat, 0u });
        rig_run(&r, &p, 200000u);
        cam_outcome_t o = cam_decode(r.words[0], &p).outcome;
        if (!check_fired(&r, &p, o)) { fprintf(stderr, "  at latency %llu\n", (unsigned long long)lat); return false; }
        CHECK(o == CAM_OUT_EARLY || o == CAM_OUT_LATE);
        if (o != prev) flips++;
        prev = o;
    }
    CHECK(flips == 1);
    CHECK(prev == CAM_OUT_LATE);
    return true;
}

// The two strobes at different times: it waits for the later one.
static bool staggered(void) {
    rig_t r;
    rig_init(&r, (cam_model_t){ 100u * 150u, 150u * 150u, 0u });
    cam_plan_t p = plan_us(200u, CAM_TIMEOUT_US, 10u);
    rig_run(&r, &p, 2000000u);
    if (!check_fired(&r, &p, CAM_OUT_EARLY)) return false;
    float t = cam_cycles_to_us(cam_decode(r.words[0], &p).detect_cycles, SYS_HZ);
    CHECK(t >= 150.0f && t < 150.05f);
    return true;
}

// Strobe 0 pulses and is gone before strobe 1 arrives: never both at once.
static bool never_both(void) {
    rig_t r;
    rig_init(&r, (cam_model_t){ 10u * 150u, 50u * 150u, 10u * 150u });
    cam_plan_t p = plan_us(20u, 100u, 10u);
    rig_run(&r, &p, 200000u);
    CHECK(!r.cam.error);
    CHECK(r.nwords == 1u);
    CHECK(r.words[0] == CAM_WORD_TIMEOUT);
    CHECK(r.cam.irq_set_count[8u + 4u] == 0u);
    return true;
}

// 7a timeout: one jumper removed. The trigger drops at the timeout, one word, and
// no FIRE -- so the strobe engine's gate never opens.
static bool timeout_one_strobe(void) {
    const uint64_t lat1[2] = { NEVER, 0u };
    for (int i = 0; i < 2; i++) {
        rig_t r;
        rig_init(&r, (cam_model_t){ i ? NEVER : 0u, lat1[i], 0u });
        cam_plan_t p = plan_us(200u, 1000u, 100u);
        rig_run(&r, &p, 2000000u);
        CHECK(!r.cam.error);
        CHECK(r.nwords == 1u);
        CHECK(cam_decode(r.words[0], &p).outcome == CAM_OUT_TIMEOUT);
        CHECK(r.cam.irq_set_count[8u + 4u] == 0u);
        int64_t rel = release_cycle(&r), want = (int64_t)cam_timeout_release_cycles(&p);
        CHECK(rel == want);
        CHECK(cam_cycles_to_us((uint32_t)rel, SYS_HZ) > 999.9f);
        CHECK(cam_cycles_to_us((uint32_t)rel, SYS_HZ) < 1000.1f);
    }
    return true;
}

// Small counts, where every fixed cycle shows: the exact constants.
static bool exact_small_counts(void) {
    for (uint32_t d = 0; d < 4u; d++)
    for (uint32_t t = 0; t < 3u; t++) {
        cam_plan_t p = { SYS_HZ, d, t, 1u };
        rig_t r;
        rig_init(&r, (cam_model_t){ NEVER, NEVER, 0u });
        rig_run(&r, &p, 10000u);
        CHECK(r.nwords == 1u && r.words[0] == CAM_WORD_TIMEOUT);
        int64_t rel = release_cycle(&r), want = (int64_t)cam_timeout_release_cycles(&p);
        CHECK(rel == want);

        // Strobes already high at the first look: early, unless D = 0 left no early poll.
        for (uint64_t lat = 0; lat < 24u; lat++) {
            rig_init(&r, (cam_model_t){ lat, lat, 0u });
            rig_run(&r, &p, 10000u);
            cam_outcome_t o = cam_decode(r.words[0], &p).outcome;
            if (o == CAM_OUT_TIMEOUT) {
                // Only when they came after the last late poll.
                CHECK(seen_both(&r.model) + 10u > cam_timeout_release_cycles(&p));
                CHECK(r.cam.irq_set_count[8u + 4u] == 0u);
                continue;
            }
            if (!check_fired(&r, &p, o)) {
                fprintf(stderr, "  D %u T %u latency %llu\n", (unsigned)d, (unsigned)t,
                        (unsigned long long)lat);
                return false;
            }
        }
    }
    return true;
}

// A zero first delay: every answer is "late", and fires 11 cycles after it is seen.
static bool first_delay_zero(void) {
    rig_t r;
    rig_init(&r, (cam_model_t){ 0u, 0u, 0u });
    cam_plan_t p = plan_us(0u, 100u, 10u);
    CHECK(p.d == 0u);
    rig_run(&r, &p, 200000u);
    return check_fired(&r, &p, CAM_OUT_LATE);
}

// Two handshakes in a row on the same state machine: after halt, engine_reset()
// returns PC to CAM_OFFSET and the second handshake starts clean.
static bool back_to_back(void) {
    rig_t r;
    rig_init(&r, (cam_model_t){ 600u, 600u, 0u });
    cam_plan_t p = plan_us(20u, 200u, 5u);
    rig_run(&r, &p, 200000u);
    if (!check_fired(&r, &p, CAM_OUT_EARLY)) return false;
    // Parked cleanly at halt (29) with GPIO10 low.
    CHECK(r.cam.pc == CAM_OFFSET + 29u);
    CHECK(((r.cam.out_level >> PIN_CAM_TRIGGER) & 1u) == 0u);
    // Second: reset PC as camera.c engine_reset() does; strobes are late this time.
    uint64_t base = r.cam.cycle;
    r.cam.enabled = false;
    r.cam.tx.head = r.cam.tx.count = 0u;
    r.cam.rx.head = r.cam.rx.count = 0u;
    r.cam.osr = 0u; r.cam.osr_count = 32u;
    r.cam.isr = 0u; r.cam.isr_count = 0u;
    r.cam.delay_left = 0u;
    pio_sim_set_pc(&r.cam, CAM_OFFSET);
    r.model.lat0 = r.model.lat1 = 40u * 150u;
    r.nwords = 0;
    r.cam.irq_set_count[12] = 0;
    r.rise_pad = r.fall_pad = -1;
    r.n_trig_rise = r.n_trig_fall = 0u;
    rig_run(&r, &p, 200000u);
    CHECK(r.rise_pad > (int64_t)base);
    return check_fired(&r, &p, CAM_OUT_LATE);
}

// End to end with the strobe engine in PIO0: the gate holds the burst until FIRE,
// the first rising edge comes 4-5 us after it, and the burst itself is the burst
// 6a measured (width N + 2 us, period width + gap) -- unchanged by the gate.
static bool gate_then_burst(void) {
    strobe_burst_t b = { 14u, 596u, 3u };
    for (uint32_t phase = 0; phase < 150u; phase += 37u) {
        rig_t r;
        rig_init(&r, (cam_model_t){ 150u * 150u, 150u * 150u, 0u });
        CHECK(rig_add_strobe(&r, &b, phase));
        cam_plan_t p = plan_us(200u, CAM_TIMEOUT_US, strobe_burst_duration_us(&b) + CAM_HOLD_MARGIN_US);
        rig_run(&r, &p, 3000000u);
        if (!check_fired(&r, &p, CAM_OUT_EARLY)) return false;
        CHECK(!r.str.error);
        CHECK(r.n_rise == b.count && r.n_fall == b.count);
        int64_t fire_abs = (int64_t)r.cam.irq_set_cycle[12];
        int64_t lag = (int64_t)r.pulse_rise[0] - fire_abs;
        CHECK(lag >= 4 * 150 && lag <= 5 * 150);
        CHECK(lag <= (int64_t)(STROBE_PIO_GATE_TO_EDGE_US + 1u) * 150);
        for (unsigned i = 0; i < b.count; i++)
            CHECK(r.pulse_fall[i] - r.pulse_rise[i] == (uint64_t)b.width_us * 150u);
        for (unsigned i = 1; i < b.count; i++)
            CHECK(r.pulse_rise[i] - r.pulse_rise[i - 1u] == (uint64_t)(b.width_us + b.gap_us) * 150u);
        CHECK(r.str.irq[0]);                                // the burst's completion flag
        CHECK(!r.irq_pio0[4]);                              // the gate consumed FIRE
        // The trigger was still high for the whole burst.
        CHECK(r.fall_pad > (int64_t)r.pulse_fall[b.count - 1u]);
    }
    return true;
}

// The 7a timeout with the strobe engine armed: the gate never opens, GPIO25
// never rises, and the schedule is still in the FIFO.
static bool gate_holds_on_timeout(void) {
    strobe_burst_t b = { 14u, 596u, 3u };
    rig_t r;
    rig_init(&r, (cam_model_t){ 0u, NEVER, 0u });
    CHECK(rig_add_strobe(&r, &b, 0u));
    cam_plan_t p = plan_us(200u, 1000u, 2000u);
    rig_run(&r, &p, 3000000u);
    CHECK(r.nwords == 1u && r.words[0] == CAM_WORD_TIMEOUT);
    CHECK(!r.gate_left);
    CHECK(r.str.pc == GATE_OFFSET);
    CHECK(r.n_rise == 0u);
    CHECK(r.str.tx.count == PIO_SIM_FIFO_DEPTH);           // nothing pulled
    CHECK(!r.str.irq[0]);
    return true;
}

// ---------------------------------------------------------------------------
// H7-F1 (independent review 2026-11-10): image 1.4 read strobe 0 and strobe 1 one
// clock apart, so a hand-over from one to the other between the two reads was
// taken for "both exposing" and FIREd. Now each poll is one sample of both.
// ---------------------------------------------------------------------------

// The cycles (from the trigger's `set`) at which the program samples the strobes,
// as cam_plan.h states them: early polls 1 + 5k for k = 0..D, late polls
// 5D + 9 + 5j for j = 0..T. The PIO sees a pad 2 clocks late, and the pad rose at
// cycle 1, so a strobe window [a, b) on the pad (from the pad rise) is high in
// the sample at s exactly when s - 3 is in [a, b).
static bool high_at(uint64_t lat, uint64_t width, uint64_t s) {
    if (lat == NEVER || s < 1u + PIO_SIM_SYNC_CYCLES) return false;
    uint64_t t = s - 1u - PIO_SIM_SYNC_CYCLES;
    return t >= lat && (width == 0u || t < lat + width);
}

// The outcome a coherent sampler must give: the first sample with both high.
static cam_outcome_t predicted(const cam_model_t *m, const cam_plan_t *p, uint32_t *at) {
    for (uint32_t k = 0; k <= p->d; k++) {
        uint64_t s = CAM_PIO_EARLY_POLL0_CYCLES + (uint64_t)CAM_PIO_LOOP_CYCLES * k;
        if (high_at(m->lat0, m->s0_width, s) && high_at(m->lat1, m->s1_width, s)) {
            *at = (uint32_t)s;
            return CAM_OUT_EARLY;
        }
    }
    for (uint32_t j = 0; j <= p->t; j++) {
        uint64_t s = (uint64_t)CAM_PIO_LOOP_CYCLES * p->d + CAM_PIO_LATE_POLL0_CYCLES
                   + (uint64_t)CAM_PIO_LOOP_CYCLES * j;
        if (high_at(m->lat0, m->s0_width, s) && high_at(m->lat1, m->s1_width, s)) {
            *at = (uint32_t)s;
            return CAM_OUT_LATE;
        }
    }
    return CAM_OUT_TIMEOUT;
}

// The reviewer's case, then a hand-over at every one of five consecutive cycles
// (every poll phase), in both orders, in the early and in the late window. The
// two strobes are never high in the same clock: every one must time out.
static bool nonoverlap_handover(void) {
    {
        rig_t r;
        rig_init(&r, (cam_model_t){ 0u, 1499u, 1499u, 0u });   // the review's probe
        cam_plan_t p = plan_us(200u, 1000u, 100u);
        rig_run(&r, &p, 300000u);
        CHECK(!r.cam.error);
        CHECK(r.nwords == 1u && r.words[0] == CAM_WORD_TIMEOUT);
        CHECK(r.cam.irq_set_count[8u + 4u] == 0u);
    }
    const cam_plan_t p = { SYS_HZ, 40u, 40u, 1u };
    const uint64_t early_b = 60u, late_b = 5u * 40u + 60u;     // well inside each window
    for (int phase_window = 0; phase_window < 2; phase_window++)
    for (int order = 0; order < 2; order++)
    for (uint64_t off = 0; off < 2u * CAM_PIO_LOOP_CYCLES; off++) {
        uint64_t b = (phase_window ? late_b : early_b) + off;  // the hand-over, on the pad
        cam_model_t m;
        memset(&m, 0, sizeof m);
        // The first strobe: high from 2 until b. The second: from b on.
        if (order == 0) { m.lat0 = 2u; m.s0_width = b - 2u; m.lat1 = b; }
        else            { m.lat1 = 2u; m.s1_width = b - 2u; m.lat0 = b; }
        rig_t r;
        rig_init(&r, m);
        rig_run(&r, &p, 20000u);
        if (r.nwords != 1u || r.words[0] != CAM_WORD_TIMEOUT || r.cam.irq_set_count[12]) {
            fprintf(stderr, "  %s window, strobe %d first, hand-over at pad cycle %llu: "
                    "%u words, word0 %08lx, FIRE %u\n", phase_window ? "late" : "early",
                    order, (unsigned long long)b, r.nwords, (unsigned long)r.words[0],
                    r.cam.irq_set_count[12]);
            CHECK(false);
        }
    }
    return true;
}

// The whole claim, over many waveforms: FIRE happens exactly when one poll's single
// sample saw both strobes high, and t_cam is that sample. Windows of every length
// from 1 cycle, overlapping or not, in either order, early or late (a fixed LCG,
// so the run is the same every time).
static bool coherent_property(void) {
    uint32_t seed = 0x2611100u;
    unsigned fired = 0, timed_out = 0;
    for (unsigned n = 0; n < 4000u; n++) {
        seed = seed * 1664525u + 1013904223u;
        cam_plan_t p = { SYS_HZ, (seed >> 4) % 9u, (seed >> 9) % 9u, 1u };
        cam_model_t m;
        memset(&m, 0, sizeof m);
        uint32_t span = CAM_PIO_LOOP_CYCLES * (p.d + p.t) + 30u;
        seed = seed * 1664525u + 1013904223u; m.lat0     = (seed >> 8) % span;
        seed = seed * 1664525u + 1013904223u; m.s0_width = 1u + (seed >> 8) % 40u;
        if ((seed >> 24) % 4u == 0u) m.s0_width = 0u;           // sometimes stays up
        seed = seed * 1664525u + 1013904223u; m.lat1     = (seed >> 8) % span;
        seed = seed * 1664525u + 1013904223u; m.s1_width = 1u + (seed >> 8) % 40u;
        if ((seed >> 24) % 4u == 0u) m.s1_width = 0u;
        uint32_t at = 0;
        cam_outcome_t want = predicted(&m, &p, &at);
        rig_t r;
        rig_init(&r, m);
        rig_run(&r, &p, 20000u);
        CHECK(!r.cam.error);
        cam_decoded_t d = cam_decode(r.words[0], &p);
        if (d.outcome != want || (want != CAM_OUT_TIMEOUT && d.detect_cycles != at)) {
            fprintf(stderr, "  case %u: D %u T %u, s0 [%llu,+%llu) s1 [%llu,+%llu): want %d at %u,"
                    " got %d at %u\n", n, (unsigned)p.d, (unsigned)p.t,
                    (unsigned long long)m.lat0, (unsigned long long)m.s0_width,
                    (unsigned long long)m.lat1, (unsigned long long)m.s1_width,
                    (int)want, (unsigned)at, (int)d.outcome, (unsigned)d.detect_cycles);
            CHECK(false);
        }
        if (want == CAM_OUT_TIMEOUT) {
            timed_out++;
            CHECK(r.nwords == 1u && r.cam.irq_set_count[12] == 0u);
        } else {
            fired++;
            CHECK(r.nwords == 2u && r.cam.irq_set_count[12] == 1u);
            CHECK(fire_cycle(&r) == (int64_t)d.fire_cycles);
        }
    }
    printf("  %u fired, %u timed out\n", fired, timed_out);
    CHECK(fired > 500u && timed_out > 500u);       // both outcomes well exercised
    return true;
}

// WP1 PIO verification: a variable-width strobe_profile_t runs through the
// REAL assembled cam_handshake + strobe_gate + strobe_burst PIO programs, and
// every pulse width, gap, and IRQ0 completion matches to the exact microsecond.
static bool profile_variable_width_pio(void) {
    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 5u;
    prof.width_us[0] = 9u;  prof.gap_us[0] = 211u;
    prof.width_us[1] = 11u; prof.gap_us[1] = 350u;
    prof.width_us[2] = 35u; prof.gap_us[2] = 500u;
    prof.width_us[3] = 52u; prof.gap_us[3] = 610u;
    prof.width_us[4] = 80u; prof.gap_us[4] = 0u;
    CHECK(strobe_validate_profile(&prof, STROBE_SW_MAX_US, STROBE_PROFILE_MAX_SPAN_US) == STROBE_BURST_OK);

    cam_model_t m = { 30u, 30u, 0u, 0u }; // Mira220 ~0.2 us
    rig_t r;
    rig_init(&r, m);
    r.with_strobe = true;
    pio_sim_t *s = &r.str;
    pio_sim_init(s, r.irq_pio0);
    pio_sim_load(s, strobe_burst_program_instructions,
                 (unsigned)(sizeof strobe_burst_program_instructions / 2u), BURST_OFFSET);
    pio_sim_load(s, strobe_gate_program_instructions, 1u, GATE_OFFSET);
    s->wrap_bottom = BURST_OFFSET + strobe_burst_wrap_target;
    s->wrap_top    = BURST_OFFSET + strobe_burst_wrap;
    s->set_base = PIN_STROBE_PULSE; s->set_count = 1;
    s->sideset_base = PIN_STROBE_PULSE; s->sideset_count = 1; s->sideset_opt = true;
    s->out_shift_right = false;
    s->clkdiv = SYS_HZ / 1000000u;
    s->clk_phase = 0u;
    r.feed_n = strobe_encode_profile(&prof, r.feed, count_of(r.feed));
    CHECK(r.feed_n == 11u);
    pio_sim_set_pc(s, GATE_OFFSET);
    s->enabled = true;

    const uint32_t dur_us = strobe_profile_duration_us(&prof);
    const cam_plan_t p = plan_us(20u, 200u, dur_us + 50u);
    rig_run(&r, &p, (uint64_t)(dur_us + 400u) * 150u);

    CHECK(!r.str.error && r.str.irq[0]);
    CHECK(r.n_rise == prof.count && r.n_fall == prof.count);
    for (uint32_t i = 0; i < prof.count; i++) {
        uint64_t w_cyc = r.pulse_fall[i] - r.pulse_rise[i];
        CHECK(w_cyc == (uint64_t)prof.width_us[i] * 150u);
        if (i + 1u < prof.count) {
            uint64_t g_cyc = r.pulse_rise[i + 1u] - r.pulse_fall[i];
            CHECK(g_cyc == (uint64_t)prof.gap_us[i] * 150u);
        }
    }
    // IRQ0 executes exactly STROBE_PIO_IRQ_AFTER_LAST_US (8 us) after `set pins, 0`.
    // rig_step records pulse_fall after pio_sim_step increments s->cycle (+1 sysclk).
    CHECK(r.str.irq_set_cycle[0] - (r.pulse_fall[prof.count - 1u] - 1u) ==
          (uint64_t)STROBE_PIO_IRQ_AFTER_LAST_US * 150u);
    return true;
}

// WP1.4 two-stage fast-start PIO proof: push ONLY Stage 0 (pulse 0 width) at arm,
// let pulse 0 fire and park LOW on `pull block`, wait `wait_us` simulating ADC5
// refinement, then push Stage 1 -- pulse 1 lands at the EXACT scheduled microsecond
// (0 us drift) for on-time analysis, and slips predictably with pin LOW when late.
static bool two_stage_fast_start_pio(void) {
    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 3u;
    prof.width_us[0] = 9u;  prof.gap_us[0] = 500u;
    prof.width_us[1] = 15u; prof.gap_us[1] = 400u;
    prof.width_us[2] = 40u; prof.gap_us[2] = 0u;

    const uint32_t waits[] = { 0u, 150u, 492u, 530u }; // on-time, mid, exact edge, late
    for (size_t wi = 0; wi < sizeof(waits) / sizeof(waits[0]); wi++) {
        const uint32_t wait_us = waits[wi];
        pio_sim_t s;
        bool irq[8] = { false };
        pio_sim_init(&s, irq);
        pio_sim_load(&s, strobe_burst_program_instructions,
                     (unsigned)(sizeof strobe_burst_program_instructions / 2u), BURST_OFFSET);
        s.wrap_bottom = BURST_OFFSET + strobe_burst_wrap_target;
        s.wrap_top    = BURST_OFFSET + strobe_burst_wrap;
        s.set_base = PIN_STROBE_PULSE; s.set_count = 1;
        s.sideset_base = PIN_STROBE_PULSE; s.sideset_count = 1; s.sideset_opt = true;
        s.out_shift_right = false;
        s.clkdiv = 1u; // 1 tick = 1 us directly
        pio_sim_set_pc(&s, BURST_OFFSET);
        s.enabled = true;

        // Stage 0: push ONLY pulse 0's width word.
        uint32_t w0 = 0u;
        CHECK(strobe_encode_stage0(prof.width_us[0], &w0) == 1u);
        CHECK(pio_sim_tx_push(&s, w0));

        uint64_t rise[4] = {0}, fall[4] = {0};
        unsigned nr = 0u, nf = 0u;
        bool prev = false;
        bool stage1_pushed = false;
        uint32_t s1[16];
        size_t s1_n = 0u, s1_i = 0u;
        strobe_stage1_info_t info;
        memset(&info, 0, sizeof info);

        for (uint32_t tick = 0; tick < 5000u && !irq[0]; tick++) {
            // Once pulse 0 falls, wait `wait_us` ticks before pushing Stage 1.
            // During the stall, GPIO25 MUST remain strictly LOW.
            if (nf == 1u && !stage1_pushed) {
                CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 0u);
                if (s.cycle == fall[0] + wait_us) {
                    s1_n = strobe_encode_stage1(&prof, prof.width_us[0], wait_us, s1, 16u, &info);
                    CHECK(s1_n == 6u);
                    stage1_pushed = true;
                }
            }
            while (stage1_pushed && s1_i < s1_n && pio_sim_tx_push(&s, s1[s1_i])) s1_i++;
            pio_sim_step(&s);
            CHECK(!s.error);
            bool p = ((s.out_level >> PIN_STROBE_PULSE) & 1u) != 0u;
            if (p && !prev && nr < 4u) rise[nr++] = s.cycle;
            if (!p && prev && nf < 4u) fall[nf++] = s.cycle;
            prev = p;
        }
        CHECK(irq[0] && nr == 3u && nf == 3u);
        CHECK(fall[0] - rise[0] == prof.width_us[0]);
        CHECK(fall[1] - rise[1] == prof.width_us[1]);
        CHECK(fall[2] - rise[2] == prof.width_us[2]);
        // Exact gap 0 match: 0 us error on-time, exact predicted slip when late!
        CHECK(rise[1] - fall[0] == info.actual_gap0_us);
        if (wait_us <= 492u) {
            CHECK(!info.late && rise[1] - fall[0] == prof.gap_us[0]);
        } else {
            CHECK(info.late && rise[1] - fall[0] == wait_us + STROBE_PIO_GAP_OVERHEAD_US);
        }
        CHECK(rise[2] - fall[1] == prof.gap_us[1]);
    }
    return true;
}

// V124-F4 PIO proof: fixed D8 10 us Stage 0 loaded BEFORE speed is known,
// followed by Stage 1 from EVERY ONE of the 184 strict 12 deg LUT hits
// (RH + LH, bins 4..95, including RH 60.0 m/s where planned width[0]=15 and
// rise1=900 us) on the real assembled strobe_burst.pio. Every pulse 1..N-1
// MUST land on the exact scheduled rising and falling cycle (0 us error)!
static bool two_stage_fixed_d8_all_strict_lut_pio(void) {
    unsigned checked = 0u;
    for (unsigned h = 0u; h < STROBE_HAND__COUNT; h++) {
        for (uint32_t b = 2u; b <= STROBE_LUT_BIN_MAX; b++) {
            strobe_pattern_cfg_t cfg;
            strobe_pattern_cfg_default(&cfg, STROBE_PAT_LUT);
            cfg.hand = (strobe_hand_t)h;
            cfg.require_slot0 = true;

            strobe_pattern_result_t res;
            float v = (b == 60u && h == STROBE_HAND_RH) ? 60.0f
                    : (b == STROBE_LUT_BIN_MAX)         ? STROBE_V_MAX_MPS
                    : ((float)b + 0.5f);
            CHECK(strobe_build_pattern(&cfg, v, &res) == STROBE_PLAN_OK);
            if (res.used_fallback) continue;
            checked++;

            pio_sim_t s;
            bool irq[8] = { false };
            pio_sim_init(&s, irq);
            pio_sim_load(&s, strobe_burst_program_instructions,
                         (unsigned)(sizeof strobe_burst_program_instructions / 2u), BURST_OFFSET);
            s.wrap_bottom = BURST_OFFSET + strobe_burst_wrap_target;
            s.wrap_top    = BURST_OFFSET + strobe_burst_wrap;
            s.set_base = PIN_STROBE_PULSE; s.set_count = 1;
            s.sideset_base = PIN_STROBE_PULSE; s.sideset_count = 1; s.sideset_opt = true;
            s.out_shift_right = false;
            s.clkdiv = 1u;
            pio_sim_set_pc(&s, BURST_OFFSET);
            s.enabled = true;

            uint32_t w0 = 0u;
            CHECK(strobe_encode_stage0(STROBE_D8_PULSE0_US, &w0) == 1u);
            CHECK(pio_sim_tx_push(&s, w0));

            const uint32_t wait_us = (b == 60u && h == STROBE_HAND_RH) ? 0u : 120u;
            uint64_t rise[STROBE_PROFILE_MAX_PULSES], fall[STROBE_PROFILE_MAX_PULSES];
            unsigned nr = 0u, nf = 0u;
            bool prev = false, s1_pushed = false;
            uint32_t s1[2u * STROBE_PROFILE_MAX_PULSES + 2u];
            size_t s1_n = 0u, s1_i = 0u;
            strobe_stage1_info_t info;
            memset(&info, 0, sizeof info);

            const uint32_t max_ticks = strobe_profile_duration_us(&res.profile) + 500u;
            for (uint32_t tick = 0u; tick < max_ticks && !irq[0]; tick++) {
                if (nf == 1u && !s1_pushed && s.cycle == fall[0] + wait_us) {
                    s1_n = strobe_encode_stage1(&res.profile, STROBE_D8_PULSE0_US, wait_us,
                                                s1, sizeof(s1) / sizeof(s1[0]), &info);
                    CHECK(s1_n == 2u * res.profile.count && !info.late);
                    s1_pushed = true;
                }
                while (s1_pushed && s1_i < s1_n && pio_sim_tx_push(&s, s1[s1_i])) s1_i++;
                pio_sim_step(&s);
                CHECK(!s.error);
                bool p = ((s.out_level >> PIN_STROBE_PULSE) & 1u) != 0u;
                if (p && !prev && nr < STROBE_PROFILE_MAX_PULSES) rise[nr++] = s.cycle;
                if (!p && prev && nf < STROBE_PROFILE_MAX_PULSES) fall[nf++] = s.cycle;
                prev = p;
            }
            CHECK(irq[0] && nr == res.profile.count && nf == res.profile.count);
            CHECK(fall[0] - rise[0] == STROBE_D8_PULSE0_US);
            for (uint32_t k = 1u; k < res.profile.count; k++) {
                CHECK(rise[k] - rise[0] == res.profile.t_rise_us[k]);
                CHECK(fall[k] - rise[k] == res.profile.width_us[k]);
            }
        }
    }
    CHECK(checked == 184u);
    return true;
}

// V125-F1 PIO proof: upstream putter at 9 us (original duration 145,020 us) on
// the real assembled strobe_burst.pio.
//   - wait=9,963 us: passes at exact 150,000 us duration (149,989 us rise-to-fall)
//   - wait=9,964 us & 10,000 us: Stage 1 REFUSES (STROBE_BURST_SPAN); feeding
//     strobe_encode_stage1_abort() ([0, 0]) holds GPIO25 strictly LOW after
//     pulse 0 and raises IRQ0 8 us later with ZERO additional pulses.
static bool two_stage_late_span_limit_and_abort_pio(void) {
    strobe_pattern_cfg_t cfg;
    strobe_pattern_result_t res;
    strobe_pattern_cfg_default(&cfg, STROBE_PAT_UPSTREAM);
    cfg.upstream_kind = STROBE_UPSTREAM_PUTTER;
    cfg.short_width_us = STROBE_D8_PULSE0_US;
    CHECK(strobe_build_pattern(&cfg, 0.0f, &res) == STROBE_PLAN_OK);

    const uint32_t waits[] = { 9961u, 9962u, 10000u };
    for (size_t wi = 0u; wi < sizeof(waits) / sizeof(waits[0]); wi++) {
        const uint32_t wait_us = waits[wi];
        const bool expect_ok = (wait_us == 9961u);

        pio_sim_t s;
        bool irq[8] = { false };
        pio_sim_init(&s, irq);
        pio_sim_load(&s, strobe_burst_program_instructions,
                     (unsigned)(sizeof strobe_burst_program_instructions / 2u), BURST_OFFSET);
        s.wrap_bottom = BURST_OFFSET + strobe_burst_wrap_target;
        s.wrap_top    = BURST_OFFSET + strobe_burst_wrap;
        s.set_base = PIN_STROBE_PULSE; s.set_count = 1;
        s.sideset_base = PIN_STROBE_PULSE; s.sideset_count = 1; s.sideset_opt = true;
        s.out_shift_right = false;
        s.clkdiv = 1u;
        pio_sim_set_pc(&s, BURST_OFFSET);
        s.enabled = true;

        uint32_t w0 = 0u;
        CHECK(strobe_encode_stage0(STROBE_D8_PULSE0_US, &w0) == 1u);
        CHECK(pio_sim_tx_push(&s, w0));

        uint64_t rise[STROBE_PROFILE_MAX_PULSES], fall[STROBE_PROFILE_MAX_PULSES];
        unsigned nr = 0u, nf = 0u;
        bool prev = false, s1_pushed = false;
        uint32_t s1[2u * STROBE_PROFILE_MAX_PULSES + 2u];
        size_t s1_n = 0u, s1_i = 0u;
        strobe_stage1_info_t info;
        memset(&info, 0, sizeof info);

        for (uint32_t tick = 0u; tick < 160000u && !irq[0]; tick++) {
            if (nf == 1u && !s1_pushed) {
                CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 0u);
                if (s.cycle == fall[0] + wait_us) {
                    s1_n = strobe_encode_stage1(&res.profile, STROBE_D8_PULSE0_US, wait_us,
                                                s1, sizeof(s1) / sizeof(s1[0]), &info);
                    if (expect_ok) {
                        CHECK(s1_n == 12u && info.err == STROBE_BURST_OK &&
                              info.realized_duration_us == 150000u);
                    } else {
                        CHECK(s1_n == 0u && info.err == STROBE_BURST_SPAN);
                        s1_n = strobe_encode_stage1_abort(s1, sizeof(s1) / sizeof(s1[0]));
                        CHECK(s1_n == 2u && s1[0] == 0u && s1[1] == 0u);
                    }
                    s1_pushed = true;
                }
            }
            while (s1_pushed && s1_i < s1_n && pio_sim_tx_push(&s, s1[s1_i])) s1_i++;
            pio_sim_step(&s);
            CHECK(!s.error);
            bool p = ((s.out_level >> PIN_STROBE_PULSE) & 1u) != 0u;
            if (p && !prev && nr < STROBE_PROFILE_MAX_PULSES) rise[nr++] = s.cycle;
            if (!p && prev && nf < STROBE_PROFILE_MAX_PULSES) fall[nf++] = s.cycle;
            prev = p;
        }
        CHECK(irq[0]);
        CHECK(fall[0] - rise[0] == STROBE_D8_PULSE0_US);
        if (expect_ok) {
            CHECK(nr == 6u && nf == 6u);
            CHECK(fall[5] - rise[0] == 149989u);
            CHECK((fall[5] - rise[0]) + 3u + STROBE_PIO_IRQ_AFTER_LAST_US == 150000u);
        } else {
            // Safe LOW termination: ONLY Stage 0's pulse 0 was emitted, pin strictly LOW after!
            CHECK(nr == 1u && nf == 1u);
            CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 0u);
            CHECK(s.irq_set_cycle[0] - (fall[0] - 1u) == wait_us + STROBE_PIO_IRQ_AFTER_LAST_US);
        }
    }
    return true;
}

// V126-F4 PIO proof: single-pulse 9 us profile on real assembled strobe_burst.pio.
//   - wait = 149,980 us -> Stage 1 OK (150,000 us enable->IRQ0), 1 pulse, final LOW
//   - wait = 149,981 us -> Stage 1 REFUSED (STROBE_BURST_SPAN, buffer untouched),
//     explicit strobe_encode_stage1_abort() finishes LOW with 1 pulse and IRQ0 +8 us.
static bool two_stage_one_pulse_span_pio(void) {
    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 1u;
    prof.width_us[0] = STROBE_D8_PULSE0_US; // 10 us

    const uint32_t waits[] = { 149979u, 149980u };
    for (size_t wi = 0u; wi < sizeof(waits) / sizeof(waits[0]); wi++) {
        const uint32_t wait_us = waits[wi];
        const bool expect_ok = (wait_us == 149979u);

        pio_sim_t s;
        bool irq[8] = { false };
        pio_sim_init(&s, irq);
        pio_sim_load(&s, strobe_burst_program_instructions,
                     (unsigned)(sizeof strobe_burst_program_instructions / 2u), BURST_OFFSET);
        s.wrap_bottom = BURST_OFFSET + strobe_burst_wrap_target;
        s.wrap_top    = BURST_OFFSET + strobe_burst_wrap;
        s.set_base = PIN_STROBE_PULSE; s.set_count = 1;
        s.sideset_base = PIN_STROBE_PULSE; s.sideset_count = 1; s.sideset_opt = true;
        s.out_shift_right = false;
        s.clkdiv = 1u;
        pio_sim_set_pc(&s, BURST_OFFSET);
        s.enabled = true;

        uint32_t w0 = 0u;
        CHECK(strobe_encode_stage0(STROBE_D8_PULSE0_US, &w0) == 1u);
        CHECK(pio_sim_tx_push(&s, w0));

        uint64_t rise[2] = { 0 }, fall[2] = { 0 };
        unsigned nr = 0u, nf = 0u;
        bool prev = false, s1_pushed = false;
        uint32_t s1[4] = { 0xDEADBEEFu, 0xCAFEBABEu, 0u, 0u };
        size_t s1_n = 0u, s1_i = 0u;
        strobe_stage1_info_t info;
        memset(&info, 0, sizeof info);

        for (uint32_t tick = 0u; tick < 155000u && !irq[0]; tick++) {
            if (nf == 1u && !s1_pushed) {
                CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 0u);
                if (s.cycle == fall[0] + wait_us) {
                    s1_n = strobe_encode_stage1(&prof, STROBE_D8_PULSE0_US, wait_us, s1, 4u, &info);
                    if (expect_ok) {
                        CHECK(s1_n == 2u && info.err == STROBE_BURST_OK &&
                              info.realized_duration_us == 150000u && s1[0] == 0u && s1[1] == 0u);
                    } else {
                        CHECK(s1_n == 0u && info.err == STROBE_BURST_SPAN &&
                              info.realized_duration_us == 150001u &&
                              s1[0] == 0xDEADBEEFu && s1[1] == 0xCAFEBABEu);
                        s1_n = strobe_encode_stage1_abort(s1, 4u);
                        CHECK(s1_n == 2u && s1[0] == 0u && s1[1] == 0u);
                    }
                    s1_pushed = true;
                }
            }
            while (s1_pushed && s1_i < s1_n && pio_sim_tx_push(&s, s1[s1_i])) s1_i++;
            pio_sim_step(&s);
            CHECK(!s.error);
            bool p = ((s.out_level >> PIN_STROBE_PULSE) & 1u) != 0u;
            if (p && !prev && nr < 2u) rise[nr++] = s.cycle;
            if (!p && prev && nf < 2u) fall[nf++] = s.cycle;
            prev = p;
        }
        CHECK(irq[0] && nr == 1u && nf == 1u);
        CHECK(fall[0] - rise[0] == STROBE_D8_PULSE0_US);
        CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 0u);
        CHECK(s.irq_set_cycle[0] - (fall[0] - 1u) == wait_us + STROBE_PIO_IRQ_AFTER_LAST_US);
    }
    return true;
}

// ---------------------------------------------------------------------------
// V126-F1: End-to-end physical waveform -> REAL assembled detect.pio ->
// detect_shot_fsm_t across all 75 SM clock phases and realistic FIFO polling.
// ---------------------------------------------------------------------------
typedef struct {
    uint64_t rise_cyc[4];
    uint64_t fall_cyc[4];
    unsigned count;
} detect_wave_t_sim;

static uint32_t detect_wave_pins(uint64_t cycle, void *ctx) {
    const detect_wave_t_sim *w = (const detect_wave_t_sim *)ctx;
    for (unsigned i = 0u; i < w->count; i++) {
        if (cycle >= w->rise_cyc[i] && cycle < w->fall_cyc[i]) return 1u;
    }
    return 0u;
}

typedef struct {
    unsigned shots;
    detect_shot_event_t ev[4];
    uint32_t glitches_rejected;
    uint32_t ambiguous_dropped;
    unsigned words_pushed;
    uint32_t words[4];
    uint64_t push_delay_min_cyc;
    uint64_t push_delay_max_cyc;
} detect_sim_out_t;

// Simulate a physical comparator waveform through assembled detect.pio at
// clkdiv=75 (2 MHz SM clock, 150 MHz sysclk) and feed every FIFO word to
// detect_shot_fsm_t. If poll_period_us == 0, feed exact physical fall timestamps
// [fall_us, fall_us]; if > 0, poll RX FIFO every poll_period_us with conservative
// push-delay bounds [max(0, t_empty - 3), t_read].
static bool run_detect_pio_fsm(const detect_wave_t_sim *w, uint32_t clk_phase,
                               uint32_t poll_period_us, uint64_t sim_end_us,
                               detect_sim_out_t *out) {
    memset(out, 0, sizeof *out);
    out->push_delay_min_cyc = UINT64_MAX;

    pio_sim_t s;
    bool irq[8] = { false };
    pio_sim_init(&s, irq);
    pio_sim_load(&s, detect_transit_program_instructions,
                 (unsigned)(sizeof detect_transit_program_instructions / 2u), 0u);
    s.wrap_bottom = detect_transit_wrap_target;
    s.wrap_top    = detect_transit_wrap;
    s.in_base     = 0u;
    s.jmp_pin     = 0u;
    s.clkdiv      = 75u; // 150 MHz / (2 * 1 MHz) = 75 exact (detect.c:115)
    s.clk_phase   = clk_phase % 75u;
    s.pins        = detect_wave_pins;
    s.pins_ctx    = (void *)w;
    pio_sim_set_pc(&s, 0u);
    s.enabled     = true;

    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    detect_shot_event_t ev;

    uint64_t last_empty_us = 0u;
    const uint64_t end_cyc = sim_end_us * 150u;
    const uint64_t poll_cyc = (uint64_t)poll_period_us * 150u;
    unsigned prev_rx_count = 0u;
    unsigned push_idx = 0u;

    for (uint64_t c = 0u; c <= end_cyc; c++) {
        pio_sim_step(&s);
        if (s.error) return false;

        // Track exact cycle when each word enters the RX FIFO (for push-delay proof).
        if (s.rx.count > prev_rx_count && push_idx < w->count) {
            uint64_t d = (c >= w->fall_cyc[push_idx]) ? (c - w->fall_cyc[push_idx]) : 0u;
            if (d < out->push_delay_min_cyc) out->push_delay_min_cyc = d;
            if (d > out->push_delay_max_cyc) out->push_delay_max_cyc = d;
            push_idx++;
        }
        prev_rx_count = s.rx.count;

        if (poll_period_us == 0u) {
            // Exact physical fall observer (matches V126-F1 reproduction):
            // pop every FIFO word pushed by detect.pio, feed [fall_us, fall_us],
            // then poll LOW at sim_end_us after the waveform finishes.
            uint32_t word = 0u;
            while (pio_sim_rx_pop(&s, &word)) {
                unsigned wi = out->words_pushed;
                if (wi < 4u) out->words[wi] = word;
                out->words_pushed++;
                uint64_t f_us = (wi < w->count) ? (w->fall_cyc[wi] / 150u) : (c / 150u);
                if (detect_shot_feed_word(&fsm, f_us, f_us, word, &ev) == DSHOT_FEED_EMITTED) {
                    if (out->shots < 4u) out->ev[out->shots] = ev;
                    out->shots++;
                }
            }
            prev_rx_count = s.rx.count;
            if (c == end_cyc) {
                const bool pio_active = detect_shot_pio_is_active(s.pc, 0u);
                // PIO-domain quiet confirmation (V128-F1): arm at sim_end_us and
                // confirm quiet_us + DETECT_PIO_QUIET_MARGIN_US later while SM stays idle.
                if (detect_shot_poll(&fsm, sim_end_us, pio_active, &ev)) return false;
                if (detect_shot_poll(&fsm, sim_end_us + DETECT_SHOT_QUIET_US_DEFAULT +
                                           DETECT_PIO_QUIET_MARGIN_US, pio_active, &ev)) {
                    if (out->shots < 4u) out->ev[out->shots] = ev;
                    out->shots++;
                }
            }
        } else if (c > 0u && (c % poll_cyc) == 0u) {
            const uint64_t now_us = c / 150u;
            if (s.rx.count == 0u) {
                last_empty_us = now_us;
            } else {
                uint32_t word = 0u;
                while (pio_sim_rx_pop(&s, &word)) {
                    if (out->words_pushed < 4u) out->words[out->words_pushed] = word;
                    out->words_pushed++;
                    uint64_t f_min = 0u, f_max = 0u;
                    detect_shot_fall_bounds_from_fifo(last_empty_us, now_us, &f_min, &f_max);
                    if (detect_shot_feed_word(&fsm, f_min, f_max, word, &ev) == DSHOT_FEED_EMITTED) {
                        if (out->shots < 4u) out->ev[out->shots] = ev;
                        out->shots++;
                    }
                }
                prev_rx_count = s.rx.count;
                last_empty_us = now_us;
            }
            const uint32_t sm_pc = s.pc;
            if (s.rx.count == 0u) {
                const bool pio_active = detect_shot_pio_is_active(sm_pc, 0u);
                if (detect_shot_poll(&fsm, now_us, pio_active, &ev)) {
                    if (out->shots < 4u) out->ev[out->shots] = ev;
                    out->shots++;
                }
            }
        }
    }
    out->glitches_rejected = fsm.glitches_rejected;
    out->ambiguous_dropped = fsm.ambiguous_dropped;
    return true;
}

static bool detect_pio_waveform_thresholds(void) {
    detect_sim_out_t out;

    // 1. Exact V126-F1 counterexample: two 60 us HIGHs separated by 50 us LOW
    //    ([20, 80) and [130, 190) us) across ALL 75 SM clock phases (0..74),
    //    with BOTH exact fall times and FIFO polling -> MUST emit ZERO shots!
    {
        detect_wave_t_sim w = { .rise_cyc = { 20u * 150u, 130u * 150u },
                                .fall_cyc = { 80u * 150u, 190u * 150u }, .count = 2u };
        for (uint32_t phase = 0u; phase < 75u; phase++) {
            CHECK(run_detect_pio_fsm(&w, phase, 0u, 260u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 0u);
            // Prove push delay is strictly inside [1.513 us, 2.520 us) = [227, 378] sysclks.
            CHECK(out.push_delay_min_cyc >= 225u && out.push_delay_max_cyc <= 380u);

            if (phase % 15u == 0u) {
                CHECK(run_detect_pio_fsm(&w, phase, 1u, 260u, &out));
                CHECK(out.words_pushed == 2u && out.shots == 0u);
                CHECK(run_detect_pio_fsm(&w, phase, 10u, 260u, &out));
                CHECK(out.words_pushed == 2u && out.shots == 0u);
            }
        }
        // Width/phase sweep around 60 us (59.5, 60.0, 60.4 us) at 50 us LOW -> ALWAYS 0 shots!
        const uint64_t widths_cyc[] = { 59u * 150u + 75u, 60u * 150u, 60u * 150u + 60u };
        for (size_t wi = 0u; wi < 3u; wi++) {
            uint64_t h = widths_cyc[wi];
            detect_wave_t_sim ws = { .rise_cyc = { 20u * 150u, 20u * 150u + h + 50u * 150u },
                                     .fall_cyc = { 20u * 150u + h, 20u * 150u + 2u * h + 50u * 150u },
                                     .count = 2u };
            for (uint32_t phase = 0u; phase < 75u; phase += 5u) {
                CHECK(run_detect_pio_fsm(&ws, phase, 0u, 260u, &out));
                CHECK(out.shots == 0u);
            }
        }
    }

    // 2. Isolated 99 us (and 99.9 us) HIGHs with ample separation (60 us LOW)
    //    across ALL 75 clock phases -> NEVER promote a sub-100 us pulse to a shot!
    {
        detect_wave_t_sim w99 = { .rise_cyc = { 20u * 150u, 179u * 150u },
                                  .fall_cyc = { 119u * 150u, 278u * 150u }, .count = 2u };
        for (uint32_t phase = 0u; phase < 75u; phase++) {
            CHECK(run_detect_pio_fsm(&w99, phase, 0u, 360u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 0u && out.glitches_rejected == 2u);
        }
        // 99.9 us single pulse: 14,985 sysclks < 100 us -> MUST still emit 0 shots!
        detect_wave_t_sim w999 = { .rise_cyc = { 20u * 150u },
                                   .fall_cyc = { 20u * 150u + 99u * 150u + 135u }, .count = 1u };
        for (uint32_t phase = 0u; phase < 75u; phase += 3u) {
            CHECK(run_detect_pio_fsm(&w999, phase, 0u, 200u, &out));
            CHECK(out.words_pushed == 1u && out.shots == 0u);
        }
        // Control: 101 us single pulse across all 75 phases -> MUST qualify (1 shot)!
        detect_wave_t_sim w101 = { .rise_cyc = { 20u * 150u },
                                   .fall_cyc = { 121u * 150u }, .count = 1u };
        for (uint32_t phase = 0u; phase < 75u; phase += 5u) {
            CHECK(run_detect_pio_fsm(&w101, phase, 0u, 200u, &out));
            CHECK(out.words_pushed == 1u && out.shots == 1u && out.ev[0].cmp_transit_us == 100u);
        }
    }

    // 3. Clearly short LOW (20 us) followed by long HIGH (980 us) after a 60 us
    //    leading fragment -> MUST still merge and qualify as 1 shot (2 fragments)!
    {
        detect_wave_t_sim wch = { .rise_cyc = { 20u * 150u, 100u * 150u },
                                  .fall_cyc = { 80u * 150u, 1080u * 150u }, .count = 2u };
        for (uint32_t phase = 0u; phase < 75u; phase += 5u) {
            CHECK(run_detect_pio_fsm(&wch, phase, 0u, 1160u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 1u && out.ev[0].fragments == 2u);
            CHECK(out.ev[0].cmp_transit_us >= 1030u);

            CHECK(run_detect_pio_fsm(&wch, phase, 10u, 1160u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 1u && out.ev[0].fragments == 2u);
        }
    }

    // 4. Two clearly qualifying, clearly separated passes (200 us + 200 us LOW + 250 us)
    //    -> MUST emit EXACTLY 2 shots in order!
    {
        detect_wave_t_sim w2 = { .rise_cyc = { 20u * 150u, 420u * 150u },
                                 .fall_cyc = { 220u * 150u, 670u * 150u }, .count = 2u };
        for (uint32_t phase = 0u; phase < 75u; phase += 5u) {
            CHECK(run_detect_pio_fsm(&w2, phase, 0u, 760u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 2u);
            CHECK(out.ev[0].seq == 1u && out.ev[1].seq == 2u);
            CHECK(out.ev[0].cmp_transit_us == 199u && out.ev[1].cmp_transit_us == 249u);

            CHECK(run_detect_pio_fsm(&w2, phase, 10u, 760u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 2u);
            CHECK(out.ev[0].seq == 1u && out.ev[1].seq == 2u);
        }
    }

    // 5. Explicit FIFO push-delay proof: an empty FIFO observed at t_empty can
    //    occur AFTER the physical fall (because detect.pio takes 1.51..2.52 us
    //    from physical fall to `push noblock`). Verify across all 75 phases that
    //    empty-after-fall happens AND detect_shot_fall_bounds_from_fifo() STILL
    //    strictly brackets the true physical fall [f_min <= fall_us <= f_max]!
    {
        detect_wave_t_sim wp = { .rise_cyc = { 20u * 150u },
                                 .fall_cyc = { 140u * 150u }, .count = 1u };
        unsigned empty_after_fall_seen = 0u;
        for (uint32_t phase = 0u; phase < 75u; phase++) {
            pio_sim_t s;
            bool irq[8] = { false };
            pio_sim_init(&s, irq);
            pio_sim_load(&s, detect_transit_program_instructions,
                         (unsigned)(sizeof detect_transit_program_instructions / 2u), 0u);
            s.wrap_bottom = detect_transit_wrap_target;
            s.wrap_top    = detect_transit_wrap;
            s.in_base = 0u; s.jmp_pin = 0u;
            s.clkdiv = 75u; s.clk_phase = phase;
            s.pins = detect_wave_pins; s.pins_ctx = (void *)&wp;
            pio_sim_set_pc(&s, 0u);
            s.enabled = true;

            uint64_t last_empty_us = 0u, pop_us = 0u;
            bool popped = false;
            for (uint64_t c = 0u; c <= 160u * 150u && !popped; c++) {
                pio_sim_step(&s);
                CHECK(!s.error);
                if ((c % 150u) == 0u) {
                    const uint64_t now_us = c / 150u;
                    if (s.rx.count == 0u) {
                        last_empty_us = now_us;
                    } else {
                        uint32_t word = 0u;
                        CHECK(pio_sim_rx_pop(&s, &word));
                        pop_us = now_us;
                        popped = true;
                    }
                }
            }
            CHECK(popped);
            if (last_empty_us > 140u) empty_after_fall_seen++;
            uint64_t f_min = 0u, f_max = 0u;
            detect_shot_fall_bounds_from_fifo(last_empty_us, pop_us, &f_min, &f_max);
            CHECK(f_min <= 140u && 140u <= f_max);
        }
        CHECK(empty_after_fall_seen == 75u); // EVERY phase has FIFO still empty at fall+1 us!
    }
    return true;
}

// V127-F3 exact periodic-notch waveform: HIGH envelope [20, 130) us with ninety
// 30-sysclk (0.2 us) LOW notches at integer us 30..119 inclusive (92 us physical
// HIGH, 110 us sampled envelope).
static uint32_t detect_periodic_notch_pins(uint64_t cycle, void *ctx) {
    (void)ctx;
    if (cycle < 20u * 150u || cycle >= 130u * 150u) return 0u;
    uint64_t us = cycle / 150u;
    uint64_t rem = cycle % 150u;
    if (us >= 30u && us <= 119u && rem < 30u) return 0u;
    return 1u;
}

typedef struct {
    uint64_t gap1_after_us; // skip polls in (gap1_after_us, gap1_resume_us)
    uint64_t gap1_resume_us;
    uint64_t gap2_after_us; // optional second gap in (gap2_after_us, gap2_resume_us)
    uint64_t gap2_resume_us;
} detect_poll_sched_t;

static bool run_detect_pio_sched_at(pio_sim_pins_fn pins_fn, void *pins_ctx,
                                    uint32_t clk_phase, unsigned prog_offset,
                                    const detect_poll_sched_t *sched,
                                    uint64_t sim_end_us, detect_sim_out_t *out) {
    memset(out, 0, sizeof *out);

    // Verify assembled detect.pio offset 1 is `wait 1 pin, 0` (0x20a0).
    if (detect_transit_program_instructions[DETECT_PIO_IDLE_PC_OFFSET] != 0x20a0u) return false;

    pio_sim_t s;
    bool irq[8] = { false };
    pio_sim_init(&s, irq);
    pio_sim_load(&s, detect_transit_program_instructions,
                 (unsigned)(sizeof detect_transit_program_instructions / 2u), prog_offset);
    s.wrap_bottom = prog_offset + detect_transit_wrap_target;
    s.wrap_top    = prog_offset + detect_transit_wrap;
    s.in_base     = 0u;
    s.jmp_pin     = 0u;
    s.clkdiv      = 75u;
    s.clk_phase   = clk_phase % 75u;
    s.pins        = pins_fn;
    s.pins_ctx    = pins_ctx;
    pio_sim_set_pc(&s, prog_offset);
    s.enabled     = true;

    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    detect_shot_event_t ev;

    uint64_t last_empty_us = 0u;
    unsigned prev_dropped = 0u;
    const uint64_t end_cyc = sim_end_us * 150u;

    for (uint64_t c = 0u; c <= end_cyc; c++) {
        pio_sim_step(&s);
        if (s.error) return false;
        if (c == 0u || (c % 150u) != 0u) continue;
        const uint64_t now_us = c / 150u;
        if (sched) {
            if (sched->gap1_resume_us > sched->gap1_after_us &&
                now_us > sched->gap1_after_us && now_us < sched->gap1_resume_us) {
                continue;
            }
            if (sched->gap2_resume_us > sched->gap2_after_us &&
                now_us > sched->gap2_after_us && now_us < sched->gap2_resume_us) {
                continue;
            }
        }
        if (s.rx.count == 0u) {
            last_empty_us = now_us;
        } else {
            uint32_t word = 0u;
            while (pio_sim_rx_pop(&s, &word)) {
                if (out->words_pushed < 4u) out->words[out->words_pushed] = word;
                out->words_pushed++;
                uint64_t f_min = 0u, f_max = 0u;
                detect_shot_fall_bounds_from_fifo(last_empty_us, now_us, &f_min, &f_max);
                if (detect_shot_feed_word(&fsm, f_min, f_max, word, &ev) == DSHOT_FEED_EMITTED) {
                    if (out->shots < 4u) out->ev[out->shots] = ev;
                    out->shots++;
                }
            }
            last_empty_us = now_us;
        }
        if (s.rx_dropped != prev_dropped) {
            prev_dropped = s.rx_dropped;
            detect_shot_note_overflow(&fsm, now_us);
        }
        // Caller contract (V128-F1): read SM PC, then verify RX FIFO empty & no
        // new overflow before passing PIO-domain activity to detect_shot_poll().
        const uint32_t sm_pc = s.pc;
        if (s.rx.count == 0u && s.rx_dropped == prev_dropped) {
            const bool pio_active = detect_shot_pio_is_active(sm_pc, prog_offset);
            if (detect_shot_poll(&fsm, now_us, pio_active, &ev)) {
                if (out->shots < 4u) out->ev[out->shots] = ev;
                out->shots++;
            }
        }
    }
    out->glitches_rejected = fsm.glitches_rejected;
    out->ambiguous_dropped = fsm.ambiguous_dropped;
    return true;
}

static bool run_detect_pio_sched(pio_sim_pins_fn pins_fn, void *pins_ctx,
                                 uint32_t clk_phase, const detect_poll_sched_t *sched,
                                 uint64_t sim_end_us, detect_sim_out_t *out) {
    return run_detect_pio_sched_at(pins_fn, pins_ctx, clk_phase, 0u, sched, sim_end_us, out);
}

// V127-F2 + V127-F3: Service-gap chatter immunity (two-observation quiet
// confirmation) across all 75 SM phases, plus explicit 1 MHz-sampled HIGH
// envelope characterization (0.2 us periodic notches vs resolved 1.0 us and
// 3.5 us LOW controls).
static bool detect_pio_service_gap_and_notches(void) {
    detect_sim_out_t out;

    // 1. V127-F2 exact counterexample: HIGH on [20, 220) and [240, 490) us
    //    (20 us intervening LOW < 50 us quiet -> ONE chattered pass).
    //    Check continuous 1 us polling AND gap (1..300, resume at 491, then 1 us)
    //    AND no-pin-HIGH gap (1..225, resume at 491, then 1 us) AND double gap
    //    (1..300, 491, 550+) across ALL 75 SM clock phases!
    {
        detect_wave_t_sim wch = { .rise_cyc = { 20u * 150u, 240u * 150u },
                                  .fall_cyc = { 220u * 150u, 490u * 150u }, .count = 2u };
        const detect_poll_sched_t gap_300_491 = { 300u, 491u, 0u, 0u };
        const detect_poll_sched_t gap_225_491 = { 225u, 491u, 0u, 0u };
        const detect_poll_sched_t gap_double  = { 300u, 491u, 491u, 550u };

        for (uint32_t phase = 0u; phase < 75u; phase++) {
            // Schedule A: continuous 1 us -> 1 event, 2 fragments.
            CHECK(run_detect_pio_sched(detect_wave_pins, &wch, phase, NULL, 600u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 1u);
            CHECK(out.ev[0].fragments == 2u && out.ev[0].cmp_transit_us == 448u);

            // Schedule B (exact V127-F2): stall 300 -> 491 us (1 us after 2nd fall,
            // before detect.pio pushes word 2 at 491.5..492.5 us) -> MUST STILL emit
            // 1 event, 2 fragments (NEVER 2 events!).
            CHECK(run_detect_pio_sched(detect_wave_pins, &wch, phase, &gap_300_491, 600u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 1u);
            CHECK(out.ev[0].fragments == 2u && out.ev[0].cmp_transit_us == 448u);

            // Schedule C: stall 225 -> 491 us (never even observed fragment 2 HIGH!) ->
            // MUST STILL merge into 1 event, 2 fragments!
            CHECK(run_detect_pio_sched(detect_wave_pins, &wch, phase, &gap_225_491, 600u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 1u);
            CHECK(out.ev[0].fragments == 2u && out.ev[0].cmp_transit_us == 448u);

            // Schedule D: double stall (300 -> 491 -> 550) makes word 2's interval
            // [488, 550] cross quiet_us -> MUST fail closed (0 events, NEVER 2 events!).
            CHECK(run_detect_pio_sched(detect_wave_pins, &wch, phase, &gap_double, 650u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 0u && out.ambiguous_dropped >= 1u);
        }
    }

    // 2. Genuinely separated two-shot control ([20, 220) + [420, 670), 200 us LOW)
    //    under both continuous polling AND a service gap landing 1 us after 2nd fall
    //    (1..250, resume at 671, then 1 us) -> MUST emit EXACTLY 2 events in order!
    {
        detect_wave_t_sim w2 = { .rise_cyc = { 20u * 150u, 420u * 150u },
                                 .fall_cyc = { 220u * 150u, 670u * 150u }, .count = 2u };
        const detect_poll_sched_t gap_250_671 = { 250u, 671u, 0u, 0u };
        for (uint32_t phase = 0u; phase < 75u; phase += 5u) {
            CHECK(run_detect_pio_sched(detect_wave_pins, &w2, phase, NULL, 760u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 2u);
            CHECK(out.ev[0].seq == 1u && out.ev[1].seq == 2u);
            CHECK(out.ev[0].cmp_transit_us == 199u && out.ev[1].cmp_transit_us == 249u);

            CHECK(run_detect_pio_sched(detect_wave_pins, &w2, phase, &gap_250_671, 760u, &out));
            CHECK(out.words_pushed == 2u && out.shots == 2u);
            CHECK(out.ev[0].seq == 1u && out.ev[1].seq == 2u);
            CHECK(out.ev[0].cmp_transit_us == 199u && out.ev[1].cmp_transit_us == 249u);
        }
    }

    // 3. V127-F3 explicit 1 MHz-sampled HIGH envelope contract characterization:
    //    3a. Exact reviewer periodic 0.2 us (30-sysclk) notch waveform at phase 0:
    //        envelope [20, 130) us, 92 us physical HIGH -> falls between 1 MHz
    //        jmp-pin samples, producing 1 word = 109 and qualifying on its
    //        1 MHz-sampled HIGH envelope (cmp_transit_us == 109 >= 100).
    CHECK(run_detect_pio_sched(detect_periodic_notch_pins, NULL, 0u, NULL, 210u, &out));
    CHECK(out.words_pushed == 1u && out.words[0] == 109u);
    CHECK(out.shots == 1u && out.ev[0].cmp_transit_us == 109u);

    //    3b. Resolved 1.0 us (150-sysclk) LOW notch control across ALL 150 1-MHz
    //        count-loop phases (75 SM phases x 2 half-us edge offsets):
    //        a >= 1.0 us LOW ALWAYS hits jmp pin and terminates word 1 at <= 51
    //        (never merges into word 109!).
    for (uint32_t shift = 0u; shift <= 75u; shift += 75u) {
        detect_wave_t_sim wn1 = { .rise_cyc = { 20u * 150u, 71u * 150u + shift },
                                  .fall_cyc = { 70u * 150u + shift, 130u * 150u + shift }, .count = 2u };
        for (uint32_t phase = 0u; phase < 75u; phase++) {
            CHECK(run_detect_pio_sched(detect_wave_pins, &wn1, phase, NULL, 210u, &out));
            CHECK(out.words_pushed >= 1u && out.words[0] <= 51u);
        }
    }

    //    3c. Resolved 3.02 us (453-sysclk) and 3.5 us (525-sysclk) LOW separation
    //        controls across ALL 150 1-MHz count-loop phases (75 SM phases x 2
    //        half-us edge offsets): a >= 3.02 us LOW ALWAYS terminates word 1 AND
    //        passes wait-0 so detect.pio pushes 2 distinct words, which the FSM
    //        merges into 1 two-fragment event!
    {
        const uint32_t low_cycs[2] = { 453u, 525u };
        for (size_t li = 0u; li < 2u; li++) {
            for (uint32_t shift = 0u; shift <= 75u; shift += 75u) {
                const uint64_t f1 = 80u * 150u + shift;
                const uint64_t r2 = f1 + low_cycs[li];
                detect_wave_t_sim wsep = { .rise_cyc = { 20u * 150u, r2 },
                                           .fall_cyc = { f1, r2 + 60u * 150u }, .count = 2u };
                for (uint32_t phase = 0u; phase < 75u; phase++) {
                    CHECK(run_detect_pio_sched(detect_wave_pins, &wsep, phase, NULL, 220u, &out));
                    CHECK(out.words_pushed == 2u && out.words[0] <= 61u && out.words[1] <= 60u);
                    CHECK(out.shots == 1u && out.ev[0].fragments == 2u && out.ev[0].cmp_transit_us >= 116u);
                }
            }
        }
    }
    return true;
}

typedef struct {
    detect_wave_t_sim base;
    uint64_t notch_lo[96];
    uint64_t notch_hi[96];
    size_t   notch_n;
} detect_notched_wave_t;

static uint32_t detect_notched_wave_pins(uint64_t cycle, void *ctx) {
    const detect_notched_wave_t *w = (const detect_notched_wave_t *)ctx;
    if (!detect_wave_pins(cycle, (void *)&w->base)) return 0u;
    for (size_t i = 0u; i < w->notch_n; i++) {
        if (cycle >= w->notch_lo[i] && cycle < w->notch_hi[i]) return 0u;
    }
    return 1u;
}

// V128-F1 + V129-N3: CPU-visible 0.2 us LOW notches inside an active PIO-counted
// HIGH envelope MUST NOT split one sampled pass into two events (both with a
// 300->350->354 service schedule AND with continuous 1 us polling) across ALL
// 75 SM clock phases at BOTH program offsets 0 and 24.
static bool detect_pio_notches_during_poll(void) {
    detect_sim_out_t ctrl, out;
    const unsigned offsets[2] = { 0u, 24u };

    for (size_t oi = 0u; oi < 2u; oi++) {
        const unsigned off = offsets[oi];

        // 1. Reviewer's exact two-notch trace: [20,220) + [240,490) us with 30-sysclk
        //    (0.2 us) LOW notches at [350*150-10, 350*150+20) and [354*150-10, 354*150+20).
        //    Service every 1 us through 300, then at 350, 354, and every 1 us thereafter.
        {
            detect_notched_wave_t wn;
            memset(&wn, 0, sizeof wn);
            wn.base.rise_cyc[0] = 20u * 150u;  wn.base.fall_cyc[0] = 220u * 150u;
            wn.base.rise_cyc[1] = 240u * 150u; wn.base.fall_cyc[1] = 490u * 150u;
            wn.base.count = 2u;
            wn.notch_lo[0] = 350u * 150u - 10u; wn.notch_hi[0] = 350u * 150u + 20u;
            wn.notch_lo[1] = 354u * 150u - 10u; wn.notch_hi[1] = 354u * 150u + 20u;
            wn.notch_n = 2u;
            const detect_poll_sched_t sched_300_350_354 = { 300u, 350u, 350u, 354u };

            unsigned same_words_phases = 0u;
            for (uint32_t phase = 0u; phase < 75u; phase++) {
                CHECK(run_detect_pio_sched_at(detect_wave_pins, &wn.base, phase, off,
                                              &sched_300_350_354, 620u, &ctrl));
                CHECK(ctrl.words_pushed == 2u && ctrl.shots == 1u);
                CHECK(ctrl.ev[0].fragments == 2u && ctrl.ev[0].cmp_transit_us == 448u);

                CHECK(run_detect_pio_sched_at(detect_notched_wave_pins, &wn, phase, off,
                                              &sched_300_350_354, 620u, &out));
                CHECK(out.shots <= 1u); // NEVER 2 events for one chattered pass!
                if (out.words_pushed == 2u && out.words[0] == ctrl.words[0] &&
                    out.words[1] == ctrl.words[1]) {
                    same_words_phases++;
                    CHECK(out.shots == 1u && out.ev[0].fragments == 2u &&
                          out.ev[0].cmp_transit_us == 448u);
                }
            }
            CHECK(same_words_phases == 55u);
        }

        // 2. Reviewer's exact NO-SERVICE-GAP trace: 30-sysclk LOW notch at every
        //    integer us poll from 300 through 380 inclusive, continuous 1 us service.
        {
            detect_notched_wave_t wn;
            memset(&wn, 0, sizeof wn);
            wn.base.rise_cyc[0] = 20u * 150u;  wn.base.fall_cyc[0] = 220u * 150u;
            wn.base.rise_cyc[1] = 240u * 150u; wn.base.fall_cyc[1] = 490u * 150u;
            wn.base.count = 2u;
            for (uint64_t t = 300u; t <= 380u; t++) {
                wn.notch_lo[wn.notch_n] = t * 150u - 10u;
                wn.notch_hi[wn.notch_n] = t * 150u + 20u;
                wn.notch_n++;
            }
            for (uint32_t phase = 0u; phase < 75u; phase++) {
                CHECK(run_detect_pio_sched_at(detect_wave_pins, &wn.base, phase, off, NULL, 620u, &ctrl));
                CHECK(run_detect_pio_sched_at(detect_notched_wave_pins, &wn, phase, off, NULL, 620u, &out));
                CHECK(out.shots <= 1u); // NEVER 2 events!
                if (phase == 0u) {
                    CHECK(out.words_pushed == 2u && out.words[0] == 199u && out.words[1] == 249u);
                    CHECK(out.shots == 1u && out.ev[0].fragments == 2u &&
                          out.ev[0].cmp_transit_us == 448u);
                }
            }
        }

        // 3. Genuinely separated two-shot control at both offsets -> 2 events in order.
        {
            detect_wave_t_sim w2 = { .rise_cyc = { 20u * 150u, 420u * 150u },
                                     .fall_cyc = { 220u * 150u, 670u * 150u }, .count = 2u };
            for (uint32_t phase = 0u; phase < 75u; phase += 5u) {
                CHECK(run_detect_pio_sched_at(detect_wave_pins, &w2, phase, off, NULL, 760u, &out));
                CHECK(out.words_pushed == 2u && out.shots == 2u);
                CHECK(out.ev[0].seq == 1u && out.ev[1].seq == 2u);
            }
        }
    }
    return true;
}

// WP5 / D3: Verify camera exposure hold arithmetic & real assembled PIO for
// 150 ms + CAM_HOLD_MARGIN_US (145 ms putter & 150 ms max D3 span) across
// 150 MHz and 300 MHz without integer overflow.
static bool wp5_hold_150ms_d3_span(void) {
    // 1. Overflow-free plan & cycle math across 150 MHz and CAM_SYS_HZ_MAX (300 MHz)
    //    for D3 max span + margin (150,050 us) and full CAM_HOLD_MAX_US (250,000 us).
    const uint32_t clocks[] = { SYS_HZ, CAM_SYS_HZ_MAX };
    const uint32_t holds[]  = { STROBE_LIVE_SPAN_MAX_US + CAM_HOLD_MARGIN_US, CAM_HOLD_MAX_US };
    for (size_t ci = 0u; ci < 2u; ci++) {
        for (size_t hi = 0u; hi < 2u; hi++) {
            cam_req_t req = { 200u, 20000u, holds[hi] };
            cam_plan_t p;
            CHECK(cam_plan_make(&req, clocks[ci], &p) == CAM_PLAN_OK);
            CHECK(p.d <= CAM_COUNT_MAX && p.t <= CAM_COUNT_MAX && p.h <= CAM_COUNT_MAX);
            uint32_t fire_c = cam_fire_early_cycles(&p);
            uint32_t rel_c  = cam_release_after_fire_cycles(&p, fire_c);
            CHECK(rel_c > fire_c);
            float hold_actual_us = cam_cycles_to_us(rel_c - fire_c, clocks[ci]);
            CHECK(fabsf(hold_actual_us - (float)holds[hi]) < 0.2f);
        }
    }

    // 2. Real assembled cam_handshake.pio + strobe_gate.pio + strobe_burst.pio
    //    end-to-end at 10 MHz (CAM_SYS_HZ_MIN -> 1.5M cycles for 150.05 ms, fast in sim)
    //    proving trigger stays HIGH past the final putter pulse at 145 ms and drops cleanly.
    strobe_profile_t putter;
    CHECK(strobe_build_upstream(STROBE_UPSTREAM_PUTTER, STROBE_D8_PULSE0_US, &putter) == STROBE_BURST_OK);
    const uint32_t dur_us  = strobe_profile_duration_us(&putter);
    const uint32_t hold_us = dur_us + CAM_HOLD_MARGIN_US;
    cam_req_t req = { 200u, 5000u, hold_us };
    cam_plan_t p;
    CHECK(cam_plan_make(&req, CAM_SYS_HZ_MIN, &p) == CAM_PLAN_OK);

    rig_t r;
    rig_init(&r, (cam_model_t){ 50u, 50u, 0u, 0u });
    rig_run(&r, &p, 2000000u);
    CHECK(check_fired(&r, &p, CAM_OUT_EARLY));
    cam_decoded_t dec = cam_decode(r.words[0], &p);
    CHECK(dec.outcome == CAM_OUT_EARLY);
    float actual_hold_us = cam_cycles_to_us((uint32_t)(r.fall_pad - r.rise_pad - (int64_t)dec.fire_cycles),
                                            CAM_SYS_HZ_MIN);
    CHECK(fabsf(actual_hold_us - (float)hold_us) < 1.0f);
    return true;
}

// V149-F7: Real assembled strobe_gate.pio + strobe_burst.pio in pio_sim proving
// atomic hardware-latched sticky IRQ1 emission witness:
//   - Cycle 4 (before first rise, PC at `irq nowait 1 side 1`, 0 edges): IRQ1 == 0, pad == 0!
//   - Cycle 5 (exact rising edge cycle): IRQ1 == 1 AND pad == 1 simultaneously!
//   - Cycle 604 (two-pulse 600 us start-to-start train, PC back at pending 2nd
//     `irq nowait 1 side 1`, IRQ0 == 0, ZERO intervening polls): IRQ1 STILL == 1!
static bool v149_f7_pio_irq1_sticky_emission(void) {
    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 2u;
    prof.width_us[0] = 20u; prof.gap_us[0] = 580u; prof.t_rise_us[0] = 0u;
    prof.width_us[1] = 20u; prof.gap_us[1] = 0u;   prof.t_rise_us[1] = 600u;

    uint32_t words[8];
    const size_t nw = strobe_encode_profile(&prof, words, count_of(words));
    CHECK(nw == 5u);

    bool irq0[8] = { false };
    pio_sim_t s;
    pio_sim_init(&s, irq0);
    pio_sim_load(&s, strobe_burst_program_instructions,
                 (unsigned)(sizeof strobe_burst_program_instructions / 2u), BURST_OFFSET);
    pio_sim_load(&s, strobe_gate_program_instructions, 1u, GATE_OFFSET);
    s.wrap_bottom   = BURST_OFFSET + strobe_burst_wrap_target;
    s.wrap_top      = BURST_OFFSET + strobe_burst_wrap;
    s.set_base      = PIN_STROBE_PULSE; s.set_count = 1;
    s.sideset_base  = PIN_STROBE_PULSE; s.sideset_count = 1; s.sideset_opt = true;
    s.out_shift_right = false;
    s.clkdiv = 1u; // 1 tick = 1 us directly
    pio_sim_set_pc(&s, GATE_OFFSET);
    for (size_t i = 0u; i < 4u; i++) CHECK(pio_sim_tx_push(&s, words[i]));
    s.enabled = true;

    // Raise FIRE (PIO0 flag 4) at cycle 0:
    irq0[4] = true;
    // Step 4 cycles (wait, pull, mov, jmp !x) -> PC now sits AT pending first rise (BURST_OFFSET + 3)!
    for (int c = 0; c < 4; c++) pio_sim_step(&s);
    CHECK(!s.error);
    CHECK(s.pc == BURST_OFFSET + 3u);
    CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 0u);
    CHECK(!irq0[1]); // ZERO physical rising edges -> IRQ1 MUST be 0!
    CHECK(!irq0[0]);

    // Step 1 more cycle (cycle 5): `irq nowait 1 side 1` executes atomically!
    pio_sim_step(&s);
    CHECK(!s.error);
    CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 1u); // physical rising edge!
    CHECK(irq0[1]); // hardware sticky emission flag latched on exact rising edge!
    CHECK(!irq0[0]);

    // Push final sentinel word (5th word) once FIFO has room, and step to cycle 604
    // (PC back at pending SECOND rise BURST_OFFSET + 3, with IRQ0 still 0)!
    CHECK(pio_sim_tx_push(&s, words[4]));
    for (int c = 5; c < 604; c++) pio_sim_step(&s);
    CHECK(!s.error);
    CHECK(s.pc == BURST_OFFSET + 3u); // pending 2nd rise!
    CHECK(((s.out_level >> PIN_STROBE_PULSE) & 1u) == 0u);
    CHECK(!irq0[0]); // burst not done yet!
    CHECK(irq0[1]);  // STILL hardware-latched 1 across loop iterations without ANY poll!

    // Finish pulse 2 -> IRQ0 sets, IRQ1 remains 1!
    for (int c = 0; c < 40 && !irq0[0]; c++) pio_sim_step(&s);
    CHECK(!s.error && irq0[0] && irq0[1]);
    return true;
}

typedef struct { uint32_t level; } tail_pin_ctx_t;
static uint32_t tail_pins_cb(uint64_t cycle, void *ctx) {
    (void)cycle;
    return ((const tail_pin_ctx_t *)ctx)->level;
}

// V151-F3 + V152-F1 + v1.76: Real assembled strobe_tail.pio (offsets 0..18,
// 19 insns with 3-insn pre_wait:, zero-gap `mov pins, pins` with
// IN_BASE=JMP_PIN=GPIO10, OUT_BASE=GPIO25, OUT_COUNT=1, INPUT_SYNC_BYPASS):
//   (a) GPIO10 drops LOW right before cycle 6 (D=0) -> 0 rising edges, IRQ1==0, IRQ0==0, PC==cut!
//   (b) GPIO10 stays HIGH through pulse 0 (exact 20 us width), drops LOW during
//       the 580 us gap -> pulse 1 VETOED in hardware (1 rise total, IRQ0==0, PC==cut)!
//   (c) Nominal exposure (GPIO10 HIGH throughout, D=0) -> 2 pulses at exact 20 us
//       widths and exact 580 us gap (600 us period), first rise at cycle 6*150, IRQ0==1!
//   (d) Min width 5 us encodes as X = 1 (non-zero!) and produces exact 5 us HIGH!
//   (e) v1.76 non-zero pre_wait (D = 2500 us): exact rise at (2500 + 6)*150 cycles
//       with GPIO25 strictly LOW throughout pre_wait; GPIO10 drop mid-pre_wait
//       produces 0 rises, IRQ1==0, IRQ0==0, PC==cut!
static void init_tail_sim(pio_sim_t *s, bool irq0[8], unsigned tail_off,
                          pio_sim_pins_fn pfn, void *pctx) {
    pio_sim_init(s, irq0);
    pio_sim_load(s, strobe_tail_program_instructions,
                 (unsigned)count_of(strobe_tail_program_instructions), tail_off);
    s->set_base = PIN_STROBE_PULSE; s->set_count = 1;
    s->sideset_base = PIN_STROBE_PULSE; s->sideset_count = 1; s->sideset_opt = true;
    s->in_base = PIN_CAM_TRIGGER; s->in_count = 1;
    s->out_base = PIN_STROBE_PULSE; s->out_count = 1;
    s->jmp_pin = PIN_CAM_TRIGGER;
    s->input_sync_bypass = 1u << PIN_CAM_TRIGGER;
    s->out_shift_right = false;
    s->clkdiv = 150u;
    s->pins = pfn; s->pins_ctx = pctx;
    pio_sim_set_pc(s, tail_off);
}

static bool v151_f3_strobe_tail_hw_cam_trigger_veto(void) {
    const unsigned tail_len = (unsigned)count_of(strobe_tail_program_instructions);
    const unsigned TAIL_OFFSET = GATE_OFFSET - tail_len;
    CHECK(TAIL_OFFSET == 0u);
    CHECK(tail_len == 19u);

    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 2u;
    prof.width_us[0] = 20u; prof.gap_us[0] = 580u; prof.t_rise_us[0] = 0u;
    prof.width_us[1] = 20u; prof.gap_us[1] = 0u;   prof.t_rise_us[1] = 600u;

    uint32_t words[8];
    words[0] = 0u; // pre_wait D = 0 us -> rise at D + 6 = 6 us
    const size_t nw = strobe_encode_profile_tail(&prof, &words[1], count_of(words) - 1u);
    CHECK(nw == 5u);
    const size_t total_w = nw + 1u;

    // (a) GPIO10 drops LOW right before cycle 6 (no ISR at all!) -> 0 rises!
    {
        bool irq0[8] = { false };
        tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
        pio_sim_t s;
        init_tail_sim(&s, irq0, TAIL_OFFSET, tail_pins_cb, &pctx);
        size_t next_w = 0u;
        while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
        s.enabled = true;

        uint32_t rises = 0u, prev = 0u;
        for (uint64_t cyc = 0u; cyc < 100u * 150u; cyc++) {
            while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
            if (cyc == 6u * 150u - 10u) pctx.level = 0u;
            pio_sim_step(&s);
            CHECK(!s.error);
            uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev && cur) rises++;
            prev = cur;
        }
        CHECK(rises == 0u);
        CHECK(!irq0[1] && !irq0[0]);
        CHECK(s.pc == TAIL_OFFSET + strobe_tail_CUT_OFFSET);
    }

    // (b) GPIO10 drops LOW mid-gap -> pulse 0 fires (exact 20 us), pulse 1 VETOED!
    {
        bool irq0[8] = { false };
        tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
        pio_sim_t s;
        init_tail_sim(&s, irq0, TAIL_OFFSET, tail_pins_cb, &pctx);
        size_t next_w = 0u;
        while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
        s.enabled = true;

        uint32_t rises = 0u, prev = 0u, high_us = 0u;
        for (uint64_t cyc = 0u; cyc < 700u * 150u; cyc++) {
            while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
            if (cyc == 200u * 150u) pctx.level = 0u; // END arrives mid-gap!
            pio_sim_step(&s);
            CHECK(!s.error);
            uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev && cur) rises++;
            if (cur && (cyc % 150u) == 0u) high_us++;
            prev = cur;
        }
        CHECK(rises == 1u && high_us == 20u);
        CHECK(irq0[1] && !irq0[0]);
        CHECK(s.pc == TAIL_OFFSET + strobe_tail_CUT_OFFSET);
    }

    // (c) Nominal exposure (GPIO10 HIGH throughout) -> 2 pulses at exact 20 us widths & 600 us period!
    {
        bool irq0[8] = { false };
        tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
        pio_sim_t s;
        init_tail_sim(&s, irq0, TAIL_OFFSET, tail_pins_cb, &pctx);
        size_t next_w = 0u;
        while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
        s.enabled = true;

        uint64_t rise_t[4] = {0}, fall_t[4] = {0};
        uint32_t rises = 0u, falls = 0u, prev = 0u;
        for (uint64_t cyc = 0u; cyc < 700u * 150u; cyc++) {
            while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
            pio_sim_step(&s);
            CHECK(!s.error);
            uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev && cur && rises < 4u) rise_t[rises++] = cyc;
            if (prev && !cur && falls < 4u) fall_t[falls++] = cyc;
            prev = cur;
        }
        CHECK(rises == 2u && falls == 2u);
        CHECK(rise_t[0] == 6u * 150u);
        CHECK((fall_t[0] - rise_t[0]) == 20u * 150u);
        CHECK((fall_t[1] - rise_t[1]) == 20u * 150u);
        CHECK((rise_t[1] - rise_t[0]) == 600u * 150u);
        CHECK(irq0[1] && irq0[0]);
    }

    // (d) Minimum width 5 us encodes as X = 1 (non-zero!) and produces exact 5 us HIGH!
    {
        strobe_profile_t p5;
        memset(&p5, 0, sizeof p5);
        p5.count = 1u; p5.width_us[0] = 5u;
        uint32_t w5[4];
        w5[0] = 0u;
        CHECK(strobe_encode_profile_tail(&p5, &w5[1], 3u) == 3u);
        CHECK(w5[1] == 1u && w5[2] == 0u && w5[3] == 0u);

        bool irq0[8] = { false };
        tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
        pio_sim_t s;
        init_tail_sim(&s, irq0, TAIL_OFFSET, tail_pins_cb, &pctx);
        for (size_t i = 0u; i < 4u; i++) CHECK(pio_sim_tx_push(&s, w5[i]));
        s.enabled = true;
        uint64_t rt = 0u, ft = 0u;
        uint32_t rises = 0u, falls = 0u, prev = 0u;
        for (uint64_t cyc = 0u; cyc < 50u * 150u; cyc++) {
            pio_sim_step(&s);
            CHECK(!s.error);
            uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev && cur) { rt = cyc; rises++; }
            if (prev && !cur) { ft = cyc; falls++; }
            prev = cur;
        }
        CHECK(rises == 1u && falls == 1u && rt == 6u * 150u &&
              (ft - rt) == 5u * 150u && irq0[0] && irq0[1]);
    }

    // (e) v1.76 pre_wait with non-zero D = 2500 us: exact rise at (2500 + 6)*150
    //     cycles when GPIO10 stays HIGH; 0 rises & PC==cut when GPIO10 drops mid-pre_wait!
    {
        uint32_t wd[8];
        wd[0] = 2500u;
        CHECK(strobe_encode_profile_tail(&prof, &wd[1], count_of(wd) - 1u) == 5u);

        // Nominal:
        {
            bool irq0[8] = { false };
            tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
            pio_sim_t s;
            init_tail_sim(&s, irq0, TAIL_OFFSET, tail_pins_cb, &pctx);
            size_t next_w = 0u;
            while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, wd[next_w++]));
            s.enabled = true;

            uint64_t rise_t[4] = {0}, fall_t[4] = {0};
            uint32_t rises = 0u, falls = 0u, prev = 0u;
            for (uint64_t cyc = 0u; cyc < 3200u * 150u; cyc++) {
                while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, wd[next_w++]));
                pio_sim_step(&s);
                CHECK(!s.error);
                uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
                if (!prev && cur && rises < 4u) rise_t[rises++] = cyc;
                if (prev && !cur && falls < 4u) fall_t[falls++] = cyc;
                prev = cur;
            }
            CHECK(rises == 2u && falls == 2u);
            CHECK(rise_t[0] == (2500u + 6u) * 150u);
            CHECK((fall_t[0] - rise_t[0]) == 20u * 150u);
            CHECK((rise_t[1] - rise_t[0]) == 600u * 150u);
            CHECK(irq0[1] && irq0[0]);
        }

        // GPIO10 drops LOW mid-pre_wait (at 1000 us, ZERO CPU ISR) -> 0 rises, PC==cut!
        {
            bool irq0[8] = { false };
            tail_pin_ctx_t pctx = { 1u << PIN_CAM_TRIGGER };
            pio_sim_t s;
            init_tail_sim(&s, irq0, TAIL_OFFSET, tail_pins_cb, &pctx);
            size_t next_w = 0u;
            while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, wd[next_w++]));
            s.enabled = true;

            uint32_t rises = 0u, prev = 0u;
            for (uint64_t cyc = 0u; cyc < 2600u * 150u; cyc++) {
                while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, wd[next_w++]));
                if (cyc == 1000u * 150u) pctx.level = 0u;
                pio_sim_step(&s);
                CHECK(!s.error);
                uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
                if (!prev && cur) rises++;
                prev = cur;
            }
            CHECK(rises == 0u && !irq0[1] && !irq0[0]);
            CHECK(s.pc == TAIL_OFFSET + strobe_tail_CUT_OFFSET);
        }
    }
    return true;
}

typedef struct { uint64_t fall_cyc; } tail_fall_ctx_t;
static uint32_t tail_fall_pins_cb(uint64_t cycle, void *ctx) {
    const tail_fall_ctx_t *fc = (const tail_fall_ctx_t *)ctx;
    return (cycle < fc->fall_cyc) ? (1u << PIN_CAM_TRIGGER) : 0u;
}

// V152-F1: Exhaustive cycle-by-cycle sweep of GPIO10 falling at EVERY SINGLE
// system clock 450..1050 (pulse 0 rise at clk 900 with D=0) AND 90,450..91,050
// (pulse 1 rise at clk 90,900) with ZERO CPU ISR -> ZERO rising edges strictly
// after GPIO10 falls at ANY clock!
static bool v152_f1_strobe_tail_zero_gap_clock_sweep(void) {
    const unsigned tail_len = (unsigned)count_of(strobe_tail_program_instructions);
    const unsigned TAIL_OFFSET = GATE_OFFSET - tail_len;

    strobe_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.count = 2u;
    prof.width_us[0] = 20u; prof.gap_us[0] = 580u; prof.t_rise_us[0] = 0u;
    prof.width_us[1] = 20u; prof.gap_us[1] = 0u;   prof.t_rise_us[1] = 600u;

    uint32_t words[8];
    words[0] = 0u;
    CHECK(strobe_encode_profile_tail(&prof, &words[1], count_of(words) - 1u) == 5u);
    const size_t total_w = 6u;

    // 1. Pulse 0: sweep ALL 601 fall clocks 450..1050 inclusive (rise at 900)!
    for (uint64_t fall_cyc = 450u; fall_cyc <= 1050u; fall_cyc++) {
        bool irq0[8] = { false };
        tail_fall_ctx_t fctx = { fall_cyc };
        pio_sim_t s;
        init_tail_sim(&s, irq0, TAIL_OFFSET, tail_fall_pins_cb, &fctx);
        size_t next_w = 0u;
        while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
        s.enabled = true;

        uint32_t rises = 0u, rises_after_fall = 0u, prev = 0u;
        for (uint64_t cyc = 0u; cyc < 18u * 150u; cyc++) {
            while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
            pio_sim_step(&s);
            CHECK(!s.error);
            uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev && cur) {
                rises++;
                if (cyc >= fall_cyc) rises_after_fall++;
            }
            prev = cur;
        }
        CHECK(rises_after_fall == 0u);
        if (fall_cyc <= 900u) {
            CHECK(rises == 0u && !irq0[1] && !irq0[0]);
        } else {
            CHECK(rises == 1u && !irq0[0]);
        }
        CHECK(s.pc == TAIL_OFFSET + strobe_tail_CUT_OFFSET);
    }

    // 2. Pulse 1: exhaustive unit-stride sweep across ALL 601 fall clocks
    //    90,450..91,050 inclusive in the PIO model (rise at 90,900)!
    for (uint64_t fall_cyc = 90450u; fall_cyc <= 91050u; fall_cyc++) {
        bool irq0[8] = { false };
        tail_fall_ctx_t fctx = { fall_cyc };
        pio_sim_t s;
        init_tail_sim(&s, irq0, TAIL_OFFSET, tail_fall_pins_cb, &fctx);
        size_t next_w = 0u;
        while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
        s.enabled = true;

        uint32_t rises = 0u, rises_after_fall = 0u, prev = 0u;
        for (uint64_t cyc = 0u; cyc < 625u * 150u; cyc++) {
            while (next_w < total_w && s.tx.count < 4u) CHECK(pio_sim_tx_push(&s, words[next_w++]));
            pio_sim_step(&s);
            CHECK(!s.error);
            uint32_t cur = (s.out_level >> PIN_STROBE_PULSE) & 1u;
            if (!prev && cur) {
                rises++;
                if (cyc >= fall_cyc) rises_after_fall++;
            }
            prev = cur;
        }
        CHECK(rises_after_fall == 0u);
        if (fall_cyc <= 90900u) {
            CHECK(rises == 1u && !irq0[0]);
        } else {
            CHECK(rises == 2u && !irq0[0]);
        }
        CHECK(s.pc == TAIL_OFFSET + strobe_tail_CUT_OFFSET);
    }
    return true;
}

// 1.80: Cycle-accurate multi-frame PIO1 verification for 2-frame PIV, 3-frame PIV+BG,
// and 12-frame 87 fps movie against the real assembled 32-word cam_handshake.pio.
static bool v180_multiframe_2_3_12_segments(void) {
    const struct { uint8_t fc; uint32_t h0, g, hr; } cases[] = {
        {  2u, 20u, 10u,  50u },  // 2-frame PIV straddle (fast cycle count)
        {  3u, 50u, 15u,  80u },  // 3-frame PIV + BG
        { 12u, 50u, 10u, 100u },  // 12-frame movie + BG (exercises continuous TX FIFO top-up)
    };
    for (size_t ci = 0u; ci < count_of(cases); ci++) {
        const cam_req_t req = { 20u, 200u, 100u };
        const cam_multi_t m = { cases[ci].fc, cases[ci].h0, cases[ci].g, cases[ci].hr };
        cam_plan_t p;
        CHECK(cam_plan_make_multi(&req, &m, SYS_HZ, &p) == CAM_PLAN_OK);
        CHECK(p.frame_count == cases[ci].fc);

        rig_t r;
        rig_init(&r, (cam_model_t){ 150u, 150u, 0u, 0u });
        const uint64_t total_cyc = (uint64_t)cam_release_after_fire_cycles(&p, cam_fire_early_cycles(&p));
        rig_run(&r, &p, total_cyc + 20000u);

        CHECK(!r.cam.error);
        CHECK(r.nwords == 2u && r.words[1] == CAM_WORD_END);
        CHECK(r.cam.irq_set_count[8u + 4u] == 1u); // FIRE exactly once
        cam_decoded_t d = cam_decode(r.words[0], &p);
        CHECK(d.outcome == CAM_OUT_EARLY && fire_cycle(&r) == (int64_t)d.fire_cycles);
        CHECK(r.n_trig_rise == cases[ci].fc);
        CHECK(r.n_trig_fall == cases[ci].fc);

        // Verify EVERY rising & falling edge of GPIO10 to the exact clock cycle!
        int64_t expect_fall = (int64_t)d.fire_cycles
                            + (int64_t)CAM_PIO_LOOP_CYCLES * (int64_t)p.h
                            + (int64_t)CAM_PIO_HOLD_RELEASE_CYCLES;
        CHECK((int64_t)r.trig_falls[0] - 1 - set_cycle(&r) == expect_fall);
        const int64_t gap_cyc  = (int64_t)CAM_PIO_LOOP_CYCLES * (int64_t)p.g
                               + (int64_t)CAM_PIO_SEG_OVERHEAD_CYCLES;
        const int64_t hold_cyc = (int64_t)CAM_PIO_LOOP_CYCLES * (int64_t)p.h_rest
                               + (int64_t)CAM_PIO_SEG_OVERHEAD_CYCLES;
        for (uint8_t f = 1u; f < cases[ci].fc; f++) {
            int64_t expect_rise = expect_fall + gap_cyc;
            CHECK((int64_t)r.trig_rises[f] - 1 - set_cycle(&r) == expect_rise);
            expect_fall = expect_rise + hold_cyc;
            CHECK((int64_t)r.trig_falls[f] - 1 - set_cycle(&r) == expect_fall);
        }
        CHECK(release_cycle(&r) == (int64_t)cam_release_after_fire_cycles(&p, d.fire_cycles));
        CHECK(((r.cam.out_level >> PIN_CAM_TRIGGER) & 1u) == 0u);
        CHECK(r.cam.pc == CAM_OFFSET + 29u); // parked at halt
    }
    return true;
}

// Frame metadata is relative to FIRE, but profile rises are relative to the
// first GPIO25 edge. Check actual simulated pin edges, not just the two plans.
static bool v180_piv_frame_clearance(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_multiframe_cfg_default(&cfg);
    strobe_profile_t prof;
    strobe_frame_plan_t fp;
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    const cam_req_t req = { 80u, 4000u, 0u };
    const cam_multi_t m = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
    cam_plan_t plan;
    CHECK(cam_plan_make_multi(&req, &m, SYS_HZ, &plan) == CAM_PLAN_OK);
    const uint32_t ticks = SYS_HZ / 1000000u;
    for (uint32_t phase = 0u; phase < ticks; phase += 37u) {
        rig_t r;
        rig_init(&r, (cam_model_t){ 30u, 36u, 0u, 0u });
        const strobe_burst_t seed = { 10u, 500u, 2u };
        CHECK(rig_add_strobe(&r, &seed, phase));
        r.feed_n = strobe_encode_profile(&prof, r.feed, count_of(r.feed));
        CHECK(r.feed_n > 0u);
        rig_run(&r, &plan, 26000u * ticks);
        CHECK(!r.cam.error && !r.str.error && r.str.irq[0]);
        CHECK(r.n_rise == prof.count && r.n_fall == prof.count);
        CHECK(r.n_trig_rise == 3u && r.n_trig_fall == 3u);
        for (unsigned i = 0; i < prof.count; ++i) {
            const unsigned f = fp.pulse_frame_idx[i];
            CHECK(f < 2u);
            CHECK(r.pulse_rise[i] >= r.trig_rises[f] + 80u * ticks);
            CHECK(r.pulse_fall[i] + 15u * ticks <= r.trig_falls[f]);
        }
    }
    return true;
}

// 1.80: Timeout with 4 preloaded words [D, T, seg0, seg1] MUST drop GPIO10, push
// CAM_WORD_TIMEOUT, park at halt forever (zero spurious re-trigger, zero FIRE),
// and mid-gap TX stall MUST park safely with GPIO10 == 0!
static bool v180_multiframe_timeout_and_midgap_failsafe(void) {
    // 1. Timeout with 4 preloaded TX words (multi-frame) + late camera strobes arriving
    //    after timeout: must NEVER re-raise GPIO10 or fire irq prev 4!
    {
        const cam_req_t req = { 20u, 100u, 100u };
        const cam_multi_t m = { 3u, 50u, 20u, 80u };
        cam_plan_t p;
        CHECK(cam_plan_make_multi(&req, &m, SYS_HZ, &p) == CAM_PLAN_OK);
        rig_t r;
        rig_init(&r, (cam_model_t){ NEVER, NEVER, 0u, 0u });
        rig_run(&r, &p, 50000u);
        // Run 20,000 extra cycles after timeout to prove SM stays parked at halt!
        for (int i = 0; i < 20000; i++) rig_step(&r);
        CHECK(!r.cam.error);
        CHECK(r.nwords == 1u && r.words[0] == CAM_WORD_TIMEOUT);
        CHECK(r.cam.irq_set_count[8u + 4u] == 0u);
        CHECK(r.n_trig_rise == 1u && r.n_trig_fall == 1u);
        CHECK(release_cycle(&r) == (int64_t)cam_timeout_release_cycles(&p));
        CHECK(((r.cam.out_level >> PIN_CAM_TRIGGER) & 1u) == 0u);
        CHECK(r.cam.pc == CAM_OFFSET + 29u);
    }

    // 2. Abort / CPU stall mid-gap: only [D, T, seg0=(h0<<1)|1, seg1=(g<<1)|0] loaded,
    //    CPU stops feeding after seg1 -> GPIO10 MUST stay parked LOW (0) while stalled!
    {
        const cam_req_t req = { 10u, 100u, 100u };
        const cam_multi_t m = { 4u, 20u, 10u, 50u };
        cam_plan_t p;
        CHECK(cam_plan_make_multi(&req, &m, SYS_HZ, &p) == CAM_PLAN_OK);
        rig_t r;
        rig_init(&r, (cam_model_t){ 0u, 0u, 0u, 0u });
        pio_sim_tx_push(&r.cam, p.d);
        pio_sim_tx_push(&r.cam, p.t);
        pio_sim_tx_push(&r.cam, cam_seg_word(p.h, true));
        pio_sim_tx_push(&r.cam, cam_seg_word(p.g, false));
        r.cam.enabled = true;
        // Run past D + h0 + g + extra stall time with empty TX FIFO.
        for (int i = 0; i < 30000; i++) rig_step(&r);
        CHECK(!r.cam.error);
        CHECK(r.nwords == 1u); // READY only; stalled on seg pull with GPIO10 == 0
        CHECK(r.n_trig_rise == 1u && r.n_trig_fall == 1u);
        CHECK(((r.cam.out_level >> PIN_CAM_TRIGGER) & 1u) == 0u);
        CHECK(r.cam.pc == CAM_OFFSET + 21u); // stalled safely at `seg: pull block` with pin LOW
    }
    return true;
}

// 1.86: Verify real assembled cam_handshake.pio + strobe_burst.pio execute
// Outdoor Shutter Mode (long LOW gap = 8230 us, short HIGH hold = 120 us) with
// every strobe pulse clearing [trig_rise + 25 us, trig_fall - 15 us]!
static bool v186_outdoor_shutter_pio_clearance(void) {
    strobe_multiframe_cfg_t cfg;
    strobe_multiframe_cfg_default(&cfg);
    cfg.exposure_mode = (uint8_t)STROBE_PIV_EXP_OUTDOOR;
    cfg.period_us     = 8350u;
    strobe_profile_t prof;
    strobe_frame_plan_t fp;
    CHECK(strobe_plan_multiframe_fixed(&cfg, &prof, &fp) == STROBE_PLAN_OK);
    CHECK(fp.frame_count == 4u && fp.frame_gap_us == 8230u && fp.hold_rest_us == 120u);

    const cam_req_t req = { 80u, 4000u, 0u };
    const cam_multi_t m = { fp.frame_count, fp.hold0_us, fp.frame_gap_us, fp.hold_rest_us };
    cam_plan_t plan;
    CHECK(cam_plan_make_multi(&req, &m, SYS_HZ, &plan) == CAM_PLAN_OK);

    const uint32_t ticks = SYS_HZ / 1000000u;
    rig_t r;
    rig_init(&r, (cam_model_t){ 35u, 36u, 0u, 0u }); // ~240 ns measured Mira220 t_cam!
    const strobe_burst_t seed = { 10u, 500u, 2u };
    CHECK(rig_add_strobe(&r, &seed, 0u));
    r.feed_n = strobe_encode_profile(&prof, r.feed, count_of(r.feed));
    CHECK(r.feed_n > 0u);
    rig_run(&r, &plan, 27000u * ticks);

    CHECK(!r.cam.error && !r.str.error && r.str.irq[0]);
    CHECK(r.n_rise == prof.count && r.n_fall == prof.count);
    CHECK(r.n_trig_rise == 4u && r.n_trig_fall == 4u);
    for (unsigned i = 0u; i < prof.count; ++i) {
        const unsigned f = fp.pulse_frame_idx[i];
        CHECK(f < 3u);
        const uint32_t min_open = (f == 0u) ? 80u : (uint32_t)STROBE_PIV_OUTDOOR_OPEN_PAD_US;
        CHECK(r.pulse_rise[i] >= r.trig_rises[f] + min_open * ticks);
        CHECK(r.pulse_fall[i] + 15u * ticks <= r.trig_falls[f]);
    }
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(encodings), TEST(loopback), TEST(delayed_early), TEST(delayed_late),
        TEST(boundary_sweep), TEST(staggered), TEST(never_both), TEST(timeout_one_strobe),
        TEST(exact_small_counts), TEST(first_delay_zero), TEST(back_to_back),
        TEST(gate_then_burst), TEST(gate_holds_on_timeout),
        TEST(nonoverlap_handover), TEST(coherent_property),
        TEST(profile_variable_width_pio), TEST(two_stage_fast_start_pio),
        TEST(two_stage_fixed_d8_all_strict_lut_pio),
        TEST(two_stage_late_span_limit_and_abort_pio),
        TEST(two_stage_one_pulse_span_pio),
        TEST(detect_pio_waveform_thresholds),
        TEST(detect_pio_service_gap_and_notches),
        TEST(detect_pio_notches_during_poll),
        TEST(wp5_hold_150ms_d3_span),
        TEST(v149_f7_pio_irq1_sticky_emission),
        TEST(v151_f3_strobe_tail_hw_cam_trigger_veto),
        TEST(v152_f1_strobe_tail_zero_gap_clock_sweep),
        TEST(v180_multiframe_2_3_12_segments),
        TEST(v180_piv_frame_clearance),
        TEST(v180_multiframe_timeout_and_midgap_failsafe),
        TEST(v186_outdoor_shutter_pio_clearance),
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
