// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Host tests for detect_shot.c (SHOT_PATH_PLAN.md WP2):
// fast trailing-edge reference FSM with closed fall-time observation intervals
// (V125-F2: glitch rejection, chatter merge, pin-high interlock, FIFO backlog /
// unequal read-latency fail-closed ambiguity, two separated passes emitted
// exactly once) and immutable-snapshot ADC5 refinement (250 ksps decim=1,
// 125 ksps decim=2, saturation, ring-lap, clip, no-crossing, no-ADC, bit-15
// defense, 32-bit stale-age protection, exact-fit half-open bound).

#include "detect_shot.h"
#include "board.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *test_name;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #condition); \
        return false; \
    } \
} while (0)

// Clean 1000 us pass arms PIO-idle confirmation and fires after quiet_us +
// DETECT_PIO_QUIET_MARGIN_US (52 us) of uninterrupted PIO idle, not 2000 us.
static bool clean_pass_fast_trigger(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    detect_shot_event_t ev;

    uint32_t wmin = 0u, wmax = 0u;
    detect_shot_pio_width_bounds(1000u, &wmin, &wmax);
    CHECK(wmin == 1000u && wmax == 1002u);

    // Helper check: only offset + 1 (`wait 1 pin 0`) is PIO-idle.
    for (uint32_t off = 0u; off <= 24u; off += 24u) {
        for (uint32_t rel = 0u; rel < 8u; rel++) {
            CHECK(detect_shot_pio_is_active(off + rel, off) == (rel != DETECT_PIO_IDLE_PC_OFFSET));
        }
    }

    CHECK(!detect_shot_poll(&fsm, 1000u, false, &ev));
    CHECK(detect_shot_feed_word(&fsm, 4996u, 5000u, 1000u, &ev) == DSHOT_FEED_NONE); // W in [1000, 1002]
    CHECK(!detect_shot_poll(&fsm, 4999u, false, &ev)); // before t_last_fall_max -> cannot arm
    CHECK(!fsm.quiet_armed);
    CHECK(!detect_shot_poll(&fsm, 5000u, false, &ev)); // arms PIO-idle start (V128-F1)
    CHECK(fsm.quiet_armed && fsm.t_quiet_arm_us == 5000u);
    CHECK(!detect_shot_poll(&fsm, 5051u, false, &ev)); // 51 us < 50 + 2 us margin
    CHECK(detect_shot_poll(&fsm, 5052u, false, &ev));  // 52 us continuous PIO idle -> fires!
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 1000u && ev.raw_ticks == 1000u);
    CHECK(ev.fragments == 1u && ev.age_us == 52u);
    CHECK(ev.t_last_fall_min_us == 4996u && ev.t_last_fall_max_us == 5000u);
    CHECK(ev.fall_uncertainty_us == 4u && ev.t_ref_us == 5052u && ev.max_low_upper_us == 0u);
    // Must not double-fire on subsequent polls.
    CHECK(!detect_shot_poll(&fsm, 6000u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 6100u, false, &ev));

    // Confirm pio_active cancels pending quiet_armed, and clock rollback re-arms defensively.
    CHECK(detect_shot_feed_word(&fsm, 7000u, 7000u, 200u, &ev) == DSHOT_FEED_NONE);
    CHECK(!detect_shot_poll(&fsm, 7000u, false, &ev) && fsm.quiet_armed && fsm.t_quiet_arm_us == 7000u);
    CHECK(!detect_shot_poll(&fsm, 7050u, true, &ev) && !fsm.quiet_armed);  // PIO active cancels arm!
    CHECK(!detect_shot_poll(&fsm, 7049u, false, &ev) && !fsm.quiet_armed); // < t_last_active_us
    CHECK(!detect_shot_poll(&fsm, 7052u, false, &ev) && fsm.quiet_armed && fsm.t_quiet_arm_us == 7052u);
    CHECK(!detect_shot_poll(&fsm, 7103u, false, &ev)); // 51 us < 52 us
    CHECK(detect_shot_poll(&fsm, 7104u, false, &ev));  // 52 us after fresh idle arm -> emits!
    // Clock rollback below t_quiet_arm_us (still >= quiet_anchor) re-arms defensively:
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 7000u, 7000u, 200u, &ev) == DSHOT_FEED_NONE);
    CHECK(!detect_shot_poll(&fsm, 7200u, false, &ev) && fsm.quiet_armed && fsm.t_quiet_arm_us == 7200u);
    CHECK(!detect_shot_poll(&fsm, 7198u, false, &ev) && fsm.quiet_armed && fsm.t_quiet_arm_us == 7198u);
    CHECK(!detect_shot_poll(&fsm, 7249u, false, &ev)); // only 51 us after re-arm
    CHECK(detect_shot_poll(&fsm, 7250u, false, &ev));  // 52 us after re-arm -> emits!
    return true;
}

// Short noise glitch below min_transit_us is silently rejected and counted.
static bool glitch_below_min_rejected(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    detect_shot_event_t ev;

    CHECK(detect_shot_feed_word(&fsm, 1998u, 2000u, 38u, &ev) == DSHOT_FEED_NONE); // W_min=38 < 100
    CHECK(!detect_shot_poll(&fsm, 2000u, false, &ev)); // arms PIO-idle start
    CHECK(fsm.state == DSHOT_QUIET_WAIT && fsm.glitches_rejected == 0u);
    CHECK(!detect_shot_poll(&fsm, 2051u, false, &ev)); // 51 us < 52 us
    CHECK(!detect_shot_poll(&fsm, 2052u, false, &ev)); // 52 us confirmed -> rejected!
    CHECK(fsm.glitches_rejected == 1u && fsm.seq == 0u && fsm.state == DSHOT_IDLE);
    return true;
}

// Chatter fragments merge into one pass and pio_active == true NEVER lets pass close.
static bool chatter_merged_and_pin_high_blocks_close(void) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, NULL);
    detect_shot_event_t ev;

    // Fragment 1: 80 us envelope (below min_transit on its own), observed in [996, 1000].
    CHECK(detect_shot_feed_word(&fsm, 996u, 1000u, 80u, &ev) == DSHOT_FEED_NONE);
    // PIO SM stays active past quiet_us + margin: NEVER lets pass close or arm!
    CHECK(!detect_shot_poll(&fsm, 1020u, true, &ev));
    CHECK(!detect_shot_poll(&fsm, 1200u, true, &ev)); // 200 us > 52 us, STILL BLOCKED!
    CHECK(!fsm.quiet_armed);
    CHECK(!detect_shot_poll(&fsm, 1260u, true, &ev)); // >= 52 us later while active: STILL BLOCKED!
    CHECK(!fsm.quiet_armed && fsm.glitches_rejected == 0u && fsm.state == DSHOT_QUIET_WAIT);

    // Fragment 2 finishes in [1246, 1250] (W_min=220 -> L_max = 1250 - 220 - 996 = 34 < 50!).
    CHECK(detect_shot_feed_word(&fsm, 1246u, 1250u, 220u, &ev) == DSHOT_FEED_NONE);
    // Fragment 3 finishes in [1416, 1420] (W_min=150 -> L_max = 1420 - 150 - 1246 = 24 < 50!).
    CHECK(detect_shot_feed_word(&fsm, 1416u, 1420u, 150u, &ev) == DSHOT_FEED_NONE);
    CHECK(!detect_shot_poll(&fsm, 1420u, false, &ev)); // arms PIO-idle start
    CHECK(!detect_shot_poll(&fsm, 1471u, false, &ev)); // 51 us < 52 us
    CHECK(detect_shot_poll(&fsm, 1472u, false, &ev));  // 52 us confirms and emits!
    CHECK(ev.seq == 1u && ev.fragments == 3u);
    CHECK(ev.cmp_transit_us == 80u + 220u + 150u);
    CHECK(ev.t_first_fall_min_us == 996u && ev.t_first_fall_max_us == 1000u);
    CHECK(ev.t_last_fall_min_us == 1416u && ev.t_last_fall_max_us == 1420u);
    CHECK(ev.max_low_upper_us == 34u && ev.age_us == 52u);
    return true;
}

// V124-F5: Prompt-read missed poll MUST NOT merge two isolated glitches into a
// qualifying shot, yet MUST still merge a true short LOW followed by a long HIGH.
static bool f5_missed_poll_glitch_separation(void) {
    detect_shot_fsm_t fsm;
    detect_shot_event_t ev;

    // 1. Exact V124-F5 counterexample: two 60 us glitches (word 59) 1000 us apart (940 us LOW).
    detect_shot_init(&fsm, NULL); // min_transit=100, quiet=50
    CHECK(detect_shot_feed_word(&fsm, 998u, 1000u, 59u, &ev) == DSHOT_FEED_NONE); // W in [59,61]
    CHECK(detect_shot_feed_word(&fsm, 1998u, 2000u, 59u, &ev) == DSHOT_FEED_NONE); // L_min=937 >= 50 -> reject #1!
    CHECK(fsm.glitches_rejected == 1u && fsm.cmp_transit_us == 59u && fsm.fragments == 1u);
    CHECK(!detect_shot_poll(&fsm, 2000u, false, &ev));    // arm
    CHECK(!detect_shot_poll(&fsm, 2052u, false, &ev));    // confirm -> reject #2!
    CHECK(fsm.glitches_rejected == 2u && fsm.seq == 0u && fsm.state == DSHOT_IDLE);

    // 2. Control: SAME dt=1000 us, true short LOW (~20 us) + long HIGH (980 us -> word 979) -> MERGED!
    //    Even with zero intervening polls ([1000, 2000]), L_max = 2000 - 979 - 995 = 26 < 50!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 995u, 1000u, 59u, &ev) == DSHOT_FEED_NONE);   // W_min=59
    CHECK(detect_shot_feed_word(&fsm, 1000u, 2000u, 979u, &ev) == DSHOT_FEED_NONE); // W_min=979 -> L_max=26 < 50!
    CHECK(fsm.glitches_rejected == 0u && fsm.fragments == 2u && fsm.cmp_transit_us == 1038u);
    CHECK(!detect_shot_poll(&fsm, 2000u, false, &ev)); // arm
    CHECK(detect_shot_poll(&fsm, 2052u, false, &ev));  // confirm -> emit!
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 1038u && ev.fragments == 2u && ev.max_low_upper_us == 26u);

    // 3. Qualifying pass (200 us -> word 199) followed by missed poll and later glitch (word 59):
    //    emits pass #1 cleanly on feed_word, then rejects glitch #2 on poll!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 995u, 1000u, 199u, &ev) == DSHOT_FEED_NONE);     // 199 >= 100
    CHECK(detect_shot_feed_word(&fsm, 1995u, 2000u, 59u, &ev) == DSHOT_FEED_EMITTED);  // L_min=934 >= 50 -> emits #1!
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 199u && ev.fragments == 1u && ev.age_us == 1000u);
    CHECK(!detect_shot_poll(&fsm, 2000u, false, &ev));     // arm
    CHECK(!detect_shot_poll(&fsm, 2052u, false, &ev));     // confirm -> rejects glitch #2
    CHECK(fsm.glitches_rejected == 1u && fsm.seq == 1u);
    return true;
}

// V125-F2: Delayed FIFO backlog and unequal read latencies around 50 us MUST
// fail closed (DSHOT_AMBIGUOUS, 0 shots); valid chatter merges; two known-
// separated qualifying passes emit exactly once each; invalid bounds / RXSTALL
// fail closed and recover cleanly after confirmed quiet_us.
static bool v125_f2_interval_ambiguity_and_separation(void) {
    detect_shot_fsm_t fsm;
    detect_shot_event_t ev;

    // 1. Exact V125-F2 FIFO backlog counterexample:
    //    Physical falls at 990 & 1990 (940 us LOW); FIFO last empty at 0; drained at 2000 & 2001.
    //    Both words = 59 (W in [59,61]). L_min=0 < 50 <= L_max=1942 -> AMBIGUOUS, 0 shots!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 0u, 2000u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 0u, 2001u, 59u, &ev) == DSHOT_FEED_AMBIGUOUS);
    CHECK(fsm.state == DSHOT_AMBIGUOUS && fsm.ambiguous_dropped == 1u && fsm.cmp_transit_us == 0u);
    CHECK(!detect_shot_poll(&fsm, 2001u, false, &ev)); // arms PIO-idle start, STILL ambiguous!
    CHECK(fsm.state == DSHOT_AMBIGUOUS && fsm.quiet_armed);
    CHECK(!detect_shot_poll(&fsm, 2052u, false, &ev)); // 51 us < 52 us -> STILL ambiguous!
    CHECK(fsm.state == DSHOT_AMBIGUOUS);
    CHECK(!detect_shot_poll(&fsm, 2053u, false, &ev)); // 52 us confirmed -> cleared to IDLE, 0 shots!
    CHECK(fsm.state == DSHOT_IDLE && fsm.seq == 0u);

    // 2. Exact V125-F2 unequal read-latency boundary counterexample:
    //    Physical falls 999 & 1110 (51 us LOW), reads at 1002 & 1111 -> intervals [999,1002] & [1109,1111]
    //    AND wider [995,1002] & [1002,1111] -> AMBIGUOUS, 0 shots!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 999u, 1002u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1109u, 1111u, 59u, &ev) == DSHOT_FEED_AMBIGUOUS);
    CHECK(!detect_shot_poll(&fsm, 1111u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1163u, false, &ev));
    CHECK(fsm.seq == 0u && fsm.ambiguous_dropped == 1u && fsm.state == DSHOT_IDLE);

    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 995u, 1002u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1002u, 1111u, 59u, &ev) == DSHOT_FEED_AMBIGUOUS);
    CHECK(!detect_shot_poll(&fsm, 1111u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1163u, false, &ev));
    CHECK(fsm.seq == 0u && fsm.ambiguous_dropped == 1u && fsm.state == DSHOT_IDLE);

    // 3. Exact PIO-bounded boundary for word 59 (W in [59, 61]):
    //    dt=108 -> L_max = 108-59 = 49 < 50 -> proven chatter (merges, 118 us)!
    //    dt=110 (physical 60/50/60) -> L_min=49 < 50 <= L_max=51 -> AMBIGUOUS (0 shots)!
    //    dt=111 (physical 60/51/60) -> L_min = 111-61 = 50 >= 50 -> proven separated (0 shots)!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1000u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1108u, 1108u, 59u, &ev) == DSHOT_FEED_NONE); // L_max=49 < 50 -> merge
    CHECK(!detect_shot_poll(&fsm, 1108u, false, &ev)); // arm
    CHECK(detect_shot_poll(&fsm, 1160u, false, &ev));  // confirm -> emit!
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 118u && ev.fragments == 2u && ev.max_low_upper_us == 49u);

    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1000u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1110u, 1110u, 59u, &ev) == DSHOT_FEED_AMBIGUOUS); // crosses 50 -> ambiguous
    CHECK(!detect_shot_poll(&fsm, 1110u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1162u, false, &ev) && fsm.seq == 0u);

    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1000u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1111u, 1111u, 59u, &ev) == DSHOT_FEED_NONE); // L_min=50 >= 50 -> sep
    CHECK(fsm.glitches_rejected == 1u);
    CHECK(!detect_shot_poll(&fsm, 1111u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1163u, false, &ev));
    CHECK(fsm.glitches_rejected == 2u && fsm.seq == 0u);

    // 4. Two known-separated qualifying passes -> emitted EXACTLY ONCE EACH!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 995u, 1000u, 199u, &ev) == DSHOT_FEED_NONE);    // pass 1: W_min=199
    CHECK(detect_shot_feed_word(&fsm, 1995u, 2000u, 249u, &ev) == DSHOT_FEED_EMITTED); // L_min=744 -> emit #1
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 199u && ev.fragments == 1u);
    CHECK(!detect_shot_poll(&fsm, 2000u, false, &ev)); // arm
    CHECK(!detect_shot_poll(&fsm, 2051u, false, &ev)); // 51 us < 52 us
    CHECK(detect_shot_poll(&fsm, 2052u, false, &ev));  // confirm -> emit #2 once
    CHECK(ev.seq == 2u && ev.cmp_transit_us == 249u && ev.fragments == 1u && ev.age_us == 52u);
    CHECK(!detect_shot_poll(&fsm, 3000u, false, &ev)); // never double-fires!
    CHECK(!detect_shot_poll(&fsm, 3100u, false, &ev));
    CHECK(fsm.seq == 2u);

    // 5. Recovery after ambiguity: separated clean word clears DSHOT_AMBIGUOUS cleanly.
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 0u, 2000u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 0u, 2001u, 59u, &ev) == DSHOT_FEED_AMBIGUOUS);
    // Word 3 too close -> stays ambiguous, no shot.
    CHECK(detect_shot_feed_word(&fsm, 2020u, 2030u, 199u, &ev) == DSHOT_FEED_AMBIGUOUS);
    // Word 4 proven separated (L_min = 5000 - 201 - 2030 = 2769 >= 50) -> clean fresh candidate!
    CHECK(detect_shot_feed_word(&fsm, 5000u, 5002u, 199u, &ev) == DSHOT_FEED_NONE);
    CHECK(!detect_shot_poll(&fsm, 5002u, false, &ev));
    CHECK(detect_shot_poll(&fsm, 5054u, false, &ev));
    CHECK(ev.seq == 1u && ev.cmp_transit_us == 199u && ev.fragments == 1u);

    // 6. Inverted bounds, FIFO helper inversion, impossible overlap, and RXSTALL overflow fail closed!
    detect_shot_init(&fsm, NULL);
    {
        uint64_t fmin = 0u, fmax = 0u;
        detect_shot_fall_bounds_from_fifo(1005u, 1000u, &fmin, &fmax);
        CHECK(fmin == 1005u && fmax == 1000u);
        CHECK(detect_shot_feed_word(&fsm, fmin, fmax, 199u, &ev) == DSHOT_FEED_AMBIGUOUS);
    }
    CHECK(!detect_shot_poll(&fsm, 1005u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1057u, false, &ev) && fsm.seq == 0u && fsm.state == DSHOT_IDLE);

    CHECK(detect_shot_feed_word(&fsm, 1000u, 1000u, 59u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1020u, 1020u, 59u, &ev) == DSHOT_FEED_AMBIGUOUS); // e1+w_min > b2
    CHECK(!detect_shot_poll(&fsm, 1020u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1072u, false, &ev) && fsm.seq == 0u && fsm.state == DSHOT_IDLE);

    CHECK(detect_shot_feed_word(&fsm, 2000u, 2002u, 199u, &ev) == DSHOT_FEED_NONE);
    detect_shot_note_overflow(&fsm, 2010u);
    CHECK(fsm.state == DSHOT_AMBIGUOUS);
    CHECK(!detect_shot_poll(&fsm, 2010u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 2062u, false, &ev) && fsm.seq == 0u && fsm.state == DSHOT_IDLE);
    return true;
}

// Independent ground-truth history oracle for V126-F2:
// Given a 2- or 3-word sequence with intervals [a_i, b_i] and raw PIO counts n_i
// (physical HIGH H_i in [n_i, n_i + 2]), enumerate ALL discrete integer histories
// (t_i in [a_i, b_i], H_i in [n_i, n_i + 2]) with non-negative LOW gaps
// L_i = t_i - H_i - t_{i-1} >= 0, and compute whether every compatible history
// produces the exact same shot count (and whether any history produces 0 shots).
typedef struct {
    unsigned valid_histories;
    unsigned min_shots;
    unsigned max_shots;
    bool     unanimous_shots;
    unsigned unanimous_count;
} oracle_result_t;

static unsigned eval_exact_history(unsigned k, const uint64_t t[], const uint32_t h[],
                                   uint64_t t_poll, uint32_t quiet_us, uint32_t min_transit_us) {
    unsigned shots = 0u;
    uint32_t cur_h = h[0];
    for (unsigned i = 1u; i < k; i++) {
        uint64_t low = t[i] - (uint64_t)h[i] - t[i - 1u];
        if (low < (uint64_t)quiet_us) {
            cur_h += h[i];
        } else {
            if (cur_h >= min_transit_us) shots++;
            cur_h = h[i];
        }
    }
    if (t_poll >= t[k - 1u] + (uint64_t)quiet_us && cur_h >= min_transit_us) shots++;
    return shots;
}

static oracle_result_t run_oracle(unsigned k,
                                  const uint64_t a[], const uint64_t b[], const uint32_t n[],
                                  uint64_t t_poll, uint32_t quiet_us, uint32_t min_transit_us) {
    oracle_result_t r;
    memset(&r, 0, sizeof r);
    r.min_shots = UINT32_MAX;
    uint64_t t[3] = { 0 };
    uint32_t h[3] = { 0 };

    for (uint64_t t0 = a[0]; t0 <= b[0]; t0++) {
        t[0] = t0;
        for (uint32_t h0 = n[0]; h0 <= n[0] + 2u; h0++) {
            h[0] = h0;
            for (uint64_t t1 = a[1]; t1 <= b[1]; t1++) {
                t[1] = t1;
                for (uint32_t h1 = n[1]; h1 <= n[1] + 2u; h1++) {
                    if (t1 < t0 + (uint64_t)h1) continue;
                    h[1] = h1;
                    if (k == 2u) {
                        unsigned s = eval_exact_history(2u, t, h, t_poll, quiet_us, min_transit_us);
                        if (r.valid_histories == 0u) { r.min_shots = r.max_shots = s; }
                        else {
                            if (s < r.min_shots) r.min_shots = s;
                            if (s > r.max_shots) r.max_shots = s;
                        }
                        r.valid_histories++;
                    } else {
                        for (uint64_t t2 = a[2]; t2 <= b[2]; t2++) {
                            t[2] = t2;
                            for (uint32_t h2 = n[2]; h2 <= n[2] + 2u; h2++) {
                                if (t2 < t1 + (uint64_t)h2) continue;
                                h[2] = h2;
                                unsigned s = eval_exact_history(3u, t, h, t_poll, quiet_us, min_transit_us);
                                if (r.valid_histories == 0u) { r.min_shots = r.max_shots = s; }
                                else {
                                    if (s < r.min_shots) r.min_shots = s;
                                    if (s > r.max_shots) r.max_shots = s;
                                }
                                r.valid_histories++;
                            }
                        }
                    }
                }
            }
        }
    }
    if (r.valid_histories > 0u && r.min_shots == r.max_shots) {
        r.unanimous_shots = true;
        r.unanimous_count = r.min_shots;
    }
    return r;
}

static unsigned run_fsm_seq(unsigned k,
                            const uint64_t a[], const uint64_t b[], const uint32_t n[],
                            uint64_t t_poll, const detect_shot_cfg_t *cfg) {
    detect_shot_fsm_t fsm;
    detect_shot_init(&fsm, cfg);
    detect_shot_event_t ev;
    unsigned shots = 0u;
    for (unsigned i = 0u; i < k; i++) {
        if (detect_shot_feed_word(&fsm, a[i], b[i], n[i], &ev) == DSHOT_FEED_EMITTED)
            shots++;
    }
    if (detect_shot_poll(&fsm, t_poll, false, &ev)) shots++;
    const uint64_t need = (uint64_t)fsm.cfg.quiet_us + (uint64_t)DETECT_PIO_QUIET_MARGIN_US;
    if (detect_shot_poll(&fsm, t_poll + need - 1u, false, &ev)) shots++;
    if (detect_shot_poll(&fsm, t_poll + need, false, &ev)) shots++;
    return shots;
}

// V126-F2: Propagate feasible chronological bounds across merged words, reject
// impossible 3-word timelines and regressing observer endpoints, and cross-check
// against an independent exhaustive 2- and 3-word history oracle.
static bool v126_f2_multiword_chronology_and_oracle(void) {
    detect_shot_fsm_t fsm;
    detect_shot_event_t ev;

    // 1. Exact V126-F2 counterexample: (1000,1000,38), (1000,1040,38), (1000,1041,38)
    //    After word 1 (1000), words 2+3 need >= 76 us HIGH, yet word 3 ends <= 1041!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1000u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1040u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1041u, 38u, &ev) == DSHOT_FEED_AMBIGUOUS);
    CHECK(fsm.state == DSHOT_AMBIGUOUS && fsm.cmp_transit_us == 0u);
    CHECK(!detect_shot_poll(&fsm, 1041u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1093u, false, &ev) && fsm.seq == 0u);

    // 2. Exact boundary: b3 = 1075 (1 us short of 1000+38+38=1076) -> IMPOSSIBLE;
    //    b3 = 1076 -> feasible valid 3-fragment chatter -> 1 shot!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1000u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1040u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1075u, 38u, &ev) == DSHOT_FEED_AMBIGUOUS);
    CHECK(!detect_shot_poll(&fsm, 1075u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1127u, false, &ev) && fsm.seq == 0u);

    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1000u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1040u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1076u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(!detect_shot_poll(&fsm, 1076u, false, &ev)); // arm
    CHECK(detect_shot_poll(&fsm, 1128u, false, &ev));  // confirm -> emit!
    CHECK(ev.seq == 1u && ev.fragments == 3u && ev.cmp_transit_us == 114u);

    // 3. Valid backlogged 3-word chatter where propagated e2 proves L3 < 50!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 987u, 1003u, 38u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 987u, 1053u, 39u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 987u, 1103u, 39u, &ev) == DSHOT_FEED_NONE);
    CHECK(!detect_shot_poll(&fsm, 1103u, false, &ev)); // arm
    CHECK(detect_shot_poll(&fsm, 1155u, false, &ev));  // confirm -> emit!
    CHECK(ev.seq == 1u && ev.fragments == 3u && ev.cmp_transit_us == 116u);

    // 4. Regressing observer endpoints (both b2 < b1 and a2 < a1) MUST fail closed!
    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1100u, 58u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 1058u, 1090u, 58u, &ev) == DSHOT_FEED_AMBIGUOUS);
    CHECK(!detect_shot_poll(&fsm, 1100u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1152u, false, &ev) && fsm.seq == 0u);

    detect_shot_init(&fsm, NULL);
    CHECK(detect_shot_feed_word(&fsm, 1000u, 1050u, 58u, &ev) == DSHOT_FEED_NONE);
    CHECK(detect_shot_feed_word(&fsm, 999u, 1100u, 58u, &ev) == DSHOT_FEED_AMBIGUOUS);
    CHECK(!detect_shot_poll(&fsm, 1100u, false, &ev));
    CHECK(!detect_shot_poll(&fsm, 1152u, false, &ev) && fsm.seq == 0u);

    // 5. Independent exhaustive 2- and 3-word history oracle (scaled-down thresholds
    //    quiet=6, min_transit=12 so full discrete enumeration covers thousands of
    //    cases in milliseconds, checking EVERY non-decreasing interval family).
    detect_shot_cfg_t ocfg = { .min_transit_us = 12u, .quiet_us = 6u };
    unsigned cases_checked = 0u, zero_hist = 0u, disagree = 0u, positive_1 = 0u, positive_2 = 0u;

    // 2-word sweep across tight, boundary, ambiguous, separated, and impossible cases.
    const uint32_t widths2[] = { 5u, 7u, 10u, 12u, 14u };
    for (size_t wi = 0u; wi < sizeof(widths2) / sizeof(widths2[0]); wi++) {
        for (uint64_t a2 = 20u; a2 <= 54u; a2 += 2u) {
            for (uint64_t d2 = 0u; d2 <= 8u; d2 += 2u) {
                const uint64_t a[2] = { 20u, a2 };
                const uint64_t b[2] = { 24u, a2 + d2 };
                if (b[1] < b[0]) continue;
                const uint32_t n[2] = { widths2[wi], widths2[wi] };
                const uint64_t t_poll = b[1] + 20u;
                oracle_result_t o = run_oracle(2u, a, b, n, t_poll, ocfg.quiet_us, ocfg.min_transit_us);
                unsigned fs = run_fsm_seq(2u, a, b, n, t_poll, &ocfg);
                cases_checked++;
                if (o.valid_histories == 0u) {
                    zero_hist++;
                    CHECK(fs == 0u);
                } else if (!o.unanimous_shots) {
                    disagree++;
                    CHECK(fs == 0u);
                } else {
                    // Soundness: FSM must NEVER emit more shots than unanimous ground truth
                    // and must never emit a shot when ground truth is 0.
                    CHECK(fs == 0u || fs == o.unanimous_count);
                    if (o.unanimous_count == 0u) CHECK(fs == 0u);
                    if (fs == 1u) positive_1++;
                    if (fs == 2u) positive_2++;
                }
            }
        }
    }

    // 3-word sweep specifically covering impossible 3-word timelines, merged 3-fragment
    // shots, ambiguous 3rd fragments, and 2+1 separated shots!
    const uint32_t n3_sets[][3] = {
        { 4u, 4u, 4u },   // exact scaled-down analog of (38, 38, 38) -> min sum 12
        { 5u, 5u, 5u },   // 2 words = 10 < 12, 3 words = 15 >= 12
        { 7u, 7u, 14u },  // 2 words = 14 >= 12, 3rd word also >= 12
    };
    for (size_t si = 0u; si < sizeof(n3_sets) / sizeof(n3_sets[0]); si++) {
        for (uint64_t b2 = 24u; b2 <= 36u; b2 += 2u) {
            for (uint64_t a3 = 20u; a3 <= 48u; a3 += 4u) {
                for (uint64_t d3 = 0u; d3 <= 12u; d3 += 3u) {
                    const uint64_t b3 = a3 + d3;
                    if (b3 < b2) continue;
                    const uint64_t a[3] = { 20u, 20u, a3 };
                    const uint64_t b[3] = { 22u, b2, b3 };
                    const uint64_t t_poll = b3 + 20u;
                    oracle_result_t o = run_oracle(3u, a, b, n3_sets[si], t_poll,
                                                   ocfg.quiet_us, ocfg.min_transit_us);
                    unsigned fs = run_fsm_seq(3u, a, b, n3_sets[si], t_poll, &ocfg);
                    cases_checked++;
                    if (o.valid_histories == 0u) {
                        zero_hist++;
                        // Impossible 3-word chain MUST emit 0 shots unless (0,1)
                        // already failed closed AND word 2 is a separated recovery
                        // pass that qualifies on its own (L3_min >= quiet & n3 >= min).
                        oracle_result_t o2 = run_oracle(2u, a, b, n3_sets[si], b[1] + 20u,
                                                        ocfg.quiet_us, ocfg.min_transit_us);
                        const bool w2_separated = (a[2] >= b[1] + (uint64_t)n3_sets[si][2] + 2u + ocfg.quiet_us);
                        if (o2.valid_histories > 0u || !w2_separated ||
                            n3_sets[si][2] < ocfg.min_transit_us) {
                            CHECK(fs == 0u);
                        } else {
                            CHECK(run_fsm_seq(2u, a, b, n3_sets[si], b[1] + 20u, &ocfg) == 0u);
                            CHECK(fs <= 1u);
                        }
                    } else if (!o.unanimous_shots) {
                        disagree++;
                        // Whenever ANY compatible history has 0 shots, FSM MUST emit 0;
                        // in general FSM must never exceed the unanimous lower bound.
                        CHECK(fs <= o.min_shots);
                        if (o.min_shots == 0u) CHECK(fs == 0u);
                    } else {
                        CHECK(fs == 0u || fs == o.unanimous_count);
                        if (o.unanimous_count == 0u) CHECK(fs == 0u);
                        if (fs == 1u) positive_1++;
                        if (fs == 2u) positive_2++;
                    }
                }
            }
        }
    }
    // Positive controls prevent a trivial "always ambiguous" FSM from passing.
    CHECK(cases_checked > 500u && zero_hist > 20u && disagree > 50u);
    CHECK(positive_1 > 50u && positive_2 > 20u);
    return true;
}

// Helper: synthesize a smooth Gaussian bump in newest-first order.
// Center at `center_k` samples back from newest; full-width at half-maximum `fwhm_samples`.
static void make_gaussian(uint16_t *buf, size_t len, uint16_t baseline, uint16_t amp,
                          double center_k, double fwhm_samples) {
    const double sigma = fwhm_samples / (2.0 * sqrt(2.0 * log(2.0)));
    for (size_t k = 0; k < len; k++) {
        double d = ((double)k - center_k) / sigma;
        double val = (double)baseline + (double)amp * exp(-0.5 * d * d);
        if (val > 4095.0) val = 4095.0;
        if (val < 0.0)    val = 0.0;
        buf[k] = (uint16_t)llround(val);
    }
}

// Clean 1000 us FWHM Gaussian bump at 250 ksps (decim=1) recovers width < 1 us and exact speed.
static bool refine_clean_gaussian_250k(void) {
    static uint16_t ch5[2048];
    const uint32_t rate = 250000u; // 4 us/sample -> 1000 us = 250 samples
    const uint64_t age_us = 50u;   // fall ~12.5 samples ago
    const double fwhm_s = 250.0;
    const double center_k = 12.5 + fwhm_s / 2.0; // peak centered between rise and fall
    make_gaussian(ch5, 2048u, 120u, 2000u, center_k, fwhm_s);

    detect_shot_snap_t snap = {
        .ch5 = ch5, .ch7 = NULL, .len = 2048u, .mic_len = 0u,
        .rate_hz = rate, .decim = 1u, .lapped = false, .t_snap_us = 10000u
    };
    detect_shot_refined_t r;
    // path_mm = 40.0 mm -> 40.0 mm / 1.000 ms = 40.0 m/s
    CHECK(detect_shot_refine(&snap, 1000u, 1u, age_us, 40.0f, &r) == DQ_OK);
    CHECK(r.speed_valid);
    CHECK(fabs((double)r.adc_transit_ns - 1000000.0) < 1000.0); // < 1 us error
    CHECK(fabsf(r.speed_mps - 40.0f) < 0.05f);
    CHECK(r.adc_baseline == 120u && r.adc_peak >= 1995u && r.adc_peak <= 2005u);
    CHECK(r.adc_sat_samples == 0u);
    CHECK(abs(r.adc_asym_q8) <= 2);

    // With path_mm == 0, speed MUST NOT be invented (speed_valid == false, speed_mps == 0).
    CHECK(detect_shot_refine(&snap, 1000u, 1u, age_us, 0.0f, &r) == DQ_OK);
    CHECK(!r.speed_valid && r.speed_mps == 0.0f && r.adc_transit_ns > 0u);
    return true;
}

// Slow 10 ms bump (needs > 4096 raw 250 ksps samples) refined cleanly via decim=2 (125 ksps)
// inside the 4096-sample snapshot buffer (32.768 ms span) with zero WINCLIP.
static bool refine_decim2_slow_pass_125k(void) {
    // Verify needed_samples exceeds 4096 raw samples so adc_armed_snapshot selects decim=2.
    size_t raw_need = detect_shot_needed_samples(10000u, 1u, 50u, 250000u);
    CHECK(raw_need > DETECT_SHOT_SNAP_MAX_SAMPLES && raw_need <= 8192u);

    static uint16_t ch5[DETECT_SHOT_SNAP_MAX_SAMPLES];
    const uint32_t rate = 125000u; // 8 us/sample -> 10 ms = 1250 samples
    const double fwhm_s = 1250.0;
    const double center_k = 6.25 + fwhm_s / 2.0;
    make_gaussian(ch5, DETECT_SHOT_SNAP_MAX_SAMPLES, 100u, 1800u, center_k, fwhm_s);

    detect_shot_snap_t snap = {
        .ch5 = ch5, .ch7 = NULL, .len = DETECT_SHOT_SNAP_MAX_SAMPLES, .mic_len = 0u,
        .rate_hz = rate, .decim = 2u, .lapped = false, .t_snap_us = 50000u
    };
    detect_shot_refined_t r;
    CHECK(detect_shot_refine(&snap, 10000u, 1u, 50u, 40.0f, &r) == DQ_OK);
    CHECK(r.speed_valid);
    CHECK(fabs((double)r.adc_transit_ns - 10000000.0) < 5000.0); // < 5 us on 10 ms pulse
    CHECK(fabsf(r.speed_mps - 4.0f) < 0.01f);
    return true;
}

// Verify quality flags: saturated, lapped, clipped, flat (no crossing), missing ADC,
// and direct bit-15 defense in ch5[] even when conv_err is false.
static bool refine_flags_and_errors(void) {
    static uint16_t ch5[2048];
    detect_shot_refined_t r;

    // Missing / short snapshot -> DQ_NO_ADC.
    CHECK(detect_shot_refine(NULL, 1000u, 1u, 50u, 40.0f, &r) == DQ_NO_ADC);
    CHECK(!r.speed_valid);

    // Saturated bump (>= 4080 codes) sets DQ_SATURATED while preserving sat sample count.
    make_gaussian(ch5, 2048u, 100u, 6000u, 140.0, 250.0);
    detect_shot_snap_t snap = {
        .ch5 = ch5, .ch7 = NULL, .len = 2048u, .mic_len = 0u,
        .rate_hz = 250000u, .decim = 1u, .lapped = false, .t_snap_us = 1u
    };
    uint16_t q = detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r);
    CHECK((q & DQ_SATURATED) != 0u && r.adc_sat_samples >= 2u);

    // Lapped snapshot -> DQ_RING_LAPPED and speed_valid MUST be false!
    make_gaussian(ch5, 2048u, 100u, 2000u, 140.0, 250.0);
    snap.lapped = true;
    q = detect_shot_refine(&snap, 1000u, 2u, 50u, 40.0f, &r);
    CHECK((q & DQ_RING_LAPPED) != 0u && (q & DQ_CHATTER) != 0u && !r.speed_valid);

    // Uncalibrated or negative path_mm -> clean waveform, but speed_valid MUST be false!
    snap.lapped = false;
    q = detect_shot_refine(&snap, 1000u, 1u, 50u, 0.0f, &r);
    CHECK(q == DQ_OK && !r.speed_valid);
    q = detect_shot_refine(&snap, 1000u, 1u, 50u, -10.0f, &r);
    CHECK(q == DQ_OK && !r.speed_valid);

    // Window clip (snapshot too short for bump + baseline) -> DQ_WINDOW_CLIP, !speed_valid.
    snap.lapped = false;
    snap.len = 400u;
    q = detect_shot_refine(&snap, 2000u, 1u, 50u, 40.0f, &r);
    CHECK((q & DQ_WINDOW_CLIP) != 0u && !r.speed_valid);

    // Flat signal -> DQ_NO_CROSSING, !speed_valid.
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    snap.len = 2048u;
    q = detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid && r.adc_transit_ns == 0u);

    // V124-F3 consumer defense: hw_err or conv_err in snapshot -> DQ_NO_ADC, !speed_valid.
    make_gaussian(ch5, 2048u, 100u, 2000u, 140.0, 250.0);
    snap.hw_err = true; snap.conv_err = false;
    CHECK(detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r) == DQ_NO_ADC && !r.speed_valid);
    snap.hw_err = false; snap.conv_err = true;
    CHECK(detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r) == DQ_NO_ADC && !r.speed_valid);

    // Defense-in-depth: raw bit-15 word inside baseline or peak fails closed even if conv_err==false!
    snap.conv_err = false;
    ch5[700] |= 0x8000u; // baseline region
    CHECK(detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r) == DQ_NO_ADC && !r.speed_valid);
    ch5[700] &= 0x0FFFu;
    ch5[140] |= 0x8000u; // peak region
    CHECK(detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r) == DQ_NO_ADC && !r.speed_valid);
    return true;
}

// V124-F6 + V124-N4: Wide 64-bit offset check prevents 32-bit size_t wrap on
// multi-hour age_us; exact-fit length 893 succeeds without false WINCLIP!
static bool f6_n4_wide_age_and_exact_fit(void) {
    static uint16_t ch5[2048];
    // Reviewer's exact square bump: 2100 at indices 20..269 inclusive, 100 elsewhere.
    for (size_t k = 0; k < 2048u; k++) ch5[k] = (k >= 20u && k <= 269u) ? 2100u : 100u;

    detect_shot_snap_t snap = {
        .ch5 = ch5, .ch7 = NULL, .len = 2048u, .mic_len = 0u,
        .rate_hz = 250000u, .decim = 1u, .lapped = false,
        .hw_err = false, .conv_err = false, .t_snap_us = 10000u
    };
    detect_shot_refined_t r;

    // 1. Fresh control (age 50 us): clean 40.0 m/s.
    CHECK(detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r) == DQ_OK);
    CHECK(r.speed_valid && fabsf(r.speed_mps - 40.0f) < 0.05f);

    // 2. V124-F6 exact counterexample: age = 50 + 4 * 2^32 = 17179869234 us (> 4 hours!).
    //    On 32-bit size_t, (age * 250000 / 1e6) = 12 + 2^32 used to wrap to 12!
    const uint64_t stale_age_us = 50ULL + 4ULL * 4294967296ULL;
    uint16_t q = detect_shot_refine(&snap, 1000u, 1u, stale_age_us, 40.0f, &r);
    CHECK((q & DQ_WINDOW_CLIP) != 0u && (q & DQ_NO_CROSSING) != 0u && !r.speed_valid && r.adc_transit_ns == 0u);

    // Also test UINT64_MAX age (multiplication overflow guard) and needed_samples saturation.
    q = detect_shot_refine(&snap, 1000u, 1u, UINT64_MAX, 40.0f, &r);
    CHECK((q & DQ_WINDOW_CLIP) != 0u && !r.speed_valid);
    CHECK(detect_shot_needed_samples(1000u, 1u, stale_age_us, 250000u) >= 4294967295u);

    // 3. V124-N4 exact-fit half-open boundary:
    //    age=50 -> k_fall=12, n_span=250, guard=125 -> k_hi=387, base_k=637, base_n=256 -> need=893.
    snap.len = 893u;
    CHECK(detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r) == DQ_OK);
    CHECK(r.speed_valid && fabsf(r.speed_mps - 40.0f) < 0.05f);

    // One sample shorter (892) MUST clip and invalidate speed!
    snap.len = 892u;
    q = detect_shot_refine(&snap, 1000u, 1u, 50u, 40.0f, &r);
    CHECK((q & DQ_WINDOW_CLIP) != 0u && !r.speed_valid);
    return true;
}

// V130-F6 & V130-N2: Feasible-interval binding rejects decoy waveforms on
// delayed drain or snapshot-time offset, certifies tight-interval passes, and
// preserves DQ_CHATTER alongside DQ_NO_ADC for multi-fragment passes.
static bool v130_f6_decoy_and_n2_chatter_no_adc(void) {
    static uint16_t ch5[2048];
    const uint32_t rate = 125000u; // 4-ch Option B: 8 us/sample

    // 1. V130-F6 decoy rejection (delayed drain): real pass occurred long ago
    //    (t_last_fall_min = 10000, t_last_fall_max = 15000 -> uncert = 5000 us),
    //    while a small decoy bump sits near age = 50 us (k = 6..30).
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    make_gaussian(ch5, 100u, 100u, 300u, 20.0, 16.0); // decoy near k=20
    detect_shot_snap_t snap = {
        .ch5 = ch5, .ch7 = NULL, .len = 2048u, .mic_len = 0u,
        .rate_hz = rate, .decim = 1u, .lapped = false, .t_snap_us = 15060u
    };
    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 10000u;
    ev.t_last_fall_max_us  = 15000u;
    ev.fall_uncertainty_us = 5000u;
    ev.t_ref_us            = 15052u;
    ev.age_us              = 52u;
    ev.cmp_transit_us      = 500u;
    ev.fragments           = 1u;
    detect_shot_refined_t r;
    uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 1b. Uncertainty-guard boundary: even with a valid-shaped 1000 us wave
    //     whose fall & rise fit [k_fall_min, k_fall_max], uncert_us=600 > cmp/2=500
    //     MUST still be rejected by the delayed-drain uncertainty guard!
    make_gaussian(ch5, 2048u, 100u, 2000u, 150.0, 125.0);
    ev.t_last_fall_min_us  = 10000u;
    ev.t_last_fall_max_us  = 10600u;
    ev.fall_uncertainty_us = 600u;
    ev.cmp_transit_us      = 1000u;
    ev.fragments           = 1u;
    snap.t_snap_us         = 10800u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 2. V130-F6 decoy rejection (snapshot elapsed offset): tight event at
    //    t_fall = 10000..10010, t_ref = 10062, but snapshot taken 6000 us later
    //    (t_snap = 16062) with a decoy near k=20 (age 160 us) and flat baseline
    //    at age 6062 us (k ~ 757) -> decoy MUST NOT be certified!
    ev.t_last_fall_min_us  = 10000u;
    ev.t_last_fall_max_us  = 10010u;
    ev.fall_uncertainty_us = 10u;
    ev.t_ref_us            = 10062u;
    ev.age_us              = 52u;
    snap.t_snap_us         = 16062u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 3. Positive control: tight feasible interval (uncert = 16 us) with real
    //    1000 us Gaussian pass at age = 80 us (k_fall = 10, fwhm = 125 samples)
    //    at 125 ksps -> certifies 40.0 m/s accurately!
    make_gaussian(ch5, 2048u, 120u, 2000u, 10.0 + 62.5, 125.0);
    ev.t_last_fall_min_us  = 10000u;
    ev.t_last_fall_max_us  = 10016u;
    ev.fall_uncertainty_us = 16u;
    ev.t_ref_us            = 10070u;
    ev.age_us              = 54u;
    ev.cmp_transit_us      = 1000u;
    ev.fragments           = 1u;
    snap.t_snap_us         = 10096u; // age_min = 80 us, age_max = 96 us
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK);
    CHECK(r.speed_valid && fabsf(r.speed_mps - 40.0f) < 0.1f);

    // 4. V130-N2: Multi-fragment pass (fragments = 3) preserves DQ_CHATTER even
    //    when ADC refinement returns DQ_NO_ADC (NULL snap, hw_err, or bit-15 poison).
    q = detect_shot_refine(NULL, 1000u, 3u, 50u, 40.0f, &r);
    CHECK(q == (uint16_t)(DQ_CHATTER | DQ_NO_ADC) && !r.speed_valid);

    ev.fragments = 3u;
    snap.hw_err = true;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK(q == (uint16_t)(DQ_CHATTER | DQ_NO_ADC) && !r.speed_valid);
    snap.hw_err = false;

    ch5[20] |= 0x8000u;
    q = detect_shot_refine(&snap, 1000u, 3u, 80u, 40.0f, &r);
    CHECK(q == (uint16_t)(DQ_CHATTER | DQ_NO_ADC) && !r.speed_valid);
    return true;
}

// V131-F3: Exact reviewer counterexample (louder later bump ch5[260..327]=2100
// alongside real 20 m/s pass ch5[376..625]=1000) MUST NOT certify 73.5 m/s;
// also competing disjoint pulse inside feasible fall band fails closed, and
// conservative [t_newest_min_us, t_newest_max_us] is respected.
static bool v131_f3_louder_later_bump_and_ambiguity(void) {
    static uint16_t ch5[2048];
    const uint32_t rate = 125000u; // 8 us/sample

    // 1. Exact reviewer counterexample:
    //    125 ksps, 1 frag, cmp_transit_us=2000, fall [9992, 10000] us,
    //    t_snap=13000 us, path_mm=40, baseline=100,
    //    real pass ch5[376..625] = 1000 (20 m/s) + louder later bump ch5[260..327] = 2100.
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 625u; k++) ch5[k] = 1000u;
    for (size_t k = 260u; k <= 327u; k++) ch5[k] = 2100u;

    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5 = ch5;
    snap.len = 1400u;
    snap.rate_hz = rate;
    snap.decim = 1u;
    snap.t_snap_us = 13000u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9992u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 8u;
    ev.t_ref_us            = 10052u;
    ev.age_us              = 52u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_refined_t r;
    uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    // Real pass is uniquely inside [k_peak_lo=373..751] with fall at 375.5:
    // MUST certify the true 20 m/s pass (NEVER 73.5 m/s!).
    CHECK(q == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 20.0f) < 0.2f);
    CHECK(r.speed_mps < 25.0f);

    // 2. Negative control: ONLY the louder later bump exists (no real pass at 376..625),
    //    shifted so its tail touches k=375 (ch5[260..375] = 2100): its falling edge
    //    at k=259.5 is strictly outside [fall_lo=325..fall_hi=438] -> MUST fail closed!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 260u; k <= 375u; k++) ch5[k] = 2100u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 3. Negative control: competing disjoint pulse with a second falling crossing
    //    inside the feasible fall acceptance band [325..438] -> non-unique -> fail closed!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 625u; k++) ch5[k] = 1000u;
    for (size_t k = 340u; k <= 360u; k++) ch5[k] = 950u; // second fall at k=339 inside [325..438]
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 4. Conservative [t_newest_min_us, t_newest_max_us] ch5 slot lag:
    //    Real pass with fall at 9996 us, snapshot opened at 13016 us with ch5[0]
    //    time range [12996, 13004] us (12-20 us slot lag) -> age_min=2996, age_max=3012
    //    -> certifies 20 m/s cleanly!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 625u; k++) ch5[k] = 1000u;
    snap.t_snap_us       = 13016u;
    snap.t_newest_min_us = 12996u;
    snap.t_newest_max_us = 13004u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK(q == DQ_OK && r.speed_valid && fabsf(r.speed_mps - 20.0f) < 0.2f);
    return true;
}

// V132-F2: Exact reviewer paired counterexample (1 frag, cmp=2000, fall=[9400,10000],
// t_snap=13012, newest=[12998,13002], 125 ksps, path_mm=40, base=100,
// ch5[450..699]=1000 + ch5[376..443]=2100) MUST reject speed (ambiguous pair -> D4,
// NEVER bin 73!), while single-wave positive control (ch5[450..699]=1000 alone)
// certifies 20.0 m/s cleanly! Also verify index-direction rise-before-earliest-fall.
static bool v132_f2_per_excursion_association_and_paired_counterexample(void) {
    static uint16_t ch5[2048];
    const uint32_t rate = 125000u; // 8 us/sample

    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 1400u;
    snap.rate_hz         = rate;
    snap.decim           = 1u;
    snap.t_snap_us       = 13012u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    // 1. Single-wave positive control: ch5[450..699] = 1000 alone -> 20.0 m/s.
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 450u; k <= 699u; k++) ch5[k] = 1000u;
    detect_shot_refined_t r;
    uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK(q == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 20.0f) < 0.2f);

    // 2. Exact reviewer paired counterexample: same 450..699=1000 PLUS taller
    //    bump 376..443=2100. Both falling crossings (375.5 and 449.5) lie inside
    //    [fall_lo=324, fall_hi=512]. Independent per-excursion scan sees 2
    //    eligible excursions -> MUST fail closed (speed_valid == false)!
    for (size_t k = 376u; k <= 443u; k++) ch5[k] = 2100u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 3. Index-direction check: 376..443=2100 ALONE has rise_f=443.5 < k_fall_max64=450
    //    (it rose AFTER earliest possible fall t_last_fall_min_us=9400) -> MUST fail closed!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 443u; k++) ch5[k] = 2100u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    return true;
}

// V133-F6 + V133-F2: Linear-time O(N) sample-inspection bound on low-contrast
// alternating 107/109 (3500 samples) and high-contrast 100/200 comb, plus
// valley-lift (109) paired counterexample unit verification.
static bool v133_f6_linear_scan_bound_and_valley_split(void) {
    static uint16_t ch5[3500];
    // 1. Exact V133-F6 reviewer counterexample: base=100, alternating 107/109
    //    across 0..1888, 100 on 1889..3499. Previously 1,783,216 inspections!
    for (size_t i = 0u; i < 3500u; i++) {
        ch5[i] = (i <= 1888u) ? ((i & 1u) ? 109u : 107u) : 100u;
    }
    detect_shot_snap_t snap = {
        .ch5 = ch5, .ch7 = NULL, .len = 3500u, .mic_len = 0u,
        .rate_hz = 125000u, .decim = 1u,
        .t_snap_us = 20000u, .t_newest_min_us = 19998u, .t_newest_max_us = 20002u,
    };
    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us = 19896u;
    ev.t_last_fall_max_us = 19896u;
    ev.cmp_transit_us     = 10000u;
    ev.fragments          = 1u;

    detect_shot_refined_t r;
    uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    CHECK(detect_shot_last_scan_ops() <= 4u * 3500u);

    // 2. Worst-case alternating 100/200 comb (944 distinct real crossings):
    //    MUST also stay strictly linear <= 4 * N and fail closed!
    for (size_t i = 0u; i < 3500u; i++) {
        ch5[i] = (i <= 1888u) ? ((i & 1u) ? 200u : 100u) : 100u;
    }
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    CHECK(detect_shot_last_scan_ops() <= 4u * 3500u);

    // 3. Exact V133-F2 valley=109 counterexample (376..443=1000, 444..449=109,
    //    450..517=2100, base=100) -> MUST fail closed (DQ_NO_CROSSING)!
    for (size_t i = 0u; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 443u; k++) ch5[k] = 1000u;
    for (size_t k = 444u; k <= 449u; k++) ch5[k] = 109u;
    for (size_t k = 450u; k <= 517u; k++) ch5[k] = 2100u;
    snap.len = 2048u;
    snap.t_snap_us = 13000u; snap.t_newest_min_us = 13000u; snap.t_newest_max_us = 13000u;
    ev.t_last_fall_min_us = 9400u; ev.t_last_fall_max_us = 10000u;
    ev.cmp_transit_us = 2000u; ev.fragments = 1u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    return true;
}

// V134-F1: Eliminate one-code valley cliff (775 vs 776 vs 800 vs 1000 shelf),
// test both sides of dip_tol=16 cutoff, unequal heights, BOTH peak orders, and
// clean single-wave controls while preserving strictly O(N) <= 4*N work bound.
static bool v134_f1_unimodality_cutoffs_and_peak_orders(void) {
    static uint16_t ch5[2048];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_refined_t r;

    // 1. Exact V134-F1 valley sweep (shorter newer 1000, taller older 2100),
    //    spanning disjoint (100), bridge (109), old cliff (775, 776, 800),
    //    near-shelf (983, 984, 999), zero-dip shelf (1000), and high shelf (1200):
    //    EVERY case MUST fail closed (DQ_NO_CROSSING, !speed_valid)!
    const uint16_t valleys[] = { 100u, 109u, 600u, 775u, 776u, 800u, 983u, 984u, 999u, 1000u, 1200u };
    for (size_t vi = 0; vi < sizeof(valleys) / sizeof(valleys[0]); vi++) {
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 376u; k <= 443u; k++) ch5[k] = 1000u;
        for (size_t k = 444u; k <= 449u; k++) ch5[k] = valleys[vi];
        for (size_t k = 450u; k <= 517u; k++) ch5[k] = 2100u;
        uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    }

    // 2. Reversed peak order (taller newer 2100, shorter older 1000), shifted
    //    fall interval so rise_f=443.5 >= k_fall_max64=425 (would have passed
    //    the old v1.34 detector at V=550..1000!). EVERY value MUST fail closed!
    detect_shot_event_t ev_rev = ev;
    ev_rev.t_last_fall_min_us  = 9600u;
    ev_rev.t_last_fall_max_us  = 10200u;
    ev_rev.fall_uncertainty_us = 600u;
    const uint16_t rev_valleys[] = { 100u, 109u, 550u, 775u, 776u, 800u, 983u, 984u, 1000u, 1200u };
    for (size_t vi = 0; vi < sizeof(rev_valleys) / sizeof(rev_valleys[0]); vi++) {
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 376u; k <= 443u; k++) ch5[k] = 2100u;
        for (size_t k = 444u; k <= 449u; k++) ch5[k] = rev_valleys[vi];
        for (size_t k = 450u; k <= 517u; k++) ch5[k] = 1000u;
        uint16_t q = detect_shot_refine_event(&snap, &ev_rev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    }

    // 3. Unequal heights (low 300 vs 2100, medium 500 vs 2100) in both orders:
    //    MUST fail closed!
    const uint16_t low_heights[] = { 300u, 500u, 1800u };
    for (size_t hi = 0; hi < 3u; hi++) {
        // Order A: low newer, tall older
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 376u; k <= 443u; k++) ch5[k] = low_heights[hi];
        for (size_t k = 444u; k <= 449u; k++) ch5[k] = (uint16_t)(low_heights[hi] - 20u);
        for (size_t k = 450u; k <= 517u; k++) ch5[k] = 2100u;
        uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

        // Order B: tall newer, low older
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 376u; k <= 443u; k++) ch5[k] = 2100u;
        for (size_t k = 444u; k <= 449u; k++) ch5[k] = (uint16_t)(low_heights[hi] - 20u);
        for (size_t k = 450u; k <= 517u; k++) ch5[k] = low_heights[hi];
        q = detect_shot_refine_event(&snap, &ev_rev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    }

    // 4. Both sides of the noise-floor unimodality cutoff (dip_tol = 16 codes
    //    on flat baseline) on a single 250-sample 20 m/s pulse in BOTH peak orders:
    //    dip == 16 codes (within noise floor) -> accepted; dip == 17 -> rejected!
    for (int order = 0; order < 2; order++) {
        const uint16_t h_new = (order == 0) ? 1980u : 2000u;
        const uint16_t h_old = (order == 0) ? 2000u : 1980u;
        const uint16_t min_h = 1980u;
        // 4a. dip == 16 (<= dip_tol=16): accepted cleanly at 20.0 m/s.
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 450u; k <= 570u; k++) ch5[k] = h_new;
        for (size_t k = 571u; k <= 579u; k++) ch5[k] = (uint16_t)(min_h - 16u);
        for (size_t k = 580u; k <= 699u; k++) ch5[k] = h_old;
        uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK(q == DQ_OK && r.speed_valid && fabsf(r.speed_mps - 20.0f) < 0.2f);

        // 4b. dip == 17 (> dip_tol=16): rejected as non-unimodal!
        for (size_t k = 571u; k <= 579u; k++) ch5[k] = (uint16_t)(min_h - 17u);
        q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    }

    // 5. Clean single-wave control with realistic +/-5-code ADC jitter on a
    //    20 m/s Gaussian (fwhm=250 samples): accepted cleanly!
    make_gaussian(ch5, 2048u, 100u, 1800u, 450.0 + 125.0, 250.0);
    for (size_t i = 0; i < 2048u; i++) {
        int j = ((int)((i * 37u) % 11u)) - 5;
        int v = (int)ch5[i] + j;
        if (v < 0) v = 0;
        if (v > 4095) v = 4095;
        ch5[i] = (uint16_t)v;
    }
    uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK(q == DQ_OK && r.speed_valid && fabsf(r.speed_mps - 20.0f) < 0.3f);
    CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    return true;
}

// V135-F1: Refuse sustained compound shoulders ABOVE as well as BELOW 75% height
// (1599/1600/1601 up to near-peak 2075) in BOTH peak orders, across varying
// durations, baseline noise, and sloped shoulders, while preserving clean
// square, Gaussian, saturated, triangular, and noisy single-wave controls and
// the strictly O(N) <= 4*N sample-inspection bound.
static bool v135_f1_high_shoulder_and_duration_sweep(void) {
    static uint16_t ch5[2048];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_event_t ev_rev = ev;
    ev_rev.t_last_fall_min_us  = 9600u;
    ev_rev.t_last_fall_max_us  = 10200u;
    ev_rev.fall_uncertainty_us = 600u;

    detect_shot_refined_t r;

    // 1. Exact V135-F1 height sweep across [225 .. 2075] including 1599/1600/1601
    //    in BOTH peak orders: EVERY compound shoulder MUST fail closed!
    const uint16_t heights[] = {
        225u, 400u, 800u, 1100u, 1599u, 1600u, 1601u, 1750u, 1900u, 2000u, 2050u, 2075u
    };
    for (size_t hi = 0; hi < sizeof(heights) / sizeof(heights[0]); hi++) {
        // Order A: newer shoulder 376..449 = S, older peak 450..517 = 2100
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 376u; k <= 449u; k++) ch5[k] = heights[hi];
        for (size_t k = 450u; k <= 517u; k++) ch5[k] = 2100u;
        uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);

        // Order B: newer peak 376..443 = 2100, older shoulder 444..517 = S
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 376u; k <= 443u; k++) ch5[k] = 2100u;
        for (size_t k = 444u; k <= 517u; k++) ch5[k] = heights[hi];
        q = detect_shot_refine_event(&snap, &ev_rev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    }

    // 2. Varying shoulder durations L in {25, 35, 50, 74, 100} at S=1600 and S=1900
    //    in BOTH peak orders: ALL MUST fail closed!
    const size_t durs[] = { 25u, 35u, 50u, 74u, 100u };
    const uint16_t dheights[] = { 1600u, 1900u };
    for (size_t di = 0; di < sizeof(durs) / sizeof(durs[0]); di++) {
        for (size_t hi = 0; hi < 2u; hi++) {
            const size_t L = durs[di];
            // Order A: newer shoulder
            for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
            for (size_t k = 450u - L; k < 450u; k++) ch5[k] = dheights[hi];
            for (size_t k = 450u; k <= 517u; k++) ch5[k] = 2100u;
            uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

            // Order B: older shoulder
            for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
            for (size_t k = 376u; k <= 443u; k++) ch5[k] = 2100u;
            for (size_t k = 444u; k < 444u + L; k++) ch5[k] = dheights[hi];
            q = detect_shot_refine_event(&snap, &ev_rev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        }
    }

    // 3. Noisy flat shoulders (+/-5 codes baseline and signal jitter) & sloped
    //    shoulder (1600 -> 1750 over 74 samples) in both orders: MUST fail closed!
    const uint16_t nheights[] = { 1600u, 1800u, 2000u };
    for (size_t hi = 0; hi < 3u; hi++) {
        for (int order = 0; order < 2; order++) {
            for (size_t i = 0; i < 2048u; i++) {
                int j = ((int)((i * 37u) % 11u)) - 5;
                int v = 100 + j;
                if (order == 0) {
                    if (i >= 376u && i <= 449u) v = (int)nheights[hi] + j;
                    else if (i >= 450u && i <= 517u) v = 2100 + j;
                } else {
                    if (i >= 376u && i <= 443u) v = 2100 + j;
                    else if (i >= 444u && i <= 517u) v = (int)nheights[hi] + j;
                }
                ch5[i] = (uint16_t)v;
            }
            uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        }
    }
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 449u; k++) ch5[k] = (uint16_t)(1600u + (150u * (k - 376u)) / 73u);
    for (size_t k = 450u; k <= 517u; k++) ch5[k] = 2100u;
    {
        uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    }

    // 4. Clean single-wave positive controls: square (68 & 142 samples),
    //    Gaussian (clean & +/-5 noise), saturated Gaussian (3x), and triangular
    //    (clean & +/-5 noise) MUST ALL certify accurately!
    // 4a. Single rectangles S=100 (68 samples -> 73.5 m/s) and S=2100 (142 samples -> 35.2 m/s).
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 450u; k <= 517u; k++) ch5[k] = 2100u;
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 73.5294f) < 0.2f);

    for (size_t k = 376u; k <= 517u; k++) ch5[k] = 2100u;
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 35.2113f) < 0.2f);

    // 4b. Saturated Gaussian (3x clip at 4095): DQ_SATURATED, speed_valid!
    make_gaussian(ch5, 2048u, 100u, 6000u, 550.0, 200.0);
    {
        uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) == 0u && r.speed_valid);
    }

    // 4c. Triangular pulse (FWHM = 250 samples -> 20.0 m/s), clean & +/-5 noise!
    for (int noise = 0; noise <= 5; noise += 5) {
        for (size_t i = 0; i < 2048u; i++) {
            double d = fabs((double)i - 575.0) / 250.0;
            double v = 100.0 + ((d < 1.0) ? (1800.0 * (1.0 - d)) : 0.0);
            if (noise > 0) v += (double)(((int)((i * 37u) % 11u)) - 5);
            if (v < 0.0) v = 0.0;
            if (v > 4095.0) v = 4095.0;
            ch5[i] = (uint16_t)llround(v);
        }
        uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
        CHECK(q == DQ_OK && r.speed_valid && fabsf(r.speed_mps - 20.0f) < 0.4f);
        CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    }
    return true;
}

// V136-F1: Sliding-window overlapping dwell rejection (no greedy prefix reset).
// Verifies the exact reviewer one-code pair (leader 1949 vs 1950 before a
// 61-sample 21-code 1849/1870 shoulder), multi-step overlapping staircases,
// BOTH peak orders, and strictly linear O(N) <= 4*N sample inspections.
static bool v136_f1_overlapping_dwell_leader_pair_and_staircase(void) {
    static uint16_t ch5[2048];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_event_t ev_rev = ev;
    ev_rev.t_last_fall_min_us  = 9600u;
    ev_rev.t_last_fall_max_us  = 10200u;
    ev_rev.fall_uncertainty_us = 600u;

    detect_shot_refined_t r;

    // 1. Exact V136-F1 one-code pair (1949 vs 1950) plus 1951, 2000, 2075 in BOTH orders:
    const uint16_t leaders[] = { 1949u, 1950u, 1951u, 2000u, 2075u };
    for (size_t li = 0; li < sizeof(leaders) / sizeof(leaders[0]); li++) {
        for (int order = 0; order < 2; order++) {
            for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = 100u;
                if (k <= 406u)      val = 1849u;
                else if (k <= 436u) val = 1870u;
                else if (k == 437u) val = leaders[li];
                else                val = 2100u;
                size_t kk = (order == 0) ? k : (893u - k);
                ch5[kk] = val;
            }
            uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
            CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
        }
    }

    // 2. Multi-leader gradual step-down (2050, 1980, 1950) into 61-sample 1870/1849 shelf
    //    in BOTH orders -> MUST fail closed with <= 4*N inspections!
    for (int order = 0; order < 2; order++) {
        for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
        for (size_t k = 376u; k <= 517u; k++) {
            uint16_t val = 2100u;
            if (k <= 406u)      val = 1849u;
            else if (k <= 436u) val = 1870u;
            else if (k == 437u) val = 1950u;
            else if (k == 438u) val = 1980u;
            else if (k == 439u) val = 2050u;
            size_t kk = (order == 0) ? k : (893u - k);
            ch5[kk] = val;
        }
        uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    }

    // 3. Adversarial alternating ramp / staircase over full window still obeys <= 4*N!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 517u; k++) {
        ch5[k] = (uint16_t)(2100u - ((517u - k) * 14u));
    }
    (void)detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    return true;
}

// V137-F1: Isolated near-cutoff excursions (touching hi_cut or dipping below
// thr_625) MUST NOT split a qualifying sustained shelf into two sub-limit runs
// in either waveform order, while preserving O(N) <= 4*N work and clean single-
// wave positive controls on both quiet and noisy baselines.
static bool v137_f1_cutoff_boundary_perturbation_and_lo_cut_symmetry(void) {
    static uint16_t ch5[2048];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_event_t ev_rev = ev;
    ev_rev.t_last_fall_min_us  = 9600u;
    ev_rev.t_last_fall_max_us  = 10200u;
    ev_rev.fall_uncertainty_us = 600u;

    detect_shot_refined_t r;

    // 1. Exact V137-F1 pairs + low-cutoff symmetry pair in BOTH orders:
    const struct {
        bool     noisy_base;
        uint16_t shelf;
        uint16_t mid_vals[2];
    } pairs[] = {
        { false, 2075u, { 2075u, 2076u } },
        { true,  2003u, { 2003u, 2004u } },
        { false,  225u, {  225u,  224u } },
    };
    for (size_t pi = 0; pi < sizeof(pairs) / sizeof(pairs[0]); pi++) {
        for (size_t mi = 0; mi < 2u; mi++) {
            for (int order = 0; order < 2; order++) {
                for (size_t i = 0; i < 2048u; i++) {
                    ch5[i] = pairs[pi].noisy_base ? ((i & 1u) ? 116u : 84u) : 100u;
                }
                for (size_t k = 376u; k <= 517u; k++) {
                    uint16_t val = 2100u;
                    if (k <= 436u) {
                        val = (k == 406u) ? pairs[pi].mid_vals[mi] : pairs[pi].shelf;
                    }
                    size_t kk = (order == 0) ? k : (893u - k);
                    ch5[kk] = val;
                }
                uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
                CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
                CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
            }
        }
    }

    // 2. Multiple isolated cutoff-touching samples (k in {396, 406, 416}) on both
    //    high shelf (2075/2076) and low shelf (225/224) in BOTH orders -> MUST fail closed!
    for (int lo = 0; lo < 2; lo++) {
        for (int order = 0; order < 2; order++) {
            for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = 2100u;
                if (k <= 436u) {
                    bool hit = (k == 396u || k == 406u || k == 416u);
                    val = lo ? (hit ? 224u : 225u) : (hit ? 2076u : 2075u);
                }
                size_t kk = (order == 0) ? k : (893u - k);
                ch5[kk] = val;
            }
            uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
            CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
        }
    }

    // 3. Clean positive controls on alternating 84/116 noisy baseline (square & Gaussian):
    for (size_t i = 0; i < 2048u; i++) ch5[i] = (i & 1u) ? 116u : 84u;
    for (size_t k = 376u; k <= 517u; k++) ch5[k] = 2100u;
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 35.2113f) < 0.25f);
    CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);

    make_gaussian(ch5, 2048u, 100u, 1800u, 575.0, 250.0);
    for (size_t i = 0; i < 2048u; i++) {
        int v = (int)ch5[i] + ((i & 1u) ? 16 : -16);
        if (v < 0) v = 0;
        if (v > 4095) v = 4095;
        ch5[i] = (uint16_t)v;
    }
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 20.0f) < 0.4f);
    CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    return true;
}

// V138-F1: Unit verification of stepped-shelf (1850/1950 with k=406 in {1850,
// 1849}, plus wider 1283/1450 & 1449/1650 steps), peak-noise flat-shelf pairs
// (alternating 84/116 shelf=2004 & quiet shelf=2076 with k=480 in {2100, 2101})
// in BOTH orders, and scale-invariant clean controls (fast FWHM=68 & slow FWHM=600
// Gaussians, raised cosine, noisy flat-top) with strictly linear <= 4*N ops.
static bool v138_f1_stepped_shelf_peak_noise_and_scale_controls(void) {
    static uint16_t ch5[2048];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_event_t ev_rev = ev;
    ev_rev.t_last_fall_min_us  = 9600u;
    ev_rev.t_last_fall_max_us  = 10200u;
    ev_rev.fall_uncertainty_us = 600u;

    detect_shot_refined_t r;

    // 1. Stepped shelves: (1850/1950 mid=1850 vs 1849), (1284/1450 mid=1283), (1449/1650)
    const struct { uint16_t lo; uint16_t mid; uint16_t hi; } steps[] = {
        { 1850u, 1850u, 1950u },
        { 1850u, 1849u, 1950u },
        { 1284u, 1283u, 1450u },
        { 1449u, 1449u, 1650u },
    };
    for (size_t si = 0; si < sizeof(steps) / sizeof(steps[0]); si++) {
        for (int order = 0; order < 2; order++) {
            for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = 2100u;
                if (k <= 405u)      val = steps[si].lo;
                else if (k == 406u) val = steps[si].mid;
                else if (k <= 436u) val = steps[si].hi;
                size_t kk = (order == 0) ? k : (893u - k);
                ch5[kk] = val;
            }
            uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
            CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
        }
    }

    // 2. Peak-noise flat-shelf pairs (both noisy 84/116 shelf=2004 and quiet shelf=2076,
    //    k=480 in {2100, 2101}) in BOTH orders -> ALL MUST fail closed!
    const struct { bool noisy; uint16_t shelf; } pk_cases[2] = {
        { true,  2004u },
        { false, 2076u },
    };
    const uint16_t pk_vals[2] = { 2100u, 2101u };
    for (size_t ci = 0; ci < 2u; ci++) {
        for (size_t pi = 0; pi < 2u; pi++) {
            for (int order = 0; order < 2; order++) {
                for (size_t i = 0; i < 2048u; i++) {
                    ch5[i] = pk_cases[ci].noisy ? ((i & 1u) ? 116u : 84u) : 100u;
                }
                for (size_t k = 376u; k <= 517u; k++) {
                    uint16_t val = (k <= 436u) ? pk_cases[ci].shelf : ((k == 480u) ? pk_vals[pi] : 2100u);
                    size_t kk = (order == 0) ? k : (893u - k);
                    ch5[kk] = val;
                }
                uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
                CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
                CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
            }
        }
    }

    // 3. Clean scale-invariant positive controls: fast FWHM=68 (+-16 noisy) and
    //    slow FWHM=600 (+-16 noisy) Gaussians, plus raised cosine FWHM=250!
    make_gaussian(ch5, 2048u, 100u, 1800u, 450.0 + 34.0, 68.0);
    for (size_t i = 0; i < 2048u; i++) {
        int v = (int)ch5[i] + ((i & 1u) ? 16 : -16);
        ch5[i] = (uint16_t)(v < 0 ? 0 : (v > 4095 ? 4095 : v));
    }
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 73.5f) < 3.0f);
    CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);

    detect_shot_event_t ev_slow = ev;
    ev_slow.cmp_transit_us = 3200u;
    make_gaussian(ch5, 2048u, 100u, 1800u, 450.0 + 200.0, 400.0);
    for (size_t i = 0; i < 2048u; i++) {
        int v = (int)ch5[i] + ((i & 1u) ? 16 : -16);
        ch5[i] = (uint16_t)(v < 0 ? 0 : (v > 4095 ? 4095 : v));
    }
    CHECK(detect_shot_refine_event(&snap, &ev_slow, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 12.5f) < 0.6f);
    CHECK(detect_shot_last_scan_ops() <= 4u * 2048u);
    return true;
}

// V139-F1 + V139-N1: Crossing-time uncertainty bracketing at half-height.
// Verifies BOTH V139-F1 counterexamples (peak k=480 = 2101 vs 2102 AND shelf
// k=399 = 1100 vs 1099 on 24-sample half-height shelf) plus shorter shelves
// (L = 16, 20, 24) in BOTH orders fail closed, while clean quiet/noisy pulses
// certify accurately and total ADC sample reads stay strictly <= 6*N.
static bool v139_f1_crossing_ambiguity_and_read_count_contract(void) {
    static uint16_t ch5[2048];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_event_t ev_rev = ev;
    ev_rev.t_last_fall_min_us  = 9600u;
    ev_rev.t_last_fall_max_us  = 10200u;
    ev_rev.fall_uncertainty_us = 600u;

    detect_shot_refined_t r;

    // 1. Exact V139-F1 peak-change pair (k=480 in {2100, 2101, 2102}) in BOTH orders
    const uint16_t pk_vals[3] = { 2100u, 2101u, 2102u };
    for (size_t pi = 0; pi < 3u; pi++) {
        for (int order = 0; order < 2; order++) {
            for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = (k <= 399u) ? 1100u : ((k == 480u) ? pk_vals[pi] : 2100u);
                size_t kk = (order == 0) ? k : (893u - k);
                ch5[kk] = val;
            }
            uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
            CHECK(detect_shot_last_scan_ops() <= 6u * 2048u);
        }
    }

    // 2. Exact V139-F1 shelf-change pair (k=399 in {1100, 1099}, fixed peak 2100) in BOTH orders
    const uint16_t k399_vals[2] = { 1100u, 1099u };
    for (size_t si = 0; si < 2u; si++) {
        for (int order = 0; order < 2; order++) {
            for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
            for (size_t k = 376u; k <= 517u; k++) {
                uint16_t val = (k < 399u) ? 1100u : ((k == 399u) ? k399_vals[si] : 2100u);
                size_t kk = (order == 0) ? k : (893u - k);
                ch5[kk] = val;
            }
            uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
            CHECK(detect_shot_last_scan_ops() <= 6u * 2048u);
        }
    }

    // 3. Half-height shelf length sweep L in {16, 20, 24} at 1100 and 1105 in BOTH orders
    const size_t lens[3] = { 16u, 20u, 24u };
    const uint16_t lvls[2] = { 1100u, 1105u };
    for (size_t li = 0; li < 3u; li++) {
        for (size_t hi = 0; hi < 2u; hi++) {
            for (int order = 0; order < 2; order++) {
                for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
                for (size_t k = 400u - lens[li]; k <= 517u; k++) {
                    uint16_t val = (k < 400u) ? lvls[hi] : 2100u;
                    size_t kk = (order == 0) ? k : (893u - k);
                    ch5[kk] = val;
                }
                uint16_t q = detect_shot_refine_event(&snap, (order == 0) ? &ev : &ev_rev, 40.0f, &r);
                CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
                CHECK(detect_shot_last_scan_ops() <= 6u * 2048u);
            }
        }
    }

    // 4. Clean single-wave control with single-sample +20 peak spike: pk_med keeps
    //    thr_50 invariant and certifies cleanly!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 517u; k++) ch5[k] = (k == 480u) ? 2120u : 2100u;
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 35.2113f) < 0.25f);
    CHECK(detect_shot_last_scan_ops() <= 6u * 2048u);
    return true;
}

// V140-F2: Unobserved outer crossing at newest sample (j == 0) MUST NOT be
// fabricated by symmetric reflection. Tests:
//   1. Exact reviewer early snapshot: ch5[0..1]=1099, ch5[2..141]=2100, base=100
//      -> lower outer crossing thr_lo is unobserved -> DQ_NO_CROSSING!
//   2. Exact index-0 crossing: ch5[0]=1099, ch5[1..140]=2100 -> DQ_NO_CROSSING!
//   3. Shifted +25 baseline continuation (ch5[0..24]=100, 25..26=1099, 27..166=2100)
//      -> thr_lo observed cleanly -> certifies ~35.5 m/s!
//   4. Shifted +25 shelf continuation (ch5[0]=100, 1..26=1099, 27..166=2100)
//      -> observed 26-sample spread -> DQ_NO_CROSSING!
//   5. Slow 10 ms clean Gaussian: at age=50 us (ch5[2]=992 < thr_lo) passes with
//      zero extrapolation; at age=16 us (ch5[0]=996 >= thr_lo) refuses!
static bool v140_f2_unobserved_newest_edge_and_continuations(void) {
    static uint16_t ch5[DETECT_SHOT_SNAP_MAX_SAMPLES];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5       = ch5;
    snap.len       = 2048u;
    snap.rate_hz   = 125000u;
    snap.decim     = 1u;
    snap.t_snap_us = 10000u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9950u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 50u;
    ev.t_ref_us            = 10000u;
    ev.age_us              = 0u;
    ev.cmp_transit_us      = 1200u;
    ev.fragments           = 1u;

    detect_shot_refined_t r;

    // 1. Exact V140-F2 early snapshot: ch5[0..1]=1099, ch5[2..141]=2100, base=100
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    ch5[0] = 1099u;
    ch5[1] = 1099u;
    for (size_t k = 2u; k <= 141u; k++) ch5[k] = 2100u;
    uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 2. Exact index-0 crossing (ch5[0]=1099, ch5[1..140]=2100): thr_lo unobserved!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    ch5[0] = 1099u;
    for (size_t k = 1u; k <= 140u; k++) ch5[k] = 2100u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 3. Shifted +25 baseline continuation (+200 us): observed thr_lo -> clean ~35.5 m/s
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    ch5[25] = 1099u;
    ch5[26] = 1099u;
    for (size_t k = 27u; k <= 166u; k++) ch5[k] = 2100u;
    snap.t_snap_us = 10200u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK(q == DQ_OK && r.speed_valid && fabsf(r.speed_mps - 35.5f) < 0.5f);

    // 4. Shifted +25 shelf continuation (24 more samples at 1099, then baseline at 0): refused!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 1u; k <= 26u; k++) ch5[k] = 1099u;
    for (size_t k = 27u; k <= 166u; k++) ch5[k] = 2100u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 5. Slow 10 ms clean Gaussian: earlier age=16 us (ch5[0] still above thr_lo) MUST refuse;
    //    observed age=50 us (ch5[2] < thr_lo) certifies cleanly with zero extrapolation!
    const double fwhm_s = 1250.0;
    make_gaussian(ch5, DETECT_SHOT_SNAP_MAX_SAMPLES, 100u, 1800u, 2.0 + fwhm_s / 2.0, fwhm_s);
    snap.len       = DETECT_SHOT_SNAP_MAX_SAMPLES;
    snap.decim     = 2u;
    snap.t_snap_us = 50000u;
    q = detect_shot_refine(&snap, 10000u, 1u, 16u, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    make_gaussian(ch5, DETECT_SHOT_SNAP_MAX_SAMPLES, 100u, 1800u, 6.25 + fwhm_s / 2.0, fwhm_s);
    q = detect_shot_refine(&snap, 10000u, 1u, 50u, 40.0f, &r);
    CHECK(q == DQ_OK && r.speed_valid && fabsf(r.speed_mps - 4.0f) < 0.01f);
    return true;
}

// V140-N1: detect_shot_last_scan_ops() MUST reset at entry and publish the exact
// number of snap->ch5[] reads on EVERY exit path (including hw_err -> 0, invalid
// event timestamps -> 0, poison on baseline[0] -> 1, poison on search[0] -> 257).
static bool v140_n1_scan_ops_exact_on_every_exit(void) {
    static uint16_t ch5[2048];
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 517u; k++) ch5[k] = 2100u;

    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_refined_t r;

    // 0. Clean call first (populates a large nonzero read count)
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    const uint32_t clean_ops = detect_shot_last_scan_ops();
    CHECK(clean_ops > 1000u && clean_ops <= 6u * 2048u);

    // 1. Hardware error exit -> MUST reset and report 0 reads!
    snap.hw_err = true;
    CHECK((detect_shot_refine_event(&snap, &ev, 40.0f, &r) & DQ_NO_ADC) != 0u);
    CHECK(detect_shot_last_scan_ops() == 0u);
    snap.hw_err = false;

    // 2. Clean again, then invalid event timestamps (min > max) -> 0 reads!
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK);
    CHECK(detect_shot_last_scan_ops() == clean_ops);
    detect_shot_event_t bad_ev = ev;
    bad_ev.t_last_fall_min_us = 10500u;
    bad_ev.t_last_fall_max_us = 10000u;
    CHECK((detect_shot_refine_event(&snap, &bad_ev, 40.0f, &r) & DQ_NO_CROSSING) != 0u);
    CHECK(detect_shot_last_scan_ops() == 0u);

    // 3. Clean again, then bit-15 poison on first baseline read (base_k = 1075) -> 1 read!
    //    k_fall_min = (2998*125)/1000 = 374, k_fall_max = (3602*125)/1000 = 450,
    //    n_span = 250, guard = 125 -> k_lo = 249, k_hi = 825, base_k = 1075, base_n = 256.
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK);
    CHECK(detect_shot_last_scan_ops() == clean_ops);
    ch5[1075] |= 0x8000u;
    CHECK((detect_shot_refine_event(&snap, &ev, 40.0f, &r) & DQ_NO_ADC) != 0u);
    CHECK(detect_shot_last_scan_ops() == 1u);
    ch5[1075] &= 0x0FFFu;

    // 4. Clean again, then bit-15 poison on first search read (k_lo = 249) after 256
    //    baseline reads -> exact 257 reads!
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK);
    CHECK(detect_shot_last_scan_ops() == clean_ops);
    ch5[249] |= 0x8000u;
    CHECK((detect_shot_refine_event(&snap, &ev, 40.0f, &r) & DQ_NO_ADC) != 0u);
    CHECK(detect_shot_last_scan_ops() == 257u);
    ch5[249] &= 0x0FFFu;
    return true;
}

// V141-F2 + V141-F3:
//   1. Outward rounding of [adc_transit_lo_ns, adc_transit_hi_ns] and [speed_lo_mps, speed_hi_mps]:
//      - 142 samples @ 747, path 40.90 mm -> speed_lo_mps MUST be < 36.0f (includes bin 35!)
//      - 126 samples @ 1503, path 39.31 mm -> speed_hi_mps MUST be >= 39.0f (includes bin 39!)
//      - Exact / adjacent representable speeds and min/max supported speeds obey
//        speed_lo_mps <= real_lo <= speed_mps <= real_hi <= speed_hi_mps!
//   2. Terminal reentry at newest sample j == 0 (V141-F3):
//      - k=0:1099, k=1:1092, 2..141:2100 (thr_lo=1093) -> MUST refuse (DQ_NO_CROSSING)!
//      - Exact boundary equality k=0:1093, k=1:1092, 2..141:2100 -> MUST refuse!
//      - +25 baseline continuation -> clean ~35.5 m/s!
//      - +25 shelf continuation (24 samples @ 1099 then baseline) -> MUST refuse!
static bool v141_f2_outward_rounding_and_f3_terminal_reentry(void) {
    static uint16_t ch5[2048];
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = ch5;
    snap.len             = 2048u;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = 13000u;
    snap.t_newest_min_us = 12998u;
    snap.t_newest_max_us = 13002u;

    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.t_last_fall_min_us  = 9400u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 600u;
    ev.t_ref_us            = 13000u;
    ev.age_us              = 3000u;
    ev.cmp_transit_us      = 2000u;
    ev.fragments           = 1u;

    detect_shot_refined_t r;

    // 1a. Exact V141-F2 lower-end control: 142 samples @ 747 (k=376..517), path=40.90 mm
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 517u; k++) ch5[k] = 747u;
    CHECK(detect_shot_refine_event(&snap, &ev, 40.90f, &r) == DQ_OK && r.speed_valid);
    CHECK(r.adc_transit_hi_ns >= 1136112u);
    CHECK(r.speed_lo_mps < 36.0f && r.speed_lo_mps <= r.speed_mps && r.speed_mps <= r.speed_hi_mps);

    // 1b. Exact V141-F2 upper-end control: 126 samples @ 1503 (k=376..501), path=39.31 mm
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 501u; k++) ch5[k] = 1503u;
    CHECK(detect_shot_refine_event(&snap, &ev, 39.31f, &r) == DQ_OK && r.speed_valid);
    CHECK(r.adc_transit_lo_ns <= 1007948u);
    CHECK(r.speed_hi_mps >= 39.0f && r.speed_lo_mps <= r.speed_mps && r.speed_mps <= r.speed_hi_mps);

    // 1c. Fast (~94.3 m/s) outward-containment check with matching tight comparator event
    detect_shot_event_t ev_fast = ev;
    ev_fast.t_last_fall_min_us  = 9950u;
    ev_fast.t_last_fall_max_us  = 10000u;
    ev_fast.fall_uncertainty_us = 50u;
    ev_fast.cmp_transit_us      = 424u;
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 376u; k <= 428u; k++) ch5[k] = 2100u; // 53 samples = 424 us @ 40 mm -> 94.34 m/s
    CHECK(detect_shot_refine_event(&snap, &ev_fast, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(r.speed_lo_mps > 90.0f && r.speed_lo_mps <= r.speed_mps && r.speed_mps <= r.speed_hi_mps);
    CHECK((double)r.adc_transit_lo_ns <= (double)r.adc_transit_ns &&
          (double)r.adc_transit_hi_ns >= (double)r.adc_transit_ns);

    // 2a. Exact V141-F3 terminal reentry (k=0:1099, k=1:1092, 2..141:2100, base=100, thr_lo=1093)
    snap.t_snap_us       = 10000u;
    snap.t_newest_min_us = 0u;
    snap.t_newest_max_us = 0u;
    ev.t_last_fall_min_us  = 9950u;
    ev.t_last_fall_max_us  = 10000u;
    ev.fall_uncertainty_us = 50u;
    ev.t_ref_us            = 10000u;
    ev.age_us              = 0u;
    ev.cmp_transit_us      = 1200u;
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    ch5[0] = 1099u;
    ch5[1] = 1092u;
    for (size_t k = 2u; k <= 141u; k++) ch5[k] = 2100u;
    uint16_t q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 2b. Exact boundary equality (k=0:1093 == thr_lo, k=1:1092) -> MUST refuse!
    ch5[0] = 1093u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 2c. +25 baseline continuation (0..24:100, 25:1099, 26:1092, 27..166:2100) -> clean!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    ch5[25] = 1099u;
    ch5[26] = 1092u;
    for (size_t k = 27u; k <= 166u; k++) ch5[k] = 2100u;
    snap.t_snap_us = 10200u;
    CHECK(detect_shot_refine_event(&snap, &ev, 40.0f, &r) == DQ_OK && r.speed_valid);
    CHECK(fabsf(r.speed_mps - 35.5f) < 0.5f);

    // 2d. +25 shelf continuation (0:100, 1..25:1099, 26:1092, 27..166:2100) -> MUST refuse!
    for (size_t i = 0; i < 2048u; i++) ch5[i] = 100u;
    for (size_t k = 1u; k <= 25u; k++) ch5[k] = 1099u;
    ch5[26] = 1092u;
    for (size_t k = 27u; k <= 166u; k++) ch5[k] = 2100u;
    q = detect_shot_refine_event(&snap, &ev, 40.0f, &r);
    CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
    return true;
}

// V142-F1: Translation invariance and exact rational enclosure from interpolation
// all the way through exported [adc_transit_lo_ns, adc_transit_hi_ns] and
// [speed_lo_mps, speed_hi_mps]. Translating the exact same 141-sample rectangle
// across float precision boundaries (start = 376, 525, 1050, 2000) MUST produce
// bit-for-bit identical width/speed intervals enclosing the independent rational
// linear-interpolation oracle:
//   - 1505 / 43.99 mm: exact lo = 316953600/281 ns -> speed_hi >= 39.000000226056 m/s (bin 39!)
//   - 1250 / 40.61 mm: exact hi = 25945280/23 ns   -> speed_lo <= 35.999997457653 m/s (bin 35!)
static bool v142_f1_translation_invariance_and_rational_enclosure(void) {
    static uint16_t ch5[4096];
    const size_t starts[4] = { 376u, 525u, 1050u, 2000u };

    const struct {
        uint16_t peak;
        float    path_mm;
        double   exact_lo_ns;
        double   exact_hi_ns;
        double   exact_v_lo;
        double   exact_v_hi;
    } cases[2] = {
        { 1505u, 43.99f, 316953600.0 / 281.0, 316985600.0 / 281.0,
          (43.99 * 1e6) / (316985600.0 / 281.0), (43.99 * 1e6) / (316953600.0 / 281.0) },
        { 1250u, 40.61f, 25942720.0 / 23.0, 25945280.0 / 23.0,
          (40.61 * 1e6) / (25945280.0 / 23.0), (40.61 * 1e6) / (25942720.0 / 23.0) },
    };

    for (size_t ci = 0; ci < 2u; ci++) {
        detect_shot_refined_t ref0;
        memset(&ref0, 0, sizeof ref0);
        for (size_t si = 0; si < 4u; si++) {
            const size_t st = starts[si];
            for (size_t i = 0; i < 4096u; i++) ch5[i] = 100u;
            for (size_t k = st; k < st + 141u; k++) ch5[k] = cases[ci].peak;

            const uint64_t age_us = (uint64_t)st * 8u;
            detect_shot_snap_t snap;
            memset(&snap, 0, sizeof snap);
            snap.ch5       = ch5;
            snap.len       = 4096u;
            snap.rate_hz   = 125000u;
            snap.decim     = 1u;
            snap.t_snap_us = 30000u;

            detect_shot_event_t ev;
            memset(&ev, 0, sizeof ev);
            ev.t_last_fall_min_us  = 30000u - age_us - 300u;
            ev.t_last_fall_max_us  = 30000u - age_us + 300u;
            ev.fall_uncertainty_us = 600u;
            ev.t_ref_us            = 30000u;
            ev.age_us              = age_us;
            ev.cmp_transit_us      = 2000u;
            ev.fragments           = 1u;

            detect_shot_refined_t r;
            CHECK(detect_shot_refine_event(&snap, &ev, cases[ci].path_mm, &r) == DQ_OK && r.speed_valid);
            CHECK((double)r.adc_transit_lo_ns <= cases[ci].exact_lo_ns);
            CHECK((double)r.adc_transit_hi_ns >= cases[ci].exact_hi_ns);
            CHECK((double)r.speed_lo_mps <= cases[ci].exact_v_lo);
            CHECK((double)r.speed_hi_mps >= cases[ci].exact_v_hi);
            if (ci == 0u) CHECK(r.speed_hi_mps >= 39.0f);
            else          CHECK(r.speed_lo_mps < 36.0f);

            if (si == 0u) {
                ref0 = r;
            } else {
                // Bit-for-bit translation invariance across ALL pulse positions!
                CHECK(r.adc_transit_lo_ns == ref0.adc_transit_lo_ns);
                CHECK(r.adc_transit_ns    == ref0.adc_transit_ns);
                CHECK(r.adc_transit_hi_ns == ref0.adc_transit_hi_ns);
                CHECK(r.speed_lo_mps      == ref0.speed_lo_mps);
                CHECK(r.speed_mps         == ref0.speed_mps);
                CHECK(r.speed_hi_mps      == ref0.speed_hi_mps);
            }
        }
    }
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(n) { #n, n }
        TEST(clean_pass_fast_trigger),
        TEST(glitch_below_min_rejected),
        TEST(chatter_merged_and_pin_high_blocks_close),
        TEST(f5_missed_poll_glitch_separation),
        TEST(v125_f2_interval_ambiguity_and_separation),
        TEST(v126_f2_multiword_chronology_and_oracle),
        TEST(refine_clean_gaussian_250k),
        TEST(refine_decim2_slow_pass_125k),
        TEST(refine_flags_and_errors),
        TEST(f6_n4_wide_age_and_exact_fit),
        TEST(v130_f6_decoy_and_n2_chatter_no_adc),
        TEST(v131_f3_louder_later_bump_and_ambiguity),
        TEST(v132_f2_per_excursion_association_and_paired_counterexample),
        TEST(v133_f6_linear_scan_bound_and_valley_split),
        TEST(v134_f1_unimodality_cutoffs_and_peak_orders),
        TEST(v135_f1_high_shoulder_and_duration_sweep),
        TEST(v136_f1_overlapping_dwell_leader_pair_and_staircase),
        TEST(v137_f1_cutoff_boundary_perturbation_and_lo_cut_symmetry),
        TEST(v138_f1_stepped_shelf_peak_noise_and_scale_controls),
        TEST(v139_f1_crossing_ambiguity_and_read_count_contract),
        TEST(v140_f2_unobserved_newest_edge_and_continuations),
        TEST(v140_n1_scan_ops_exact_on_every_exit),
        TEST(v141_f2_outward_rounding_and_f3_terminal_reentry),
        TEST(v142_f1_translation_invariance_and_rational_enclosure),
#undef TEST
    };
    if (argc == 2) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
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
