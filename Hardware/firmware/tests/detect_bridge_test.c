// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Host tests for the VERBATIM detect_arm(), detect_arm_shot(),
// detect_shot_mode_active(), detect_shot_step(), and detect_service() copied
// out of src/detect.c by extract_functions.py. Verifies WP3's mandatory
// PC/FIFO/RXSTALL observation contract (INDEPENDENT_REVIEW_v1.29.md):
//   1. While shot mode owns PIO2 SM0, detect_service() calls adc_ring_poll_wrap()
//      but NEVER drains PIO2 SM0's RX FIFO, and detect_arm(true) is refused.
//   2. Inside detect_shot_step(), the IRQ-masked bracket strictly executes
//      L (lock) -> P (pio_sm_get_pc) -> E (rx_empty) -> T (time_us_64) -> U (unlock)
//      with rxstall checked inside the bracket before unlock.
//   3. A FIFO word or RXSTALL arriving between initial drain and the masked
//      bracket causes detect_shot_step() to loop back and drain/report overflow
//      rather than calling detect_shot_poll() with an undrained FIFO.

#include "detect.h"
#include "detect_shot.h"
#include "adc_engine.h"
#include "service.h"
#include "board.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *test_name;
#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #c); \
    return false; } } while (0)

typedef unsigned int uint;
typedef struct { uint32_t fdebug; } mock_pio_t;
#define PIO_FDEBUG_RXSTALL_LSB 0u
#define PIO_SM_DETECT          0u
static mock_pio_t s_pio2;
#define PIO_BLK_HIGH (&s_pio2)

// Minimal static state matching src/detect.c.
static uint          s_pio_offset = 24u;
static bool          s_armed;
static bool          s_shot_mode;
static uint64_t      s_shot_last_empty_us;
static uint32_t      s_events, s_fragments, s_dropped;
static uint32_t      s_coalesce_us = DETECT_COALESCE_US;
static bool          s_frag_open;
static uint64_t      s_frag_last_end_us;
static detect_pass_t s_building;
static bool          s_have_last;
static uint16_t      s_thr_level;
static hpf_mode_t    s_hpf = HPF_TRACK;
static detect_wave_t s_wave[DETECT_WAVE_N];
static size_t        s_wave_head, s_wave_n;
static bool          m_gpio33_level;
static bool          m_gpio33_written_high_unpowered;
static unsigned      m_yield_calls;
static unsigned      m_drop_rails_on_yield;
static bool          m_abort_pending;

// Controllable PIO2 SM0 + clock + observation-order recorder.
static bool     m_rails = true;
static bool     m_shot_adc_owned = false;
static bool     m_sm_enabled;
static bool     m_rxstall;
static uint32_t m_sm_pc = 25u;
static uint32_t m_rx[8];
static unsigned m_rx_head, m_rx_n;
static uint64_t m_now_us = 1000u;
static uint64_t m_delay_on_rx_empty_us;
static unsigned m_wrap_polls;
static unsigned m_close_passes;
static bool     m_inject_word_on_pc_read;
static uint32_t m_inject_word_val;
static bool     m_inject_rxstall_on_pc_read;
static unsigned m_refill_remaining;
static uint32_t m_refill_word_val;
static unsigned m_rx_reads;
static char     m_obs[64];
static unsigned m_obs_n;
static bool     m_rec_obs;

static void rec(char c) {
    if (m_rec_obs && m_obs_n + 1u < sizeof m_obs) {
        m_obs[m_obs_n++] = c;
        m_obs[m_obs_n] = '\0';
    }
}

static void push_rx(uint32_t w) {
    m_rx[(m_rx_head + m_rx_n) % 8u] = w;
    m_rx_n++;
}

static void reset_fixture(void) {
    memset(&s_pio2, 0, sizeof s_pio2);
    s_pio_offset = 24u;
    s_armed = s_shot_mode = false;
    s_shot_last_empty_us = 0u;
    s_events = s_fragments = s_dropped = 0u;
    s_frag_open = s_have_last = false;
    s_frag_last_end_us = 0u;
    memset(&s_building, 0, sizeof s_building);
    m_rails = true;
    m_shot_adc_owned = false;
    m_sm_enabled = false;
    m_rxstall = false;
    m_sm_pc = 25u; // offset 24 + 1 (`wait 1 pin 0`)
    m_rx_head = m_rx_n = 0u;
    m_now_us = 1000u;
    m_delay_on_rx_empty_us = 0u;
    m_wrap_polls = m_close_passes = 0u;
    m_inject_word_on_pc_read = false;
    m_inject_word_val = 0u;
    m_inject_rxstall_on_pc_read = false;
    m_refill_remaining = 0u;
    m_refill_word_val = 0u;
    m_rx_reads = 0u;
    m_obs_n = 0u;
    m_obs[0] = '\0';
    m_rec_obs = false;
    s_hpf = HPF_TRACK;
    s_wave_head = s_wave_n = 0u;
    memset(s_wave, 0, sizeof s_wave);
    m_gpio33_level = false;
    m_gpio33_written_high_unpowered = false;
    m_yield_calls = 0u;
    m_drop_rails_on_yield = 0u;
    m_abort_pending = false;
}

static bool power_rails_ready(void) { return m_rails; }
bool adc_engine_shot_owned(void) { return m_shot_adc_owned; }
void adc_ring_poll_wrap(void) { m_wrap_polls++; }
static void close_pass(void) { m_close_passes++; s_frag_open = false; }
static void gpio_put(uint pin, bool val) {
    if (pin == PIN_HPF_TOGGLE) {
        if (val && !m_rails) m_gpio33_written_high_unpowered = true;
        m_gpio33_level = val;
    }
}
bool adc_ring_avg(unsigned ch, unsigned n, uint16_t *out) {
    (void)ch; (void)n;
    if (out) *out = m_gpio33_level ? 1000u : 100u;
    return true;
}
bool pitrac_abort_pending(void) { return m_abort_pending; }
yield_t pitrac_yield_ms(uint32_t ms) {
    m_yield_calls++;
    m_now_us += (uint64_t)ms * 1000u;
    if (m_drop_rails_on_yield && m_yield_calls == m_drop_rails_on_yield) {
        m_rails = false;
        // Model power_fsm PS_FORCE_OFF calling detect_hpf_safe_off()
        m_gpio33_level = false;
        s_hpf = HPF_TRACK;
    }
    return m_abort_pending ? YIELD_ABORT_KEY : YIELD_OK;
}
static uint64_t time_us_64(void) { rec('T'); return m_now_us; }
static uint64_t get_absolute_time(void) { return m_now_us; }
static uint32_t to_ms_since_boot(uint64_t t) { return (uint32_t)(t / 1000u); }
static bool m_in_irq_lock;
static uint32_t save_and_disable_interrupts(void) { rec('L'); m_in_irq_lock = true; return 0u; }
static void restore_interrupts(uint32_t s) { (void)s; m_in_irq_lock = false; rec('U'); }

static void pio_sm_set_enabled(mock_pio_t *p, uint sm, bool en) {
    (void)p; (void)sm;
    m_sm_enabled = en;
    rec(en ? 'S' : 'X');
}
static void pio_sm_clear_fifos(mock_pio_t *p, uint sm) { (void)p; (void)sm; m_rx_head = m_rx_n = 0u; }
static void pio_sm_restart(mock_pio_t *p, uint sm) { (void)p; (void)sm; }
static uint pio_encode_jmp(uint addr) { return addr; }
static void pio_sm_exec(mock_pio_t *p, uint sm, uint addr) { (void)p; (void)sm; m_sm_pc = addr; }
static bool pio_sm_is_rx_fifo_empty(mock_pio_t *p, uint sm) {
    (void)p; (void)sm;
    rec('E');
    if (m_in_irq_lock && m_delay_on_rx_empty_us) {
        m_now_us += m_delay_on_rx_empty_us;
        m_delay_on_rx_empty_us = 0u;
    }
    return m_rx_n == 0u;
}
static uint32_t pio_sm_get(mock_pio_t *p, uint sm) {
    (void)p; (void)sm;
    uint32_t v = m_rx[m_rx_head];
    m_rx_head = (m_rx_head + 1u) % 8u;
    m_rx_n--;
    m_rx_reads++;
    if (m_refill_remaining > 0u && m_rx_n == 0u) {
        m_refill_remaining--;
        m_now_us += 1u;
        push_rx(m_refill_word_val);
    }
    return v;
}
static bool detect_rxstall_peek(void) {
    rec('R');
    return m_rxstall || ((s_pio2.fdebug & (1u << (PIO_FDEBUG_RXSTALL_LSB + PIO_SM_DETECT))) != 0u);
}
static void detect_rxstall_clear(void) {
    m_rxstall = false;
    s_pio2.fdebug &= ~(1u << (PIO_FDEBUG_RXSTALL_LSB + PIO_SM_DETECT));
}

static uint32_t pio_sm_get_pc(mock_pio_t *p, uint sm) {
    (void)p; (void)sm;
    rec('P');
    if (m_inject_word_on_pc_read) {
        m_inject_word_on_pc_read = false;
        push_rx(m_inject_word_val);
    }
    if (m_inject_rxstall_on_pc_read) {
        m_inject_rxstall_on_pc_read = false;
        m_rxstall = true;
    }
    return m_sm_pc;
}

// Verbatim extracted functions from src/detect.c!
#include "detect_bridge_extract.c"

// 1. Shot mode exclusively owns PIO2 SM0: detect_service() still polls wrap
//    tracker but steals ZERO FIFO words, and detect_arm(true) is refused.
static bool shot_mode_excludes_detect_service(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    CHECK(detect_arm_shot(true, &fsm));
    CHECK(detect_shot_mode_active() && m_sm_enabled);
    CHECK(!detect_arm(true)); // bench arm refused while shot mode owns PIO2 SM0!

    push_rx(200u);
    detect_service();
    CHECK(m_wrap_polls == 1u);
    CHECK(m_rx_n == 1u && s_fragments == 0u); // word NOT stolen by detect_service()!

    detect_shot_event_t ev;
    m_sm_pc = 25u; // offset 24 + 1 (wait 1 pin 0)
    m_now_us = 1200u;
    CHECK(!detect_shot_step(&fsm, &ev)); // drains word 200 and arms quiet
    CHECK(m_rx_n == 0u && fsm.state == DSHOT_QUIET_WAIT && fsm.quiet_armed);

    m_now_us = 1252u; // +52 us continuous PIO idle -> emits!
    CHECK(detect_shot_step(&fsm, &ev));
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 200u && ev.fragments == 1u);

    CHECK(detect_arm_shot(false, &fsm));
    CHECK(!detect_shot_mode_active() && !m_sm_enabled);
    return true;
}

// 2. Exact V129 + V130-F5 observation order inside detect_shot_step():
//    PC read FIRST, t_before_empty BEFORE rx_empty, then rxstall, then now_us
//    inside the IRQ-masked bracket (E R L P T E R T U).
static bool exact_pc_fifo_rxstall_order(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    CHECK(detect_arm_shot(true, &fsm));

    detect_shot_event_t ev;
    m_sm_pc = 25u;
    m_obs_n = 0u; m_obs[0] = '\0'; m_rec_obs = true;
    CHECK(!detect_shot_step(&fsm, &ev));
    m_rec_obs = false;
    // E (drain check) -> R (rxstall check) -> L T(before_pc) P T(before_empty) E R T(after_check) U!
    CHECK(strcmp(m_obs, "ERLTPTERTU") == 0);
    return true;
}

// 3. A word or RXSTALL arriving right as PC is read forces a retry loop back to
//    drain / note_overflow instead of calling detect_shot_poll() prematurely!
static bool mid_bracket_word_and_rxstall_retry(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    CHECK(detect_arm_shot(true, &fsm));

    // Seed candidate 1 (200 us) at t=1000 and arm quiet at t=1000.
    push_rx(200u);
    m_sm_pc = 25u;
    m_now_us = 1000u;
    detect_shot_event_t ev;
    CHECK(!detect_shot_step(&fsm, &ev) && fsm.state == DSHOT_QUIET_WAIT && fsm.quiet_armed);

    // At t=1052 (+52 us!), inject a feasible chatter word (30 us) right during
    // pio_sm_get_pc()! Without the retry loop, detect_shot_poll() would emit
    // candidate 1 prematurely instead of merging word 2!
    m_now_us = 1052u;
    m_inject_word_on_pc_read = true;
    m_inject_word_val = 30u;
    CHECK(!detect_shot_step(&fsm, &ev)); // loops back, drains 30, merges/re-arms -> NOT emitted!
    CHECK(fsm.seq == 0u && fsm.state == DSHOT_QUIET_WAIT && fsm.fragments == 2u);
    CHECK(fsm.cmp_transit_us == 230u);

    // Now inject RXSTALL right during pio_sm_get_pc() at t=1104 (+52 us)!
    // Must retry, observe RXSTALL, enter DSHOT_AMBIGUOUS, and emit ZERO shots!
    m_now_us = 1104u;
    m_inject_rxstall_on_pc_read = true;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(fsm.seq == 0u && fsm.state == DSHOT_AMBIGUOUS && s_dropped == 1u);
    CHECK(!m_rxstall);
    return true;
}

// 4. V130-F4: Owner-aware disarm in both directions AND observational detect_dropped()
//    during shot mode (must NOT clear W1C RXSTALL!).
static bool v130_f4_owner_aware_disarm_and_observational_status(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);

    // (a) Bench detect_arm(false) while shot-owned MUST refuse and preserve shot SM!
    CHECK(detect_arm_shot(true, &fsm));
    CHECK(!detect_arm(false));
    CHECK(detect_shot_mode_active() && s_armed && m_sm_enabled);

    // (b) Calling detect_dropped() while RXSTALL is latched in shot mode MUST
    //     report >= 1 WITHOUT clearing W1C RXSTALL, so detect_shot_step() sees it!
    s_pio2.fdebug |= (1u << (PIO_FDEBUG_RXSTALL_LSB + PIO_SM_DETECT));
    CHECK(detect_dropped() == 1u);
    CHECK((s_pio2.fdebug & (1u << (PIO_FDEBUG_RXSTALL_LSB + PIO_SM_DETECT))) != 0u);
    detect_shot_event_t ev;
    m_sm_pc = 25u;
    m_now_us = 1200u;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(fsm.state == DSHOT_AMBIGUOUS && s_dropped == 1u);
    CHECK((s_pio2.fdebug & (1u << (PIO_FDEBUG_RXSTALL_LSB + PIO_SM_DETECT))) == 0u);

    CHECK(detect_arm_shot(false, &fsm));
    CHECK(!detect_shot_mode_active() && !s_armed && !m_sm_enabled);

    // (c) detect_arm_shot(false, &fsm) while bench-owned MUST preserve bench SM!
    CHECK(detect_arm(true) && s_armed && m_sm_enabled && !detect_shot_mode_active());
    CHECK(detect_arm_shot(false, &fsm));
    CHECK(s_armed && m_sm_enabled && !detect_shot_mode_active());
    CHECK(detect_arm(false) && !s_armed && !m_sm_enabled);

    // (d) Option B: while shot sequencer owns ADC (without owning PIO2 SM0),
    //     bench detect_arm(true) MUST refuse; once released, it succeeds again!
    m_shot_adc_owned = true;
    CHECK(!detect_arm(true) && !s_armed && !m_sm_enabled);
    m_shot_adc_owned = false;
    CHECK(detect_arm(true) && s_armed && m_sm_enabled);
    CHECK(detect_arm(false) && !s_armed && !m_sm_enabled);
    return true;
}

// 5. V130-F5: Pre-enable timestamp ordering, pre-empty vs post-empty bracket
//    clock separation, and drain-time RXSTALL checked BEFORE publishing EMITTED!
static bool v130_f5_pre_enable_ts_bracket_split_and_drain_rxstall(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);

    // (a) detect_arm_shot(true) captures s_shot_last_empty_us BEFORE enabling SM ('T' before 'S').
    m_now_us = 5000u;
    m_obs_n = 0u; m_obs[0] = '\0'; m_rec_obs = true;
    CHECK(detect_arm_shot(true, &fsm));
    m_rec_obs = false;
    const char *pT = strchr(m_obs, 'T');
    const char *pS = strchr(m_obs, 'S');
    CHECK(pT != NULL && pS != NULL && pT < pS);
    CHECK(s_shot_last_empty_us == 5000u);

    // (b) Simulated 20 us delay inside rx_empty: t_before_empty (5100) must be saved
    //     as s_shot_last_empty_us, separate from closing poll clock now_us (5120)!
    m_now_us = 5100u;
    m_sm_pc = 25u;
    m_delay_on_rx_empty_us = 20u;
    detect_shot_event_t ev;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(s_shot_last_empty_us == 5100u && m_now_us == 5120u);

    // (c) Drain-time RXSTALL before DSHOT_FEED_EMITTED:
    //     Seed clean candidate 1 (200 us) at t=6000.
    push_rx(200u);
    m_now_us = 6000u;
    CHECK(!detect_shot_step(&fsm, &ev) && fsm.state == DSHOT_QUIET_WAIT);

    //     Now advance far enough (t=7000) that a separated word 2 (150 us) would
    //     normally emit candidate 1 during drain -- BUT RXSTALL is latched!
    //     detect_shot_step() MUST observe RXSTALL BEFORE publishing EMITTED!
    m_now_us = 7000u;
    s_shot_last_empty_us = 6950u;
    push_rx(150u);
    m_rxstall = true;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(fsm.seq == 0u && fsm.state == DSHOT_AMBIGUOUS && s_dropped == 1u && !m_rxstall);
    return true;
}

// 6. V131-F4: Closing quiet timestamp MUST NOT postdate the last idle-PC read.
//    Negative control: word fall near 997 us, first idle bracket closes at 1000 us.
//    Second poll reads idle PC at t_before_pc=1032 us, then a 20 us delay inside
//    rx_empty makes t_after_check=1052 us (e.g. a new HIGH started at 1033 us and
//    has not yet pushed a word). Only 32 us elapsed between idle-PC observations
//    (< 50+2 us) -> MUST NOT declare quiet!
//    Positive control: true long idle with t_before_pc=1052 us (even with 20 us
//    rx_empty delay -> t_after_check=1072 us) -> 52 us >= 52 us -> emits cleanly!
static bool v131_f4_closing_quiet_ts_bound(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    m_now_us = 995u;
    CHECK(detect_arm_shot(true, &fsm));

    detect_shot_event_t ev;
    push_rx(200u);
    m_sm_pc = 25u; // WAIT 1 PIN 0 (idle)
    m_now_us = 1000u;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(fsm.state == DSHOT_QUIET_WAIT && fsm.quiet_armed && fsm.t_quiet_arm_us == 1000u);

    // Negative control: t_before_pc = 1032, rx_empty delays 20 us -> t_after_check = 1052.
    m_now_us = 1032u;
    m_delay_on_rx_empty_us = 20u;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(fsm.seq == 0u && fsm.state == DSHOT_QUIET_WAIT && m_now_us == 1052u);

    // Positive control: true long idle at t_before_pc = 1052 (+52 us from 1000).
    m_now_us = 1052u;
    m_delay_on_rx_empty_us = 20u;
    CHECK(detect_shot_step(&fsm, &ev));
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 200u && ev.fragments == 1u);
    return true;
}

// 7. V134-N3: Per-service FIFO drain work budget bounds sustained refills
//    (10,000 refills with 1 word resident at a time -> exactly
//    DETECT_SHOT_MAX_WORDS_PER_STEP reads per detect_shot_step(), never 10,001),
//    preserves s_shot_last_empty_us while deferring, and never infers quiet
//    from an undrained FIFO.
static bool v134_n3_fifo_drain_budget_preserves_bounds(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    m_now_us = 2000u;
    CHECK(detect_arm_shot(true, &fsm));
    CHECK(s_shot_last_empty_us == 2000u);

    // Seed 1 resident word + 10,000 refills (each pop immediately refills 1 short word).
    push_rx(1u);
    m_refill_remaining = 10000u;
    m_refill_word_val  = 1u;
    m_sm_pc            = 25u; // idle PC -- must NOT arm quiet while FIFO is undrained!
    m_rx_reads         = 0u;

    detect_shot_event_t ev;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(m_rx_reads == DETECT_SHOT_MAX_WORDS_PER_STEP);
    CHECK(m_rx_n == 1u); // remaining work cleanly deferred
    CHECK(s_shot_last_empty_us == 2000u); // last-empty lower bound preserved!
    CHECK(!fsm.quiet_armed); // NEVER infer quiet from an undrained FIFO!

    // Advance time well past quiet_us while refills continue: still bounded,
    // still preserves s_shot_last_empty_us, still never arms quiet or emits!
    m_now_us += 200u;
    m_rx_reads = 0u;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(m_rx_reads == DETECT_SHOT_MAX_WORDS_PER_STEP);
    CHECK(s_shot_last_empty_us == 2000u);
    CHECK(!fsm.quiet_armed && fsm.seq == 0u);

    // Stop refills and let the last resident word drain cleanly:
    // now FIFO actually empties, s_shot_last_empty_us advances to current time,
    // and quiet arming proceeds normally!
    m_refill_remaining = 0u;
    m_rx_reads = 0u;
    const uint64_t t_drain = m_now_us;
    CHECK(!detect_shot_step(&fsm, &ev));
    CHECK(m_rx_reads == 1u && m_rx_n == 0u);
    CHECK(s_shot_last_empty_us == t_drain);
    CHECK(fsm.quiet_armed);
    return true;
}

// W1-4: Shutdown / rail drop during detect_hpf_test()'s pitrac_yield_ms()
// (starting from TRACK AND starting from HOLD) aborts the test, never drives
// GPIO33 high into unpowered U14, and leaves GPIO33 low!
static bool w1_4_hpf_test_shutdown_leaves_gpio33_low(void) {
    for (int start_hold = 0; start_hold < 2; start_hold++) {
        for (unsigned drop_at = 1u; drop_at <= 4u; drop_at++) {
            reset_fixture();
            m_rails = true;
            if (start_hold) {
                CHECK(detect_hpf_set(HPF_HOLD));
                CHECK(m_gpio33_level == (HPF_SEL_HOLD != 0));
            } else {
                CHECK(detect_hpf_set(HPF_TRACK));
                CHECK(m_gpio33_level == (HPF_SEL_TRACK != 0));
            }
            m_drop_rails_on_yield = drop_at;
            hpf_test_t res;
            detect_hpf_test(&res, 100u);
            CHECK(!res.conclusive);
            CHECK(!m_gpio33_level);
            CHECK(!m_gpio33_written_high_unpowered);
        }
    }
    // Calling detect_hpf_test() while unpowered is refused with zero GPIO33 high writes.
    reset_fixture();
    m_rails = false;
    hpf_test_t res;
    detect_hpf_test(&res, 100u);
    CHECK(!res.conclusive && !m_gpio33_level && !m_gpio33_written_high_unpowered);
    return true;
}

// W1-16: Monotonic pass_seq across detect_arm(true) re-arms prevents
// detect_wave_for() from returning a stale arm-1 waveform for arm-2 passes.
static bool w1_16_detect_wave_for_monotonic_seq(void) {
    reset_fixture();
    s_pass_seq = 0u;
    CHECK(detect_arm(true));
    push_rx(500u);
    detect_service();
    const uint32_t seq1 = s_building.seq;
    CHECK(seq1 == 1u);
    s_wave[s_wave_head].pass_seq = seq1;
    s_wave[s_wave_head].baseline = 111u;
    s_wave_head = (s_wave_head + 1u) % DETECT_WAVE_N;
    s_wave_n++;
    CHECK(detect_arm(false));

    // Re-arm: s_events resets to 0, but s_pass_seq continues monotonically to 2!
    CHECK(detect_arm(true));
    CHECK(s_events == 0u);
    push_rx(600u);
    detect_service();
    const uint32_t seq2 = s_building.seq;
    CHECK(seq2 == 2u && seq2 != seq1);
    s_wave[s_wave_head].pass_seq = seq2;
    s_wave[s_wave_head].baseline = 222u;
    s_wave_head = (s_wave_head + 1u) % DETECT_WAVE_N;
    s_wave_n++;

    const detect_wave_t *w1 = detect_wave_for(seq1);
    const detect_wave_t *w2 = detect_wave_for(seq2);
    CHECK(w1 != NULL && w1->baseline == 111u);
    CHECK(w2 != NULL && w2->baseline == 222u);
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(shot_mode_excludes_detect_service),
        TEST(exact_pc_fifo_rxstall_order),
        TEST(mid_bracket_word_and_rxstall_retry),
        TEST(v130_f4_owner_aware_disarm_and_observational_status),
        TEST(v130_f5_pre_enable_ts_bracket_split_and_drain_rxstall),
        TEST(v131_f4_closing_quiet_ts_bound),
        TEST(v134_n3_fifo_drain_budget_preserves_bounds),
        TEST(w1_4_hpf_test_shutdown_leaves_gpio33_low),
        TEST(w1_16_detect_wave_for_monotonic_seq),
#undef TEST
    };
    if (argc == 2) {
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            if (strcmp(argv[1], cases[i].name) != 0) continue;
            test_name = cases[i].name;
            reset_fixture();
            if (!cases[i].run()) return 1;
            printf("PASS %s\n", test_name);
            return 0;
        }
    }
    fprintf(stderr, "Expected one registered test name\n");
    return 2;
}
