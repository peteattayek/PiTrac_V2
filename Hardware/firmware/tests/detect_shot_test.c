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
