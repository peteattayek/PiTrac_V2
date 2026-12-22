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

// Option B (1.67): Software Schmitt-trigger FSM unit & adversarial tests:
//   1. Threshold invariants (thr_low >= 32, thr_high >= thr_low + 32, base+thr_high < SAT).
//   2. Pre-arm quiet sync rejects already-in-curtain object until ch5 <= thr_low.
//   3. Sub-sample linear interpolation achieves < 2 us precision on 8 us samples.
//   4. Glitch rejection (< min_transit_us), chatter merge in QUIET_WAIT, and
//      hysteresis deadband (thr_low, thr_high) resetting quiet run.
//   5. Blocked beam (> 28 ms) discards and stays armed, recovering after quiet clear.
//   6. Sustained HPF_HOLD idle drift (both upward & downward) signals DSHOT_ADC_DRIFT_FAULT,
//      while brief sub-threshold dim pass (< 25 ms) does NOT false-trip drift fault.
//   7. Group gap, bit-15 poison, and detect_adc_note_overrun() fail closed cleanly.
static bool option_b_schmitt_fsm_core_and_adversarial(void) {
    detect_adc_fsm_t fsm;
    detect_adc_cfg_t cfg;
    detect_adc_cfg_default(&cfg);
    CHECK(cfg.thr_high_delta == 180u && cfg.thr_low_delta == 90u);
    CHECK(cfg.quiet_us == 50u && cfg.min_transit_us == 100u);

    // 1. Threshold invariants
    CHECK(detect_adc_thresholds_valid(10u, 180u, 90u));
    CHECK(detect_adc_thresholds_valid(10u, 64u, 32u));
    CHECK(!detect_adc_thresholds_valid(10u, 180u, 31u));        // thr_low < 32
    CHECK(!detect_adc_thresholds_valid(10u, 121u, 90u));        // hyst < 32
    CHECK(!detect_adc_thresholds_valid(3900u, 180u, 90u));      // base + thr_high == 4080 >= SAT
    CHECK(!detect_adc_init(&fsm, &cfg, 3900u));
    CHECK(!detect_adc_thresholds_valid(10u, 180u, UINT16_MAX));

    // 2. Pre-arm quiet sync: ball already in curtain at arm time (2000 codes) must NOT trigger!
    CHECK(detect_adc_init(&fsm, &cfg, 10u)); // thr_low=100, thr_high=190
    CHECK(fsm.state == DSHOT_ADC_SYNC_QUIET);
    static uint16_t buf[512];
    for (size_t i = 0u; i < 40u; i++) buf[i] = 2000u; // already high
    for (size_t i = 40u; i < 60u; i++) buf[i] = 10u;  // leaves curtain -> syncs to IDLE
    detect_shot_event_t ev;
    size_t consumed = 0u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 60u, 0u, 10000u, 10000u, 125000u, &ev, &consumed)
          == DSHOT_ADC_NONE);
    CHECK(consumed == 60u && fsm.state == DSHOT_ADC_IDLE && fsm.seq == 0u);

    // 3. Sub-sample linear interpolation accuracy (< 2 us from 8 us samples):
    //    Test fractional falling crossings alpha = {0.125, 0.25, 0.5, 0.75, 0.875}.
    const double alphas[] = { 0.125, 0.25, 0.5, 0.75, 0.875 };
    for (size_t ai = 0u; ai < sizeof(alphas) / sizeof(alphas[0]); ai++) {
        CHECK(detect_adc_init(&fsm, &cfg, 10u)); // thr_low = 100, thr_high = 190
        // Set up exact linear slope of 80 codes across 8 us straddling thr_low = 100:
        //   v_prev = 100 + alpha * 80, v_cur = 100 - (1 - alpha) * 80
        const uint16_t vp = (uint16_t)llround(100.0 + alphas[ai] * 80.0);
        const uint16_t vc = (uint16_t)llround(100.0 - (1.0 - alphas[ai]) * 80.0);
        buf[0] = 10u; // sync quiet
        for (size_t i = 1u; i <= 30u; i++) buf[i] = 500u; // 240 us pulse
        buf[30] = vp;
        buf[31] = vc;
        for (size_t i = 32u; i < 48u; i++) buf[i] = 10u; // quiet confirmation
        const uint64_t t0 = 50000u;
        CHECK(detect_adc_feed_batch(&fsm, buf, 48u, 0u, t0, t0, 125000u, &ev, &consumed)
              == DSHOT_ADC_EMITTED);
        const double true_fall = (double)(t0 + 30u * 8u) + alphas[ai] * 8.0;
        CHECK(fabs((double)ev.t_last_fall_est_us - true_fall) <= 1.0);
        CHECK((double)ev.t_last_fall_min_us <= true_fall && true_fall <= (double)ev.t_last_fall_max_us);
        // A monotone but curved analog edge can cross anywhere between these
        // same two measured codes; do not mistake the fitted point for proof.
        CHECK(ev.t_last_fall_min_us == t0 + 30u * 8u && ev.t_last_fall_max_us == t0 + 31u * 8u);
        CHECK(ev.fall_uncertainty_us == 8u);
        CHECK(ev.fragments == 1u && ev.cmp_transit_us >= 230u && ev.cmp_transit_us <= 250u);
        // Stops early at confirming sample (31 + 7 = 38 -> consumed == 39)!
        CHECK(consumed == 39u);
    }

    // 4a. Short glitch (< min_transit_us = 100 us) is rejected cleanly.
    CHECK(detect_adc_init(&fsm, &cfg, 10u));
    buf[0] = 10u;
    for (size_t i = 1u; i <= 8u; i++) buf[i] = 300u; // ~64 us < 100 us
    for (size_t i = 9u; i < 24u; i++) buf[i] = 10u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 24u, 0u, 10000u, 10000u, 125000u, &ev, NULL)
          == DSHOT_ADC_NONE);
    CHECK(fsm.glitches_rejected == 1u && fsm.seq == 0u && fsm.state == DSHOT_ADC_IDLE);

    // The identical 64 us glitch split across batches remains sub-minimum
    // when the second physical clock bracket is wider than the first.
    CHECK(detect_adc_init(&fsm, &cfg, 10u));
    CHECK(detect_adc_feed_batch(&fsm, buf, 6u, 0u, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(detect_adc_feed_batch(&fsm, buf + 6u, 18u, 6u, 10048u, 10148u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.glitches_rejected == 1u && fsm.seq == 0u);

    // Seventeen identical chatter fragments measure 17*8*(11+101)/161
    // = 94.609 us in total, not 17 individually rounded 6 us fragments.
    CHECK(detect_adc_init(&fsm, &cfg, 10u));
    buf[0] = 40u;
    for (size_t j = 0u; j < 17u; j++) { buf[1u+2u*j] = 201u; buf[2u+2u*j] = 40u; }
    for (size_t j = 35u; j < 45u; j++) buf[j] = 40u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 45u, 0u, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.glitches_rejected == 1u && fsm.seq == 0u);

    // 4b. Chatter merge inside QUIET_WAIT + deadband sample resetting quiet run!
    CHECK(detect_adc_init(&fsm, &cfg, 10u));
    size_t idx = 0u;
    buf[idx++] = 10u;                                        // sync quiet
    for (size_t i = 0u; i < 10u; i++) buf[idx++] = 400u;     // frag 1 (~80 us)
    for (size_t i = 0u; i < 4u;  i++) buf[idx++] = 10u;      // 32 us quiet (< 50 us)
    for (size_t i = 0u; i < 10u; i++) buf[idx++] = 400u;     // frag 2 (~80 us -> total ~160 us >= 100)
    for (size_t i = 0u; i < 5u;  i++) buf[idx++] = 10u;      // 40 us quiet (< 50 us)
    buf[idx++] = 140u;                                       // hysteresis deadband (100 < 140 < 190)!
    for (size_t i = 0u; i < 5u;  i++) buf[idx++] = 10u;      // only 32 us after deadband -> MUST NOT emit yet!
    CHECK(detect_adc_feed_batch(&fsm, buf, idx, 0u, 20000u, 20000u, 125000u, &ev, NULL)
          == DSHOT_ADC_NONE);
    CHECK(fsm.state == DSHOT_ADC_QUIET_WAIT && fsm.fragments == 2u && fsm.seq == 0u);
    // 4 more quiet samples finish the uninterrupted 56 us quiet run -> emits merged pass!
    uint16_t tail[4] = { 10u, 10u, 10u, 10u };
    CHECK(detect_adc_feed_batch(&fsm, tail, 4u, idx, 20000u + idx * 8u, 20000u + idx * 8u,
                                125000u, &ev, NULL) == DSHOT_ADC_EMITTED);
    CHECK(ev.fragments == 2u && ev.cmp_transit_us >= 140u && ev.seq == 1u);

    // 5. Blocked beam (> DETECT_ADC_BLOCKED_MAX_US = 80 ms default, AND custom 28 ms)
    //    discards, enters BLOCKED_WAIT, stays armed, clears on quiet, then emits a clean pass!
    CHECK(detect_adc_init(&fsm, &cfg, 10u));
    CHECK(fsm.cfg.blocked_max_us == DETECT_ADC_BLOCKED_MAX_US && fsm.cfg.drift_blocks == DETECT_ADC_DRIFT_BLOCKS);
    uint64_t g = 0u;
    uint16_t q0[2] = { 10u, 10u };
    CHECK(detect_adc_feed_batch(&fsm, q0, 2u, g, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    g += 2u;
    for (size_t i = 0u; i < 256u; i++) buf[i] = 1500u;
    for (int b = 0; b < 40; b++) { // 40 * 256 = 10,240 samples = 81.92 ms > 80 ms default
        CHECK(detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                    125000u, &ev, NULL) == DSHOT_ADC_NONE);
        g += 256u;
    }
    CHECK(fsm.state == DSHOT_ADC_BLOCKED_WAIT && fsm.blocked_discarded == 1u && fsm.seq == 0u);
    // Clear with 12 quiet samples (96 us > 50 us): returns cleanly to IDLE!
    for (size_t i = 0u; i < 12u; i++) buf[i] = 10u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 12u, g, 10000u + g * 8u, 10000u + g * 8u,
                                125000u, &ev, NULL) == DSHOT_ADC_NONE);
    g += 12u;
    CHECK(fsm.state == DSHOT_ADC_IDLE);
    // Real pass right after clear triggers cleanly!
    for (size_t i = 0u; i < 20u; i++) buf[i] = 600u;
    for (size_t i = 20u; i < 32u; i++) buf[i] = 10u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 32u, g, 10000u + g * 8u, 10000u + g * 8u,
                                125000u, &ev, NULL) == DSHOT_ADC_EMITTED);
    CHECK(ev.seq == 1u);

    // 5b. 1.73: Custom blocked_max_us = 28,000 us still trips BLOCKED_WAIT at 30.72 ms,
    //     while out-of-range blocked_max_us / drift_blocks fail detect_adc_init() cleanly!
    {
        detect_adc_cfg_t c28 = cfg;
        c28.blocked_max_us = 1999u; CHECK(!detect_adc_init(&fsm, &c28, 10u));
        c28.blocked_max_us = 100001u; CHECK(!detect_adc_init(&fsm, &c28, 10u));
        c28.blocked_max_us = 28000u;
        c28.drift_blocks = 4u; CHECK(!detect_adc_init(&fsm, &c28, 10u));
        c28.drift_blocks = 251u; CHECK(!detect_adc_init(&fsm, &c28, 10u));
        c28.drift_blocks = 25u;
        CHECK(detect_adc_init(&fsm, &c28, 10u));
        uint64_t g2 = 0u;
        CHECK(detect_adc_feed_batch(&fsm, q0, 2u, g2, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
        g2 += 2u;
        for (size_t i = 0u; i < 256u; i++) buf[i] = 1500u;
        for (int b = 0; b < 15; b++) { // 30.72 ms > 28 ms
            CHECK(detect_adc_feed_batch(&fsm, buf, 256u, g2, 10000u + g2 * 8u, 10000u + g2 * 8u,
                                        125000u, &ev, NULL) == DSHOT_ADC_NONE);
            g2 += 256u;
        }
        CHECK(fsm.state == DSHOT_ADC_BLOCKED_WAIT && fsm.blocked_discarded == 1u);
    }

    // A 27.5 ms pass ended before the 28 ms ceiling; a 2 ms quiet window
    // must not turn it into a >28 ms blocked beam while it is already low.
    cfg.quiet_us = 2000u;
    cfg.blocked_max_us = 28000u;
    CHECK(detect_adc_init(&fsm, &cfg, 10u));
    g = 0u; buf[0] = 10u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 1u, g++, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    for (size_t j = 0u; j < 256u; j++) buf[j] = 500u;
    while (g < 3440u) {
        size_t n = (3440u - g < 256u) ? (size_t)(3440u - g) : 256u;
        CHECK(detect_adc_feed_batch(&fsm, buf, n, g, 10000u + g*8u, 10000u + g*8u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
        g += n;
    }
    for (size_t j = 0u; j < 256u; j++) buf[j] = 10u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g*8u, 10000u + g*8u, 125000u, &ev, NULL) == DSHOT_ADC_EMITTED);
    CHECK(fsm.blocked_discarded == 0u && ev.cmp_transit_us > 27000u);
    detect_adc_cfg_default(&cfg);

    // 6a. Brief sub-threshold dim pass (75 codes above base for 20 ms = 10 blocks < 25)
    //     MUST NOT false-trip HPF_HOLD drift fault!
    CHECK(detect_adc_init(&fsm, &cfg, 100u)); // drift_limit = 3/4 * 90 = 67 codes
    g = 0u;
    buf[0] = 100u; // transitions SYNC_QUIET -> IDLE
    CHECK(detect_adc_feed_batch(&fsm, buf, 1u, g, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    g += 1u;
    for (size_t i = 0u; i < 256u; i++) buf[i] = 100u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    g += 256u;
    for (size_t i = 0u; i < 256u; i++) buf[i] = 175u; // +75 >= 67, < thr_high 280
    for (int b = 0; b < 10; b++) {
        CHECK(detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                    125000u, &ev, NULL) == DSHOT_ADC_NONE);
        g += 256u;
    }
    for (size_t i = 0u; i < 256u; i++) buf[i] = 100u; // returns to baseline -> resets counter!
    CHECK(detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                125000u, &ev, NULL) == DSHOT_ADC_NONE);
    g += 256u;
    CHECK(fsm.drift_faults == 0u && fsm.idle_drift_blks == 0u);

    // 6b. Sustained upward drift (+75 codes for 25 blocks = 51.2 ms) -> DSHOT_ADC_DRIFT_FAULT!
    for (size_t i = 0u; i < 256u; i++) buf[i] = 175u;
    detect_adc_step_t st = DSHOT_ADC_NONE;
    for (int b = 0; b < 30 && st == DSHOT_ADC_NONE; b++) {
        st = detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                   125000u, &ev, NULL);
        g += 256u;
    }
    CHECK(st == DSHOT_ADC_DRIFT_FAULT && fsm.drift_faults == 1u);

    // 6c. Sustained downward drift (base=200 -> 125, -75 codes for 25 blocks) -> DSHOT_ADC_DRIFT_FAULT!
    CHECK(detect_adc_init(&fsm, &cfg, 200u));
    g = 0u;
    for (size_t i = 0u; i < 256u; i++) buf[i] = 200u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    g += 256u;
    for (size_t i = 0u; i < 256u; i++) buf[i] = 125u;
    st = DSHOT_ADC_NONE;
    for (int b = 0; b < 30 && st == DSHOT_ADC_NONE; b++) {
        st = detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                   125000u, &ev, NULL);
        g += 256u;
    }
    CHECK(st == DSHOT_ADC_DRIFT_FAULT && fsm.drift_faults == 1u);

    // 7. Group gap and bit-15 poison fail closed mid-pulse -> SYNC_QUIET, 0 shots!
    CHECK(detect_adc_init(&fsm, &cfg, 10u));
    buf[0] = 10u;
    for (size_t i = 1u; i < 20u; i++) buf[i] = 500u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 20u, 0u, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.state == DSHOT_ADC_IN_PULSE);
    // Group jump (expected 20, pass 50) followed by quiet samples: must NOT emit!
    for (size_t i = 0u; i < 16u; i++) buf[i] = 10u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 16u, 50u, 10400u, 10400u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.overruns == 1u && fsm.seq == 0u && fsm.state == DSHOT_ADC_IDLE);
    // Bit-15 poison mid-pulse -> fails closed to SYNC_QUIET!
    buf[0] = 500u; buf[1] = 500u; buf[2] = 0x8000u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 3u, 66u, 10528u, 10528u, 125000u, &ev, &consumed) == DSHOT_ADC_NONE);
    CHECK(consumed == 3u && fsm.overruns == 2u && fsm.state == DSHOT_ADC_SYNC_QUIET);
    return true;
}

// A clipped estimate can be reported but does not bound the hidden peak.
static bool no_planning_interval(const detect_shot_refined_t *r) {
    return r->adc_transit_lo_ns == 0u && r->adc_transit_hi_ns == 0u &&
           r->speed_lo_mps == 0.0f && r->speed_hi_mps == 0.0f;
}

// Option B (1.67): Clipped-flank 4:1 Gaussian FWHM speed recovery across
// 5..100 m/s & 4500..50000 amplitudes, headroom fallback, and adversarial rejections.
static bool option_b_clipped_fwhm_recovery_and_adversarial(void) {
    static uint16_t ch5[4096];
    const uint32_t rate = 125000u; // 8 us/sample
    const float path_mm = 41.0f;

    // 1. Speed & amplitude sweep (5..100 m/s, amp 4500..50000 -> up to 12x saturated!):
    const float speeds[] = { 5.0f, 20.0f, 42.0f, 80.0f, 100.0f };
    const double amps[]  = { 4500.0, 8000.0, 20000.0, 50000.0 };
    for (size_t si = 0u; si < sizeof(speeds) / sizeof(speeds[0]); si++) {
        const double true_fwhm_us = ((double)path_mm / (double)speeds[si]) * 1000.0;
        const double true_fwhm_s  = true_fwhm_us / 8.0;
        const double sigma_s      = true_fwhm_s / (2.0 * sqrt(2.0 * log(2.0)));
        for (size_t ai = 0u; ai < sizeof(amps) / sizeof(amps[0]); ai++) {
            const double half_tail = sigma_s * sqrt(2.0 * log(amps[ai] / 90.0));
            const double fall_k    = 12.0; // ~96 us after falling thr_low
            const double center_k  = fall_k + half_tail;
            for (size_t k = 0u; k < 4096u; k++) {
                double d = ((double)k - center_k) / sigma_s;
                double v = 10.0 + amps[ai] * exp(-0.5 * d * d);
                if (v > 4095.0) v = 4095.0;
                ch5[k] = (uint16_t)llround(v);
            }
            const double rise_tail = sigma_s * sqrt(2.0 * log(amps[ai] / 180.0));
            const uint32_t cmp_us  = (uint32_t)llround((half_tail + rise_tail) * 8.0);
            detect_shot_snap_t snap;
            memset(&snap, 0, sizeof snap);
            snap.ch5 = ch5; snap.len = 4093u; snap.rate_hz = rate; snap.decim = 1u;
            snap.t_snap_us = 100000u; snap.t_newest_min_us = 99992u; snap.t_newest_max_us = 100000u;
            detect_shot_event_t ev;
            memset(&ev, 0, sizeof ev);
            ev.t_last_fall_min_us  = 99996u - (uint64_t)llround(fall_k * 8.0) - 4u;
            ev.t_last_fall_max_us  = 99996u - (uint64_t)llround(fall_k * 8.0) + 4u;
            ev.fall_uncertainty_us = 8u;
            ev.t_ref_us            = 100000u;
            ev.age_us              = (uint64_t)llround(fall_k * 8.0);
            ev.cmp_transit_us      = cmp_us;
            ev.fragments           = 1u;

            detect_shot_refined_t r;
            const uint16_t q = detect_shot_refine_event(&snap, &ev, path_mm, &r);
            CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) == 0u && r.speed_valid);
            CHECK(r.adc_sat_samples >= 2u);
            CHECK(fabsf(r.speed_mps - speeds[si]) / speeds[si] < 0.015f);
            CHECK(fabs((double)r.adc_transit_ns / 1000.0 - true_fwhm_us) < 0.015 * true_fwhm_us);
            CHECK(no_planning_interval(&r));
            CHECK(abs(r.adc_asym_q8) <= 3);
            CHECK(detect_shot_last_scan_ops() <= 6u * snap.len);
        }
    }

    // 2. Headroom fallback across baselines: 10 (800/3200), 900 (600/2400), 1700 (400/1600),
    //    and 2400 (insufficient headroom -> fails closed with DQ_SATURATED | DQ_NO_CROSSING!).
    const uint16_t bases[] = { 10u, 900u, 1700u, 2400u };
    for (size_t bi = 0u; bi < sizeof(bases) / sizeof(bases[0]); bi++) {
        make_gaussian(ch5, 2048u, bases[bi], 10000u, 300.0, 125.0); // 41 mm / 1000 us = 41 m/s
        detect_shot_snap_t snap;
        memset(&snap, 0, sizeof snap);
        snap.ch5 = ch5; snap.len = 2048u; snap.rate_hz = rate; snap.decim = 1u;
        snap.t_snap_us = 100000u;
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, 2000u, 1u, 1200u, path_mm, &r);
        CHECK((q & DQ_SATURATED) != 0u);
        if (bases[bi] <= 1700u) {
            CHECK((q & DQ_NO_CROSSING) == 0u && r.speed_valid);
            CHECK(fabsf(r.speed_mps - 41.0f) < 0.5f && no_planning_interval(&r));
            // A diagnostic-only speed still needs a calibrated path and a
            // healthy snapshot. Clipping is not permission to bypass either.
            CHECK(detect_shot_refine(&snap, 2000u, 1u, 1200u, 0.0f, &r) & DQ_SATURATED);
            CHECK(r.adc_transit_ns > 0u && !r.speed_valid && r.speed_mps == 0.0f && no_planning_interval(&r));
            snap.lapped = true;
            CHECK(detect_shot_refine(&snap, 2000u, 1u, 1200u, path_mm, &r) & DQ_RING_LAPPED);
            CHECK(!r.speed_valid && r.speed_mps == 0.0f && no_planning_interval(&r));
        } else {
            CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid);
        }
    }

    // 3. Adversarial rejections (ALL MUST fail closed with DQ_SATURATED | DQ_NO_CROSSING, !speed_valid):
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5 = ch5; snap.len = 2048u; snap.rate_hz = rate; snap.decim = 1u; snap.t_snap_us = 100000u;
    detect_shot_refined_t r;

    // 3a. Clipped square wave (vertical flanks -> w1 == w2, < 2 flank samples):
    for (size_t k = 0u; k < 2048u; k++) ch5[k] = (k >= 150u && k <= 350u) ? 4095u : 10u;
    uint16_t q = detect_shot_refine(&snap, 1600u, 1u, 1200u, path_mm, &r);
    CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 3b. Double-peak saturated waveform (valley dip to 2000 between two 4095 plateaus -> sat_broken):
    make_gaussian(ch5, 2048u, 10u, 10000u, 300.0, 125.0);
    for (size_t k = 290u; k <= 310u; k++) ch5[k] = 2000u;
    q = detect_shot_refine(&snap, 2000u, 1u, 1200u, path_mm, &r);
    CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 3c. Asymmetric one-flank-stretched clipped waveform:
    for (size_t k = 0u; k < 2048u; k++) {
        double sigma_use = (k < 300u) ? 53.0 : 180.0;
        double d = ((double)k - 300.0) / sigma_use;
        double v = 10.0 + 10000.0 * exp(-0.5 * d * d);
        if (v > 4095.0) v = 4095.0;
        ch5[k] = (uint16_t)llround(v);
    }
    q = detect_shot_refine(&snap, 3200u, 1u, 1200u, path_mm, &r);
    CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 3d. Stepped shelf inside [L1, L2] (distorts mid-flank wmid^2 vs (w1^2+w2^2)/2):
    for (size_t k = 0u; k < 2048u; k++) ch5[k] = 10u;
    for (size_t k = 150u; k <= 450u; k++) {
        if (k >= 220u && k <= 380u) ch5[k] = 4095u;
        else if ((k >= 210u && k < 220u) || (k > 380u && k <= 390u)) ch5[k] = 3210u;
        else ch5[k] = 1000u; // long flat shelf below Lmid = 1610 -> wmid collapses to w2!
    }
    q = detect_shot_refine(&snap, 2400u, 1u, 1200u, path_mm, &r);
    CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // A reversal between the two flank levels cannot certify a monotone limb,
    // even if it is smaller than the baseline excursion dip tolerance.
    make_gaussian(ch5, 2048u, 10u, 10000u, 300.0, 125.0);
    size_t limb = 0u;
    while (limb < 300u && ch5[limb] < 2100u) limb++;
    CHECK(limb > 0u && limb < 300u);
    ch5[limb] = (uint16_t)(ch5[limb - 1u] - 12u);
    q = detect_shot_refine(&snap, 2000u, 1u, 1200u, path_mm, &r);
    CHECK((q & (DQ_SATURATED | DQ_NO_CROSSING)) == (DQ_SATURATED | DQ_NO_CROSSING) && !r.speed_valid);

    // Smooth, symmetric but linear flanks. Their 2:1 midpoint contradicts
    // the Gaussian width law even though the 4:1 radicand alone is positive.
    for (size_t j = 0u; j < 2048u; j++) {
        double h = 20000.0 - 100.0 * fabs((double)j - 300.0);
        ch5[j] = (uint16_t)(h > 4085.0 ? 4095.0 : h > 0.0 ? 10.0 + h : 10.0);
    }
    q = detect_shot_refine(&snap, 3200u, 1u, 840u, path_mm, &r);
    CHECK((q & (DQ_SATURATED | DQ_NO_CROSSING)) == (DQ_SATURATED | DQ_NO_CROSSING) && !r.speed_valid);

    // A clipped excursion at the search edge cannot be certified by the
    // 50% width of a clean but unrelated, otherwise eligible bump.
    make_gaussian(ch5, 2048u, 10u, 2000u, 300.0, 100.0);
    ch5[130] = 4095u; ch5[131] = 4095u;
    q = detect_shot_refine(&snap, 2000u, 1u, 1600u, path_mm, &r);
    CHECK((q & (DQ_SATURATED | DQ_NO_CROSSING)) == (DQ_SATURATED | DQ_NO_CROSSING) && !r.speed_valid);

    // A flat shelf *between* measurement levels need not spoil the midpoint
    // check. Below half-height it does not change the actual Gaussian FWHM,
    // but extending it through L1 moves just the outer crossing(s). Require
    // fallback rather than a confident wrong speed, with and without noise.
    const double fast_sigma = (41000.0 / 90.0 / 8.0) / sqrt(8.0 * log(2.0));
    const double fast_center = 12.0 + fast_sigma * sqrt(2.0 * log(10000.0 / 90.0));
    const double outer_k = fast_sigma * sqrt(2.0 * log(10000.0 / 800.0));
    const uint32_t fast_us = (uint32_t)llround(fast_sigma * 8.0 *
        (sqrt(2.0 * log(10000.0 / 180.0)) + sqrt(2.0 * log(10000.0 / 90.0))));
    for (unsigned noise = 0u; noise <= 3u; noise += 3u) {
        for (unsigned side = 0u; side < 4u; side++) { // neither, newer, older, both
            for (size_t j = 0u; j < snap.len; j++) {
                const double d = (double)j - fast_center;
                double h = 10000.0 * exp(-0.5 * d * d / (fast_sigma * fast_sigma));
                if ((side & (d < 0.0 ? 1u : 2u)) && fabs(d) <= outer_k + 2.0 && h <= 1050.0)
                    h = 1050.0;
                const double jitter = (j & 1u) ? (double)noise : -(double)noise;
                ch5[j] = (uint16_t)llround(fmin(4095.0, 75.0 + h + jitter));
            }
            q = detect_shot_refine(&snap, fast_us, 1u, 96u, path_mm, &r);
            CHECK(q & DQ_SATURATED);
            if (side == 0u) {
                CHECK(r.speed_valid && fabsf(r.speed_mps - 90.0f) < 1.0f && no_planning_interval(&r));
            } else {
                CHECK((q & DQ_NO_CROSSING) && !r.speed_valid);
            }
        }
    }

    // 3e. Window-edge clipped (bump still above L1 at ch5[0]):
    make_gaussian(ch5, 2048u, 10u, 10000u, 50.0, 125.0);
    q = detect_shot_refine(&snap, 2000u, 1u, 50u, path_mm, &r);
    CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) != 0u && !r.speed_valid);

    // 4. Realistic 125 ksps SAR noise (+/-4 codes, base_span = 8 codes) on slow
    //    (4.2 m/s) and medium (10.0 m/s) clipped balls: noise-adaptive limb
    //    tolerance MUST recover accurate speed without 100% false rejection,
    //    while a genuine +16-code (> base_span) limb reversal STILL fails closed!
    const float noisy_speeds[2] = { 4.2f, 10.0f };
    for (size_t ni = 0u; ni < 2u; ni++) {
        const double fwhm_s = (((double)path_mm / (double)noisy_speeds[ni]) * 1000.0) / 8.0;
        const double sig_s  = fwhm_s / (2.0 * sqrt(2.0 * log(2.0)));
        const double h_tail = sig_s * sqrt(2.0 * log(10000.0 / 90.0));
        const double c_k    = 12.0 + h_tail;
        const uint32_t cmp_u = (uint32_t)llround(2.0 * h_tail * 8.0);
        uint32_t lcg = 0x13579BDFu + (uint32_t)ni * 97u;
        for (size_t k = 0u; k < 4096u; k++) {
            lcg = lcg * 1664525u + 1013904223u;
            const int jitter = (int)((lcg >> 24) % 9u) - 4; // [-4, +4] -> base_span = 8
            double d = ((double)k - c_k) / sig_s;
            double v = 12.0 + 10000.0 * exp(-0.5 * d * d) + (double)jitter;
            if (v < 0.0) v = 0.0;
            if (v > 4095.0) v = 4095.0;
            ch5[k] = (uint16_t)llround(v);
        }
        detect_shot_snap_t nsnap;
        memset(&nsnap, 0, sizeof nsnap);
        nsnap.ch5 = ch5; nsnap.len = 3840u; nsnap.rate_hz = rate; nsnap.decim = 1u;
        nsnap.t_snap_us = 200000u; nsnap.t_newest_min_us = 199992u; nsnap.t_newest_max_us = 200000u;
        detect_shot_event_t nev;
        memset(&nev, 0, sizeof nev);
        nev.t_last_fall_min_us  = 199996u - 96u - 4u;
        nev.t_last_fall_max_us  = 199996u - 96u + 4u;
        nev.fall_uncertainty_us = 8u;
        nev.t_ref_us            = 200000u;
        nev.age_us              = 100u;
        nev.cmp_transit_us      = cmp_u;
        nev.fragments           = 1u;
        q = detect_shot_refine_event(&nsnap, &nev, path_mm, &r);
        CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) == 0u && r.speed_valid);
        CHECK(fabsf(r.speed_mps - noisy_speeds[ni]) / noisy_speeds[ni] < 0.05f);
        CHECK(no_planning_interval(&r));

        // Inject a genuine +16-code reversal (> base_span = 8) inside [L1, L2]:
        // MUST fail closed!
        size_t ridx = 12u;
        while (ridx < 3800u && ch5[ridx] < 2100u) ridx++;
        CHECK(ridx > 14u && ridx < 3800u);
        ch5[ridx] = (uint16_t)(ch5[ridx - 1u] - 16u);
        q = detect_shot_refine_event(&nsnap, &nev, path_mm, &r);
        CHECK((q & (DQ_SATURATED | DQ_NO_CROSSING)) == (DQ_SATURATED | DQ_NO_CROSSING) && !r.speed_valid);
    }
    return true;
}

// Embedded real Board 5 optical waveforms from wp03_3c_waves.txt (15625 Hz = 64 us/sample):
//   - seq 24: unclipped pass (len 254, baseline 9, peak 2969, Board 5 adc_us = 4301 us)
//   - seq 28: heavily clipped pass (len 208, baseline 9, 71 saturated samples @ 4095,
//             naive clipped 50% was 5803 us; diagnostic 4:1 flank estimate ~3318 us)
static const uint16_t k_board5_seq24[254] = {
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
static const uint16_t k_board5_seq28[208] = {
    9u, 10u, 9u, 9u, 9u, 9u, 9u, 9u, 9u, 10u, 9u, 9u, 9u, 10u, 9u, 9u,
    9u, 10u, 9u, 9u, 9u, 9u, 9u, 9u, 9u, 10u, 9u, 9u, 9u, 9u, 9u, 9u,
    9u, 10u, 10u, 9u, 9u, 9u, 10u, 12u, 14u, 16u, 20u, 24u, 29u, 35u, 44u, 51u,
    65u, 79u, 96u, 120u, 150u, 182u, 224u, 274u, 328u, 394u, 464u, 547u, 640u, 740u, 849u, 968u,
    1095u, 1229u, 1374u, 1526u, 1683u, 1851u, 2025u, 2206u, 2395u, 2591u, 2794u, 2998u, 3216u, 3436u, 3666u, 3896u,
    4081u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u,
    4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u,
    4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u,
    4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u,
    4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4095u, 4064u, 3856u, 3631u, 3405u, 3186u, 2978u, 2773u, 2574u, 2383u,
    2198u, 2019u, 1849u, 1683u, 1524u, 1375u, 1232u, 1095u, 971u, 851u, 734u, 632u, 537u, 448u, 372u, 301u,
    237u, 185u, 139u, 97u, 66u, 39u, 17u, 9u, 9u, 10u, 9u, 9u, 9u, 9u, 9u, 9u,
    9u, 10u, 9u, 9u, 9u, 9u, 9u, 9u, 9u, 10u, 9u, 9u, 9u, 9u, 9u, 9u,
};

// Reconstruct 125 ksps (8x upsampled via linear interpolation + pre-ball baseline
// prefix) from a 15625 Hz Board 5 waveform, stream chronologically through the
// real software Schmitt FSM, then refine the newest-first snapshot via
// detect_shot_refine_event().
static bool run_board5_wave(const uint16_t *wave_15k, size_t n_15k,
                            bool expect_sat, double min_fwhm_us, double max_fwhm_us) {
    static uint16_t chrono[4096];
    static uint16_t snap_nf[4096];
    const size_t pre_pad = 1600u; // 12.8 ms of flat pre-ball baseline = 9
    size_t total = 0u;
    for (size_t i = 0u; i < pre_pad; i++) chrono[total++] = 9u;
    for (size_t i = 0u; i + 1u < n_15k && total + 8u <= 4096u; i++) {
        const int32_t a = (int32_t)wave_15k[i];
        const int32_t b = (int32_t)wave_15k[i + 1u];
        for (size_t sub = 0u; sub < 8u; sub++) {
            chrono[total++] = (uint16_t)(a + ((b - a) * (int32_t)sub) / 8);
        }
    }

    detect_adc_fsm_t fsm;
    detect_adc_cfg_t cfg;
    detect_adc_cfg_default(&cfg);
    CHECK(detect_adc_init(&fsm, &cfg, 9u));

    const uint64_t t0 = 100000u;
    detect_shot_event_t ev;
    memset(&ev, 0, sizeof ev);
    size_t consumed_total = 0u;
    bool emitted = false;
    for (size_t off = 0u; off < total; ) {
        const size_t chunk = ((total - off) > 256u) ? 256u : (total - off);
        size_t cons = 0u;
        const detect_adc_step_t st = detect_adc_feed_batch(
            &fsm, &chrono[off], chunk, (uint64_t)off,
            t0 + (uint64_t)off * 8u, t0 + (uint64_t)off * 8u + 4u,
            125000u, &ev, &cons);
        CHECK(st != DSHOT_ADC_DRIFT_FAULT);
        off += cons;
        if (st == DSHOT_ADC_EMITTED) {
            consumed_total = off;
            emitted = true;
            break;
        }
    }
    CHECK(emitted && ev.fragments == 1u && ev.seq == 1u); // zero chatter!

    // Build newest-first snapshot ending right at consumed_total (matching real shot.c).
    const size_t snap_len = (consumed_total <= 4093u) ? consumed_total : 4093u;
    for (size_t k = 0u; k < snap_len; k++) {
        snap_nf[k] = chrono[consumed_total - 1u - k];
    }
    const uint64_t t_newest = t0 + (uint64_t)(consumed_total - 1u) * 8u;
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch5             = snap_nf;
    snap.len             = snap_len;
    snap.rate_hz         = 125000u;
    snap.decim           = 1u;
    snap.t_snap_us       = t_newest + 12u;
    snap.t_newest_min_us = t_newest;
    snap.t_newest_max_us = t_newest + 4u;

    detect_shot_refined_t r;
    const uint16_t q = detect_shot_refine_event(&snap, &ev, 41.0f, &r);
    CHECK((q & (DQ_NO_CROSSING | DQ_WINDOW_CLIP | DQ_RING_LAPPED | DQ_NO_ADC)) == 0u);
    CHECK(((q & DQ_SATURATED) != 0u) == expect_sat);
    CHECK(r.speed_valid && r.adc_baseline == 9u);
    const double fwhm_us = (double)r.adc_transit_ns / 1000.0;
    CHECK(fwhm_us >= min_fwhm_us && fwhm_us <= max_fwhm_us);
    CHECK(fabs((double)r.speed_mps - 41000.0 / fwhm_us) < 0.001);
    if (expect_sat) {
        CHECK(no_planning_interval(&r));
    } else {
        CHECK(r.adc_transit_lo_ns <= r.adc_transit_ns && r.adc_transit_ns <= r.adc_transit_hi_ns);
        CHECK(r.speed_lo_mps > 0.0f && r.speed_lo_mps <= r.speed_mps && r.speed_mps <= r.speed_hi_mps);
    }
    CHECK(abs(r.adc_asym_q8) <= 6); // symmetric even on clipped seq 28 (was 100!)
    return true;
}

static bool option_b_board5_real_seq24_and_seq28_regression(void) {
    // seq 24: unclipped real Board 5 pass (~4304 us FWHM, matches Board 5 log 4301 us)
    CHECK(run_board5_wave(k_board5_seq24, 254u, false, 4250.0, 4360.0));
    // Seq 28: nominal 4:1 flank width, not a measured hidden half-peak.
    CHECK(run_board5_wave(k_board5_seq28, 208u, true, 3250.0, 3400.0));

    // Known *model* widths from the two linearly interpolated level widths of
    // the original seq 24 samples. Gain does not change the true 4304.5 us
    // width: it changes which flanks remain observable and hence this nominal.
    static const struct { double gain, nominal_us; } cases[] = {
        {1.5, 4131.3}, {2.0, 4046.3}, {3.0, 3902.1},
        {4.0, 3806.5}, {8.0, 3543.2}, {12.0, 3424.8}
    };
    uint16_t scaled[254];
    for (size_t g = 0u; g < sizeof(cases)/sizeof(cases[0]); g++) {
        for (size_t i = 0u; i < 254u; i++) {
            double v = 9.0 + cases[g].gain * ((double)k_board5_seq24[i] - 9.0);
            scaled[i] = (uint16_t)llround(fmin(4095.0, v));
        }
        CHECK(run_board5_wave(scaled, 254u, true, cases[g].nominal_us - 16.0, cases[g].nominal_us + 16.0));
    }
    return true;
}

static bool v168_clip_frac_q8_and_zero_bounds(void) {
    // 1. Unclipped Gaussian: adc_clip_frac_q8 == 0, valid outward-rounded interval.
    uint16_t ch5[2048];
    const uint32_t rate = 125000u;
    const double fwhm_s = 125.0; // 1000 us FWHM -> 42.0 m/s at path 42 mm
    const double sigma  = fwhm_s / sqrt(8.0 * log(2.0));
    const double center = 400.0;
    {
        for (size_t k = 0u; k < 2048u; k++) {
            const double d = ((double)k - center) / sigma;
            ch5[k] = (uint16_t)llround(100.0 + 2500.0 * exp(-0.5 * d * d));
        }
        detect_shot_snap_t snap = {
            .ch5 = ch5, .ch7 = NULL, .len = 2048u, .mic_len = 0u,
            .rate_hz = rate, .decim = 1u, .t_snap_us = 100000u
        };
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, 1000u, 1u, (uint64_t)((center - 0.5 * fwhm_s) * 8.0), 42.0f, &r);
        CHECK(q == DQ_OK && r.speed_valid && r.adc_clip_frac_q8 == 0u);
        CHECK(r.adc_transit_lo_ns > 0u && r.adc_transit_hi_ns >= r.adc_transit_lo_ns);
        CHECK(r.speed_lo_mps > 0.0f && r.speed_hi_mps >= r.speed_lo_mps);
    }

    // 2. Clipped Gaussians at increasing overdrive (1.5x..8x rail):
    //    adc_clip_frac_q8 grows monotonically and matches sqrt(log2(overdrive)) * 256;
    //    all four certified interval endpoints MUST stay strictly zero!
    static const double overdrives[] = { 1.5, 2.0, 3.0, 4.0, 8.0 };
    uint16_t prev_q8 = 0u;
    for (size_t oi = 0u; oi < sizeof(overdrives) / sizeof(overdrives[0]); oi++) {
        const double amp = overdrives[oi] * (double)(DETECT_SAT_CODE - 100u);
        size_t sat_lo = 2048u, sat_hi = 0u;
        for (size_t k = 0u; k < 2048u; k++) {
            const double d = ((double)k - center) / sigma;
            const double v = 100.0 + amp * exp(-0.5 * d * d);
            ch5[k] = (uint16_t)llround(fmin(4095.0, v));
            if (ch5[k] >= DETECT_SAT_CODE) {
                if (k < sat_lo) sat_lo = k;
                if (k > sat_hi) sat_hi = k;
            }
        }
        const double f1_est = center - sigma * sqrt(2.0 * log(amp / 800.0));
        const double cmp_est = 2.0 * sigma * sqrt(2.0 * log(amp / 100.0)) * 8.0;
        detect_shot_snap_t snap = {
            .ch5 = ch5, .ch7 = NULL, .len = 2048u, .mic_len = 0u,
            .rate_hz = rate, .decim = 1u, .t_snap_us = 100000u
        };
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, (uint32_t)cmp_est, 1u, (uint64_t)(f1_est * 8.0), 42.0f, &r);
        CHECK((q & DQ_SATURATED) != 0u && (q & DQ_NO_CROSSING) == 0u && r.speed_valid);
        CHECK(no_planning_interval(&r));
        const double exp_q8 = ((double)(sat_hi - sat_lo + 1u) / fwhm_s) * 256.0;
        CHECK(r.adc_clip_frac_q8 > prev_q8);
        CHECK(fabs((double)r.adc_clip_frac_q8 - exp_q8) <= 6.0);
        prev_q8 = r.adc_clip_frac_q8;

        // With path_mm == 0: nominal width & clip_frac_q8 still exported, speed_valid false, bounds zero.
        detect_shot_refined_t r0;
        const uint16_t q0 = detect_shot_refine(&snap, (uint32_t)cmp_est, 1u, (uint64_t)(f1_est * 8.0), 0.0f, &r0);
        CHECK((q0 & DQ_SATURATED) != 0u && !r0.speed_valid && r0.adc_clip_frac_q8 == r.adc_clip_frac_q8);
        CHECK(no_planning_interval(&r0));
    }

    // 3. Clipped square wave (fails 4:1 quality gate): DQ_NO_CROSSING, !speed_valid, adc_clip_frac_q8 == 0!
    for (size_t k = 0u; k < 2048u; k++) ch5[k] = (k >= 340u && k <= 460u) ? 4095u : 100u;
    {
        detect_shot_snap_t snap = {
            .ch5 = ch5, .ch7 = NULL, .len = 2048u, .mic_len = 0u,
            .rate_hz = rate, .decim = 1u, .t_snap_us = 100000u
        };
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, 960u, 1u, 340u * 8u, 42.0f, &r);
        CHECK((q & (DQ_SATURATED | DQ_NO_CROSSING)) == (DQ_SATURATED | DQ_NO_CROSSING));
        CHECK(!r.speed_valid && r.adc_clip_frac_q8 == 0u && no_planning_interval(&r));
    }
    return true;
}

static bool v168_mic_onset_scoring_and_bit15_safety(void) {
    uint16_t ch7[2048];
    detect_shot_mic_t m;

    // 1. Null / empty / zero-rate / hw_err return false cleanly.
    CHECK(!detect_shot_refine_mic(NULL, 0u, &m) && !m.valid);
    {
        detect_shot_snap_t bad = { .ch7 = ch7, .mic_len = 0u, .rate_hz = 125000u };
        CHECK(!detect_shot_refine_mic(&bad, 0u, &m) && !m.valid);
        bad.mic_len = 128u; bad.rate_hz = 0u;
        CHECK(!detect_shot_refine_mic(&bad, 0u, &m) && !m.valid);
        bad.rate_hz = 125000u; bad.mic_len = DETECT_SHOT_SNAP_MAX_SAMPLES + 1u;
        CHECK(!detect_shot_refine_mic(&bad, 0, &m) && !m.valid);
        bad.mic_len = 128u; bad.hw_err = true;
        CHECK(!detect_shot_refine_mic(&bad, 0u, &m) && !m.valid);
    }

    // A lapped capture can contain recent words in its oldest slots. Do not
    // report a chronological onset or window statistics from that mixed history.
    memset(ch7, 0, sizeof ch7);
    ch7[10] = 100u;
    detect_shot_snap_t edge = { .ch7 = ch7, .mic_len = 768u, .rate_hz = 125000u, .lapped = true };
    CHECK(!detect_shot_refine_mic(&edge, 0, &m) && !m.valid && !m.onset_valid);
    edge.lapped = false;
    ch7[10] = 1u;
    // One code of energy: 16/sqrt(N), just above, on, and below a Q4 half-step.
    CHECK(detect_shot_refine_mic(&edge, 0, &m) && m.rms_x16 == 1u);
    edge.mic_len = 1024u;
    CHECK(detect_shot_refine_mic(&edge, 0, &m) && m.rms_x16 == 1u);
    edge.mic_len = 1025u;
    CHECK(detect_shot_refine_mic(&edge, 0, &m) && m.rms_x16 == 0u);
    // The fall can be newer than the guarded snapshot head (minimum quiet setting).
    ch7[10] = 100u;
    CHECK(detect_shot_refine_mic(&edge, -12, &m) && m.onset_valid && m.onset_lead_us == 92);
    CHECK(detect_shot_refine_mic(&edge, INT64_MIN, &m) && m.onset_lead_us == INT32_MAX);
    CHECK(detect_shot_refine_mic(&edge, INT64_MAX, &m) && m.onset_lead_us == INT32_MIN);

    // 2. Quiet mic window (2048 +/- 4 codes): valid, no onset, exact baseline & rms_x16.
    for (size_t k = 0u; k < 2048u; k++) {
        ch7[k] = (uint16_t)(2048 + ((k & 1u) ? 4 : -4));
    }
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 2048u, .rate_hz = 125000u };
        CHECK(detect_shot_refine_mic(&snap, 160u, &m));
        CHECK(m.valid && !m.onset_valid && !m.conv_err);
        CHECK(m.baseline == 2048u && m.peak_dev == 4u && m.rms_x16 == 64u); // 4.0 * 16 = 64
        CHECK(m.onset_thresh == DETECT_MIC_ONSET_THRESH_MIN && m.samples == 2048u && m.onset_lead_us == 0);
    }

    // 3. Golf impact onset at newest-first k = 250 (2000 us before ch7[0]), ref_age = 160 us:
    //    positive onset_lead_us == 1840 us (mic leads optical fall by 1840 us).
    for (size_t k = 0u; k < 2048u; k++) ch7[k] = 2048u;
    ch7[250] = 2048u + 412u; // first crossing chronologically (k = 250)
    for (size_t k = 200u; k < 250u; k++) ch7[k] = (k & 1u) ? (2048u + 200u) : (2048u - 200u);
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 2048u, .rate_hz = 125000u };
        CHECK(detect_shot_refine_mic(&snap, 160u, &m));
        CHECK(m.valid && m.onset_valid && !m.conv_err);
        CHECK(m.baseline == 2048u && m.peak_dev == 412u && m.onset_lead_us == 1840);
        // Check exact integer RMS against double oracle:
        const double exp_sq = (412.0 * 412.0 + 50.0 * 200.0 * 200.0) / 2048.0;
        const uint16_t exp_rms_x16 = (uint16_t)llround(sqrt(exp_sq) * 16.0);
        CHECK(m.rms_x16 == exp_rms_x16);

        // ref_age == 0 measures directly from ch7[0] -> lead = 2000 us.
        CHECK(detect_shot_refine_mic(&snap, 0u, &m) && m.onset_valid && m.onset_lead_us == 2000);
    }

    // 4. Late onset after optical fall (k = 5 -> 40 us before ch7[0], ref_age = 160 us):
    //    negative onset_lead_us == -120 us.
    for (size_t k = 0u; k < 512u; k++) ch7[k] = 2048u;
    ch7[5] = 2048u - 150u;
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 512u, .rate_hz = 125000u };
        CHECK(detect_shot_refine_mic(&snap, 160u, &m));
        CHECK(m.valid && m.onset_valid && m.peak_dev == 150u && m.onset_lead_us == -120);
    }

    // 5. Adaptive quiet-prefix noise threshold: prefix p2p = 44 (2026..2070) -> thresh = 88;
    //    prefix never false-triggers; spike of 120 at k = 100 (800 us) triggers cleanly.
    for (size_t k = 0u; k < 512u; k++) ch7[k] = (uint16_t)(2048 + ((k & 1u) ? 22 : -22));
    ch7[100] = 2048u + 120u;
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 512u, .rate_hz = 125000u };
        CHECK(detect_shot_refine_mic(&snap, 80u, &m));
        CHECK(m.valid && m.onset_valid && m.onset_thresh == 88u && m.onset_lead_us == 720);
    }

    // 6. Active prefix fallback (p2p > 64 in oldest prefix): uses AC whole-window mean (2048),
    //    exact rms_x16 = 300 * 16 = 4800. Already active at oldest sample: onset is unknown.
    for (size_t k = 0u; k < 512u; k++) ch7[k] = (k & 1u) ? (2048u + 300u) : (2048u - 300u);
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 512u, .rate_hz = 125000u };
        CHECK(detect_shot_refine_mic(&snap, 0u, &m));
        CHECK(m.valid && m.baseline == 2048u && m.peak_dev == 300u);
        CHECK(m.rms_x16 == 4800u && !m.onset_valid && m.onset_lead_us == 0);
    }

    // 7. Bit-15 (0x8000) partial poison skipped & flagged cleanly without corrupting metrics.
    for (size_t k = 0u; k < 512u; k++) ch7[k] = 2048u;
    ch7[500] = 0x8000u | 4095u; // poisoned sample in prefix
    ch7[300] = 0x8000u | 0u;    // poisoned sample in body before real onset
    ch7[120] = 2048u + 256u;    // real onset at k = 120 (960 us)
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 512u, .rate_hz = 125000u };
        CHECK(detect_shot_refine_mic(&snap, 60u, &m));
        CHECK(m.valid && m.conv_err && m.samples == 510u);
        CHECK(m.baseline == 2048u && m.peak_dev == 256u && m.onset_valid && m.onset_lead_us == 900);
    }

    // 8. All-poisoned window (every sample has bit 15): returns false, valid=false, conv_err=true, no div0.
    for (size_t k = 0u; k < 64u; k++) ch7[k] = 0x8000u | (uint16_t)k;
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 64u, .rate_hz = 125000u };
        CHECK(!detect_shot_refine_mic(&snap, 0u, &m));
        CHECK(!m.valid && m.conv_err && m.samples == 0u);
    }

    // 9. Full-scale 12-bit oscillation (0 and 4095 -> dev <= 2048) never overflows uint16_t rms_x16.
    for (size_t k = 0u; k < 512u; k++) ch7[k] = (k & 1u) ? 4095u : 0u;
    {
        detect_shot_snap_t snap = { .ch7 = ch7, .mic_len = 512u, .rate_hz = 125000u };
        CHECK(detect_shot_refine_mic(&snap, 0u, &m));
        CHECK(m.valid && m.rms_x16 >= 32700u && m.rms_x16 <= 32800u);
    }
    return true;
}

// v1.70 Item 1: DSHOT_ADC_DRIFT_FAULT is gated strictly to cfg.check_drift == true
// (HPF_HOLD; default true in detect_adc_cfg_default()). When check_drift == false
// (HPF_TRACK), idle_blk_n and idle_drift_blks remain 0 across sustained golfer-setup
// reflections and post-BLOCKED_WAIT tau=0.653 s decay tails while preserving all
// other Schmitt FSM guards (SYNC_QUIET, hysteresis, min_transit, quiet_us, 28 ms
// BLOCKED_WAIT, group continuity, and bit-15 poison).
static bool v170_adc_check_drift_policy(void) {
    detect_adc_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    detect_adc_cfg_default(&cfg);
    CHECK(cfg.check_drift == true);

    detect_adc_fsm_t fsm;
    detect_shot_event_t ev;
    uint16_t buf[256];

    // 1. Default init (NULL cfg) enables check_drift and trips on sustained +/-75 drift.
    CHECK(detect_adc_init(&fsm, NULL, 100u));
    CHECK(fsm.cfg.check_drift == true);
    uint64_t g = 0u;
    buf[0] = 100u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 1u, g, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    g += 1u;
    for (size_t i = 0u; i < 256u; i++) buf[i] = 175u; // +75 >= drift_limit (67)
    detect_adc_step_t st = DSHOT_ADC_NONE;
    for (int b = 0; b < 30 && st == DSHOT_ADC_NONE; b++) {
        st = detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                   125000u, &ev, NULL);
        g += 256u;
    }
    CHECK(st == DSHOT_ADC_DRIFT_FAULT && fsm.drift_faults == 1u);

    // 2. check_drift = false (HPF_TRACK): sustained reflections inside
    //    [0.75 * thr_low_delta, thr_high_delta) and downward drift NEVER trip drift fault.
    detect_adc_cfg_default(&cfg);
    cfg.check_drift = false;
    CHECK(detect_adc_init(&fsm, &cfg, 100u)); // thr_low = 190, thr_high = 280, drift_limit = 67
    CHECK(!fsm.cfg.check_drift);
    g = 0u;
    buf[0] = 100u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 1u, g, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.state == DSHOT_ADC_IDLE);
    g += 1u;

    const uint16_t levels[3] = { 175u, 250u, 25u }; // +75, +150 (in deadband), -75
    for (size_t li = 0u; li < 3u; li++) {
        for (size_t i = 0u; i < 256u; i++) buf[i] = levels[li];
        // 120 blocks = 30,720 samples = 245.76 ms (> 200 ms, ~4.8x drift window)
        for (int b = 0; b < 120; b++) {
            st = detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                       125000u, &ev, NULL);
            CHECK(st == DSHOT_ADC_NONE && fsm.state == DSHOT_ADC_IDLE);
            CHECK(fsm.idle_blk_n == 0u && fsm.idle_blk_sum == 0u &&
                  fsm.idle_drift_blks == 0u && fsm.drift_faults == 0u);
            g += 256u;
        }
    }

    // 3. > DETECT_ADC_BLOCKED_MAX_US (80 ms) BLOCKED_WAIT followed by tau = 0.653 s decay tail
    //    from thr_low (190) down through 0.75 * thr_low (167, taking 192.7 ms > 188 ms) stays armed
    //    in IDLE with idle_blk_n == 0 and idle_drift_blks == 0, then triggers cleanly on a ball!
    for (size_t i = 0u; i < 256u; i++) buf[i] = 2000u;
    for (int b = 0; b < 41; b++) { // 41 * 2.048 ms = 83.97 ms > 80 ms
        st = detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                   125000u, &ev, NULL);
        CHECK(st == DSHOT_ADC_NONE);
        g += 256u;
    }
    CHECK(fsm.state == DSHOT_ADC_BLOCKED_WAIT && fsm.blocked_discarded == 1u);

    // Numerical premise check: tau = 0.653 s decay from base+90 (190) stays >= base+67 (167)
    // past 188 ms (>> 51.2 ms DETECT_ADC_DRIFT_BLOCKS window) and decays below 167 by 300 ms.
    const uint16_t v_0ms   = (uint16_t)llround(100.0 + 90.0 * exp(0.0));
    const uint16_t v_188ms = (uint16_t)llround(100.0 + 90.0 * exp(-0.188 / 0.653));
    const uint16_t v_300ms = (uint16_t)llround(100.0 + 90.0 * exp(-0.300 / 0.653));
    CHECK(v_0ms == 190u && v_188ms >= 167u && v_300ms < 167u);

    const uint64_t g_decay0 = g;
    for (int b = 0; b < 147; b++) { // ~301 ms decay tail
        for (size_t i = 0u; i < 256u; i++) {
            const double dt_s = (double)((g + (uint64_t)i) - g_decay0) / 125000.0;
            buf[i] = (uint16_t)llround(100.0 + 90.0 * exp(-dt_s / 0.653));
        }
        st = detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                                   125000u, &ev, NULL);
        CHECK(st == DSHOT_ADC_NONE && fsm.state == DSHOT_ADC_IDLE);
        CHECK(fsm.idle_blk_n == 0u && fsm.idle_drift_blks == 0u && fsm.drift_faults == 0u);
        g += 256u;
    }

    // Real 1000 us ball pass right after the decay tail triggers cleanly!
    for (size_t i = 0u; i < 16u; i++) buf[i] = 100u;
    for (size_t i = 16u; i < 141u; i++) buf[i] = 2000u; // 125 samples = 1000 us
    for (size_t i = 141u; i < 256u; i++) buf[i] = 100u;
    size_t consumed = 0u;
    st = detect_adc_feed_batch(&fsm, buf, 256u, g, 10000u + g * 8u, 10000u + g * 8u,
                               125000u, &ev, &consumed);
    CHECK(st == DSHOT_ADC_EMITTED && ev.seq == 1u && ev.fragments == 1u);
    CHECK(ev.cmp_transit_us >= 990u && ev.cmp_transit_us <= 1010u);
    CHECK(fsm.drift_faults == 0u && fsm.idle_blk_n == 0u && fsm.idle_drift_blks == 0u);

    // 4. All non-drift guards remain intact when check_drift == false:
    //    SYNC_QUIET requires <= thr_low, group gap and bit-15 poison fail closed.
    CHECK(detect_adc_init(&fsm, &cfg, 100u));
    CHECK(fsm.state == DSHOT_ADC_SYNC_QUIET);
    for (size_t i = 0u; i < 32u; i++) buf[i] = 500u; // > thr_low: stays SYNC_QUIET
    CHECK(detect_adc_feed_batch(&fsm, buf, 32u, 0u, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.state == DSHOT_ADC_SYNC_QUIET);
    buf[0] = 190u; // exact thr_low -> transitions to IDLE
    for (size_t i = 1u; i < 20u; i++) buf[i] = 500u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 20u, 32u, 10256u, 10256u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.state == DSHOT_ADC_IN_PULSE);
    for (size_t i = 0u; i < 16u; i++) buf[i] = 100u;
    // Group gap (expected 52, pass 80) mid-pulse fails closed: 0 shots!
    CHECK(detect_adc_feed_batch(&fsm, buf, 16u, 80u, 10640u, 10640u, 125000u, &ev, NULL) == DSHOT_ADC_NONE);
    CHECK(fsm.overruns == 1u && fsm.seq == 0u && fsm.state == DSHOT_ADC_IDLE);
    // Bit-15 poison mid-pulse fails closed to SYNC_QUIET!
    buf[0] = 500u; buf[1] = 0x8000u;
    CHECK(detect_adc_feed_batch(&fsm, buf, 2u, 96u, 10768u, 10768u, 125000u, &ev, &consumed) == DSHOT_ADC_NONE);
    CHECK(consumed == 2u && fsm.overruns == 2u && fsm.state == DSHOT_ADC_SYNC_QUIET);
    return true;
}

// 1.72-B / 1.72-D: Pure-C11 O(1) streaming ch7 mic onset tracker:
//   - config validation & algebraic paired-guard sweep (16 <= thr_pre <= thr_peak/2 < thr_peak)
//   - 16 ms quiet warmup gating & arbitrary DC baseline + exact integer RMS
//   - sharp impact acceptance (0 us step & <= rise_max_us ramp), exact rise boundary (800 vs 808 us)
//   - slow whoosh, modulated speech/rumble, adaptive SNR floor, bit-15 ERR skipping, overrun reset
static bool v172_b_streaming_mic_tracker_and_rejection(void) {
    // 1. Config bounds & paired-guard non-empty window check across admissible parameter space.
    detect_mic_cfg_t c;
    detect_mic_cfg_default(&c);
    CHECK(detect_mic_cfg_valid(&c));
    c.min_dev = DETECT_MIC_STREAM_MIN_DEV_MIN - 1u; CHECK(!detect_mic_cfg_valid(&c));
    detect_mic_cfg_default(&c);
    c.min_dev = DETECT_MIC_STREAM_MIN_DEV_MAX + 1u; CHECK(!detect_mic_cfg_valid(&c));
    detect_mic_cfg_default(&c);
    c.snr_mult = DETECT_MIC_STREAM_SNR_MIN - 1u; CHECK(!detect_mic_cfg_valid(&c));
    detect_mic_cfg_default(&c);
    c.snr_mult = DETECT_MIC_STREAM_SNR_MAX + 1u; CHECK(!detect_mic_cfg_valid(&c));
    detect_mic_cfg_default(&c);
    c.rise_max_us = DETECT_MIC_STREAM_RISE_MAX_MIN - 1u; CHECK(!detect_mic_cfg_valid(&c));
    detect_mic_cfg_default(&c);
    c.rise_max_us = DETECT_MIC_STREAM_RISE_MAX_MAX + 1u; CHECK(!detect_mic_cfg_valid(&c));

    const uint16_t devs[] = { 12u, 32u, 64u, 120u, 250u, 350u, 1000u, 2000u };
    const uint8_t  snrs[] = { 3u, 4u, 8u, 16u, 32u };
    for (size_t di = 0u; di < sizeof(devs) / sizeof(devs[0]); di++) {
        for (size_t si = 0u; si < sizeof(snrs) / sizeof(snrs[0]); si++) {
            detect_mic_tracker_t tr;
            detect_mic_cfg_t mc = { devs[di], 1500u, snrs[si] };
            CHECK(detect_mic_tracker_init(&tr, &mc));
            CHECK(tr.thr_pre >= 4u && tr.thr_pre <= tr.thr_peak / 2u && tr.thr_pre < tr.thr_peak);
            if (tr.thr_peak >= 64u) CHECK(tr.thr_pre >= 16u);
        }
    }

    // 2. Warmup gating + exact integer RMS on non-2048 DC bias (1600 +/- 10 codes => RMS = 10.0, q4 = 160).
    detect_mic_tracker_t tr;
    detect_mic_cfg_default(&c);
    CHECK(c.min_dev == 120u && c.snr_mult == 8u && c.rise_max_us == 1500u);
    CHECK(detect_mic_tracker_init(&tr, &c));
    uint16_t blk[256];
    uint64_t g = 0u, t_us = 1000000u;
    detect_mic_onset_t on;
    // Loud bang during warmup block 0 MUST NOT trigger (crest factor 16 >> 4)!
    for (size_t i = 0u; i < 256u; i++) blk[i] = (i == 50u) ? 3500u : 1600u;
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(!tr.ready && tr.warmup_blocks == 0u);
    g += 256u; t_us += 2048u;

    // Feed 8 quiet blocks at DC=1600 +/- 10 -> ready == true, exact DC & RMS!
    for (unsigned b = 0u; b < DETECT_MIC_STREAM_WARMUP_BLOCKS; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = (i & 1u) ? 1610u : 1590u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }
    CHECK(tr.ready && tr.warmup_blocks == DETECT_MIC_STREAM_WARMUP_BLOCKS);
    CHECK((tr.dc_mean_q4 + 8u) / 16u == 1600u);
    CHECK(tr.quiet_rms_q4 == 160u); // exact 10.0 * 16
    CHECK(tr.thr_peak == 120u);     // 1.73 default: max(8 * 10 = 80, 120) = 120

    // 3. Bit-15 ERR word (0x8000 | 4095) skipped cleanly without false trigger!
    for (size_t i = 0u; i < 256u; i++) blk[i] = (i == 40u) ? (uint16_t)(0x8000u | 4095u) : 1600u;
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr.conv_err && tr.onsets == 0u);
    g += 256u; t_us += 2048u;

    // 4. Slow club whoosh (25 ms linear ramp 0 -> +700 codes = 28 codes/ms;
    //    numerical premise: thr_pre=30 -> thr_peak=120 takes 90/0.028 = 3214 us > 1500 us): REJECTED!
    CHECK(tr.thr_pre == 30u && tr.thr_peak == 120u);
    CHECK(((tr.thr_peak - tr.thr_pre) * 25000u) / 700u > tr.cfg.rise_max_us);
    for (unsigned b = 0u; b < 13u; b++) {
        for (size_t i = 0u; i < 256u; i++) {
            uint32_t idx = b * 256u + (uint32_t)i;
            uint32_t ramp = (idx < 3125u) ? ((idx * 700u) / 3125u) : 0u;
            blk[i] = (uint16_t)(1600u + ramp);
        }
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }
    CHECK(tr.onsets == 0u && tr.slow_rejected >= 1u);

    // Return quiet for 2 blocks (4 ms) so cooldown exits cleanly back to DMIC_IDLE.
    for (unsigned b = 0u; b < 2u; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = 1600u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }
    CHECK(tr.state == (uint8_t)DMIC_IDLE);

    // 5. Speech / garage-door rumble (modulated 500 Hz wave growing slowly over 25 ms to +500;
    //    envelope slope 20 codes/ms -> 90/0.020 = 4500 us > 1500 us): REJECTED!
    CHECK(((tr.thr_peak - tr.thr_pre) * 25000u) / 500u > tr.cfg.rise_max_us);
    for (unsigned b = 0u; b < 13u; b++) {
        for (size_t i = 0u; i < 256u; i++) {
            uint32_t idx = b * 256u + (uint32_t)i;
            double env = (idx < 3125u) ? ((double)idx * 500.0 / 3125.0) : 0.0;
            double s = sin(2.0 * 3.141592653589793 * 500.0 * (double)idx / 125000.0);
            int32_t v = 1600 + (int32_t)(env * s);
            blk[i] = (uint16_t)v;
        }
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }
    CHECK(tr.onsets == 0u && tr.slow_rejected >= 2u);
    for (unsigned b = 0u; b < 2u; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = 1600u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }

    // 6. Exact rise-time boundary test for 1.73 default 1500 us:
    //    1504 us (188 samples @ 8 us) REJECTED; 1496 us (187 samples) ACCEPTED!
    for (size_t i = 0u; i < 256u; i++) blk[i] = 1600u;
    blk[20]  = 1600u + tr.thr_pre;  // start RISING at idx 20
    for (size_t i = 21u; i < 208u; i++) blk[i] = 1600u + tr.thr_pre + 10u; // stay elevated
    blk[208] = 1600u + tr.thr_peak + 50u; // 188 * 8 = 1504 us > 1500 us -> MUST REJECT!
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr.onsets == 0u);
    g += 256u; t_us += 2048u;
    for (unsigned b = 0u; b < 2u; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = 1600u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }

    for (size_t i = 0u; i < 256u; i++) blk[i] = 1600u;
    blk[20]  = 1600u + tr.thr_pre;        // start RISING at idx 20 (t_us + 160)
    for (size_t i = 21u; i < 207u; i++) blk[i] = 1600u + tr.thr_pre + 10u;
    blk[207] = 1600u + tr.thr_peak + 50u; // 187 * 8 = 1496 us <= 1500 us -> ACCEPTED!
    CHECK(detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr.onsets == 1u && on.rise_us == 1496u && on.t_onset_us == t_us + 20u * 8u);
    CHECK(on.peak_dev == tr.thr_peak + 50u && on.baseline == 1600u);
    g += 256u; t_us += 2048u;

    // 6b. 1.73: min_dev=12, snr_mult=3, rise_max_us=20000 calibrates cleanly in steady noise
    //     (rms=4, p2p=8..24) and triggers on a sharp 16-code transient!
    {
        detect_mic_tracker_t tr_lo;
        detect_mic_cfg_t c_lo = { 12u, 20000u, 3u };
        CHECK(detect_mic_tracker_init(&tr_lo, &c_lo));
        uint64_t gl = 0u, tl = 3000000u;
        for (unsigned b = 0u; b < DETECT_MIC_STREAM_WARMUP_BLOCKS; b++) {
            for (size_t i = 0u; i < 256u; i++) blk[i] = (i & 1u) ? 2052u : 2044u; // rms=4, p2p=8
            CHECK(!detect_mic_tracker_feed_batch(&tr_lo, blk, 256u, gl, tl, 125000u, &on));
            gl += 256u; tl += 2048u;
        }
        CHECK(tr_lo.ready && tr_lo.thr_peak == 12u && tr_lo.thr_pre == 6u);
        uint16_t soft[] = { 2048u, 2064u, 2048u };
        CHECK(detect_mic_tracker_feed_batch(&tr_lo, soft, 3u, gl, tl, 125000u, &on));
        CHECK(on.peak_dev == 16u);
    }

    // 6c. 1.73: detect_shot_refine_mic_ex configurable onset floor [8..500] codes.
    {
        static uint16_t ch7_ex[128];
        for (size_t i = 0u; i < 128u; i++) ch7_ex[i] = 2048u;
        ch7_ex[20] = 2048u + 14u; // +14 codes: below default 32, above min_thresh=10
        detect_shot_snap_t sn = {
            .ch5 = NULL, .ch7 = ch7_ex, .len = 0u, .mic_len = 128u,
            .rate_hz = 125000u, .decim = 1u, .lapped = false, .hw_err = false, .conv_err = false,
        };
        detect_shot_mic_t mex;
        CHECK(!detect_shot_refine_mic_ex(&sn, 0, 7u, &mex));
        CHECK(!detect_shot_refine_mic_ex(&sn, 0, 501u, &mex));
        CHECK(detect_shot_refine_mic_ex(&sn, 0, 32u, &mex) && mex.valid && !mex.onset_valid);
        CHECK(detect_shot_refine_mic_ex(&sn, 0, 10u, &mex) && mex.valid && mex.onset_valid &&
              mex.onset_thresh == 10u && mex.peak_dev == 14u);
        CHECK(detect_shot_refine_mic_ex(&sn, 0, 500u, &mex) && mex.valid && !mex.onset_valid &&
              mex.onset_thresh == 500u);
    }

    // 7. Adaptive SNR floor: noisy garage with quiet_rms = 60 -> thr_peak = 8 * 60 = 480 > 350!
    detect_mic_tracker_t tr_noisy;
    CHECK(detect_mic_tracker_init(&tr_noisy, &c));
    g = 0u; t_us = 2000000u;
    for (unsigned b = 0u; b < DETECT_MIC_STREAM_WARMUP_BLOCKS; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = (i & 1u) ? (2048u + 60u) : (2048u - 60u);
        CHECK(!detect_mic_tracker_feed_batch(&tr_noisy, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }
    CHECK(tr_noisy.ready && tr_noisy.quiet_rms_q4 == 960u && tr_noisy.thr_peak == 480u);
    // 420-code spike (> 350 default floor, but < 480 = 8 * 60 SNR floor!) MUST NOT trigger!
    for (size_t i = 0u; i < 256u; i++) blk[i] = (i == 50u) ? (2048u + 420u) : 2048u;
    CHECK(!detect_mic_tracker_feed_batch(&tr_noisy, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr_noisy.onsets == 0u);
    g += 256u; t_us += 2048u;
    // 600-code sharp driver crack (>= 480) triggers immediately (rise_us == 0)!
    for (size_t i = 0u; i < 256u; i++) blk[i] = (i == 60u) ? (2048u - 600u) : 2048u;
    CHECK(detect_mic_tracker_feed_batch(&tr_noisy, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr_noisy.onsets == 1u && on.peak_dev == 600u && on.rise_us == 0u &&
          on.t_onset_us == t_us + 60u * 8u);

    // On an off-centre mic a valid ADC step can exceed 3000 codes without
    // meeting the configured SNR. 32 * 100 = 3200: 3100 must not fire.
    c.snr_mult = 32u;
    CHECK(detect_mic_tracker_init(&tr_noisy, &c));
    for (unsigned b = 0u; b < DETECT_MIC_STREAM_WARMUP_BLOCKS; ++b) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = (i & 1u) ? 800u : 1000u;
        CHECK(!detect_mic_tracker_feed_batch(&tr_noisy, blk, 256u, b * 256u, b * 2048u, 125000u, &on));
    }
    CHECK(tr_noisy.ready);
    uint16_t high_noise[] = {900u, 4000u, 4095u};
    CHECK(!detect_mic_tracker_feed_batch(&tr_noisy, high_noise, 3u, 2048u, 16384u, 125000u, &on));
    CHECK(tr_noisy.thr_peak == 3200u);

    // Fractional-RMS upward SNR rounding: 192 samples at 2048 + 64 at 2208 =>
    // mean=2088, var=4800, rms_q4=1109 (69.3125); snr_mult=7 => 7*1109/16 =
    // 485.1875 -> upward ceiling thr_peak = 486 (485 must NOT fire; 486 MUST).
    detect_mic_cfg_default(&c);
    c.snr_mult = 7u;
    CHECK(detect_mic_tracker_init(&tr_noisy, &c));
    for (unsigned b = 0u; b < DETECT_MIC_STREAM_WARMUP_BLOCKS; ++b) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = (i < 192u) ? 2048u : 2208u;
        CHECK(!detect_mic_tracker_feed_batch(&tr_noisy, blk, 256u, b * 256u, b * 2048u, 125000u, &on));
    }
    CHECK(tr_noisy.ready && tr_noisy.quiet_rms_q4 == 1109u && tr_noisy.thr_peak == 486u);
    uint16_t below_ceil[] = { 2088u, (uint16_t)(2088u + 485u), 2088u };
    CHECK(!detect_mic_tracker_feed_batch(&tr_noisy, below_ceil, 3u, 2048u, 16384u, 125000u, &on));
    uint16_t at_ceil[] = { 2088u, (uint16_t)(2088u + 486u), 2088u };
    CHECK(detect_mic_tracker_feed_batch(&tr_noisy, at_ceil, 3u, 2051u, 16408u, 125000u, &on));

    // Neither a lost batch nor a poisoned interval witnesses a sharp rise.
    // A slowly rising signal can already be on a high plateau when DMA resumes.
    for (unsigned gap = 0u; gap < 2u; ++gap) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = 1600u;
        g += 256u; t_us += 2048u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
        if (gap == 0u) {
            g += 400u; t_us += 3200u;
        } else {
            for (size_t i = 0u; i < 256u; i++) blk[i] = 0x8000u;
            CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
            g += 256u; t_us += 2048u;
        }
        for (size_t i = 0u; i < 256u; i++) blk[i] = 2500u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
        for (size_t i = 0u; i < 256u; i++) blk[i] = 1600u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
        blk[40] = 2500u;
        CHECK(detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    }
    return true;
}

// 1.74 (Rev 06): Event/generation-bound rail saturation history survives ring
// wrap and loss; distinguishes KNOWN_CLEAN, OBSERVED_CLIPPED, and UNKNOWN
// (UNKNOWN never qualifies as KNOWN_CLEAN); exact boundaries 0/1/2 rail samples;
// zero leakage across disarm/rearm or ring generation change.
static bool v174_rev06_streaming_sat_history_and_wrap(void) {
    detect_adc_cfg_t cfg;
    detect_adc_cfg_default(&cfg);
    cfg.blocked_max_us = 100000u;

    // 1. Streaming ADC boundary: 0, 1, and 2 samples >= DETECT_SAT_CODE (4080).
    for (unsigned nsat = 0u; nsat <= 2u; nsat++) {
        detect_adc_fsm_t fsm;
        CHECK(detect_adc_init(&fsm, &cfg, 500u));
        detect_adc_set_ring_gen(&fsm, 77u + nsat);
        uint16_t wave[128];
        for (size_t i = 0u; i < 128u; i++) wave[i] = 500u;
        for (size_t i = 10u; i < 40u; i++) wave[i] = 2000u;
        for (unsigned s = 0u; s < nsat; s++) wave[20u + s] = (s == 0u) ? DETECT_SAT_CODE : 4095u;
        detect_shot_event_t ev;
        CHECK(detect_adc_feed_batch(&fsm, wave, 128u, 0u, 10000u, 10000u, 125000u, &ev, NULL) == DSHOT_ADC_EMITTED);
        CHECK(ev.sat_ring_gen == 77u + nsat);
        CHECK(ev.adc_sat_samples == nsat);
        if (nsat >= 2u) {
            CHECK(ev.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED);
        } else {
            CHECK(ev.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);
        }
    }

    // 2. Aged-out clipped peak (> 30.72 ms snapshot, 0 rail samples in snapshot):
    //    event-bound OBSERVED_CLIPPED + exact sat count survives DQ_WINDOW_CLIP!
    {
        detect_adc_fsm_t fsm;
        CHECK(detect_adc_init(&fsm, &cfg, 500u));
        detect_adc_set_ring_gen(&fsm, 42u);
        uint16_t blk[256];
        detect_shot_event_t ev;
        memset(&ev, 0, sizeof ev);
        bool emitted = false;
        uint64_t g = 0u;
        unsigned expected_sat = 0u;
        // 10 quiet groups, then 9000-group (72 ms) pulse clipped at center [2000..3158] (1159 samples), then quiet.
        for (unsigned b = 0u; b < 40u && !emitted; b++) {
            for (size_t i = 0u; i < 256u; i++) {
                uint64_t gk = g + i;
                if (gk < 10u || gk >= 9010u) {
                    blk[i] = 500u;
                } else if (gk >= 2000u && gk < 3159u) {
                    blk[i] = 4095u;
                    expected_sat++;
                } else {
                    blk[i] = 1500u;
                }
            }
            if (detect_adc_feed_batch(&fsm, blk, 256u, g, 100000u + g * 8u, 100000u + g * 8u,
                                      125000u, &ev, NULL) == DSHOT_ADC_EMITTED) {
                emitted = true;
            }
            g += 256u;
        }
        CHECK(emitted);
        CHECK(ev.sat_ring_gen == 42u);
        CHECK(ev.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED);
        CHECK(ev.adc_sat_samples == expected_sat && expected_sat == 1159u);

        // Snapshot holds ONLY the newest 3840 samples (trailing flank at 1500, ZERO rail samples!).
        static uint16_t snap_ch5[DETECT_SHOT_COPY_MAX_GROUPS];
        for (size_t k = 0u; k < DETECT_SHOT_COPY_MAX_GROUPS; k++) {
            snap_ch5[k] = (k < 20u) ? 500u : 1500u;
        }
        detect_shot_snap_t snap;
        memset(&snap, 0, sizeof snap);
        snap.ch5 = snap_ch5;
        snap.len = DETECT_SHOT_COPY_MAX_GROUPS;
        snap.rate_hz = 125000u;
        snap.decim = 1u;
        snap.t_snap_us = ev.t_ref_us;
        snap.t_newest_min_us = ev.t_ref_us;
        snap.t_newest_max_us = ev.t_ref_us;

        detect_shot_refined_t ref;
        uint16_t q = detect_shot_refine_event(&snap, &ev, 39.9f, &ref);
        CHECK((q & DQ_WINDOW_CLIP) != 0u);
        CHECK((q & DQ_SATURATED) != 0u);
        CHECK(ref.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED);
        CHECK(ref.adc_sat_samples == 1159u);
        CHECK(!ref.speed_valid && ref.speed_lo_mps == 0.0f && ref.speed_hi_mps == 0.0f);

        // 3. Same aged-out snapshot with a genuinely CLEAN streaming pass -> KNOWN_CLEAN!
        detect_shot_event_t ev_clean = ev;
        ev_clean.sat_history     = DETECT_SAT_HIST_KNOWN_CLEAN;
        ev_clean.adc_sat_samples = 0u;
        q = detect_shot_refine_event(&snap, &ev_clean, 39.9f, &ref);
        CHECK((q & DQ_WINDOW_CLIP) != 0u && (q & DQ_SATURATED) == 0u);
        CHECK(ref.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN && ref.adc_sat_samples == 0u);

        // 4. Same aged-out snapshot with UNKNOWN event history (e.g. PIO or lost witness) ->
        //    MUST remain UNKNOWN, NEVER qualify as KNOWN_CLEAN!
        detect_shot_event_t ev_unk = ev;
        ev_unk.sat_history     = DETECT_SAT_HIST_UNKNOWN;
        ev_unk.adc_sat_samples = DETECT_SAT_COUNT_UNKNOWN;
        q = detect_shot_refine_event(&snap, &ev_unk, 39.9f, &ref);
        CHECK((q & DQ_WINDOW_CLIP) != 0u && (q & DQ_SATURATED) == 0u);
        CHECK(ref.sat_history == DETECT_SAT_HIST_UNKNOWN);

        detect_shot_event_t unbound = ev_unk;
        unbound.t_last_fall_min_us = snap.t_newest_max_us + 1u;
        unbound.t_last_fall_max_us = unbound.t_last_fall_min_us;
        q = detect_shot_refine_event(&snap, &unbound, 39.9f, &ref);
        CHECK((q & DQ_NO_CROSSING) && ref.sat_history == DETECT_SAT_HIST_UNKNOWN);

        // 5. Lapped snapshot with KNOWN_CLEAN event still fails closed to UNKNOWN on DQ_RING_LAPPED!
        snap.lapped = true;
        q = detect_shot_refine_event(&snap, &ev_clean, 39.9f, &ref);
        CHECK((q & DQ_RING_LAPPED) != 0u && ref.sat_history == DETECT_SAT_HIST_UNKNOWN);
        // ...whereas OBSERVED_CLIPPED survives even a lapped/missing snapshot!
        q = detect_shot_refine_event(&snap, &ev, 39.9f, &ref);
        CHECK((q & DQ_SATURATED) != 0u && ref.sat_history == DETECT_SAT_HIST_OBSERVED_CLIPPED &&
              ref.adc_sat_samples == 1159u);

        // 6. Disarm/overrun clears candidate saturation with zero leakage into next clean pass!
        detect_adc_note_overrun(&fsm);
        uint16_t clean_w[128];
        for (size_t i = 0u; i < 128u; i++) clean_w[i] = (i >= 10u && i < 40u) ? 1600u : 500u;
        detect_shot_event_t ev2;
        CHECK(detect_adc_feed_batch(&fsm, clean_w, 128u, 20000u, 2000000u, 2000000u, 125000u, &ev2, NULL) == DSHOT_ADC_EMITTED);
        CHECK(ev2.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN && ev2.adc_sat_samples == 0u);
    }

    // 7. Legacy PIO event always emits DETECT_SAT_HIST_UNKNOWN + DETECT_SAT_COUNT_UNKNOWN.
    {
        detect_shot_fsm_t pfsm;
        detect_shot_init(&pfsm, NULL);
        detect_shot_event_t pev;
        CHECK(detect_shot_feed_word(&pfsm, 1000u, 1002u, 200u, &pev) == DSHOT_FEED_NONE);
        CHECK(!detect_shot_poll(&pfsm, 1010u, false, &pev));
        CHECK(detect_shot_poll(&pfsm, 1100u, false, &pev));
        CHECK(pev.sat_history == DETECT_SAT_HIST_UNKNOWN && pev.adc_sat_samples == DETECT_SAT_COUNT_UNKNOWN);
    }
    return true;
}

// 1.74 (Scope C): Railed mic amp fails warmup readiness; loud clipped hit reports clipped=true.
static bool v174_mic_railed_warmup_and_clipped_hit(void) {
    detect_mic_cfg_t c;
    detect_mic_cfg_default(&c);
    uint16_t blk[256];
    detect_mic_onset_t on;

    // Railed-low (50) and railed-high (4050) quiescent amp MUST NOT qualify as ready!
    const uint16_t bad_bias[2] = { 50u, 4050u };
    for (size_t bi = 0u; bi < 2u; bi++) {
        detect_mic_tracker_t tr;
        CHECK(detect_mic_tracker_init(&tr, &c));
        for (unsigned b = 0u; b < 16u; b++) {
            for (size_t i = 0u; i < 256u; i++) blk[i] = bad_bias[bi];
            CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, b * 256u, b * 2048u, 125000u, &on));
        }
        CHECK(!tr.ready && tr.warmup_blocks == 0u);
    }

    // Mid-scale quiet amp warms up in 8 blocks, then clipped 4095 impact sets clipped=true!
    detect_mic_tracker_t tr;
    CHECK(detect_mic_tracker_init(&tr, &c));
    for (unsigned b = 0u; b < DETECT_MIC_STREAM_WARMUP_BLOCKS; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = 2048u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, b * 256u, b * 2048u, 125000u, &on));
    }
    CHECK(tr.ready);
    for (size_t i = 0u; i < 256u; i++) blk[i] = 2048u;
    blk[20] = 2120u; blk[21] = 2500u; blk[22] = 4095u;
    CHECK(detect_mic_tracker_feed_batch(&tr, blk, 256u, 2048u, 16384u, 125000u, &on));
    CHECK(on.clipped && on.peak_dev == 2047u);

    // Snapshot mic scorer also marks clipped=true on 0 or 4095 rail sample.
    uint16_t snap7[128];
    for (size_t i = 0u; i < 128u; i++) snap7[i] = 2048u;
    snap7[10] = 0u;
    detect_shot_snap_t snap;
    memset(&snap, 0, sizeof snap);
    snap.ch7 = snap7; snap.mic_len = 128u; snap.rate_hz = 125000u;
    detect_shot_mic_t mout;
    CHECK(detect_shot_refine_mic(&snap, 0, &mout) && mout.valid && mout.clipped && mout.onset_valid);
    return true;
}

// 1.77 FW-2: Independent microphone max_dev diagnostic tracks max |v - base| over
// all valid post-warmup ch7 samples (subthreshold, slow-rejected, sync-quiet, and
// accepted onsets), ignores pre-warmup samples and bit-15 conversion errors, survives
// overrun recovery, and resets on detect_mic_tracker_init().
static bool v177_fw2_mic_tracker_max_dev(void) {
    detect_mic_tracker_t tr;
    detect_mic_cfg_t c;
    detect_mic_cfg_default(&c); // min_dev=120, snr_mult=8, rise_max_us=1500
    CHECK(detect_mic_tracker_init(&tr, &c));
    CHECK(tr.max_dev == 0u && !tr.ready);

    uint16_t blk[256];
    uint64_t g = 0u, t_us = 1000000u;
    detect_mic_onset_t on;

    // 1. Pre-warmup loud bang (ready == false) MUST NOT pollute max_dev!
    for (size_t i = 0u; i < 256u; i++) blk[i] = (i == 32u) ? 3900u : 2000u;
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(!tr.ready && tr.max_dev == 0u);
    g += 256u; t_us += 2048u;

    // 2. Complete 8 quiet warmup blocks at DC=2000 +/- 10 -> ready == true, max_dev STILL 0!
    for (unsigned b = 0u; b < DETECT_MIC_STREAM_WARMUP_BLOCKS; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = (i & 1u) ? 2010u : 1990u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }
    CHECK(tr.ready && tr.max_dev == 0u && tr.thr_peak == 120u && tr.thr_pre == 30u);

    // 3. Bit-15 ERR word (0x8000 | 4095) MUST NOT pollute max_dev!
    for (size_t i = 0u; i < 256u; i++) blk[i] = (i == 10u) ? (uint16_t)(0x8000u | 4095u) : 2000u;
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr.conv_err && tr.max_dev == 0u && tr.onsets == 0u && tr.slow_rejected == 0u);
    g += 256u; t_us += 2048u;

    // 4. Subthreshold pulses (< thr_peak=120, onsets=0, slow_rej=0) update max_dev accurately
    //    for both positive and negative deviations and stay monotonic.
    for (size_t i = 0u; i < 256u; i++) blk[i] = 2000u;
    blk[20] = 2055u; // +55 codes (< 120, returns quiet immediately)
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr.max_dev == 55u && tr.onsets == 0u && tr.slow_rejected == 0u && tr.last_peak_dev == 0u);
    g += 256u; t_us += 2048u;

    for (size_t i = 0u; i < 256u; i++) blk[i] = 2000u;
    blk[40] = 1912u; // -88 codes
    blk[80] = 2040u; // smaller +40 codes -> must not decrease max_dev
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr.max_dev == 88u && tr.onsets == 0u && tr.slow_rejected == 0u && tr.last_peak_dev == 0u);
    g += 256u; t_us += 2048u;

    // 5. Rise-time rejected pulse (slow_rejected=1, onsets=0, last_peak_dev=0) updates max_dev!
    for (size_t i = 0u; i < 256u; i++) blk[i] = 2000u;
    blk[10] = 2000u + tr.thr_pre; // starts DMIC_RISING at idx 10
    for (size_t i = 11u; i < 199u; i++) blk[i] = 2000u + tr.thr_pre + 10u; // stay elevated
    blk[199] = 2260u; // 189 * 8 = 1512 us > 1500 us -> slow_rejected!
    CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
    CHECK(tr.slow_rejected == 1u && tr.onsets == 0u && tr.last_peak_dev == 0u && tr.max_dev == 260u);
    g += 256u; t_us += 2048u;

    // 6. Overrun recovery (detect_mic_tracker_note_overrun) & subsequent 0x8000 ERR preserve max_dev!
    detect_mic_tracker_note_overrun(&tr);
    CHECK(tr.state == (uint8_t)DMIC_SYNC_QUIET && tr.max_dev == 260u);
    uint16_t err_and_quiet[4] = { (uint16_t)(0x8000u | 0u), 2000u, 2000u, 2000u };
    CHECK(!detect_mic_tracker_feed_batch(&tr, err_and_quiet, 4u, g + 500u, t_us + 4000u, 125000u, &on));
    CHECK(tr.max_dev == 260u && tr.state == (uint8_t)DMIC_IDLE);
    g += 504u; t_us += 4032u;

    // 7. Accepted sharp onset raises both last_peak_dev and max_dev; smaller later onset
    //    updates last_peak_dev while keeping session max_dev intact.
    uint16_t sharp1[4] = { 2000u, 2420u, 2000u, 2000u };
    CHECK(detect_mic_tracker_feed_batch(&tr, sharp1, 4u, g, t_us, 125000u, &on));
    CHECK(tr.onsets == 1u && tr.last_peak_dev == 420u && tr.max_dev == 420u);
    g += 4u; t_us += 32u;
    for (unsigned b = 0u; b < 2u; b++) {
        for (size_t i = 0u; i < 256u; i++) blk[i] = 2000u;
        CHECK(!detect_mic_tracker_feed_batch(&tr, blk, 256u, g, t_us, 125000u, &on));
        g += 256u; t_us += 2048u;
    }
    uint16_t sharp2[4] = { 2000u, 2200u, 2000u, 2000u };
    CHECK(detect_mic_tracker_feed_batch(&tr, sharp2, 4u, g, t_us, 125000u, &on));
    CHECK(tr.onsets == 2u && tr.last_peak_dev == 200u && tr.max_dev == 420u);

    // 8. Fresh init resets max_dev back to 0.
    CHECK(detect_mic_tracker_init(&tr, &c));
    CHECK(tr.max_dev == 0u);
    return true;
}

// ===========================================================================
// 1.78 Task 1: Reference double-precision oracle vs hardware-VFP float
//              refine_interval() parity across fast, medium, slow, low-SNR,
//              clipped 4:1, multi-fragment, and wide 64-bit age boundaries.
// ===========================================================================
static bool ref_double_unclipped_fwhm_ns(const uint16_t *ch5, size_t len, uint32_t rate_hz,
                                         size_t base_k, size_t base_n,
                                         size_t k_lo, size_t k_hi,
                                         double *nom_ns, double *in_ns, double *out_ns) {
    uint32_t sum = 0u;
    uint16_t bmin = 4095u, bmax = 0u;
    for (size_t i = 0u; i < base_n && base_k + i < len; i++) {
        const uint16_t v = ch5[base_k + i] & 0x0FFFu;
        sum += v;
        if (v < bmin) bmin = v;
        if (v > bmax) bmax = v;
    }
    const uint16_t base = (uint16_t)(sum / base_n);
    const uint16_t bspan = (uint16_t)(bmax - bmin);
    size_t pk_k = k_lo;
    uint16_t pk_v = 0u, pk_med = 0u;
    for (size_t k = k_lo; k <= k_hi; k++) {
        const uint16_t v = ch5[k] & 0x0FFFu;
        if (v > pk_v) { pk_v = v; pk_k = k; }
        if (k >= k_lo + 2u) {
            uint16_t a = ch5[k - 2u] & 0x0FFFu, b = ch5[k - 1u] & 0x0FFFu, c = v;
            if (a > b) { uint16_t t = a; a = b; b = t; }
            if (b > c) { uint16_t t = b; b = c; c = t; }
            if (a > b) { uint16_t t = a; a = b; b = t; }
            if (b > pk_med) pk_med = b;
        }
    }
    const uint16_t h_med = (uint16_t)(pk_med - base);
    const uint16_t h_raw = (uint16_t)(pk_v - base);
    const uint16_t thr50 = (uint16_t)(base + h_med / 2u);
    const uint16_t thr50r = (uint16_t)(base + h_raw / 2u);
    const uint16_t eb = (uint16_t)(bspan / 2u + 4u);
    const uint16_t eh = (uint16_t)(h_med / 256u);
    const uint16_t eps = eb > eh ? eb : eh;
    const uint16_t tmin = thr50 < thr50r ? thr50 : thr50r;
    const uint16_t tmax = thr50 > thr50r ? thr50 : thr50r;
    const uint16_t exc_m = bspan > 8u ? (bspan < 32u ? bspan : 32u) : 8u;
    const uint16_t exc_f = (uint16_t)(base + exc_m);
    const uint16_t tlo = (tmin > (uint16_t)(exc_f + eps)) ? (uint16_t)(tmin - eps) : exc_f;
    const uint16_t thi = ((uint32_t)tmax + eps < pk_v) ? (uint16_t)(tmax + eps) : pk_v;

    double f50 = 0.0, fin = 0.0, fout = 0.0, r50 = 0.0, rin = 0.0, rout = 0.0;
    bool f50_ok = false, fin_ok = false, fout_ok = false;
    bool r50_ok = false, rin_ok = false, rout_ok = false;
    uint16_t prev = pk_v;
    for (size_t j = pk_k; j > k_lo; ) {
        j--;
        const uint16_t s = ch5[j] & 0x0FFFu;
        if (!fin_ok && s < thi) { fin = (double)j + (double)(thi - s) / (double)(prev - s); fin_ok = true; }
        if (!f50_ok && s < thr50) { f50 = (double)j + (double)(thr50 - s) / (double)(prev - s); f50_ok = true; }
        if (prev >= tlo && s < tlo) { fout = (double)j + (double)(tlo - s) / (double)(prev - s); fout_ok = true; }
        else if (s >= tlo) fout_ok = false;
        prev = s;
    }
    prev = pk_v;
    for (size_t j = pk_k; j < k_hi; ) {
        j++;
        const uint16_t s = ch5[j] & 0x0FFFu;
        if (!rin_ok && s < thi) { rin = (double)j - (double)(thi - s) / (double)(prev - s); rin_ok = true; }
        if (!r50_ok && s < thr50) { r50 = (double)j - (double)(thr50 - s) / (double)(prev - s); r50_ok = true; }
        if (prev >= tlo && s < tlo) { rout = (double)j - (double)(tlo - s) / (double)(prev - s); rout_ok = true; }
        else if (s >= tlo) rout_ok = false;
        prev = s;
    }
    if (!f50_ok || !fin_ok || !fout_ok || !r50_ok || !rin_ok || !rout_ok) return false;
    const double ns = 1.0e9 / (double)rate_hz;
    const double w50 = r50 - f50;
    double win = rin - fin; if (win > w50) win = w50;
    double wout = rout - fout; if (wout < w50) wout = w50;
    *nom_ns = w50 * ns;
    *in_ns  = win * ns;
    *out_ns = wout * ns;
    return true;
}

static bool ref_double_clipped_4to1_ns(const uint16_t *ch5, size_t len, uint32_t rate_hz,
                                       size_t base_k, size_t base_n,
                                       size_t k_lo, size_t k_hi, double *nom_ns) {
    uint32_t sum = 0u;
    for (size_t i = 0u; i < base_n && base_k + i < len; i++) sum += ch5[base_k + i] & 0x0FFFu;
    const uint16_t base = (uint16_t)(sum / base_n);
    size_t sat_lo = k_hi, sat_hi = k_lo;
    for (size_t k = k_lo; k <= k_hi; k++) {
        if ((ch5[k] & 0x0FFFu) >= DETECT_SAT_CODE) {
            if (k < sat_lo) sat_lo = k;
            if (k > sat_hi) sat_hi = k;
        }
    }
    if (sat_lo >= sat_hi) return false;
    const uint16_t l1 = (uint16_t)(base + 800u);
    const uint16_t l2 = (uint16_t)(base + 3200u);
    double f1 = 0.0, f2 = 0.0, r1 = 0.0, r2 = 0.0;
    bool f1_ok = false, f2_ok = false, r1_ok = false, r2_ok = false;
    uint16_t prev = ch5[sat_lo] & 0x0FFFu;
    for (size_t j = sat_lo; j > k_lo; ) {
        j--;
        const uint16_t s = ch5[j] & 0x0FFFu;
        if (!f2_ok && s < l2) { f2 = (double)j + (double)(l2 - s) / (double)(prev - s); f2_ok = true; }
        if (!f1_ok && s < l1) { f1 = (double)j + (double)(l1 - s) / (double)(prev - s); f1_ok = true; }
        prev = s;
    }
    prev = ch5[sat_hi] & 0x0FFFu;
    for (size_t j = sat_hi; j < k_hi; ) {
        j++;
        const uint16_t s = ch5[j] & 0x0FFFu;
        if (!r2_ok && s < l2) { r2 = (double)j - (double)(l2 - s) / (double)(prev - s); r2_ok = true; }
        if (!r1_ok && s < l1) { r1 = (double)j - (double)(l1 - s) / (double)(prev - s); r1_ok = true; }
        prev = s;
    }
    if (!f1_ok || !f2_ok || !r1_ok || !r2_ok) return false;
    const double w1 = r1 - f1, w2 = r2 - f2;
    const double fwhm = sqrt(0.5 * (w1 * w1 - w2 * w2));
    *nom_ns = fwhm * (1.0e9 / (double)rate_hz);
    return true;
}

static bool v178_float_refine_double_parity(void) {
    static uint16_t ch5[4096];
    const uint32_t rate = 125000u; // 8 us / sample
    const float path_mm = 40.0f;

    // 1. Unclipped suite: fast (~65 m/s), medium (~25 m/s), slow (~4.5 m/s),
    //    low-SNR (~30 m/s, 220-code peak + deterministic +/-10 code noise),
    //    and multi-fragment chatter (fragments = 2).
    const struct {
        double   fwhm_s;
        uint16_t amp;
        uint16_t noise;
        uint16_t fragments;
        uint16_t exp_q;
    } ucases[] = {
        {   77.0, 2200u,  0u, 1u, DQ_OK      }, // ~65 m/s fast
        {  200.0, 2000u,  0u, 1u, DQ_OK      }, // ~25 m/s medium
        {  700.0, 1800u,  0u, 1u, DQ_OK      }, // ~7.1 m/s slow
        {  166.5,  500u,  6u, 1u, DQ_OK      }, // ~30 m/s low-SNR (~12% FS) with noise
        {  150.0, 1900u,  0u, 2u, DQ_CHATTER }, // multi-fragment pass
    };
    for (size_t ci = 0u; ci < sizeof ucases / sizeof ucases[0]; ci++) {
        const double fwhm_s   = ucases[ci].fwhm_s;
        const double fall_k   = (fwhm_s * 0.90 > 80.0) ? (fwhm_s * 0.90) : 80.0;
        const double center_k = fall_k + 0.5 * fwhm_s;
        make_gaussian(ch5, 3840u, 120u, ucases[ci].amp, center_k, fwhm_s);
        if (ucases[ci].noise > 0u) {
            uint32_t rng = 0x12345678u + (uint32_t)ci * 97u;
            for (size_t k = 0u; k < 3840u; k++) {
                rng = rng * 1664525u + 1013904223u;
                const int32_t d = (int32_t)(rng % (2u * ucases[ci].noise + 1u)) - (int32_t)ucases[ci].noise;
                int32_t v = (int32_t)ch5[k] + d;
                if (v < 0) v = 0;
                if (v > 4095) v = 4095;
                ch5[k] = (uint16_t)v;
            }
        }
        // Realistic Schmitt trigger sits slightly newer than 50% fall and wider than FWHM.
        const double   schmitt_fall_k = fall_k - 0.15 * fwhm_s;
        const uint32_t cmp_us = (uint32_t)llround(fwhm_s * 1.4 * 8.0);
        const uint64_t age_us = (uint64_t)llround(schmitt_fall_k * 8.0);
        detect_shot_snap_t snap = {
            .ch5 = ch5, .len = 3840u, .rate_hz = rate, .decim = 1u,
            .t_snap_us = 100000u, .t_newest_min_us = 100000u, .t_newest_max_us = 100000u,
        };
        detect_shot_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.cmp_transit_us      = cmp_us;
        ev.fragments           = ucases[ci].fragments;
        ev.t_last_fall_min_us  = 100000u - age_us;
        ev.t_last_fall_max_us  = 100000u - age_us;
        ev.t_last_fall_est_us  = 100000u - age_us;
        ev.t_ref_us            = 100000u;
        ev.age_us              = age_us;
        ev.sat_history         = (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN;

        detect_shot_refined_t out;
        (void)detect_shot_refine_event(&snap, &ev, path_mm, &out);
        CHECK(out.quality == ucases[ci].exp_q);
        CHECK(out.speed_valid);

        const uint64_t n_span = ((uint64_t)cmp_us * rate + 500000u) / 1000000u;
        const uint64_t k_fall = ((uint64_t)age_us * rate + 500000u) / 1000000u;
        const uint64_t guard  = (ucases[ci].fragments > 1u) ? n_span : (n_span / 2u);
        const size_t k_lo = (size_t)((k_fall > guard) ? (k_fall - guard) : 0u);
        size_t k_hi = (size_t)(k_fall + n_span + guard);
        size_t base_k = (size_t)((uint64_t)k_hi + n_span);
        if (base_k + 256u > 3840u) { base_k = 3840u - 256u; k_hi = base_k - 1u; }

        double ref_nom_ns = 0.0, ref_in_ns = 0.0, ref_out_ns = 0.0;
        CHECK(ref_double_unclipped_fwhm_ns(ch5, 3840u, rate, base_k, 256u, k_lo, k_hi,
                                           &ref_nom_ns, &ref_in_ns, &ref_out_ns));
        // Parity within <= 0.25 us (250 ns) AND strict certified outward enclosure!
        CHECK(fabs((double)out.adc_transit_ns - ref_nom_ns) <= 250.0);
        CHECK((double)out.adc_transit_lo_ns <= ref_in_ns + 1e-6);
        CHECK((double)out.adc_transit_hi_ns >= ref_out_ns - 1e-6);
        const double ref_v_nom = ((double)path_mm * 1.0e6) / ref_nom_ns;
        const double ref_v_lo  = ((double)path_mm * 1.0e6) / ref_out_ns;
        const double ref_v_hi  = ((double)path_mm * 1.0e6) / ref_in_ns;
        CHECK(fabs((double)out.speed_mps - ref_v_nom) <= 0.005);
        CHECK((double)out.speed_lo_mps <= ref_v_lo + 1e-6);
        CHECK((double)out.speed_hi_mps >= ref_v_hi - 1e-6);
        CHECK(out.speed_lo_mps <= out.speed_mps && out.speed_mps <= out.speed_hi_mps);
    }

    // 2. Clipped 4:1 saturated pulse (~28 m/s, 6500-code synthetic peak clipped at 4095).
    {
        const double fwhm_s = 178.5; // ~1428 us -> ~28 m/s
        const double center_k = 40.0 + 1.2 * fwhm_s;
        make_gaussian(ch5, 3840u, 120u, 6500u, center_k, fwhm_s);
        // Find actual falling 800-code crossing so cmp_transit_us / age match real Schmitt.
        size_t fall_k = 0u, rise_k = 0u;
        for (size_t k = 0u; k < 1000u; k++) {
            if (!fall_k && ch5[k] >= 210u) fall_k = k;
            if (ch5[k] >= 300u) rise_k = k;
        }
        const uint32_t cmp_us = (uint32_t)((rise_k - fall_k) * 8u);
        const uint64_t age_us = (uint64_t)fall_k * 8u;
        detect_shot_snap_t snap = {
            .ch5 = ch5, .len = 3840u, .rate_hz = rate, .decim = 1u,
            .t_snap_us = 100000u, .t_newest_min_us = 100000u, .t_newest_max_us = 100000u,
        };
        detect_shot_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.cmp_transit_us     = cmp_us;
        ev.fragments          = 1u;
        ev.t_last_fall_min_us = 100000u - age_us;
        ev.t_last_fall_max_us = 100000u - age_us;
        ev.t_last_fall_est_us = 100000u - age_us;
        ev.t_ref_us           = 100000u;
        ev.age_us             = age_us;
        ev.sat_history        = (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED;

        detect_shot_refined_t out;
        (void)detect_shot_refine_event(&snap, &ev, path_mm, &out);
        CHECK(out.quality == DQ_SATURATED);
        CHECK(out.speed_valid && out.adc_clip_frac_q8 > 0u);
        CHECK(out.adc_transit_lo_ns == 0u && out.adc_transit_hi_ns == 0u);
        CHECK(out.speed_lo_mps == 0.0f && out.speed_hi_mps == 0.0f);

        double ref_clip_ns = 0.0;
        CHECK(ref_double_clipped_4to1_ns(ch5, 3840u, rate, 3584u, 256u, 0u, 1200u, &ref_clip_ns));
        CHECK(fabs((double)out.adc_transit_ns - ref_clip_ns) <= 250.0);
        const double ref_v = ((double)path_mm * 1.0e6) / ref_clip_ns;
        CHECK(fabs((double)out.speed_mps - ref_v) <= 0.005);
    }

    // 3. Exact 64-bit boundary guard: huge age (> 2^24 samples) MUST fail closed
    //    (DQ_WINDOW_CLIP | DQ_NO_CROSSING) with zero 24-bit float rounding aliasing!
    {
        make_gaussian(ch5, 1024u, 120u, 2000u, 150.0, 100.0);
        detect_shot_snap_t snap = {
            .ch5 = ch5, .len = 1024u, .rate_hz = rate, .decim = 1u,
            .t_snap_us = 200000000000ull,
            .t_newest_min_us = 200000000000ull,
            .t_newest_max_us = 200000000000ull,
        };
        detect_shot_event_t ev;
        memset(&ev, 0, sizeof ev);
        ev.cmp_transit_us     = 800u;
        ev.fragments          = 1u;
        ev.t_last_fall_min_us = 1000u;
        ev.t_last_fall_max_us = 1000u;
        ev.t_last_fall_est_us = 1000u;
        ev.t_ref_us           = 200000000000ull;
        ev.age_us             = 199999999000ull;
        detect_shot_refined_t out;
        (void)detect_shot_refine_event(&snap, &ev, path_mm, &out);
        CHECK((out.quality & (DQ_WINDOW_CLIP | DQ_NO_CROSSING)) == (DQ_WINDOW_CLIP | DQ_NO_CROSSING));
        CHECK(!out.speed_valid);
    }
    return true;
}

// 1.82: Double-buffered pre-rise quiet baseline retention across slow transits (> 25 ms):
//   - Works under HPF_TRACK (check_drift = false) while keeping idle_blk_* == 0
//   - Resets partial quiet block when v > thr_low and promotes previous completed block
//     so sub-thr_low and thr_low..thr_high rising feet never contaminate adc_baseline
//   - 27.6 ms slow putt (3 ms pre-rise foot, rising 50% still in [0..3839]) refines
//     cleanly with true ~9-code baseline and zero spurious DQ_NO_CROSSING (both !compact_ok
//     and contaminated compact_full_ring tail)
//   - > 30.72 ms (~42.6 ms) transit whose rising 50% scrolled out reports true ~9-code
//     adc_baseline AND honestly flags DQ_WINDOW_CLIP | DQ_NO_CROSSING
//   - ev == NULL (detect_shot_refine) backward compatibility preserved.
static bool v182_slow_transit_pre_edge_baseline(void) {
    const uint32_t rate = 125000u;
    const uint16_t base = 9u;
    detect_adc_cfg_t acfg;
    detect_adc_cfg_default(&acfg);
    acfg.check_drift = false; // HPF_TRACK default

    // 1. Double-buffer promotion & pre-rise foot guard in DSHOT_ADC_IDLE.
    {
        detect_adc_fsm_t fsm;
        detect_shot_event_t ev;
        uint16_t blk[256];
        CHECK(detect_adc_init(&fsm, &acfg, base));
        CHECK(fsm.pre_edge_baseline == base);
        uint64_t g = 0u;

        // Enter DSHOT_ADC_IDLE on first quiet sample -> 0 completed blocks => base_code.
        blk[0] = base;
        CHECK(detect_adc_feed_batch(&fsm, blk, 1u, g, 10000u, 10000u, rate, &ev, NULL) == DSHOT_ADC_NONE);
        CHECK(fsm.state == DSHOT_ADC_IDLE && fsm.pre_edge_baseline == base);
        g += 1u;

        // Block 1 (mean 11): only 1 block completed -> fallback to latest completed block (11).
        for (size_t i = 0u; i < 256u; i++) blk[i] = 11u;
        CHECK(detect_adc_feed_batch(&fsm, blk, 256u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_NONE);
        CHECK(fsm.pre_edge_baseline == 11u && fsm.idle_blk_n == 0u && fsm.idle_drift_blks == 0u);
        g += 256u;

        // Block 2 (mean 10): promotes previous block (11), buffers 10.
        for (size_t i = 0u; i < 256u; i++) blk[i] = 10u;
        CHECK(detect_adc_feed_batch(&fsm, blk, 256u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_NONE);
        CHECK(fsm.pre_edge_baseline == 11u && fsm.quiet_prev_mean == 10u);
        g += 256u;

        // Block 3 & 4 (steady mean 9): promotes 10, then promotes 9.
        for (size_t i = 0u; i < 256u; i++) blk[i] = 9u;
        CHECK(detect_adc_feed_batch(&fsm, blk, 256u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_NONE);
        CHECK(fsm.pre_edge_baseline == 10u && fsm.quiet_prev_mean == 9u);
        g += 256u;
        CHECK(detect_adc_feed_batch(&fsm, blk, 256u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_NONE);
        CHECK(fsm.pre_edge_baseline == 9u && fsm.quiet_prev_mean == 9u);
        g += 256u;

        // Block 5 (gentle sub-thr_low foot rising 9..80, mean ~45): step > 2 holds pre_edge_baseline == 9!
        for (size_t i = 0u; i < 256u; i++) blk[i] = (uint16_t)(9u + (i * 72u) / 255u);
        CHECK(detect_adc_feed_batch(&fsm, blk, 256u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_NONE);
        CHECK(fsm.pre_edge_baseline == 9u && fsm.quiet_prev_mean > 40u);
        g += 256u;

        // Partial quiet block (100 samples at 90 <= thr_low) interrupted by 3 ms pre-rise foot
        // (thr_low=99 < v < thr_high=189): MUST reset partial block and keep pre_edge_baseline == 9!
        for (size_t i = 0u; i < 100u; i++) blk[i] = 90u;
        CHECK(detect_adc_feed_batch(&fsm, blk, 100u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_NONE);
        CHECK(fsm.quiet_blk_n == 100u && fsm.pre_edge_baseline == 9u);
        g += 100u;

        for (size_t s = 0u; s < 375u; s++) {
            uint16_t ramp = (uint16_t)(100u + (s * 88u) / 374u); // 100..188 (thr_low..thr_high)
            CHECK(detect_adc_feed_batch(&fsm, &ramp, 1u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_NONE);
            CHECK(fsm.state == DSHOT_ADC_IDLE && fsm.quiet_blk_n == 0u && fsm.pre_edge_baseline == 9u);
            g += 1u;
        }
        CHECK(fsm.idle_blk_n == 0u && fsm.idle_blk_sum == 0u && fsm.idle_drift_blks == 0u);

        // Pulse crosses thr_high and closes -> latched event carries exact pre_edge_baseline == 9!
        for (size_t i = 0u; i < 40u; i++) blk[i] = 800u;
        for (size_t i = 40u; i < 64u; i++) blk[i] = 9u;
        CHECK(detect_adc_feed_batch(&fsm, blk, 64u, g, 10000u + g * 8u, 10000u + g * 8u, rate, &ev, NULL) == DSHOT_ADC_EMITTED);
        CHECK(ev.pre_edge_baseline_valid == 1u && ev.pre_edge_baseline == 9u);
    }

    // 2. 27.6 ms slow putt (sigma=960 samples, amp=650, ~3.0 ms pre-rise foot thr_low..thr_high,
    //    rising 50% still inside [0..3839]): verify both !compact_ok (2 ms snapshot age) and
    //    immediate snapshot (contaminated compact_full_ring tail) report true adc_baseline == 9
    //    and refine cleanly without spurious DQ_NO_CROSSING!
    {
        static uint16_t chrono[9000];
        static uint16_t snap_nf[DETECT_SHOT_COPY_MAX_GROUPS];
        const double sigma = 960.0;
        const double amp   = 650.0;
        const double center = 5000.0; // > 40 ms of leading quiet & gentle Gaussian foot
        for (size_t i = 0u; i < 9000u; i++) {
            const double d = ((double)i - center) / sigma;
            double v = (double)base + amp * exp(-0.5 * d * d);
            if (v > 4095.0) v = 4095.0;
            chrono[i] = (uint16_t)llround(v);
        }

        detect_adc_fsm_t fsm;
        CHECK(detect_adc_init(&fsm, &acfg, base));
        detect_shot_event_t ev;
        memset(&ev, 0, sizeof ev);
        bool emitted = false;
        size_t consumed_total = 0u;
        const uint64_t t0 = 100000u;
        for (size_t pos = 0u; pos < 9000u && !emitted; pos += 128u) {
            const size_t n = (9000u - pos < 128u) ? (9000u - pos) : 128u;
            size_t c = 0u;
            const uint64_t tp = t0 + (uint64_t)pos * 8u;
            if (detect_adc_feed_batch(&fsm, chrono + pos, n, (uint64_t)pos, tp, tp, rate, &ev, &c) == DSHOT_ADC_EMITTED) {
                consumed_total = pos + c;
                emitted = true;
            }
        }
        CHECK(emitted && ev.pre_edge_baseline_valid == 1u &&
              ev.pre_edge_baseline >= base && ev.pre_edge_baseline <= (uint16_t)(base + 2u));
        CHECK(ev.cmp_transit_us >= 27000u && ev.cmp_transit_us <= 28200u);
        CHECK(ev.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);

        const double exp_fwhm_ns = 2.0 * sqrt(2.0 * log(2.0)) * sigma * 8000.0;

        // 2a. !compact_ok: snapshot ends 2.0 ms (250 samples) after ev.t_ref_us so
        //     k_fall_max + n_span + 256 > 3840 AND snap_nf[3839] sits inside the >100-code foot!
        const size_t end_2a = consumed_total + 250u;
        CHECK(end_2a <= 9000u && end_2a >= DETECT_SHOT_COPY_MAX_GROUPS);
        for (size_t k = 0u; k < DETECT_SHOT_COPY_MAX_GROUPS; k++) {
            snap_nf[k] = chrono[end_2a - 1u - k];
        }
        CHECK(snap_nf[DETECT_SHOT_COPY_MAX_GROUPS - 1u] > 100u); // tail is inside pre-rise foot!

        const uint64_t t_new_2a = t0 + (uint64_t)(end_2a - 1u) * 8u;
        detect_shot_snap_t snap = {
            .ch5 = snap_nf, .len = DETECT_SHOT_COPY_MAX_GROUPS, .rate_hz = rate, .decim = 1u,
            .t_snap_us = t_new_2a, .t_newest_min_us = t_new_2a, .t_newest_max_us = t_new_2a,
        };
        detect_shot_refined_t ref;
        uint16_t q = detect_shot_refine_event(&snap, &ev, 35.1f, &ref);
        CHECK((q & DQ_WINDOW_CLIP) != 0u);
        CHECK((q & DQ_NO_CROSSING) == 0u); // NO spurious DQ_NO_CROSSING!
        CHECK(!ref.speed_valid);
        CHECK(ref.adc_baseline == ev.pre_edge_baseline && ref.adc_baseline <= (uint16_t)(base + 2u));
        CHECK(ref.adc_peak >= 645u && ref.adc_peak <= 655u);
        CHECK(fabs((double)ref.adc_transit_ns - exp_fwhm_ns) < 50000.0); // within 50 us of 18.085 ms
        CHECK(abs(ref.adc_asym_q8) <= 8);
        CHECK(ref.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);

        // Negative control (ev == NULL via detect_shot_refine): legacy tail sampling sees > 100 codes!
        const uint64_t age_2a = t_new_2a - ev.t_last_fall_est_us;
        detect_shot_refined_t ref_null;
        uint16_t q_null = detect_shot_refine(&snap, ev.cmp_transit_us, ev.fragments, age_2a, 35.1f, &ref_null);
        CHECK((q_null & DQ_WINDOW_CLIP) != 0u && !ref_null.speed_valid);
        CHECK(ref_null.adc_baseline == snap_nf[DETECT_SHOT_COPY_MAX_GROUPS - 1u] &&
              ref_null.adc_baseline > 100u);

        // 2b. Immediate snapshot (age ~56 us, compact_ok initially true, [3584..3839] contaminated
        //     at > 100 codes by the 3 ms pre-rise foot): demotes to DQ_WINDOW_CLIP with true quiet floor!
        for (size_t k = 0u; k < DETECT_SHOT_COPY_MAX_GROUPS; k++) {
            snap_nf[k] = chrono[consumed_total - 1u - k];
        }
        const uint64_t t_new_2b = t0 + (uint64_t)(consumed_total - 1u) * 8u;
        snap.t_snap_us = t_new_2b; snap.t_newest_min_us = t_new_2b; snap.t_newest_max_us = t_new_2b;
        q = detect_shot_refine_event(&snap, &ev, 35.1f, &ref);
        CHECK((q & DQ_WINDOW_CLIP) != 0u && (q & DQ_NO_CROSSING) == 0u && !ref.speed_valid);
        CHECK(ref.adc_baseline == ev.pre_edge_baseline && ref.adc_baseline <= (uint16_t)(base + 2u));
        CHECK(ref.adc_peak >= 645u && ref.adc_peak <= 655u);
        CHECK(fabs((double)ref.adc_transit_ns - exp_fwhm_ns) < 50000.0);
        CHECK(abs(ref.adc_asym_q8) <= 8);
    }

    // 3. 42.6 ms very slow transit (> 30.72 ms, rising 50% scrolled out of ring):
    //    MUST report true quiet adc_baseline (9) AND honestly flag DQ_WINDOW_CLIP | DQ_NO_CROSSING!
    {
        static uint16_t chrono[12000];
        static uint16_t snap_nf[DETECT_SHOT_COPY_MAX_GROUPS];
        const double sigma = 1450.0;
        const double amp   = 700.0;
        const double center = 7000.0;
        for (size_t i = 0u; i < 12000u; i++) {
            const double d = ((double)i - center) / sigma;
            double v = (double)base + amp * exp(-0.5 * d * d);
            if (v > 4095.0) v = 4095.0;
            chrono[i] = (uint16_t)llround(v);
        }

        detect_adc_fsm_t fsm;
        CHECK(detect_adc_init(&fsm, &acfg, base));
        detect_shot_event_t ev;
        memset(&ev, 0, sizeof ev);
        bool emitted = false;
        size_t consumed_total = 0u;
        const uint64_t t0 = 200000u;
        for (size_t pos = 0u; pos < 12000u && !emitted; pos += 128u) {
            const size_t n = (12000u - pos < 128u) ? (12000u - pos) : 128u;
            size_t c = 0u;
            const uint64_t tp = t0 + (uint64_t)pos * 8u;
            if (detect_adc_feed_batch(&fsm, chrono + pos, n, (uint64_t)pos, tp, tp, rate, &ev, &c) == DSHOT_ADC_EMITTED) {
                consumed_total = pos + c;
                emitted = true;
            }
        }
        CHECK(emitted && ev.pre_edge_baseline_valid == 1u &&
              ev.pre_edge_baseline >= base && ev.pre_edge_baseline <= (uint16_t)(base + 3u));
        CHECK(ev.cmp_transit_us > 40000u && ev.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);

        for (size_t k = 0u; k < DETECT_SHOT_COPY_MAX_GROUPS; k++) {
            snap_nf[k] = chrono[consumed_total - 1u - k];
        }
        CHECK(snap_nf[DETECT_SHOT_COPY_MAX_GROUPS - 1u] > 400u); // rising 50% scrolled out!

        const uint64_t t_new = t0 + (uint64_t)(consumed_total - 1u) * 8u;
        detect_shot_snap_t snap = {
            .ch5 = snap_nf, .len = DETECT_SHOT_COPY_MAX_GROUPS, .rate_hz = rate, .decim = 1u,
            .t_snap_us = t_new, .t_newest_min_us = t_new, .t_newest_max_us = t_new,
        };
        detect_shot_refined_t ref;
        uint16_t q = detect_shot_refine_event(&snap, &ev, 35.1f, &ref);
        CHECK((q & (DQ_WINDOW_CLIP | DQ_NO_CROSSING)) == (DQ_WINDOW_CLIP | DQ_NO_CROSSING));
        CHECK(ref.adc_baseline == ev.pre_edge_baseline && ref.adc_baseline <= (uint16_t)(base + 3u));
        CHECK(!ref.speed_valid && ref.adc_transit_ns == 0u);
        CHECK(ref.sat_history == DETECT_SAT_HIST_KNOWN_CLEAN);
    }

    return true;
}

// An interrupted stream must not compare a fresh quiet block to a pre-blockage
// skirt. The next pulse starts after just ONE new 2.048 ms block.
static bool v182_post_blocked_quiet(void) {
    detect_adc_cfg_t cfg;
    detect_adc_cfg_default(&cfg);
    cfg.check_drift = false;
    detect_adc_fsm_t fsm;
    detect_shot_event_t ev;
    CHECK(detect_adc_init(&fsm, &cfg, 9u));
    static uint16_t a[11000];
    size_t n = 0u;
    for (size_t i = 0; i < 513u; i++) a[n++] = 9u;
    for (size_t i = 0; i < 10002u; i++) a[n++] = 500u; // >80 ms
    for (size_t i = 0; i < 8u + 256u; i++) a[n++] = 39u;
    for (size_t i = 0; i < 40u; i++) a[n++] = 800u;
    for (size_t i = 0; i < 8u; i++) a[n++] = 39u;
    CHECK(detect_adc_feed_batch(&fsm, a, n, 0u, 0u, 0u, 125000u, &ev, NULL) == DSHOT_ADC_EMITTED);
    CHECK(fsm.blocked_discarded == 1u && ev.pre_edge_baseline_valid);
    CHECK(ev.pre_edge_baseline == 39u);
    return true;
}

// +/-2 codes of ripple across blocks is quiet, but adjacent means differ
// by four codes forever. A sustained new floor must displace the old one.
static bool v182_quiet_ripple(void) {
    detect_adc_cfg_t cfg;
    detect_adc_cfg_default(&cfg);
    cfg.check_drift = false;
    detect_adc_fsm_t fsm;
    CHECK(detect_adc_init(&fsm, &cfg, 9u));
    uint16_t a[256] = { 9u };
    CHECK(detect_adc_feed_batch(&fsm, a, 1u, 0u, 0u, 0u, 125000u, NULL, NULL) == DSHOT_ADC_NONE);
    for (unsigned b = 0; b < 24u; ++b) {
        const uint64_t g = 1u + 256u * b;
        for (size_t i = 0; i < 256u; i++)
            a[i] = (uint16_t)(b < 2u ? 9u : (b & 1u) ? 41u : 37u);
        CHECK(detect_adc_feed_batch(&fsm, a, 256u, g, g * 8u, g * 8u, 125000u, NULL, NULL) == DSHOT_ADC_NONE);
        if (b >= 4u) CHECK(fsm.pre_edge_baseline >= 37u && fsm.pre_edge_baseline <= 41u);
    }
    CHECK(fsm.idle_blk_n == 0u && fsm.idle_blk_sum == 0u && fsm.idle_drift_blks == 0u);
    return true;
}

static bool v182_gaussian_edge(uint16_t amp, double sigma) {
    static uint16_t a[13000], nf[DETECT_SHOT_COPY_MAX_GROUPS];
    const double fwhm = sigma * 2.0 * sqrt(2.0 * log(2.0));
    make_gaussian(a, 13000u, 9u, amp, 9000.0, fwhm);
    detect_adc_cfg_t cfg;
    detect_adc_cfg_default(&cfg);
    cfg.check_drift = false;
    detect_adc_fsm_t fsm;
    detect_shot_event_t ev;
    CHECK(detect_adc_init(&fsm, &cfg, 9u));
    size_t end = 0u;
    CHECK(detect_adc_feed_batch(&fsm, a, 13000u, 0u, 0u, 0u, 125000u, &ev, &end) == DSHOT_ADC_EMITTED);
    CHECK(ev.pre_edge_baseline_valid && ev.pre_edge_baseline >= 9u && ev.pre_edge_baseline <= 12u);
    CHECK(end >= DETECT_SHOT_COPY_MAX_GROUPS);
    for (size_t i = 0; i < DETECT_SHOT_COPY_MAX_GROUPS; ++i) nf[i] = a[end - 1u - i];
    const detect_shot_snap_t snap = {
        .ch5 = nf, .len = DETECT_SHOT_COPY_MAX_GROUPS, .rate_hz = 125000u, .decim = 1u,
        .t_snap_us = (end - 1u) * 8u,
    };
    detect_shot_refined_t r;
    const uint16_t q = detect_shot_refine_event(&snap, &ev, 35.1f, &r);
    CHECK(detect_shot_last_scan_ops() <= 6u * snap.len);
    if (ev.cmp_transit_us < 25000u) {
        // A quiet compact tail must give exactly the legacy refinement.
        detect_shot_refined_t legacy;
        ev.pre_edge_baseline_valid = 0u;
        CHECK(detect_shot_refine_event(&snap, &ev, 35.1f, &legacy) == DQ_OK);
        CHECK(r.speed_valid && memcmp(&legacy, &r, sizeof r) == 0);
        return true;
    }
    CHECK(ev.cmp_transit_us <= 30720u);
    if (amp == 3500u) {
        // 25.256 ms: the compact tail rises from 16 to 35 codes. Its mean
        // of 23 is only 14 above quiet, not enough to trip a +16 guard.
        CHECK(nf[3839] == 16u && nf[3584] > 30u);
    } else {
        // 30.272 ms: observed 50% crossing, but the older OUTER uncertainty
        // bracket has left the ring. Report only the diagnostic measurement.
        CHECK(nf[3839] == 181u && nf[3839] < 9u + amp / 2u);
        CHECK(r.adc_transit_lo_ns == 0u && r.adc_transit_hi_ns == 0u);
    }
    CHECK(q == DQ_WINDOW_CLIP && !r.speed_valid);
    CHECK(r.adc_baseline == ev.pre_edge_baseline && r.adc_peak == 9u + amp - r.adc_baseline);
    CHECK(fabs((double)r.adc_transit_ns - fwhm * 8000.0) < 100000.0 && abs(r.adc_asym_q8) <= 8);
    return true;
}

static bool v182_compact_tail(void) {
    return v182_gaussian_edge(1200u, 550.0) && v182_gaussian_edge(3500u, 614.0);
}

static bool v182_retained_half_height(void) {
    return v182_gaussian_edge(350u, 1351.0);
}

// 1.83 Task 2: Self-diagnosing refine_reject_mask + reject_peak_dev while keeping
// out.adc_peak == 0 on DQ_NO_CROSSING returns and both fields 0 on clean refinement.
static bool v183_refine_reject_mask_and_peak_dev(void) {
    static uint16_t buf[2048];
    const uint32_t rate_hz = 125000u;
    const uint16_t base    = 100u;

    // 1. Clean Gaussian -> DQ_OK, refine_reject_mask == 0, reject_peak_dev == 0
    {
        for (size_t k = 0u; k < 2048u; k++) {
            const double d = ((double)k - 300.0) / 40.0;
            buf[k] = (uint16_t)(base + (uint16_t)llround(1200.0 * exp(-0.5 * d * d)));
        }
        const detect_shot_snap_t snap = {
            .ch5 = buf, .len = 2048u, .rate_hz = rate_hz, .decim = 1u,
        };
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, 800u, 1u, 2000u, 37.0f, &r);
        CHECK(q == DQ_OK && r.speed_valid && r.adc_peak == 1200u);
        CHECK(r.refine_reject_mask == 0u && r.reject_peak_dev == 0u);
    }

    // 2. Bimodal valley -> DQ_NO_CROSSING, NOT_UNIMODAL set, adc_peak == 0, reject_peak_dev > 0
    {
        for (size_t k = 0u; k < 2048u; k++) {
            const double d1 = ((double)k - 250.0) / 22.0;
            const double d2 = ((double)k - 350.0) / 22.0;
            double v = (double)base + 1100.0 * (exp(-0.5 * d1 * d1) + exp(-0.5 * d2 * d2));
            if (k >= 230u && k <= 370u && v < (double)(base + 200u)) v = (double)(base + 200u);
            buf[k] = (uint16_t)llround(v);
        }
        const detect_shot_snap_t snap = {
            .ch5 = buf, .len = 2048u, .rate_hz = rate_hz, .decim = 1u,
        };
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, 1600u, 1u, 1800u, 37.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid && r.adc_peak == 0u);
        CHECK((r.refine_reject_mask & DETECT_REJ_NOT_UNIMODAL) != 0u);
        CHECK(r.reject_peak_dev >= 1050u && r.reject_peak_dev <= 1250u);
    }

    // 3. Two disjoint eligible excursions in feasible fall band -> ELIG_MULTI set
    {
        for (size_t k = 0u; k < 2048u; k++) {
            const double d1 = ((double)k - 220.0) / 8.0;
            const double d2 = ((double)k - 300.0) / 8.0;
            const double a1 = 900.0 * exp(-0.5 * d1 * d1);
            const double a2 = 1350.0 * exp(-0.5 * d2 * d2);
            buf[k] = (uint16_t)(base + (uint16_t)llround(a1 + a2));
        }
        const detect_shot_snap_t snap = {
            .ch5 = buf, .len = 2048u, .rate_hz = rate_hz, .decim = 1u,
        };
        detect_shot_refined_t r;
        // age_us = 2000 -> k_fall = 250; cmp_transit_us = 2000 -> n_span = 250
        // fall band = [250 - 50, 250 + 100] = [200, 350] covers both falling edges!
        const uint16_t q = detect_shot_refine(&snap, 2000u, 1u, 2000u, 37.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid && r.adc_peak == 0u);
        CHECK((r.refine_reject_mask & DETECT_REJ_ELIG_MULTI) != 0u);
        CHECK(r.reject_peak_dev >= 1300u && r.reject_peak_dev <= 1400u);
    }

    // 4. Flat shelf on falling flank + long tail -> F_FLAT and/or TAIL_LIM set
    {
        for (size_t k = 0u; k < 2048u; k++) buf[k] = base;
        for (size_t k = 0u; k < 2048u; k++) {
            double v = (double)base;
            if (k >= 120u && k < 230u) {
                // Slow linear skirt on falling (newer) side -> long tail & flat flank
                v = (double)base + 60.0 + 480.0 * ((double)(k - 120u) / 110.0);
            } else if (k >= 230u && k < 270u) {
                // Horizontal mid-flank shelf around ~55% height -> F_FLAT
                v = (double)base + 540.0;
            } else if (k >= 270u && k <= 360u) {
                const double d = ((double)k - 310.0) / 18.0;
                v = (double)base + 1100.0 * exp(-0.5 * d * d);
                if (k < 290u && v < (double)(base + 540u)) v = (double)(base + 540u);
            }
            buf[k] = (uint16_t)llround(v);
        }
        const detect_shot_snap_t snap = {
            .ch5 = buf, .len = 2048u, .rate_hz = rate_hz, .decim = 1u,
        };
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, 1600u, 1u, 1800u, 37.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid && r.adc_peak == 0u);
        CHECK((r.refine_reject_mask & (DETECT_REJ_F_FLAT | DETECT_REJ_R_FLAT | DETECT_REJ_TAIL_LIM)) != 0u);
        CHECK(r.reject_peak_dev >= 1050u && r.reject_peak_dev <= 1150u);
    }

    // 5. Flat baseline (zero excursions) -> ELIG_ZERO set, reject_peak_dev == 0
    {
        for (size_t k = 0u; k < 2048u; k++) buf[k] = base;
        const detect_shot_snap_t snap = {
            .ch5 = buf, .len = 2048u, .rate_hz = rate_hz, .decim = 1u,
        };
        detect_shot_refined_t r;
        const uint16_t q = detect_shot_refine(&snap, 1000u, 1u, 2000u, 37.0f, &r);
        CHECK((q & DQ_NO_CROSSING) != 0u && !r.speed_valid && r.adc_peak == 0u);
        CHECK(r.refine_reject_mask == DETECT_REJ_ELIG_ZERO && r.reject_peak_dev == 0u);
    }

    return true;
}

// 1.83 Task 3: Passive ~224 ms streaming O(1) causal STA/LTA + peak latch.
static bool v183_mic_stalta_click_quiet_and_expiry(void) {
    detect_mic_stalta_t st;
    detect_mic_stalta_summary_t sum;
    uint16_t chunk[256];

    detect_mic_stalta_init(&st);

    // 1. Before warmup (< 4096 samples): !WARMED, stalta_q8 == 0, lead_us == 0
    for (size_t i = 0u; i < 256u; i++) chunk[i] = (uint16_t)(2048u + ((i & 1u) ? 1u : 0u) - ((i & 1u) ? 0u : 1u));
    for (uint64_t g = 0u; g < 2048u; g += 256u) {
        detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
    }
    detect_mic_stalta_summarize(&st, 2047u, &sum);
    CHECK((sum.flags & DETECT_MIC_STALTA_F_WARMED) == 0u);
    CHECK((sum.flags & DETECT_MIC_STALTA_F_HIT) == 0u);
    CHECK(sum.stalta_q8 == 0u && sum.lead_us == 0 && sum.peak_dev >= 1u && sum.peak_dev <= 2u);

    // 2. Complete warmup (reach 4096+ samples) with stationary +/-1 count noise -> stays quiet (< 768)
    for (uint64_t g = 2048u; g < 10240u; g += 256u) {
        detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
    }
    detect_mic_stalta_summarize(&st, 10239u, &sum);
    CHECK((sum.flags & DETECT_MIC_STALTA_F_WARMED) != 0u);
    CHECK((sum.flags & DETECT_MIC_STALTA_F_HIT) == 0u);
    CHECK((sum.flags & (DETECT_MIC_STALTA_F_CLIPPED | DETECT_MIC_STALTA_F_OVERRUN)) == 0u);
    CHECK(sum.stalta_q8 > 0u && sum.stalta_q8 < DETECT_MIC_STALTA_HIT_Q8);
    CHECK(sum.peak_dev >= 1u && sum.peak_dev <= 2u);

    // 3. Soft 11-count 0.5 ms (64-sample) click at g = 10240..10303, then 120 ms (15000 groups) quiet
    {
        uint16_t click_buf[256];
        for (size_t i = 0u; i < 256u; i++) {
            if (i < 64u) click_buf[i] = (uint16_t)(2048u + ((i & 1u) ? 11u : 0u) - ((i & 1u) ? 0u : 11u));
            else         click_buf[i] = chunk[i];
        }
        detect_mic_stalta_feed_batch(&st, click_buf, 256u, 10240u);
        for (uint64_t g = 10496u; g < 25344u; g += 256u) {
            detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
        }
        const uint64_t fall_g = 10240u + 15000u; // 120.0 ms after click onset
        detect_mic_stalta_summarize(&st, fall_g, &sum);
        CHECK((sum.flags & (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT)) ==
              (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT));
        CHECK(sum.stalta_q8 >= DETECT_MIC_STALTA_HIT_Q8);
        CHECK(sum.peak_dev == 11u);
        // Peak STA lands near end of the 64-sample (512 us) click -> lead_us ~= 119,500 us
        CHECK(sum.lead_us >= 119000 && sum.lead_us <= 120500);
    }

    // 4. Advance > 256 ms (~265 ms = 33,280 groups) of quiet +/-1 noise -> click expires cleanly!
    for (uint64_t g = 25344u; g < 43520u; g += 256u) {
        detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
    }
    detect_mic_stalta_summarize(&st, 43519u, &sum);
    CHECK((sum.flags & DETECT_MIC_STALTA_F_WARMED) != 0u);
    CHECK((sum.flags & DETECT_MIC_STALTA_F_HIT) == 0u);
    CHECK(sum.stalta_q8 < DETECT_MIC_STALTA_HIT_Q8 && sum.peak_dev == 1u);

    // 5. Verify bit-15 skip, clipped flag (4095), overrun flag, and causal lead_us.
    {
        detect_mic_stalta_note_overrun(&st);
        uint16_t post_buf[256];
        for (size_t i = 0u; i < 256u; i++) post_buf[i] = chunk[i];
        post_buf[10] = (uint16_t)(4095u | 0x8000u); // bit-15 conv_err MUST be skipped (not clipped!)
        detect_mic_stalta_feed_batch(&st, post_buf, 256u, 43520u);
        detect_mic_stalta_summarize(&st, 43775u, &sum);
        CHECK((sum.flags & DETECT_MIC_STALTA_F_OVERRUN) != 0u);
        CHECK((sum.flags & DETECT_MIC_STALTA_F_CLIPPED) == 0u);
        CHECK(sum.peak_dev == 1u);

        // A post-fall clip cannot be the winning latch for a pre-impact window.
        for (size_t i = 20u; i < 84u; i++) post_buf[i] = 4095u;
        detect_mic_stalta_feed_batch(&st, post_buf, 256u, 43776u);
        detect_mic_stalta_summarize(&st, 43780u, &sum);
        CHECK((sum.flags & (DETECT_MIC_STALTA_F_CLIPPED | DETECT_MIC_STALTA_F_HIT)) == 0u);
        CHECK(sum.lead_us >= 0 && sum.peak_dev <= 1u);
        detect_mic_stalta_summarize(&st, 44031u, &sum);
        CHECK((sum.flags & (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT |
                            DETECT_MIC_STALTA_F_CLIPPED | DETECT_MIC_STALTA_F_OVERRUN)) ==
              (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT |
               DETECT_MIC_STALTA_F_CLIPPED | DETECT_MIC_STALTA_F_OVERRUN));
        CHECK(sum.lead_us > 0 && sum.peak_dev >= 2046u);
    }

    // 6. One rail sample just before group low-word and epoch rollovers.
    // With a quiet DC of 2048 the denominator floor is 512: 2048*16*256/512.
    const uint64_t hit = (1ull << 32) - 100u;
    const uint16_t rail = 0u;
    for (size_t i = 0u; i < 256u; i++) chunk[i] = 2048u;
    detect_mic_stalta_init(&st);
    for (uint64_t g = hit - 4096u; g < hit; g += 256u)
        detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
    detect_mic_stalta_note_overrun(&st);
    detect_mic_stalta_feed_batch(&st, &rail, 1u, hit);
    detect_mic_stalta_summarize(&st, hit, &sum);
    CHECK(sum.flags == 0x0fu && sum.peak_dev == 2048u && sum.stalta_q8 == 16384u && sum.lead_us == 0);
    for (uint64_t g = hit + 1u; g < hit + 28000u; ) {
        const size_t n = (hit + 28000u - g > 256u) ? 256u : (size_t)(hit + 28000u - g);
        detect_mic_stalta_feed_batch(&st, chunk, n, g);
        g += n;
    }
    detect_mic_stalta_summarize(&st, hit + 27999u, &sum);
    CHECK(sum.flags == 0x0fu && sum.peak_dev == 2048u && sum.lead_us == 223992);
    detect_mic_stalta_feed_batch(&st, chunk, 1u, hit + 28000u);
    detect_mic_stalta_summarize(&st, hit + 28000u, &sum);
    CHECK(!(sum.flags & (DETECT_MIC_STALTA_F_CLIPPED | DETECT_MIC_STALTA_F_OVERRUN)));
    CHECK(sum.peak_dev == 0u && sum.stalta_q8 < 16384u && sum.lead_us < 224000);

    // Even completely invalid epochs must retire old latches before modulo reuse.
    for (size_t i = 0u; i < 256u; i++) chunk[i] = 0x8fffu;
    for (uint64_t g = hit + 28001u; g <= hit + 65536u; g += 256u)
        detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
    detect_mic_stalta_summarize(&st, hit + 65536u, &sum);
    CHECK(sum.flags == DETECT_MIC_STALTA_F_WARMED && sum.stalta_q8 == 0u && sum.peak_dev == 0u);

    // 7. Frozen for exactly 4096 high samples; slow updates resume on sample 4097.
    detect_mic_stalta_init(&st);
    for (size_t i = 0u; i < 256u; i++) chunk[i] = 2048u;
    for (uint64_t g = 0u; g < 4096u; g += 256u)
        detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
    for (size_t i = 0u; i < 256u; i++) chunk[i] = 4095u;
    for (uint64_t g = 4096u; g < 8192u; g += 256u) {
        detect_mic_stalta_feed_batch(&st, chunk, 256u, g);
        CHECK(st.dc_q12 == (2048u << 12) && st.lta_q16 == 0u);
    }
    detect_mic_stalta_feed_batch(&st, chunk, 1u, 8192u);
    CHECK(st.dc_q12 == (2048u << 12) + 2047u && st.lta_q16 == 2047u * 16u);
    detect_mic_stalta_summarize(&st, 8192u, &sum);
    CHECK(sum.stalta_q8 == UINT16_MAX);

    return true;
}

// 1.84: Near-rail op-amp clipping triggers DETECT_MIC_STALTA_F_CLIPPED (<= 16 || >= 4079)
// while loud non-clipped peaks (17, 100, 3995, 4078) and bit-15 error tags stay clear.
static bool v184_mic_stalta_near_rail_clipped(void) {
    detect_mic_stalta_t st;
    detect_mic_stalta_summary_t sum;
    uint16_t quiet[256];
    for (size_t i = 0u; i < 256u; i++) quiet[i] = 2048u;

    // 1. Loud non-clipped peaks (17, 100, 3995, 4078) and bit-15 tagged near-rail stay clear.
    static const uint16_t clean_samples[] = {
        17u, 100u, 3995u, 4078u, (uint16_t)(4u | 0x8000u), (uint16_t)(4091u | 0x8000u),
    };
    detect_mic_stalta_init(&st);
    for (uint64_t g = 0u; g < 4096u; g += 256u)
        detect_mic_stalta_feed_batch(&st, quiet, 256u, g);
    for (size_t i = 0u; i < sizeof(clean_samples) / sizeof(clean_samples[0]); i++) {
        const uint64_t g = 4096u + (uint64_t)i;
        detect_mic_stalta_feed_batch(&st, &clean_samples[i], 1u, g);
        detect_mic_stalta_summarize(&st, g, &sum);
        CHECK((sum.flags & DETECT_MIC_STALTA_F_WARMED) != 0u);
        CHECK((sum.flags & DETECT_MIC_STALTA_F_CLIPPED) == 0u);
    }

    // 2. Near-rail saturated samples (0, 4, 16, 4079, 4091, 4095) each set CLIPPED
    //    and expire cleanly after DETECT_MIC_STALTA_LOOKBACK_G (28,000 groups).
    static const uint16_t clipped_samples[] = { 0u, 4u, 16u, 4079u, 4091u, 4095u };
    for (size_t i = 0u; i < sizeof(clipped_samples) / sizeof(clipped_samples[0]); i++) {
        detect_mic_stalta_init(&st);
        for (uint64_t g = 0u; g < 4096u; g += 256u)
            detect_mic_stalta_feed_batch(&st, quiet, 256u, g);
        detect_mic_stalta_feed_batch(&st, &clipped_samples[i], 1u, 4096u);
        detect_mic_stalta_summarize(&st, 4096u, &sum);
        CHECK((sum.flags & DETECT_MIC_STALTA_F_CLIPPED) != 0u);
        CHECK((sum.flags & DETECT_MIC_STALTA_F_HIT) != 0u);
        detect_mic_stalta_summarize(&st, 4096u + DETECT_MIC_STALTA_LOOKBACK_G, &sum);
        CHECK((sum.flags & DETECT_MIC_STALTA_F_CLIPPED) == 0u);
    }
    return true;
}

// 1.85 (FW-1): Live causal STA/LTA trigger for beam-off MIC_ONLY putt mode:
//   - Requires >= 6 quiet epochs (~197 ms) + in-range DC bias (rejects railed amp)
//   - Arming transient during warmup never false-triggers and delays readiness cleanly
//   - Soft putt click (pk=76, ratio>=3.0x) triggers promptly with valid onset metadata
//   - Noise below min_dev (pk=15 < 20) OR below ratio (< 3.0x) is strictly rejected
//   - Post-arm_sync / note_overrun requires quiet witness before accepting next click
static bool v185_fw1_mic_stalta_live_trigger(void) {
    detect_mic_stalta_t st;
    detect_mic_stalta_live_t lv;
    detect_mic_stalta_live_cfg_t cfg;
    detect_mic_stalta_live_cfg_default(&cfg);
    CHECK(cfg.thr_q8 == 768u && cfg.min_dev == 20u);
    CHECK(detect_mic_stalta_live_cfg_valid(&cfg));
    detect_mic_stalta_live_cfg_t bad = { 383u, 20u };
    CHECK(!detect_mic_stalta_live_cfg_valid(&bad));
    bad.thr_q8 = 768u; bad.min_dev = 7u;
    CHECK(!detect_mic_stalta_live_cfg_valid(&bad));

    uint16_t quiet[256], railed[256], loud_floor[256];
    for (size_t i = 0u; i < 256u; i++) {
        quiet[i]      = (uint16_t)(2048u + ((i & 1u) ? 4u : 0u) - ((i & 1u) ? 0u : 4u)); // ~4-code floor
        railed[i]     = 4095u;
        loud_floor[i] = (uint16_t)(2048u + ((i & 1u) ? 25u : 0u) - ((i & 1u) ? 0u : 25u));
    }

    // 1. Railed mic amp NEVER warms up.
    CHECK(detect_mic_stalta_live_init(&lv, &st, &cfg));
    uint64_t g = 0u;
    for (unsigned b = 0u; b < 128u; b++, g += 256u) {
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, railed, 256u, g, g * 8u, 125000u, NULL));
    }
    CHECK(!lv.ready);

    // 2. Warmup guard: loud arming transient mid-warmup never fires, and requires
    //    full >= 6 quiet epochs (~197 ms) before ready==true.
    CHECK(detect_mic_stalta_live_init(&lv, &st, &cfg));
    g = 0u;
    for (unsigned b = 0u; b < 16u; b++, g += 256u) { // 1 epoch (32.7 ms)
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, NULL));
    }
    CHECK(!lv.ready);
    uint16_t click[256];
    memcpy(click, quiet, sizeof(click));
    for (size_t i = 32u; i < 96u; i++) {
        const int16_t sgn = ((i / 3u) & 1u) ? 1 : -1;
        click[i] = (uint16_t)(2048 + sgn * 400);
    }
    // Loud transient during epoch 1 must NOT fire or declare ready.
    CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, click, 256u, g, g * 8u, 125000u, NULL));
    g += 256u;
    CHECK(!lv.ready);
    // Still not ready after 4 total epochs (~131 ms).
    for (unsigned b = 0u; b < 48u; b++, g += 256u) {
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, NULL));
    }
    CHECK(!lv.ready);
    // Complete >= 6 quiet epochs -> ready==true cleanly.
    for (unsigned b = 0u; b < 64u && !lv.ready; b++, g += 256u) {
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, NULL));
    }
    CHECK(lv.ready);

    // 3. Noise rejection A: pk < min_dev (15 < 20 codes) even on dead-quiet floor.
    detect_mic_stalta_live_arm_sync(&lv, &st);
    detect_mic_onset_t mon;
    CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, &mon));
    g += 256u;
    uint16_t tiny[256];
    for (size_t i = 0u; i < 256u; i++) {
        tiny[i] = (i >= 40u && i < 120u)
                ? (uint16_t)(2048 + (((i & 1u) ? 1 : -1) * 15))
                : 2048u;
    }
    CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, tiny, 256u, g, g * 8u, 125000u, &mon));
    g += 256u;
    CHECK(lv.onsets == 0u);

    // 4. Soft putt trigger: AC click with pk = 76 codes (ratio >> 3.0x) fires cleanly!
    uint16_t putt[256];
    memcpy(putt, quiet, sizeof(putt));
    for (size_t i = 64u; i < 128u; i++) {
        // Oscillating 10-20 kHz click crossing zero every 3 samples, peak = 76
        const int16_t sgn = ((i / 3u) & 1u) ? 1 : -1;
        const int16_t amp = (i % 3u == 0u) ? 0 : 76;
        putt[i] = (uint16_t)(2048 + sgn * amp);
    }
    CHECK(detect_mic_stalta_live_feed_batch(&lv, &st, putt, 256u, g, g * 8u, 125000u, &mon));
    CHECK(lv.onsets == 1u && mon.peak_dev == 76u && mon.baseline >= 2044u && mon.baseline <= 2052u);
    CHECK(mon.onset_group >= g + 64u && mon.onset_group < g + 128u);
    detect_mic_stalta_summary_t sum;
    detect_mic_stalta_summarize(&st, g + 255u, &sum);
    CHECK((sum.flags & (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT)) ==
          (DETECT_MIC_STALTA_F_WARMED | DETECT_MIC_STALTA_F_HIT));
    CHECK(sum.stalta_q8 >= 768u && sum.peak_dev == 76u);

    // 5. Noise rejection B: pk >= 20 (40 codes) but ratio < 3.0x on loud steady floor.
    CHECK(detect_mic_stalta_live_init(&lv, &st, &cfg));
    g = 0u;
    // Lower min_dev? No, use min_dev=30 so loud_floor (25 codes) is quiet during warmup.
    cfg.min_dev = 30u;
    CHECK(detect_mic_stalta_live_init(&lv, &st, &cfg));
    for (unsigned b = 0u; b < 120u && !lv.ready; b++, g += 256u) {
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, loud_floor, 256u, g, g * 8u, 125000u, NULL));
    }
    CHECK(lv.ready);
    uint16_t mild[256];
    for (size_t i = 0u; i < 256u; i++) {
        mild[i] = (uint16_t)(2048 + (((i & 1u) ? 1 : -1) * ((i >= 40u && i < 120u) ? 45 : 25)));
    }
    CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, mild, 256u, g, g * 8u, 125000u, &mon));
    CHECK(lv.onsets == 0u);
    return true;
}

static bool v185_fw1_stalta_quiet_boundary(void) {
    detect_mic_stalta_t st;
    detect_mic_stalta_live_t lv;
    uint16_t quiet[256], noisy[256];
    for (unsigned i = 0; i < 256u; ++i) {
        quiet[i] = 2048u;
        noisy[i] = (i & 1u) ? 2148u : 1948u;
    }
    // Loud first epoch with in-range DC: bias alone isn't quiet evidence.
    CHECK(detect_mic_stalta_live_init(&lv, &st, NULL));
    uint64_t g = 0u;
    for (; g < 4096u; g += 256u)
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, noisy, 256u, g, g * 8u, 125000u, NULL));
    CHECK(lv.warm_samples < 2048u && !lv.ready);

    // First quiet qualification mid-batch is followed by a click BEFORE READY.
    CHECK(detect_mic_stalta_live_init(&lv, &st, NULL));
    for (g = 0; g < DETECT_MIC_STALTA_LIVE_WARMUP_N - 256u; g += 256u)
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, NULL));
    CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 128u, g, g * 8u, 125000u, NULL));
    g += 128u;
    memcpy(noisy, quiet, 128u * sizeof(quiet[0]));
    CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, noisy, 256u, g, g * 8u, 125000u, NULL));
    CHECK(!lv.ready && lv.quiet_tail == 0u && lv.onsets == 0u);
    g += 256u;
    for (unsigned b = 0; b < 16u && !lv.ready; ++b, g += 256u)
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, NULL));
    CHECK(lv.ready);
    // Simulate waiting for live pacing: a discontinuity interrupts the tail.
    detect_mic_stalta_live_note_overrun(&lv, &st);
    CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, NULL));
    CHECK(!lv.ready && lv.quiet_tail <= 256u);

    // Quiet codes 0,+8,0,-8 relative to DC: mean |dev| = 4, RMS = sqrt(32).
    // LINK_SHOT_MIC's Q4 RMS must not accidentally report the LTA instead.
    CHECK(detect_mic_stalta_live_init(&lv, &st, NULL));
    for (unsigned i = 0u; i < 256u; ++i)
        quiet[i] = (i & 1u) ? ((i & 2u) ? 2040u : 2056u) : 2048u;
    for (g = 0u; g < 32768u; g += 256u)
        CHECK(!detect_mic_stalta_live_feed_batch(&lv, &st, quiet, 256u, g, g * 8u, 125000u, NULL));
    CHECK(lv.ready);
    detect_mic_stalta_live_arm_sync(&lv, &st);
    detect_mic_onset_t mon;
    CHECK(detect_mic_stalta_live_feed_batch(&lv, &st, noisy, 256u, g, g * 8u, 125000u, &mon));
    CHECK(mon.quiet_rms_x16 >= 90u && mon.quiet_rms_x16 <= 91u);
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
        TEST(option_b_schmitt_fsm_core_and_adversarial),
        TEST(option_b_clipped_fwhm_recovery_and_adversarial),
        TEST(option_b_board5_real_seq24_and_seq28_regression),
        TEST(v168_clip_frac_q8_and_zero_bounds),
        TEST(v168_mic_onset_scoring_and_bit15_safety),
        TEST(v170_adc_check_drift_policy),
        TEST(v172_b_streaming_mic_tracker_and_rejection),
        TEST(v174_rev06_streaming_sat_history_and_wrap),
        TEST(v174_mic_railed_warmup_and_clipped_hit),
        TEST(v177_fw2_mic_tracker_max_dev),
        TEST(v178_float_refine_double_parity),
        TEST(v182_slow_transit_pre_edge_baseline),
        TEST(v182_post_blocked_quiet),
        TEST(v182_quiet_ripple),
        TEST(v182_compact_tail),
        TEST(v182_retained_half_height),
        TEST(v183_refine_reject_mask_and_peak_dev),
        TEST(v183_mic_stalta_click_quiet_and_expiry),
        TEST(v184_mic_stalta_near_rail_clipped),
        TEST(v185_fw1_mic_stalta_live_trigger),
        TEST(v185_fw1_stalta_quiet_boundary),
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
