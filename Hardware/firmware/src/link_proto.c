// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 PiTrac contributors
// link_proto.c -- see link_proto.h. Compiled into the host tests.

#include "link_proto.h"
#include "link_frame.h"
#include "fw_update.h"
#include "power_fsm.h"
#include "safe_state.h"
#include "adc_engine.h"
#include "shot.h"
#include "telemetry.h"
#include "board.h"
#include "cli.h"

#include "hardware/gpio.h"
#include "pico/stdlib.h"

#include <math.h>
#include <string.h>

_Static_assert(LINK_SHOT_HEADER_BYTES + LINK_SHOT_MAX_PULSES * LINK_SHOT_PULSE_BYTES <= LINK_MAX_PAYLOAD,
               "shot report must fit in one link frame");
_Static_assert(LINK_CAPS_BYTES <= LINK_MAX_PAYLOAD &&
               LINK_SUP_STATUS_BYTES <= LINK_MAX_PAYLOAD &&
               LINK_SUP_CTL_RSP_BYTES <= LINK_MAX_PAYLOAD &&
               LINK_SHOT_EXT_BYTES <= LINK_MAX_PAYLOAD &&
               LINK_SHOT_FRAMES_BYTES <= LINK_MAX_PAYLOAD,
               "1.74/1.80 extended responses must fit in one link frame");
_Static_assert(LINK_SHOT_PEAK_UNWATCHED == STROBE_PEAK_MA_UNWATCHED,
               "unwatched peak_ma wire sentinel must match strobe_live.h");

static size_t put8(uint8_t *p, size_t at, uint8_t v)   { p[at] = v; return at + 1u; }
static size_t put16(uint8_t *p, size_t at, uint16_t v) {
    p[at] = (uint8_t)v; p[at + 1u] = (uint8_t)(v >> 8);
    return at + 2u;
}
static size_t put32(uint8_t *p, size_t at, uint32_t v) {
    p[at]      = (uint8_t)v;
    p[at + 1u] = (uint8_t)(v >> 8);
    p[at + 2u] = (uint8_t)(v >> 16);
    p[at + 3u] = (uint8_t)(v >> 24);
    return at + 4u;
}
static uint16_t get16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static size_t ping(uint8_t *r) {
    size_t n = put8(r, 0u, FWU_OK);
    n = put8(r, n, LINK_PROTO_VERSION);
    return put32(r, n, PITRAC_FW_VERSION);
}

static size_t info(uint8_t *r) {
    const fwu_layout_t *L = fwu_port_layout();
    fwu_status_t st;
    fwu_status(&st);
    size_t n = put8(r, 0u, FWU_OK);
    n = put32(r, n, PITRAC_FW_VERSION);
    // The image's identity, as `id` prints it: space-padded to 20 bytes.
    const char *stamp = cli_build_stamp();
    size_t sl = strlen(stamp);
    for (size_t i = 0; i < LINK_STAMP_BYTES; i++) r[n + i] = i < sl ? (uint8_t)stamp[i] : (uint8_t)' ';
    n += LINK_STAMP_BYTES;
    n = put8(r, n, L->boot_type);
    n = put8(r, n, (uint8_t)L->boot_partition);
    n = put8(r, n, (uint8_t)((L->partitioned ? 1u : 0u) | (st.trial ? 2u : 0u) | (st.bought ? 4u : 0u)));
    n = put32(r, n, L->run_start);
    n = put32(r, n, L->run_size);
    n = put32(r, n, L->partitioned ? L->other_start : 0u);
    n = put32(r, n, L->partitioned ? L->other_size : 0u);
    return put32(r, n, FWU_STAGE_BYTES);
}

static size_t status(uint8_t *r) {
    float v = 0.0f;
    uint16_t mv = 0xFFFFu;
    if (adc_5vin_read(&v) == ADC_5VIN_FRESH && v > 0.0f && v < 65.0f)
        mv = (uint16_t)(v * 1000.0f + 0.5f);
    const uint8_t flags = (uint8_t)((power_pi_present() ? 1u : 0u)
                        | (gpio_get_out_level(PIN_LATCH_CONTROL) ? 2u : 0u)
                        | (power_rails_ready() ? 4u : 0u));
    shot_mic_tap_t tap;
    shot_mic_tap_status(&tap);
    size_t n = put8(r, 0u, FWU_OK);
    n = put8(r, n, (uint8_t)power_fsm_state());
    n = put8(r, n, (uint8_t)fault_current());
    n = put16(r, n, mv);
    n = put8(r, n, flags);
    n = put32(r, n, to_ms_since_boot(get_absolute_time()));
    n = put32(r, n, power_state_elapsed_ms());
    n = put32(r, n, tap.seq);
    return put32(r, n, tap.last_tap_ms);
}

static size_t hist(uint8_t *r) {
    size_t n = put8(r, 0u, FWU_OK);
    for (unsigned i = 0; i < TELE_WORDS; i++) n = put32(r, n, telemetry_word(i));
    return n;
}

static size_t shot_report(uint8_t *r) {
    const shot_result_t *s = shot_last_ref();
    if (!s) {
        memset(r, 0, LINK_SHOT_HEADER_BYTES);
        r[0]  = FWU_OK;
        r[36] = STROBE_LUT_NO_BIN;
        return LINK_SHOT_HEADER_BYTES;
    }

    uint8_t flags = 0u;
    if (s->test)                flags |= LINK_SHOT_F_TEST;
    if (s->refined.speed_valid) flags |= LINK_SHOT_F_SPEED_VALID;
    if (s->used_fallback)       flags |= LINK_SHOT_F_FALLBACK;
    // F7: Set LINK_SHOT_F_LIVE only when live pulse emission was confirmed
    // (not when aborted between PIO WAIT exit and the first rising edge SET).
    if (s->strobe.live && s->strobe.live_fired) flags |= LINK_SHOT_F_LIVE;
    if (s->late)                 flags |= LINK_SHOT_F_LATE;
    if (s->interval_rejected)    flags |= LINK_SHOT_F_UNCERTAIN;
    if (s->mic_backup_triggered) flags |= LINK_SHOT_F_MIC_BACKUP;
    if (s->probe)                flags |= LINK_SHOT_F_PROBE;

    uint32_t speed_mm_s = 0u;
    if (s->refined.speed_valid && isfinite(s->refined.speed_mps) && s->refined.speed_mps > 0.0f) {
        double mms = (double)s->refined.speed_mps * 1000.0;
        speed_mm_s = (mms >= (double)UINT32_MAX) ? UINT32_MAX : (uint32_t)(mms + 0.5);
    }

    uint32_t t_cam_ns = 0u;
    if ((s->cam.res.outcome == CAM_OUT_EARLY || s->cam.res.outcome == CAM_OUT_LATE) &&
        s->cam.plan.sys_hz > 0u) {
        uint64_t ns = ((uint64_t)s->cam.res.detect_cycles * 1000000000ull) / s->cam.plan.sys_hz;
        t_cam_ns = (ns > UINT32_MAX) ? UINT32_MAX : (uint32_t)ns;
    }

    uint8_t n_pulses = 0u;
    if (!s->test) {
        n_pulses = (s->profile.count > LINK_SHOT_MAX_PULSES)
                 ? (uint8_t)LINK_SHOT_MAX_PULSES : (uint8_t)s->profile.count;
    } else if (s->req.strobe) {
        n_pulses = (s->req.burst.count > LINK_SHOT_MAX_PULSES)
                 ? (uint8_t)LINK_SHOT_MAX_PULSES : (uint8_t)s->req.burst.count;
    }

    size_t n = put8(r, 0u, FWU_OK);
    n = put32(r, n, s->seq);
    n = put32(r, n, s->t_ms);
    n = put8(r,  n, flags);
    n = put8(r,  n, (uint8_t)s->end);
    n = put8(r,  n, (uint8_t)s->ended_in);
    n = put8(r,  n, (uint8_t)s->hand);
    n = put8(r,  n, (uint8_t)s->pattern_mode);
    n = put16(r, n, s->refined.quality);
    n = put32(r, n, s->det_ev.cmp_transit_us);
    n = put32(r, n, s->refined.adc_transit_ns);
    n = put16(r, n, s->refined.adc_peak);
    n = put16(r, n, s->refined.adc_baseline);
    n = put16(r, n, s->refined.adc_sat_samples);
    n = put16(r, n, (uint16_t)s->refined.adc_asym_q8);
    n = put32(r, n, speed_mm_s);
    n = put8(r,  n, s->lut_bin);
    n = put8(r,  n, s->lut_flags);
    n = put32(r, n, t_cam_ns);
    n = put32(r, n, s->test ? s->req.first_delay_us : s->first_delay_us);
    n = put8(r,  n, n_pulses);

    for (uint8_t i = 0u; i < n_pulses; i++) {
        uint32_t tr = 0u;
        uint16_t w  = 0u;
        uint16_t ma = 0u;
        if (!s->test) {
            tr = s->profile.t_rise_us[i];
            w  = (s->profile.width_us[i] > UINT16_MAX) ? UINT16_MAX : (uint16_t)s->profile.width_us[i];
            ma = s->pulse_peak_ma[i];
        } else {
            tr = (uint32_t)i * (s->req.burst.width_us + s->req.burst.gap_us);
            w  = (s->req.burst.width_us > UINT16_MAX) ? UINT16_MAX : (uint16_t)s->req.burst.width_us;
            ma = 0u;
        }
        n = put32(r, n, tr);
        n = put16(r, n, w);
        n = put16(r, n, ma);
    }
    return n;
}

static size_t shot_mic(uint8_t *r) {
    const shot_result_t *s = shot_last_ref();
    if (!s) {
        memset(r, 0, LINK_SHOT_MIC_BYTES);
        r[0] = FWU_OK;
        return LINK_SHOT_MIC_BYTES;
    }
    uint8_t mflags = 0u;
    if (s->mic.valid)            mflags |= LINK_MIC_F_VALID;
    if (s->mic.onset_valid)      mflags |= LINK_MIC_F_ONSET_VALID;
    if (s->mic.conv_err)         mflags |= LINK_MIC_F_CONV_ERR;
    if (s->mic_backup_triggered) mflags |= LINK_MIC_F_BACKUP;
    if (s->mic_only_triggered)   mflags |= LINK_MIC_F_ONLY;

    const bool acoustic_trig = s->mic_backup_triggered || s->mic_only_triggered;
    const int32_t lead = acoustic_trig ? s->mic_onset_lead_us
                       : (s->mic.onset_valid ? s->mic.onset_lead_us : 0);

    size_t n = put8(r, 0u, FWU_OK);
    n = put32(r, n, s->seq);
    n = put8(r,  n, mflags);
    n = put8(r,  n, (uint8_t)(acoustic_trig ? s->mic_backup_pat : 0u));
    n = put16(r, n, s->mic.baseline);
    n = put16(r, n, s->mic.peak_dev);
    n = put16(r, n, s->mic.rms_x16);
    n = put16(r, n, s->mic.onset_thresh);
    return put32(r, n, (uint32_t)lead);
}

static size_t caps_rsp(uint8_t *r) {
    static const uint8_t k_tail[17] = {
        (uint8_t)LINK_SHOT_MAX_PULSES,
        (uint8_t)(SHOT_SUP_LEASE_MIN_MS & 0xFFu), (uint8_t)(SHOT_SUP_LEASE_MIN_MS >> 8),
        (uint8_t)(SHOT_SUP_LEASE_MAX_MS & 0xFFu), (uint8_t)(SHOT_SUP_LEASE_MAX_MS >> 8),
        (uint8_t)(SHOT_SUP_CAL_MAX_MS & 0xFFu), (uint8_t)(SHOT_SUP_CAL_MAX_MS >> 8),
        (uint8_t)(SHOT_SUP_CAL_MAX_MS >> 16), (uint8_t)(SHOT_SUP_CAL_MAX_MS >> 24),
        (uint8_t)(SHOT_SUP_CONFIRM_MAX_MS & 0xFFu), (uint8_t)(SHOT_SUP_CONFIRM_MAX_MS >> 8),
        (uint8_t)(SHOT_SUP_CONFIRM_MAX_MS >> 16), (uint8_t)(SHOT_SUP_CONFIRM_MAX_MS >> 24),
        (uint8_t)(SHOT_SUP_TTL_MAX_MS & 0xFFu), (uint8_t)(SHOT_SUP_TTL_MAX_MS >> 8),
        (uint8_t)(SHOT_SUP_TTL_MAX_MS >> 16), (uint8_t)(SHOT_SUP_TTL_MAX_MS >> 24),
    };
    size_t n = put8(r, 0u, FWU_OK);
    n = put16(r, n, (uint16_t)SHOT_SUP_EXT_VERSION);
    n = put32(r, n, LINK_CAPS_V180_ALL);
    n = put32(r, n, shot_boot_session());
    n = put32(r, n, PITRAC_FW_VERSION);
    memcpy(r + n, k_tail, sizeof k_tail);
    return LINK_CAPS_BYTES;
}

static size_t put_sup_body(uint8_t *r, size_t n, const shot_sup_status_t *st) {
    n = put8(r,  n, st->ext_version);
    n = put32(r, n, st->boot_session_id);
    n = put32(r, n, st->sup_session_id);
    n = put32(r, n, st->attempt_gen);
    n = put8(r,  n, st->sup_state);
    n = put8(r,  n, st->sup_kind);
    n = put8(r,  n, st->req_trigger_mode);
    n = put8(r,  n, st->terminal_reason);
    n = put8(r,  n, st->auth_flags);
    n = put16(r, n, st->hw_state_flags);
    n = put8(r,  n, st->power_state);
    n = put8(r,  n, st->fault_code);
    n = put8(r,  n, st->shot_state);
    n = put8(r,  n, st->shot_disarm_reason);
    n = put8(r,  n, st->strobe_live_exit);
    n = put16(r, n, st->strobe_gate_cmd);
    n = put16(r, n, st->strobe_gate_hw);
    n = put16(r, n, st->beam_cfg_duty_pm);
    n = put16(r, n, st->beam_applied_duty_pm);
    n = put32(r, n, st->uptime_ms);
    n = put32(r, n, st->lease_rem_ms);
    n = put32(r, n, st->phase_rem_ms);
    n = put32(r, n, st->ttl_rem_ms);
    n = put32(r, n, st->bound_shot_seq);
    return put32(r, n, st->auth_nonce);
}

static size_t sup_status_rsp(uint8_t *r) {
    shot_sup_status_t st;
    shot_sup_get_status(&st);
    size_t n = put8(r, 0u, FWU_OK);
    return put_sup_body(r, n, &st);
}

static size_t put_sup_ctl(uint8_t *r, uint8_t err, uint8_t outcome, const shot_sup_status_t *st) {
    r[0] = err;
    r[1] = outcome;
    return put_sup_body(r, 2u, st);
}

static size_t sup_refusal(uint8_t *r, uint8_t error) {
    shot_sup_status_t st;
    shot_sup_get_status(&st);
    return put_sup_ctl(r, error, SHOT_SUP_OUT_REFUSED, &st);
}

size_t link_sup_during_cli(uint8_t type, const uint8_t *req, size_t n, uint8_t *rsp) {
    if (type == LINK_SUP_STATUS && !n) return sup_status_rsp(rsp);
    if (type != LINK_SUP_CTL) return 0u;
    if (n < 2u) return sup_refusal(rsp, LINK_E_LENGTH);
    if (req[1] != SHOT_SUP_EXT_VERSION) return sup_refusal(rsp, SHOT_SUP_E_UNSUPPORTED_VERSION);
    if (req[0] != LINK_SUP_OP_CANCEL && req[0] != LINK_SUP_OP_HEARTBEAT)
        return sup_refusal(rsp, SHOT_SUP_E_STATE);
    if (n != LINK_SUP_SIMPLE_REQ_BYTES) return sup_refusal(rsp, LINK_E_LENGTH);
    shot_sup_status_t st;
    shot_sup_outcome_t out;
    shot_sup_err_t err = (req[0] == LINK_SUP_OP_CANCEL)
        ? shot_sup_cancel(req[1], get32(req + 2), get32(req + 6), &out, &st)
        : shot_sup_heartbeat(req[1], get32(req + 2), get32(req + 6), &out, &st);
    return put_sup_ctl(rsp, (uint8_t)err, (uint8_t)out, &st);
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static size_t sup_ctl_rsp(const uint8_t *req, size_t req_len, uint8_t *r) {
    if (req_len < 2u) return sup_refusal(r, LINK_E_LENGTH);
    const uint8_t subop   = req[0];
    const uint8_t ext_ver = req[1];
    shot_sup_outcome_t outcome = SHOT_SUP_OUT_REFUSED;
    shot_sup_status_t  st;
    shot_sup_err_t     err = SHOT_SUP_E_UNSUPPORTED_MODE;

    switch (subop) {
    case LINK_SUP_OP_BEGIN: {
        if (req_len != LINK_SUP_BEGIN_REQ_BYTES) return sup_refusal(r, LINK_E_LENGTH);
        shot_sup_begin_req_t b;
        b.ext_version        = ext_ver;
        b.sup_kind           = req[2];
        b.req_trigger_mode   = req[3];
        b.req_mic_pat        = req[4];
        b.req_flags          = req[5];
        b.boot_session_id    = get32(&req[6]);
        b.owner_lease_ms     = get32(&req[10]);
        b.cal_timeout_ms     = get32(&req[14]);
        b.confirm_timeout_ms = get32(&req[18]);
        b.session_ttl_ms     = get32(&req[22]);
        err = shot_sup_begin(&b, &outcome, &st);
        break;
    }
    case LINK_SUP_OP_CAL_DONE:
        if (req_len != LINK_SUP_SIMPLE_REQ_BYTES) return sup_refusal(r, LINK_E_LENGTH);
        err = shot_sup_cal_done(ext_ver, get32(&req[2]), get32(&req[6]), &outcome, &st);
        break;
    case LINK_SUP_OP_CONFIRM: {
        if (req_len != LINK_SUP_CONFIRM_REQ_BYTES) return sup_refusal(r, LINK_E_LENGTH);
        shot_sup_confirm_req_t c;
        c.ext_version           = ext_ver;
        c.req_trigger_mode      = req[2];
        c.req_live              = req[3];
        c.boot_session_id       = get32(&req[4]);
        c.sup_session_id        = get32(&req[8]);
        c.auth_nonce            = get32(&req[12]);
        c.expected_beam_duty_pm = get16(&req[16]);
        c.req_pattern_mode      = req[18];
        c.req_mic_pat           = req[19];
        err = shot_sup_confirm(&c, &outcome, &st);
        break;
    }
    case LINK_SUP_OP_HEARTBEAT:
        if (req_len != LINK_SUP_SIMPLE_REQ_BYTES) return sup_refusal(r, LINK_E_LENGTH);
        err = shot_sup_heartbeat(ext_ver, get32(&req[2]), get32(&req[6]), &outcome, &st);
        break;
    case LINK_SUP_OP_CANCEL:
        if (req_len != LINK_SUP_SIMPLE_REQ_BYTES) return sup_refusal(r, LINK_E_LENGTH);
        err = shot_sup_cancel(ext_ver, get32(&req[2]), get32(&req[6]), &outcome, &st);
        break;
    default:
        shot_sup_get_status(&st);
        err = (ext_ver != SHOT_SUP_EXT_VERSION)
            ? SHOT_SUP_E_UNSUPPORTED_VERSION : SHOT_SUP_E_UNSUPPORTED_MODE;
        outcome = SHOT_SUP_OUT_REFUSED;
        break;
    }
    return put_sup_ctl(r, (uint8_t)err, (uint8_t)outcome, &st);
}

static size_t shot_ext_rsp(uint8_t *r) {
    const shot_result_t *s = shot_last_ref();
    size_t n = put8(r, 0u, FWU_OK);
    n = put8(r, n, (uint8_t)SHOT_SUP_EXT_VERSION);
    n = put32(r, n, shot_boot_session());
    if (!s) {
        memset(r + n, 0, LINK_SHOT_EXT_BYTES - n);
        r[22] = 0xFFu;                               // trigger_mode_requested
        r[25] = (uint8_t)DETECT_SAT_HIST_NOT_APPLICABLE;
        r[26] = 0xFFu; r[27] = 0xFFu;                // sat_samples_truthful = 0xFFFF
        r[28] = (uint8_t)SHOT_PROF_REQ_NONE;
        memset(r + 34, 0xFF, 28u);                   // duties(6)+mic_rise(2)+5*u32 timestamps/obs(20)
        r[69] = 0xFFu;                               // hand
        return LINK_SHOT_EXT_BYTES;
    }

    const uint8_t sat_hist = s->refined.sat_history;
    const uint16_t sat_truth =
        (sat_hist == (uint8_t)DETECT_SAT_HIST_KNOWN_CLEAN ||
         sat_hist == (uint8_t)DETECT_SAT_HIST_OBSERVED_CLIPPED)
        ? (((s->evidence_flags & SHOT_EV_RING_GEN_BOUND_SAT) && s->det_ev.sat_history == sat_hist)
           ? s->det_ev.adc_sat_samples : s->refined.adc_sat_samples)
        : DETECT_SAT_COUNT_UNKNOWN;

    uint8_t n_prog = 0u;
    if (!s->test) {
        n_prog = (s->profile.count > LINK_SHOT_MAX_PULSES)
               ? (uint8_t)LINK_SHOT_MAX_PULSES : (uint8_t)s->profile.count;
    } else if (s->req.strobe) {
        n_prog = (s->req.burst.count > LINK_SHOT_MAX_PULSES)
               ? (uint8_t)LINK_SHOT_MAX_PULSES : (uint8_t)s->req.burst.count;
    }

    n = put32(r, n, s->sup_session_id);
    n = put32(r, n, s->attempt_gen);
    n = put32(r, n, s->seq);
    n = put32(r, n, s->t_ms);
    n = put8(r,  n, s->trigger_mode_req);
    n = put8(r,  n, s->trigger_source);
    n = put8(r,  n, s->mic_decision);
    n = put8(r,  n, sat_hist);
    n = put16(r, n, sat_truth);
    n = put8(r,  n, s->profile_requested);
    n = put8(r,  n, s->profile_executed);
    n = put8(r,  n, s->fallback_reason);
    n = put8(r,  n, s->first_delay_time_ref);
    n = put16(r, n, s->evidence_flags);
    n = put16(r, n, s->arm_beam_cfg_pm);
    n = put16(r, n, s->arm_beam_applied_pm);
    n = put16(r, n, s->trig_beam_applied_pm);
    n = put16(r, n, s->mic_rise_us);
    n = put32(r, n, s->mic_onset_t_ms);
    n = put32(r, n, s->warmup_ms);
    n = put32(r, n, s->trigger_latency_us);
    n = put32(r, n, s->analysis_us);
    n = put32(r, n, s->recovery_ms);
    n = put16(r, n, s->watched_pulse_mask);
    n = put16(r, n, s->unwatched_pulse_mask);
    n = put8(r,  n, n_prog);
    n = put8(r,  n, s->n_pulses_watched);
    n = put8(r,  n, s->n_pulses_unwatched);
    n = put8(r,  n, s->test ? 0xFFu : (uint8_t)s->hand);
    n = put8(r,  n, s->speed_quality_code);
    return put8(r, n, 0u);
}

static size_t shot_frames_rsp(uint8_t *r) {
    const shot_result_t *s = shot_last_ref();
    memset(r, 0, LINK_SHOT_FRAMES_BYTES);
    size_t n = put8(r, 0u, FWU_OK);
    n = put8(r, n, (uint8_t)LINK_SHOT_FRAMES_VER);
    n = put32(r, n, shot_boot_session());
    if (!s) {
        r[34] = 0xFFu; // bg_frame_index = 0xFF (none)
        return LINK_SHOT_FRAMES_BYTES;
    }

    uint8_t n_pulses = 0u;
    if (!s->test) {
        n_pulses = (s->profile.count > LINK_SHOT_MAX_PULSES)
                 ? (uint8_t)LINK_SHOT_MAX_PULSES : (uint8_t)s->profile.count;
    } else if (s->req.strobe) {
        n_pulses = (s->req.burst.count > LINK_SHOT_MAX_PULSES)
                 ? (uint8_t)LINK_SHOT_MAX_PULSES : (uint8_t)s->req.burst.count;
    }

    const strobe_frame_plan_t *fp = &s->frame_plan;
    const uint8_t fc = fp->frame_count ? fp->frame_count : (n_pulses ? 1u : 0u);
    const uint8_t sf = fp->frame_count ? fp->strobe_frames : (n_pulses ? 1u : 0u);
    const uint8_t fl = (fc > 1u) ? fp->flags : 0u;
    const uint16_t fgap = (fc > 1u) ? fp->frame_gap_us : 0u;
    const uint16_t fper = (fc > 1u) ? fp->frame_period_us : 0u;
    const uint32_t h0   = fp->frame_count ? fp->hold0_us : s->cam_req.hold_us;
    const uint32_t hr   = (fc > 1u) ? fp->hold_rest_us : 0u;
    const uint8_t  bg   = (fc > 1u && (fl & SHOT_FRAME_F_HAS_BG_FRAME)) ? fp->bg_frame_index : 0xFFu;

    n = put32(r, n, s->seq);          // [6..9]
    n = put8(r,  n, fc);              // [10]
    n = put8(r,  n, sf);              // [11]
    n = put8(r,  n, fl);              // [12]
    n = put8(r,  n, n_pulses);        // [13]
    n = put16(r, n, fgap);            // [14..15]
    n = put16(r, n, fper);            // [16..17]
    for (uint8_t k = 0u; k < n_pulses; k++) {
        const uint8_t fidx = (fc > 1u) ? (fp->pulse_frame_idx[k] & 0x0Fu) : 0u;
        r[18u + (k >> 1)] |= (uint8_t)(fidx << ((k & 1u) * 4u));
    }
    n = 26u;
    n = put32(r, n, h0);                                // [26..29]
    n = put32(r, n, hr);                                // [30..33]
    n = put8(r,  n, bg);                                // [34]
    n = put16(r, n, s->refined.refine_reject_mask);     // [35..36]
    n = put16(r, n, s->mic_stalta.stalta_q8);           // [37..38]
    n = put16(r, n, s->mic_stalta.peak_dev);            // [39..40]
    n = put32(r, n, (uint32_t)s->mic_stalta.lead_us);   // [41..44]
    n = put8(r,  n, s->mic_stalta.flags);               // [45]
    (void)put16(r, n, s->refined.reject_peak_dev);      // [46..47]
    return LINK_SHOT_FRAMES_BYTES;
}

static size_t upd_status(uint8_t *r) {
    fwu_status_t st;
    fwu_status(&st);
    size_t n = put8(r, 0u, FWU_OK);
    n = put8(r, n, (uint8_t)st.state);
    n = put8(r, n, (uint8_t)st.last_error);
    n = put32(r, n, st.size);
    n = put32(r, n, st.received);
    n = put32(r, n, st.staged_version);
    n = put8(r, n, (uint8_t)st.result);
    n = put32(r, n, st.result_from);
    n = put32(r, n, st.result_to);
    return put8(r, n, (uint8_t)st.result_detail);
}

size_t link_proto_handle(uint8_t type, const uint8_t *req, size_t req_len,
                         uint8_t *rsp, size_t cap) {
    if (type & LINK_RESPONSE) return 0u;            // a response, or our own echo
    if (!rsp || cap < LINK_MAX_PAYLOAD) return 0u;

    // Each request has one payload shape; a `break` below is the wrong one.
    switch (type) {
    case LINK_PING:        if (req_len) break; return ping(rsp);
    case LINK_INFO:        if (req_len) break; return info(rsp);
    case LINK_STATUS:      if (req_len) break; return status(rsp);
    case LINK_HIST:        if (req_len) break; return hist(rsp);
    case LINK_SHOT_REPORT: if (req_len) break; return shot_report(rsp);
    case LINK_SHOT_MIC:    if (req_len) break; return shot_mic(rsp);
    case LINK_CAPS:        if (req_len) break; return caps_rsp(rsp);
    case LINK_SUP_STATUS:  if (req_len) break; return sup_status_rsp(rsp);
    case LINK_SUP_CTL:     return sup_ctl_rsp(req, req_len, rsp);
    case LINK_SHOT_EXT:    if (req_len) break; return shot_ext_rsp(rsp);
    case LINK_SHOT_FRAMES: if (req_len) break; return shot_frames_rsp(rsp);
    case LINK_UPD_STATUS:  if (req_len) break; return upd_status(rsp);

    case LINK_UPD_BEGIN: {
        if (req_len != 4u + 32u) break;
        fwu_err_t e = fwu_begin(get32(req), &req[4]);
        size_t n = put8(rsp, 0u, (uint8_t)e);
        return put32(rsp, n, LINK_DATA_MAX);
    }
    case LINK_UPD_DATA: {
        if (req_len < 5u || req_len > 4u + LINK_DATA_MAX) break;
        uint32_t next = 0u;
        fwu_err_t e = fwu_data(get32(req), &req[4], (uint32_t)(req_len - 4u), &next);
        size_t n = put8(rsp, 0u, (uint8_t)e);
        return put32(rsp, n, next);
    }
    case LINK_UPD_END: {
        if (req_len) break;
        uint32_t version = 0u;
        fwu_err_t e = fwu_end(&version);
        size_t n = put8(rsp, 0u, (uint8_t)e);
        return put32(rsp, n, version);
    }
    case LINK_UPD_APPLY:  if (req_len) break; return put8(rsp, 0u, (uint8_t)fwu_apply());
    case LINK_UPD_ABORT:  if (req_len) break; return put8(rsp, 0u, (uint8_t)fwu_abort());

    // The CLI family (CLI, CLI_ABORT, CLI_BEGIN) is pi_link.c's, through
    // link_cli.c: it needs the board's ticket record, and CLI the UART to stream
    // its output. None of them reaches here. Were one to, it is refused, and
    // nothing runs.
    default:
        return put8(rsp, 0u, LINK_E_UNKNOWN);
    }
    return put8(rsp, 0u, LINK_E_LENGTH);
}
