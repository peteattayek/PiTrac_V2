// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
//
// Host tests for config_store.c on a fake flash: the dual-slot record, its
// sequence numbers, the guard, and the Phase 8.6 halt telemetry's automatic
// writes (2026-10-19). No hardware, no SDK: the two config sectors are 8 KB of
// host memory behind XIP_BASE (mocks/hardware/flash.h).
#include "config_store.h"
#include "board.h"
#include "shot.h"
#include "telemetry.h"
#include "power_fsm.h"
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *test_name;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s failed: %s\n", __FILE__, __LINE__, test_name, #condition); \
        return false; \
    } \
} while (0)

#define SLOTS_OFFSET (PICO_FLASH_SIZE_BYTES - 2u * FLASH_SECTOR_SIZE)

static uint8_t   s_flash[2u * FLASH_SECTOR_SIZE];   // slot A, then slot B
uintptr_t        mock_xip_base;
uintptr_t        mock_image_end;
static unsigned  attempts, erases;
static unsigned  skip_writes;      // writes that report success and never happen
static uint32_t  last_erase;

static void in_slots(uint32_t offs, size_t count) {
    if (offs < SLOTS_OFFSET || offs + count > SLOTS_OFFSET + sizeof(s_flash)) {
        fprintf(stderr, "%s: flash access outside the config sectors: 0x%lx + %u\n",
                test_name, (unsigned long)offs, (unsigned)count);
        exit(2);
    }
}

void flash_range_erase(uint32_t offs, size_t count) {
    in_slots(offs, count);
    if (offs % FLASH_SECTOR_SIZE || count != FLASH_SECTOR_SIZE) exit(2);
    erases++;
    last_erase = offs;
    memset(s_flash + (offs - SLOTS_OFFSET), 0xFF, count);
}

void flash_range_program(uint32_t offs, const uint8_t *data, size_t count) {
    in_slots(offs, count);
    for (size_t i = 0; i < count; i++)             // programming only clears bits
        s_flash[offs - SLOTS_OFFSET + i] &= data[i];
}

int flash_safe_execute(void (*func)(void *), void *param, uint32_t timeout_ms) {
    (void)timeout_ms;
    attempts++;
    if (skip_writes) { skip_writes--; return PICO_OK; }
    func(param);
    return PICO_OK;
}

// What config_store.c reads from the rest of the firmware.
static pstate_t state;
static uint32_t state_ms, clock_ms;
static bool     beam_on, armed, pi_present, pi_sensed, s_strobe_live;
static shot_state_t s_shot_state;
static shot_cfg_t   s_shot_applied;
static unsigned     s_shot_apply_calls;
static unsigned     s_shot_restore_calls;
pstate_t power_fsm_state(void)        { return state; }
uint32_t power_state_elapsed_ms(void) { return state_ms; }
bool     power_pi_present(void)       { return pi_present; }
// power_fsm.c's definition, over this file's two inputs (image 1.10, V19-F1).
bool     power_pi_maybe_present(void) { return pi_present || pi_sensed; }
bool     beam_enabled(void)           { return beam_on; }
bool     detect_armed(void)           { return armed; }
shot_state_t shot_state(void)         { return s_shot_state; }
bool     strobe_live_armed(void)      { return s_strobe_live; }
void     shot_cfg_default(shot_cfg_t *out) {
    memset(out, 0, sizeof *out);
    out->x_ref_mm       = STROBE_EXIT_CENTER_MM;
    out->quiet_us       = DETECT_SHOT_QUIET_US_DEFAULT;
    out->min_transit_us = DETECT_SHOT_MIN_TRANSIT_US_DEFAULT;
    out->hand           = STROBE_HAND_RH;
    out->pattern_mode   = STROBE_PAT_LUT;
    out->cam_timeout_us = SHOT_CAM_TIMEOUT_DEFAULT;
}
void     shot_set_cfg(const shot_cfg_t *c) { s_shot_applied = *c; s_shot_apply_calls++; }
void     shot_restore_cfg(const shot_cfg_t *c) { s_shot_applied = *c; s_shot_apply_calls++; s_shot_restore_calls++; }
float    beam_duty(void)              { return 0.02f; }
bool     beam_configure(uint32_t f, float d, int32_t p) { (void)f; (void)d; (void)p; return true; }
// beam.c's range (board.h's BEAM_FREQ_*, 1-200 kHz), which cfg_apply_beam() uses from
// image 1.18; stop_test runs the real one against the real beam.c (cfg_carrier_comes_back).
bool     beam_freq_allowed(uint32_t f) { return f >= 1000u && f <= 200000u; }
static float    g_scale_applied;
static unsigned g_scale_calls;
static uint32_t g_coalesce_applied;
static unsigned g_coalesce_calls;
bool     adc_set_5vin_scale(float s) {
    if (!adc_5vin_scale_valid(s)) return false;
    g_scale_applied = s;
    g_scale_calls++;
    return true;
}
float    adc_default_5vin_scale(void) { return 1.063f; }
void     detect_set_coalesce_us(uint32_t us) { g_coalesce_applied = us; g_coalesce_calls++; }
void     detect_set_path_mm(float mm) { (void)mm; }
// cfg_apply_threshold()'s target. -1 = never called since the fixture reset.
static int32_t  thr_applied;
static unsigned thr_calls;
void     detect_threshold_set_level(uint16_t level) { thr_applied = level; thr_calls++; }
absolute_time_t get_absolute_time(void) { return (uint64_t)clock_ms * 1000u; }
uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000u); }

static const pitrac_cfg_t *slot(int s) {
    return (const pitrac_cfg_t *)(s_flash + (size_t)s * FLASH_SECTOR_SIZE);
}

// A power-on: RAM is gone, flash is not. What main() does, in its order.
static void boot(void) {
    telemetry_test_power_on();
    cfg_init();
    telemetry_init(cfg()->telemetry, TELE_BOOT_POWER_ON);
    state = PS_STANDBY;
    state_ms = 0u;
}

static void reset_fixture(void) {
    memset(s_flash, 0xFF, sizeof(s_flash));
    mock_xip_base = (uintptr_t)s_flash - SLOTS_OFFSET;
    mock_image_end = 80u * 1024u;
    attempts = erases = skip_writes = 0u;
    last_erase = 0u;
    state = PS_STANDBY;
    state_ms = 0u;
    clock_ms = 1000u;
    beam_on = armed = pi_present = pi_sensed = false;
    s_shot_state = SHOT_IDLE;
    memset(&s_shot_applied, 0, sizeof s_shot_applied);
    s_shot_apply_calls = 0u;
    s_shot_restore_calls = 0u;
    thr_applied = -1;
    thr_calls = 0u;
}

// The firmware's CRC is the standard reflected CRC-32; a record an older
// firmware wrote can be built with this one.
static uint32_t crc32_ref(const void *data, size_t len) {
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static void quiet_standby(void) {
    state = PS_STANDBY;
    state_ms = TELEMETRY_SAVE_QUIET_MS;
}

// ---------------------------------------------------------------------------

static bool blank_flash_defaults(void) {
    boot();
    CHECK(strcmp(cfg_source(), "defaults") == 0);
    CHECK(cfg()->seq == 0u);
    CHECK(telemetry_source() == TELE_FROM_NOTHING);
    CHECK(attempts == 0u);
    return true;
}

static bool save_and_reload(void) {
    boot();
    cfg_mut()->u12b_gain = 20.0f;
    CHECK(cfg_save());
    CHECK(erases == 1u && last_erase == SLOTS_OFFSET);       // slot A first
    CHECK(slot(0)->seq == 1u);
    CHECK(slot(0)->telemetry_only == 0u);
    CHECK(slot(0)->telemetry[TELE_BOOTS] == 1u);             // the telemetry rides along
    CHECK(slot(0)->telemetry[TELE_W_LAYOUT] == TELE_LAYOUT);
    CHECK(!telemetry_dirty());
    boot();
    CHECK(strcmp(cfg_source(), "slot A") == 0);
    CHECK(cfg()->u12b_gain == 20.0f);
    CHECK(telemetry_source() == TELE_FROM_FLASH);
    CHECK(telemetry_get(TELE_BOOTS) == 2u);
    return true;
}

// Each write goes to the slot NOT holding the newest record, so a reset during
// the erase can only cost the write in progress.
static bool slots_alternate(void) {
    boot();
    for (uint32_t i = 0; i < 5u; i++) {
        CHECK(cfg_save());
        uint32_t expect = SLOTS_OFFSET + (i % 2u) * FLASH_SECTOR_SIZE;
        CHECK(last_erase == expect);
        CHECK(slot((int)(i % 2u))->seq == i + 1u);
        if (i) CHECK(slot((int)((i + 1u) % 2u))->seq == i);  // the previous one survives
    }
    return true;
}

// The bug found 2026-10-19: `cfg default` zeroed the RAM seq, the next save
// wrote seq 1 beside an older record with a higher one, and the next boot
// quietly loaded the older record.
static bool default_then_save_sticks(void) {
    boot();
    cfg_mut()->u12b_gain = 20.0f;
    CHECK(cfg_save());                 // A, seq 1
    CHECK(cfg_save());                 // B, seq 2
    CHECK(cfg_save());                 // A, seq 3
    cfg_defaults(cfg_mut());           // `cfg default`
    CHECK(cfg_save());                 // must be seq 4, in B
    CHECK(slot(1)->seq == 4u);
    boot();
    CHECK(cfg()->u12b_gain == 14.5f);  // the defaults, not seq 3's 20
    CHECK(cfg()->seq == 4u);
    CHECK(strcmp(cfg_source(), "slot B") == 0);
    return true;
}

// A record written before 2026-10-19: zeros where the telemetry goes. It loads
// as before, the telemetry starts from nothing, and the first automatic write
// keeps every calibration field.
static bool old_record_upgrade(void) {
    pitrac_cfg_t old;
    cfg_defaults(&old);
    old.seq = 5u;
    old.u12b_gain = 20.0f;
    old.hpf_sel_track = 0u;
    old.crc32 = crc32_ref(&old, sizeof(old) - sizeof(uint32_t));
    memcpy(s_flash, &old, sizeof(old));
    boot();
    CHECK(strcmp(cfg_source(), "slot A") == 0);       // the CRC is the standard one
    CHECK(cfg()->u12b_gain == 20.0f);
    CHECK(telemetry_source() == TELE_FROM_NOTHING);
    quiet_standby();
    cfg_telemetry_service();
    CHECK(erases == 1u && last_erase == SLOTS_OFFSET + FLASH_SECTOR_SIZE);
    CHECK(slot(1)->seq == 6u);
    CHECK(slot(1)->u12b_gain == 20.0f && slot(1)->hpf_sel_track == 0u);
    CHECK(slot(1)->telemetry_only == 0u);
    CHECK(slot(1)->telemetry[TELE_BOOTS] == 1u);
    CHECK(memcmp(slot(0), &old, sizeof(old)) == 0);   // the old one untouched
    return true;
}

// Only in STANDBY, only after the quiet time, only with something new.
static bool tele_waits_for_quiet_standby(void) {
    boot();
    CHECK(telemetry_dirty());          // the boot itself
    state = PS_BENCH_RUNNING;
    state_ms = 600000u;
    cfg_telemetry_service();
    state = PS_RUNNING;
    cfg_telemetry_service();
    state = PS_STANDBY;
    state_ms = TELEMETRY_SAVE_QUIET_MS - 1u;
    cfg_telemetry_service();
    CHECK(attempts == 0u);
    state_ms = TELEMETRY_SAVE_QUIET_MS;
    cfg_telemetry_service();
    CHECK(attempts == 1u && erases == 1u);
    CHECK(!telemetry_dirty());
    cfg_telemetry_service();           // nothing new
    CHECK(attempts == 1u);
    telemetry_count(TELE_PI_SHUTDOWN_REQ);
    cfg_telemetry_service();
    CHECK(attempts == 2u);
    return true;
}

// The automatic write keeps the LAST SAVED calibration: a change made in RAM
// and never saved is not persisted behind the operator's back.
static bool tele_saves_flash_record_not_ram(void) {
    boot();
    cfg_mut()->u12b_gain = 20.0f;
    CHECK(cfg_save());
    cfg_mut()->u12b_gain = 30.0f;      // not saved
    telemetry_count(TELE_PI_POWER_CUT);
    quiet_standby();
    cfg_telemetry_service();
    CHECK(erases == 2u);
    CHECK(cfg()->u12b_gain == 30.0f);  // RAM untouched
    CHECK(cfg()->seq == 2u);
    boot();
    CHECK(cfg()->u12b_gain == 20.0f);
    CHECK(strcmp(cfg_source(), "slot B") == 0);
    CHECK(telemetry_get(TELE_PI_POWER_CUT) == 1u);
    return true;
}

// On a board that never had `cfg save`, the record is the defaults, and says so.
static bool tele_only_record(void) {
    boot();
    quiet_standby();
    cfg_telemetry_service();
    CHECK(erases == 1u);
    CHECK(slot(0)->telemetry_only == 1u);
    CHECK(strstr(cfg_source(), "telemetry only") != NULL);
    boot();
    CHECK(strstr(cfg_source(), "telemetry only") != NULL);
    CHECK(cfg()->hpf_sel_track == 0xffu);
    CHECK(telemetry_get(TELE_BOOTS) == 2u);
    CHECK(cfg_save());                 // the operator's first save clears the mark
    CHECK(strcmp(cfg_source(), "slot B") == 0);
    CHECK(slot(1)->telemetry_only == 0u);
    return true;
}

// A write that never happened leaves the older, VALID record in that slot. The
// read-back compares the whole record, so it is not mistaken for the new one.
static bool verify_catches_lost_write(void) {
    boot();
    CHECK(cfg_save());                 // A, seq 1
    CHECK(cfg_save());                 // B, seq 2
    skip_writes = 1u;
    CHECK(!cfg_save());                // A still holds seq 1
    CHECK(slot(0)->seq == 1u);
    CHECK(cfg_save());                 // and the next try lands, as seq 3
    CHECK(slot(0)->seq == 3u);
    boot();
    CHECK(cfg()->seq == 3u);
    return true;
}

// Failed automatic writes retry after TELEMETRY_SAVE_RETRY_MS and stop after
// TELEMETRY_SAVE_MAX_FAILS; `cfg save` still works.
static bool tele_retry_and_give_up(void) {
    boot();
    quiet_standby();
    skip_writes = 100u;
    cfg_telemetry_stat_t t;
    cfg_telemetry_service();
    CHECK(attempts == 1u);
    cfg_telemetry_status(&t);
    CHECK(t.failures == 1u && t.retry_wait && !t.gave_up);
    clock_ms += TELEMETRY_SAVE_RETRY_MS - 1u;
    cfg_telemetry_service();
    CHECK(attempts == 1u);
    clock_ms += 1u;
    for (unsigned k = 2; k <= TELEMETRY_SAVE_MAX_FAILS; k++) {
        cfg_telemetry_service();
        CHECK(attempts == k);
        clock_ms += TELEMETRY_SAVE_RETRY_MS;
    }
    cfg_telemetry_status(&t);
    CHECK(t.gave_up && !t.retry_wait);
    clock_ms += 10u * TELEMETRY_SAVE_RETRY_MS;
    cfg_telemetry_service();
    CHECK(attempts == TELEMETRY_SAVE_MAX_FAILS);      // stopped for this boot
    CHECK(telemetry_dirty());
    skip_writes = 0u;
    CHECK(cfg_save());
    CHECK(!telemetry_dirty());
    return true;
}

static bool guard_blocks_writes(void) {
    boot();
    quiet_standby();
    beam_on = true;
    CHECK(!cfg_save());
    cfg_telemetry_service();
    beam_on = false;
    armed = true;
    CHECK(!cfg_save());
    armed = false;
    pi_present = true;
    CHECK(!cfg_save());
    cfg_telemetry_service();
    pi_present = false;
    pi_sensed = true;                  // a Pi's 3V3, not classified (1.10)
    CHECK(!cfg_save());
    cfg_telemetry_service();
    pi_sensed = false;
    state = PS_RUNNING;
    CHECK(!cfg_save());
    CHECK(attempts == 0u);
    state = PS_BENCH_RUNNING;          // a bench session may `cfg save`...
    CHECK(cfg_save());
    return true;
}

// Image 1.6: a saved threshold reaches the DAC at boot. Board 4 (2026-11-11)
// saved level 51 and `cfg` showed it, while every reset left the DAC at 0.
static bool threshold_restored_at_boot(void) {
    boot();
    cfg_mut()->threshold_level = 51u;
    CHECK(cfg_save());
    boot();                            // RAM gone: only flash carries the 51
    CHECK(cfg()->threshold_level == 51u);
    cfg_apply_threshold();
    CHECK(thr_calls == 1u && thr_applied == 51);
    return true;
}

// A board that never saved a threshold keeps the boot default, 0.
static bool threshold_default_zero(void) {
    boot();
    cfg_apply_threshold();
    CHECK(thr_calls == 1u && thr_applied == 0);
    return true;
}

// Above DAC_TOP cannot come from `cfg save` (detect.c clamps): a corrupt record
// with a valid CRC. Nothing is applied, so the DAC keeps detect_init()'s 0.
static bool threshold_out_of_range_ignored(void) {
    pitrac_cfg_t bad;
    cfg_defaults(&bad);
    bad.seq = 3u;
    bad.threshold_level = (uint16_t)(DAC_TOP + 1u);
    bad.crc32 = crc32_ref(&bad, sizeof(bad) - sizeof(uint32_t));
    memcpy(s_flash, &bad, sizeof(bad));
    boot();
    CHECK(strcmp(cfg_source(), "slot A") == 0);       // it loads; only the level is refused
    cfg_apply_threshold();
    CHECK(thr_calls == 0u);
    // ...and the top legal level is applied as it is.
    bad.threshold_level = (uint16_t)DAC_TOP;
    bad.seq = 4u;
    bad.crc32 = crc32_ref(&bad, sizeof(bad) - sizeof(uint32_t));
    memcpy(s_flash + FLASH_SECTOR_SIZE, &bad, sizeof(bad));
    boot();
    cfg_apply_threshold();
    CHECK(thr_calls == 1u && thr_applied == (int32_t)DAC_TOP);
    return true;
}

// The current hint is non-NULL and names `want`. A NULL hint fails the CHECK
// rather than crashing inside strstr().
static bool hint_has(const char *want) {
    const char *h = cfg_save_unblock_hint();
    return h != NULL && strstr(h, want) != NULL;
}

// Image 1.6: every refusal names the command that clears it, and the hint and
// the reason always describe the same blocker.
static bool unblock_hint_names_the_command(void) {
    boot();
    CHECK(cfg_save_blocked_reason() == NULL && cfg_save_unblock_hint() == NULL);
    beam_on = true;
    CHECK(strstr(cfg_save_blocked_reason(), "beam") != NULL);
    CHECK(hint_has("'beam off'"));
    armed = true;                      // the beam still wins: the same order as the reason
    CHECK(hint_has("'beam off'"));
    beam_on = false;
    CHECK(strstr(cfg_save_blocked_reason(), "armed") != NULL);
    CHECK(hint_has("'detect disarm'"));
    armed = false;
    pi_present = true;
    CHECK(strstr(cfg_save_blocked_reason(), "Pi") != NULL);
    CHECK(hint_has("'off'"));
    pi_present = false;
    state = PS_RUNNING;
    CHECK(strstr(cfg_save_blocked_reason(), "power state") != NULL);
    CHECK(hint_has("STANDBY"));
    state = PS_BENCH_RUNNING;
    CHECK(cfg_save_blocked_reason() == NULL && cfg_save_unblock_hint() == NULL);
    return true;
}

// Image 1.10 (review finding V19-F1): a Pi's 3V3 sensed, with no Pi classified,
// blocks a save, the telemetry write and so an update's install. Each case names
// its own fix: in BENCH_RUNNING, the FSM's late-detect debounce (classify first:
// an `off` inside it is a hard cut); in STANDBY, a Pi powered some other way.
static bool sensed_pi_blocks_writes(void) {
    boot();
    state = PS_BENCH_RUNNING;
    pi_sensed = true;
    CHECK(!cfg_save());
    CHECK(strstr(cfg_save_blocked_reason(), "3V3 is sensed") != NULL);
    CHECK(hint_has("PI_BOOTING"));
    CHECK(!hint_has("USB-C"));
    pi_present = true;                 // classified: the 1.9 wording
    CHECK(strcmp(cfg_save_blocked_reason(), "a Pi is present") == 0);
    CHECK(hint_has("'off'") && !hint_has("PI_BOOTING"));
    pi_present = false;

    quiet_standby();                   // STANDBY, the latch open, a 3V3 sensed
    CHECK(!cfg_save());
    CHECK(strstr(cfg_save_blocked_reason(), "3V3 is sensed") != NULL);
    CHECK(hint_has("own USB-C") && hint_has("'3v3 0'"));
    cfg_telemetry_service();
    CHECK(attempts == 0u && erases == 0u);
    CHECK(telemetry_dirty());
    pi_sensed = false;                 // gone: the telemetry write goes ahead
    cfg_telemetry_service();
    CHECK(attempts == 1u && erases == 1u);
    CHECK(cfg_save_blocked_reason() == NULL && cfg_save_unblock_hint() == NULL);
    return true;
}

static bool overlap_refuses(void) {
    mock_image_end = SLOTS_OFFSET - 1u;  // last occupied byte of a full B image
    boot();
    CHECK(!cfg_image_overlaps() && attempts == 0u && erases == 0u);
    mock_image_end = SLOTS_OFFSET;     // the image reaches the config sectors
    boot();
    CHECK(cfg_image_overlaps());
    CHECK(strstr(cfg_source(), "OVERLAPS") != NULL);
    CHECK(!cfg_save());
    CHECK(cfg_save_blocked_reason() != NULL && cfg_save_unblock_hint() != NULL);
    quiet_standby();
    cfg_telemetry_service();
    CHECK(attempts == 0u && erases == 0u);
    return true;
}

// WP4 (image 1.30): pre-1.30 zero-byte compatibility, WP4 save/reload, NaN and
// out-of-range sanitization on restore, and shot_state != SHOT_IDLE save guard.
static bool wp4_shot_cfg_persistence_and_guard(void) {
    // 1. Pre-1.30 v1 record with all-zero WP4 bytes loads cleanly as defaults.
    pitrac_cfg_t old;
    cfg_defaults(&old);
    old.seq = 9u;
    old.adc5v_scale = 1.0688f;
    old.crc32 = crc32_ref(&old, sizeof(old) - sizeof(uint32_t));
    memcpy(s_flash, &old, sizeof(old));
    boot();
    CHECK(strcmp(cfg_source(), "slot A") == 0 && fabsf(cfg()->adc5v_scale - 1.0688f) < 1e-4f);
    cfg_apply_shot();
    CHECK(s_shot_apply_calls == 1u && s_shot_restore_calls == 1u);
    CHECK(fabsf(s_shot_applied.x_ref_mm - STROBE_EXIT_CENTER_MM) < 1e-4f);
    CHECK(s_shot_applied.quiet_us == DETECT_SHOT_QUIET_US_DEFAULT);
    CHECK(s_shot_applied.min_transit_us == DETECT_SHOT_MIN_TRANSIT_US_DEFAULT);
    CHECK(s_shot_applied.hand == STROBE_HAND_RH && s_shot_applied.pattern_mode == STROBE_PAT_LUT);

    // 2. Save & reload valid WP4 calibration and pattern selection.
    cfg_mut()->x_ref_mm             = 28.5f;
    cfg_mut()->detect_shot_quiet_us = 75u;
    cfg_mut()->detect_shot_min_us   = 120u;
    cfg_mut()->shot_hand            = (uint8_t)STROBE_HAND_LH;
    cfg_mut()->shot_pattern_mode    = (uint8_t)STROBE_PAT_MIXED;
    CHECK(cfg_save());
    boot();
    cfg_apply_shot();
    CHECK(fabsf(s_shot_applied.x_ref_mm - 28.5f) < 1e-4f);
    CHECK(s_shot_applied.quiet_us == 75u && s_shot_applied.min_transit_us == 120u);
    CHECK(s_shot_applied.hand == STROBE_HAND_LH && s_shot_applied.pattern_mode == STROBE_PAT_MIXED);

    // 3. Corrupt-but-CRC-valid NaN / out-of-range WP4 fields sanitize to defaults.
    pitrac_cfg_t bad;
    cfg_defaults(&bad);
    bad.seq                  = 20u;
    bad.x_ref_mm             = NAN;
    bad.detect_shot_quiet_us = 9999u;
    bad.detect_shot_min_us   = 3u;
    bad.shot_hand            = 9u;
    bad.shot_pattern_mode    = 99u;
    bad.crc32 = crc32_ref(&bad, sizeof(bad) - sizeof(uint32_t));
    memcpy(s_flash, &bad, sizeof(bad));
    boot();
    cfg_apply_shot();
    CHECK(fabsf(s_shot_applied.x_ref_mm - STROBE_EXIT_CENTER_MM) < 1e-4f);
    CHECK(s_shot_applied.quiet_us == DETECT_SHOT_QUIET_US_DEFAULT);
    CHECK(s_shot_applied.min_transit_us == DETECT_SHOT_MIN_TRANSIT_US_DEFAULT);
    CHECK(s_shot_applied.hand == STROBE_HAND_RH && s_shot_applied.pattern_mode == STROBE_PAT_LUT);

    // 4. shot_state() != SHOT_IDLE blocks cfg_save() even with beam off & detect disarmed.
    state = PS_BENCH_RUNNING;
    beam_on = false;
    armed = false;
    s_shot_state = SHOT_CAM_WAIT;
    CHECK(!cfg_save());
    CHECK(strstr(cfg_save_blocked_reason(), "shot") != NULL);
    CHECK(hint_has("'shot disarm'"));
    s_shot_state = SHOT_ARMED;
    CHECK(!cfg_save());
    s_shot_state = SHOT_IDLE;
    CHECK(cfg_save_blocked_reason() == NULL && cfg_save());
    return true;
}

// W1-2 & W1-13: Out-of-envelope adc5v_scale rejected on flash restore (Board 5's
// 1.0688 accepted); detect_coalesce_us == 0 restored on boot; cfg_telemetry_service()
// validates CRC before copying and never overwrites the sole valid slot with corrupt data.
static bool w1_2_and_w1_13_scale_coalesce_and_tele_crc(void) {
    // (a) Out-of-envelope adc5v_scale (1.14 -> would let USB code 2833 pass 5.05 V)
    //     is rejected on flash restore and reset to default 1.063f.
    pitrac_cfg_t rec;
    cfg_defaults(&rec);
    rec.seq = 1u;
    rec.adc5v_scale = 1.14f;
    rec.detect_coalesce_us = 0u; // explicit 0 must also restore!
    rec.crc32 = crc32_ref(&rec, sizeof(rec) - sizeof(uint32_t));
    memcpy(s_flash, &rec, sizeof(rec));
    g_scale_applied = 0.0f;
    g_coalesce_applied = 9999u;
    boot();
    CHECK(fabsf(g_scale_applied - 1.063f) < 1e-4f);
    CHECK(fabsf(cfg()->adc5v_scale - 1.063f) < 1e-4f);
    CHECK(g_coalesce_applied == 0u);

    // (b) Board 5's real trim 1.0688f restores cleanly.
    reset_fixture();
    cfg_defaults(&rec);
    rec.seq = 2u;
    rec.adc5v_scale = 1.0688f;
    rec.crc32 = crc32_ref(&rec, sizeof(rec) - sizeof(uint32_t));
    memcpy(s_flash, &rec, sizeof(rec));
    g_scale_applied = 0.0f;
    boot();
    CHECK(fabsf(g_scale_applied - 1.0688f) < 1e-4f);
    CHECK(fabsf(cfg()->adc5v_scale - 1.0688f) < 1e-4f);

    // (c) cfg_telemetry_service() CRC check: write valid slot A (seq 1) and slot B (seq 2,
    //     carrier 110000), then corrupt slot B in flash after boot. Slot B is s_last_slot.
    //     cfg_telemetry_service() MUST detect corrupt slot B, fall back to valid slot A
    //     (carrier 104166), and write into slot B (preserving slot A intact!).
    reset_fixture();
    boot();
    cfg_mut()->carrier_hz = 104166u;
    CHECK(cfg_save());  // slot A (seq 1)
    cfg_mut()->carrier_hz = 110000u;
    CHECK(cfg_save());  // slot B (seq 2, s_last_slot == 1)
    CHECK(slot(0)->carrier_hz == 104166u && slot(1)->carrier_hz == 110000u);
    // Corrupt slot B in flash (flip payload bytes without updating CRC)
    s_flash[FLASH_SECTOR_SIZE + 24] ^= 0xFFu;
    telemetry_count(TELE_PI_SHUTDOWN_CLEAN);
    quiet_standby();
    const unsigned saves0 = attempts;
    cfg_telemetry_service();
    CHECK(attempts == saves0 + 1u);
    // Slot A (sole valid backup) was NOT overwritten; slot B now holds valid fallback copy!
    CHECK(slot(0)->carrier_hz == 104166u && slot(0)->seq == 1u);
    CHECK(slot(1)->carrier_hz == 104166u && slot(1)->seq == 3u);
    CHECK(slot(1)->crc32 == crc32_ref(slot(1), sizeof(pitrac_cfg_t) - sizeof(uint32_t)));

    // (d) Corrupt BOTH slots after boot: cfg_telemetry_service() refuses to write
    //     corrupt bytes and increments failures.
    s_flash[24] ^= 0xFFu;
    s_flash[FLASH_SECTOR_SIZE + 24] ^= 0xFFu;
    telemetry_count(TELE_PI_SHUTDOWN_CLEAN);
    const unsigned writes_before = attempts;
    cfg_telemetry_service();
    cfg_telemetry_stat_t ts;
    cfg_telemetry_status(&ts);
    CHECK(attempts == writes_before && ts.failures == 1u);
    return true;
}

static bool v185_fw3_cal_hint_and_live_guard(void) {
    _Static_assert(sizeof(pitrac_cfg_t) == 256u, "pitrac_cfg_t must stay 256 bytes");
    _Static_assert(CFG_VERSION == 1u, "CFG_VERSION must stay v1");

    // 1. Pre-1.85 v1 flash record (zeroed reserved bytes) loads with hint=0 & valid CRC.
    s_strobe_live = false;
    pitrac_cfg_t old;
    cfg_defaults(&old);
    old.seq = 7u;
    old.adc5v_scale = 1.0688f;
    old.strobe_cal_hint_level = 0u;
    old.strobe_cal_hint_target_ma = 0u;
    old.crc32 = crc32_ref(&old, sizeof(old) - sizeof(uint32_t));
    memcpy(s_flash, &old, sizeof(old));
    boot();
    CHECK(strcmp(cfg_source(), "slot A") == 0);
    CHECK(cfg()->strobe_cal_hint_level == 0u && cfg()->strobe_cal_hint_target_ma == 0u);

    // 2. While strobe_live_armed() == true, cfg_save() MUST refuse (XIP stall risk).
    state = PS_BENCH_RUNNING;
    s_strobe_live = true;
    cfg_mut()->strobe_cal_hint_level     = 437u;
    cfg_mut()->strobe_cal_hint_target_ma = 9000u;
    const unsigned before_live = attempts;
    CHECK(cfg_save_blocked_reason() != NULL &&
          strstr(cfg_save_blocked_reason(), "strobe live") != NULL);
    CHECK(cfg_save_unblock_hint() != NULL &&
          strstr(cfg_save_unblock_hint(), "strobe live off") != NULL);
    CHECK(!cfg_save());
    CHECK(attempts == before_live);

    // 3. Once strobe_live_armed() == false (idle), cfg_save() persists hint cleanly.
    s_strobe_live = false;
    CHECK(cfg_save_blocked_reason() == NULL && cfg_save());
    boot();
    CHECK(cfg()->strobe_cal_hint_level == 437u && cfg()->strobe_cal_hint_target_ma == 9000u);
    CHECK(fabsf(cfg()->adc5v_scale - 1.0688f) < 1e-4f);
    return true;
}

int main(int argc, char **argv) {
    static const struct { const char *name; bool (*run)(void); } cases[] = {
#define TEST(name) {#name, name}
        TEST(blank_flash_defaults), TEST(save_and_reload), TEST(slots_alternate),
        TEST(default_then_save_sticks), TEST(old_record_upgrade),
        TEST(tele_waits_for_quiet_standby), TEST(tele_saves_flash_record_not_ram),
        TEST(tele_only_record), TEST(verify_catches_lost_write),
        TEST(tele_retry_and_give_up), TEST(guard_blocks_writes), TEST(overlap_refuses),
        TEST(threshold_restored_at_boot), TEST(threshold_default_zero),
        TEST(threshold_out_of_range_ignored), TEST(unblock_hint_names_the_command),
        TEST(sensed_pi_blocks_writes), TEST(wp4_shot_cfg_persistence_and_guard),
        TEST(w1_2_and_w1_13_scale_coalesce_and_tele_crc),
        TEST(v185_fw3_cal_hint_and_live_guard)
#undef TEST
    };
    if (argc == 2) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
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
