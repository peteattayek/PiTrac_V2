/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_board_client.hpp -- pitrac-cam Unix-socket client for pitrac-boardd (M1/M2/M3).
 *
 * Enforces Rev 3.1 §3, §4, and §6 C3:
 * - Connects as pitrac-cam (kernel SO_PEERCRED authorizes SHOT_SESSION only).
 * - Carries honest wire observables: combined t_cam (per-camera t_cam0/t_cam1
 *   and timeout_mask are std::optional and NEVER synthesized when omitted).
 * - Distinguishes scheduled_pulses, completion_state, and ADC0 watched-window
 *   readback (pulses outside the active ADC0 watched window — 28 ms on FW 1.75+,
 *   30 ms on FW <= 1.74 — or marked unwatched are flagged current_verified = false).
 * - Separates trigger_kind (TEST|DARK|DETECTED), strobe_mode (DRY|LIVE),
 *   and publish_eligible.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace golf_sim::v4 {

constexpr double kAdcWatchWindowV175Us = 28000.0;
constexpr double kAdcWatchWindowLegacyUs = 30000.0;
constexpr uint8_t kMaxShotBurstFrames = 16;
constexpr uint8_t kShotFrameFlagHasBg = 0x01;
constexpr uint8_t kShotFrameFlagPivStraddle = 0x02;
constexpr uint8_t kShotFrameFlagMovieMode = 0x04;

enum class TriggerKind {
    kDetected = 0,
    kTest = 1,
    kDark = 2,
};

enum class StrobeMode {
    kDry = 0,
    kLive = 1,
};

enum class LiveTriggerMode {
    kOpticalShort = 0,
    kMicPutter = 1,
};

enum class BurstCompletionState {
    kUnknown = 0,
    kComplete = 1,
    kPartial = 2,
    kAborted = 3,
};

enum class CamHandshakeOutcome {
    kUnknown = 0,
    kDone = 1,
    kTimeout = 2,
    kAborted = 3,
    kEngineError = 4,
};

struct ScheduledPulse {
    uint8_t slot_index = 0;         // LUT slot index (disabled slots skipped; time positions preserved)
    double t_start_us = 0.0;        // Scheduled rising edge relative to burst time origin (us)
    double width_us = 0.0;          // Scheduled pulse width (us)
    bool current_verified = false;  // True ONLY if entire pulse fell inside ADC0 watched window (28 ms FW 1.75+, 30 ms <= 1.74) and verified by readback/shot_ext
    uint8_t frame_index = 0;        // Multi-frame burst frame index (0..15; 0 for legacy 1-frame shots)

    // Nominal scheduled midpoint (NOT a measured optical center-of-light unless waveform proven!)
    double NominalMidpointUs() const { return t_start_us + 0.5 * width_us; }
};

struct ShotMicTelemetry {
    uint32_t seq = 0;
    bool valid = false;
    bool onset_valid = false;
    bool conv_err = false;
    bool mic_backup = false;
    bool mic_only = false;
    std::string backup_pat;
    uint16_t baseline = 0;
    uint16_t peak_dev = 0;
    double rms = 0.0;
    uint16_t onset_thresh = 0;
    int32_t mic_onset_lead_us = 0;
};

struct ShotExtTelemetry {
    uint8_t ext_version = 1;
    uint32_t boot_session_id = 0;
    uint32_t sup_session_id = 0;
    uint32_t attempt_gen = 0;
    uint32_t shot_seq = 0;
    uint32_t t_ms = 0;
    std::optional<uint8_t> trigger_mode_requested;
    uint8_t trigger_source_actual = 0;
    std::string trigger_source_name;
    uint8_t mic_decision_reason = 0;
    uint8_t sat_history = 0;
    std::string sat_history_name;
    std::optional<uint16_t> sat_samples_truthful;
    std::optional<uint8_t> profile_requested;
    uint8_t profile_executed = 0;
    uint8_t fallback_reason = 0;
    uint8_t first_delay_time_ref = 0;
    uint16_t evidence_flags = 0;
    std::optional<uint16_t> arm_beam_cfg_duty_pm;
    std::optional<uint16_t> arm_beam_applied_duty_pm;
    std::optional<uint16_t> trig_beam_applied_duty_pm;
    std::optional<uint16_t> mic_rise_us;
    std::optional<uint32_t> mic_onset_t_ms;
    std::optional<uint32_t> warmup_ms;
    std::optional<uint32_t> trigger_latency_us;
    std::optional<uint32_t> analysis_us;
    std::optional<uint32_t> recovery_ms;
    uint16_t watched_pulse_mask = 0;
    uint16_t unwatched_pulse_mask = 0;
    uint8_t n_pulses_programmed = 0;
    uint8_t n_pulses_watched = 0;
    uint8_t n_pulses_unwatched = 0;
    std::optional<std::string> hand;
    uint8_t speed_quality_code = 0;
};

struct BoardShotReport {
    uint32_t mcu_session = 0;
    uint32_t shot_seq = 0;
    uint32_t host_generation = 0;   // Host-assigned armed epoch (not required from wire)
    TriggerKind trigger_kind = TriggerKind::kDetected;
    StrobeMode strobe_mode = StrobeMode::kDry;
    CamHandshakeOutcome cam_outcome = CamHandshakeOutcome::kUnknown;
    BurstCompletionState completion_state = BurstCompletionState::kUnknown;
    std::string mcu_end_name;

    // Required combined t_cam (us) from camera.h detect_cycles (both strobes high)
    double t_cam_combined_us = 0.0;
    // Explicitly OPTIONAL wire fields — NEVER synthesized when firmware omits them!
    std::optional<double> t_cam0_us;
    std::optional<double> t_cam1_us;
    std::optional<uint8_t> cam_timeout_mask;
    std::optional<std::string> board_uid;
    std::optional<uint32_t> echoed_host_generation;

    // ADC0 watched-window metadata (28 ms on FW 1.75+, 30 ms on FW <= 1.74)
    double adc_watch_origin_us = 0.0;
    double adc_watch_window_us = kAdcWatchWindowV175Us;
    bool overcurrent_or_clamp_fault = false;

    // Beam velocity estimate (WP4 calibration diagnostic ONLY — never ground truth)
    std::optional<double> v_beam_mps;

    // Optional Protocol 5 optical/planner diagnostics (never required; for logging/WP4 calibration)
    std::optional<uint32_t> cmp_transit_us;
    std::optional<uint32_t> adc_transit_ns;
    std::optional<uint16_t> adc_peak;
    std::optional<uint16_t> adc_baseline;
    std::optional<uint16_t> adc_sat_samples;
    std::optional<int16_t> adc_asym_q8;
    std::optional<std::string> hand;
    std::optional<std::string> pattern_mode;
    std::optional<uint32_t> first_delay_us;
    std::optional<uint16_t> detect_quality;
    std::optional<uint8_t> lut_bin;
    bool used_fallback = false;
    bool interval_uncertain = false;
    bool late_trigger = false;
    // Firmware 1.72+ acoustic backup trigger & dark-garage ready-ball probe flags + LINK_SHOT_MIC
    bool mic_backup = false;
    bool is_probe = false;
    std::optional<ShotMicTelemetry> mic;
    // Firmware 1.74+ additive LINK_SHOT_EXT (0x0A) provenance & observables
    std::optional<ShotExtTelemetry> shot_ext;
    // Firmware 1.80+ additive LINK_SHOT_FRAMES (0x0B) multi-frame metadata (defaults to 1-frame)
    uint8_t frame_count = 1;
    uint8_t strobe_frames = 1;
    uint8_t frame_flags = 0;
    uint16_t frame_gap_us = 0;
    uint16_t frame_period_us = 0;
    uint32_t hold0_us = 0;
    uint32_t hold_rest_us = 0;
    std::optional<uint8_t> bg_frame_index;
    // Firmware 1.83+ additive LINK_SHOT_FRAMES (0x0B) [35..47] read-only telemetry (0 on <= 1.82)
    uint16_t refine_reject_mask = 0;
    uint16_t mic_stalta_q8 = 0;
    uint16_t mic_200ms_peak_dev = 0;
    int32_t mic_200ms_lead_us = 0;
    uint8_t mic_200ms_flags = 0;
    uint16_t reject_peak_dev = 0;

    // Monotonic arrival timestamp when daemon/LM observed report
    int64_t observed_monotonic_ns = 0;
    // Optional MCU millisecond timestamp from LINK_SHOT_REPORT (helps identify unchanged retained reports)
    std::optional<uint32_t> mcu_timestamp_ms;
    std::vector<ScheduledPulse> scheduled_pulses;

    // Same contract for live RPCs, join inputs and archived replay. A refused
    // attempt can have zero frames; pulses can never target a background.
    bool HasConsistentFrameLayout() const {
        if (frame_count > kMaxShotBurstFrames || strobe_frames > frame_count ||
            (!scheduled_pulses.empty() && strobe_frames == 0u) ||
            ((frame_flags & kShotFrameFlagHasBg) != 0u) != bg_frame_index.has_value() ||
            (bg_frame_index && (*bg_frame_index >= frame_count || strobe_frames >= frame_count))) {
            return false;
        }
        uint8_t previous = 0;
        for (const auto& pulse : scheduled_pulses) {
            if (pulse.frame_index >= frame_count || pulse.frame_index < previous ||
                pulse.frame_index == bg_frame_index) return false;
            previous = pulse.frame_index;
        }
        return true;
    }

    bool IsLiveEligibleByReport() const {
        return trigger_kind == TriggerKind::kDetected &&
               strobe_mode == StrobeMode::kLive &&
               cam_outcome == CamHandshakeOutcome::kDone &&
               completion_state == BurstCompletionState::kComplete &&
               !overcurrent_or_clamp_fault &&
               !is_probe &&
               (!shot_ext.has_value() || shot_ext->profile_executed != 0);
    }

    std::string BuildEventKey() const {
        return "s" + std::to_string(mcu_session) + ":q" + std::to_string(shot_seq) +
               ":g" + std::to_string(host_generation);
    }
};

struct BoardStatusSnapshot {
    bool reachable = false;
    bool stale = true;
    int64_t observed_monotonic_ms = 0;
    int64_t age_ms = -1;
    uint32_t transport_epoch = 0;
    std::optional<uint32_t> ticket_session;
    int fault_code = -1;
    bool mcu_armed = false;
    bool can_arm_dry = false;
    bool can_arm_live = false;
    bool reconcile_required = false;
    bool detected_dry_pass_arm = false;
    bool live_strobe_attestation = false;
    bool binary_shot_report = false;
    bool shot_mic_telemetry = false;
    // Firmware 1.74+ additive LINK_CAPS (0x07) capability discovery fields
    bool caps_discovered = false;
    int ext_contract_version = 0;
    uint32_t cap_flags = 0;
    std::optional<uint32_t> boot_session_id;
    bool sat_history_truthful = false;
    bool custom_profile_strict = false;
    bool supervised_oneshot_v174 = false;
    bool mic_only_beam_off = false;
    bool shot_ext_evidence = false;
    bool applied_beam_duty = false;
    bool multi_frame_shots = false;
    bool supports_outdoor_shutter = false;
    std::string exposure_mode = "indoor";
    std::string live_trigger_mode = "optical_short";
    uint32_t mic_tap_seq = 0;
    uint32_t last_tap_ms = 0;
    int beam_duty_pct = 25;
    std::optional<int> live_applied_beam_duty_pct;
    std::optional<uint8_t> strobe_live_exit;
    std::optional<uint8_t> shot_disarm_reason;
    std::string live_once_phase;
    std::string fw_version_str;
    std::string error;
};

class IBoardControlClient {
public:
    virtual ~IBoardControlClient() = default;

    virtual bool AcquireShotSessionLease(std::string& lease_id_out, std::string& err_out) = 0;
    virtual bool ReleaseShotSessionLease(const std::string& lease_id, std::string& err_out) = 0;
    virtual bool SetCamerasReady(bool ready, std::string& err_out) {
        (void)ready;
        err_out.clear();
        return true;
    }
    virtual bool VerifyLiveReadiness(bool& attested_out, std::string& detail_out) {
        attested_out = false;
        detail_out = "verify_live_readiness not implemented";
        return false;
    }
    virtual bool RegisterLiveOnce(int, bool, std::string& err_out) {
        err_out = "Supervised one-shot handover unavailable";
        return false;
    }
    virtual bool SetBeamDutyPct(int duty_pct, std::string& err_out) {
        if (duty_pct < 2 || duty_pct > 25) {
            err_out = "beam_duty_pct must be within 2..25";
            return false;
        }
        err_out.clear();
        return true;
    }
    virtual bool DisarmLiveForSleep(std::string& err_out) {
        return DisarmAndVerifyIdle(err_out);
    }
    virtual bool RearmLiveFromSleep(double target_amps, int beam_duty_pct, std::string* err_out) {
        (void)target_amps;
        (void)beam_duty_pct;
        if (err_out) *err_out = "rearm_live_from_sleep not implemented";
        return false;
    }
    virtual bool ArmOneShot(bool strobe_live, uint32_t& generation_out, int64_t& arm_ack_monotonic_ns_out,
                            std::string& err_out) = 0;
    virtual bool ArmOneShotWithBeamDuty(bool strobe_live, int beam_duty_pct, uint32_t& generation_out,
                                        int64_t& arm_ack_monotonic_ns_out, std::string& err_out) {
        if (beam_duty_pct != 0 && (beam_duty_pct < 2 || beam_duty_pct > 25)) {
            err_out = "beam_duty_pct must be 0 (mic_putter beam-off) or within 2..25";
            return false;
        }
        return ArmOneShot(strobe_live, generation_out, arm_ack_monotonic_ns_out, err_out);
    }
    virtual bool SetLiveTriggerMode(LiveTriggerMode mode, std::string& err_out) {
        (void)mode;
        err_out = "set_live_trigger_mode not implemented";
        return false;
    }
    virtual bool FireShotProbe(uint32_t width_us, uint32_t& gen_out, int64_t& ack_ns_out,
                               uint32_t& wait_ms_out, std::string& err_out) {
        (void)width_us;
        gen_out = 0;
        ack_ns_out = 0;
        wait_ms_out = 0;
        err_out = "fire_shot_probe not implemented";
        return false;
    }
    virtual bool DisarmAndVerifyIdle(std::string& err_out) = 0;
    virtual bool PollFreshStatus(BoardStatusSnapshot& status_out) = 0;
    // Fetch any retained shot report (used both on IRQ_OUT wake AND missed-IRQ reconciliation heartbeat).
    virtual bool FetchRetainedReport(std::optional<BoardShotReport>& report_out, std::string& err_out) = 0;
    // True when an acquired SHOT_SESSION lease was lost (e.g. AF_UNIX socket disconnect to pitrac-boardd).
    // Callers holding camera.lock must NOT continue operating without a lease.
    virtual bool IsLeaseLost() const { return false; }
};

constexpr size_t kMaxBoardRpcFrameBytes = 256u * 1024u;

enum class RpcFrameExtractStatus {
    kComplete = 0,
    kIncomplete = 1,
    kOversize = 2,
};

// Extract one '\n'-terminated bounded JSON-RPC line from rx_buffer.
// Returns kOversize if rx_buffer exceeds max_bytes without a newline.
RpcFrameExtractStatus ExtractBoundedRpcLine(
    std::string& rx_buffer,
    std::string& line_out,
    size_t max_bytes = kMaxBoardRpcFrameBytes);

// Parse pitrac-boardd JSON replies structurally (rejects malformed JSON and substring spoofing).
bool ParseBoardStatusResponseJson(const std::string& resp_json, BoardStatusSnapshot& status_out);
bool ParseShotReportResponseJson(const std::string& resp_json,
                                 std::optional<BoardShotReport>& report_out,
                                 std::string& err_out,
                                 const std::string& fallback_fw_version_str = "");

// Production Unix-socket client communicating with /run/pitrac-boardd/board.sock.
// Keeps ONE persistent AF_UNIX connection open while a lease is held so client
// crash (EOF) immediately triggers pitrac-boardd's on_client_disconnect disarm.
// Unexpected socket drop while a lease is held latches lease_lost_ and refuses
// silent reconnect so pitrac-lm cannot hold camera.lock without a lease.
class UnixSocketBoardClient final : public IBoardControlClient {
public:
    explicit UnixSocketBoardClient(std::string socket_path = "/run/pitrac-boardd/board.sock");
    ~UnixSocketBoardClient() override;

    bool AcquireShotSessionLease(std::string& lease_id_out, std::string& err_out) override;
    bool ReleaseShotSessionLease(const std::string& lease_id, std::string& err_out) override;
    bool SetCamerasReady(bool ready, std::string& err_out) override;
    bool VerifyLiveReadiness(bool& attested_out, std::string& detail_out) override;
    bool RegisterLiveOnce(int duty_pct, bool require_ready_ball, std::string& err_out) override;
    bool SetBeamDutyPct(int duty_pct, std::string& err_out) override;
    bool DisarmLiveForSleep(std::string& err_out) override;
    bool RearmLiveFromSleep(double target_amps, int beam_duty_pct, std::string* err_out) override;
    bool ArmOneShot(bool strobe_live, uint32_t& generation_out, int64_t& arm_ack_monotonic_ns_out,
                    std::string& err_out) override;
    bool ArmOneShotWithBeamDuty(bool strobe_live, int beam_duty_pct, uint32_t& generation_out,
                                int64_t& arm_ack_monotonic_ns_out, std::string& err_out) override;
    bool SetLiveTriggerMode(LiveTriggerMode mode, std::string& err_out) override;
    bool FireShotProbe(uint32_t width_us, uint32_t& gen_out, int64_t& ack_ns_out,
                       uint32_t& wait_ms_out, std::string& err_out) override;
    bool DisarmAndVerifyIdle(std::string& err_out) override;
    bool PollFreshStatus(BoardStatusSnapshot& status_out) override;
    bool FetchRetainedReport(std::optional<BoardShotReport>& report_out, std::string& err_out) override;
    bool IsLeaseLost() const override { return lease_lost_; }
    void Disconnect();

private:
    bool EnsureConnected(std::string& err_out);
    void HandleTransportDrop();
    bool SendRpc(const std::string& request_json, std::string& response_json, std::string& err_out,
                 int timeout_sec = 10);
    std::string socket_path_;
    int fd_ = -1;
    bool lease_held_ = false;
    bool lease_lost_ = false;
    std::string rx_buffer_;
    std::string last_fw_version_str_;
};

}  // namespace golf_sim::v4
