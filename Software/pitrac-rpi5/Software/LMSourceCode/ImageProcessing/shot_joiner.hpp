/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * shot_joiner.hpp -- Cross-generation-safe 3-input shot joiner (Rev 3.1 §6 C3).
 *
 * Joins {CAM0 frame, CAM1 frame, BoardShotReport} for one armed generation while
 * enforcing strict cross-generation isolation:
 * - Pre-arm known-idle verification records (seq0_base, seq1_base) and arm_ack_monotonic_ns.
 * - Low-rate MCU reconciliation heartbeat catches missed IRQ_OUT with zero camera frames.
 * - ANY ambiguous/timed-out/faulted generation publishes ZERO hit, latches recovery_required,
 *   and forces explicit MCU disarm verification + known-idle camera resynchronization
 *   (STREAMOFF->STREAMON->I2C slave->drain on anomalies) before generation B may arm.
 */

#pragma once

#include "camera_backend.hpp"
#include "v4_board_client.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace golf_sim::v4 {

enum class JoinOutcome {
    kJoinedClean = 0,
    kTimeoutMissingInputs,
    kCameraTimeoutReported,
    kBurstNotComplete,
    kFrameIntegrityError,
    kStaleOrOutOfEpochFrame,
    kExtraFrameAnomaly,
    kDuplicateReport,
    kBoardDisarmedWithoutFrames,
    kBoardFaultOrSessionReset,
    kRecoveryRequiredBlocked,
    kIdleWaitSliceExpired,
    kShotRefusedOrAborted,
};

struct JoinedShotBundle {
    JoinOutcome outcome = JoinOutcome::kTimeoutMissingInputs;
    uint32_t generation = 0;
    std::string event_key;
    TriggerKind trigger_kind = TriggerKind::kDetected;
    StrobeMode strobe_mode = StrobeMode::kDry;
    bool publish_eligible = false;
    bool requires_full_stream_reset = false;
    std::string reason;

    std::optional<RawFrame> cam0_frame;
    std::optional<RawFrame> cam1_frame;
    std::vector<RawFrame> cam0_frames;
    std::vector<RawFrame> cam1_frames;
    std::optional<BoardShotReport> report;
    std::optional<int> live_applied_beam_duty_pct;

    size_t FrameCount() const {
        if (!cam0_frames.empty() || !cam1_frames.empty()) {
            return std::max(cam0_frames.size(), cam1_frames.size());
        }
        if (cam0_frame.has_value() || cam1_frame.has_value()) {
            return 1u;
        }
        return 0u;
    }

    std::optional<uint8_t> BgFrameIndex() const {
        if (report.has_value() && report->bg_frame_index.has_value()) {
            const uint8_t idx = *report->bg_frame_index;
            const size_t n = std::max<size_t>(FrameCount(), static_cast<size_t>(report->frame_count));
            if (static_cast<size_t>(idx) < n) {
                return idx;
            }
        }
        return std::nullopt;
    }

    bool HasBgFrame() const { return BgFrameIndex().has_value(); }

    const RawFrame* GetCamFrame(CameraRole role, size_t frame_index) const {
        const auto& vec = (role == CameraRole::kCam0) ? cam0_frames : cam1_frames;
        if (frame_index < vec.size()) {
            return vec[frame_index].valid ? &vec[frame_index] : nullptr;
        }
        if (frame_index == 0u) {
            const auto& opt = (role == CameraRole::kCam0) ? cam0_frame : cam1_frame;
            return (opt.has_value() && opt->valid) ? &(*opt) : nullptr;
        }
        return nullptr;
    }
};

struct ShotJoinerConfig {
    int64_t join_deadline_ms = 500;         // Bounded per-input join window once ANY input arrives
    int64_t heartbeat_interval_ms = 250;    // Reconciliation heartbeat for missed IRQ + 0 frames
    int64_t max_idle_wait_ms = 5000;        // Poll slice timeout when waiting for next shot
    int poll_step_ms = 10;                  // Poll slice per camera/board iteration
    int64_t max_pair_skew_ns = 50000000LL;  // 50 ms pairing sanity guard (NOT proof of optical sync)
    int extra_frame_check_ms = 0;           // Post-join quiescence poll for extra (expected+1)-th frame
};

class ShotJoiner {
public:
    using ClockMsFn = std::function<int64_t()>;
    using ShouldStopFn = std::function<bool()>;

    ShotJoiner(ICameraCaptureBackend& backend,
               IBoardControlClient& board,
               ShotJoinerConfig cfg = {},
               ClockMsFn clock_ms = nullptr,
               ShouldStopFn should_stop = nullptr);

    // Explicitly verify MCU disarm + drain/resync cameras after ANY ambiguous generation.
    bool RecoverAfterAmbiguity(bool full_stream_reset, std::string& error_out);

    // Cleanly disarm an idle armed generation before entering low-power sleep/wake.
    bool DisarmCleanForSleep(bool disarm_live_strobe, std::string& error_out);

    // Arm generation G (fails closed if recovery_required is latched or cameras not idle).
    bool ArmNextGeneration(bool strobe_live, uint32_t& generation_out, std::string& error_out,
                           std::optional<int64_t> ready_until_ms = std::nullopt,
                           std::optional<int> beam_duty_pct = std::nullopt);

    // Wait for and join one armed generation. Never publishes a hit on ambiguity.
    // On ANY non-clean outcome, latches recovery_required_ = true so the next
    // generation CANNOT arm until RecoverAfterAmbiguity() succeeds!
    JoinedShotBundle WaitAndJoinGeneration();

    // Fire one low-rate 1-frame resting-ball probe (`shot probe <width_us>`, is_probe == true)
    // and join {CAM0, CAM1, BoardShotReport}. Never marks publish_eligible = true.
    // Records probe (mcu_session, shot_seq) in seen_reports_ so subsequent shot arms cannot collide.
    // On firmware rate-limit, populates wait_ms_out > 0 without latching recovery_required.
    JoinedShotBundle FireAndJoinProbe(uint32_t width_us, uint32_t& wait_ms_out);

    bool IsArmed() const { return armed_; }
    bool IsRecoveryRequired() const { return recovery_required_; }
    bool IsFullStreamResetRequired() const { return full_reset_required_; }
    uint32_t ActiveGeneration() const { return active_generation_; }
    int64_t ArmAckMonotonicNs() const { return arm_ack_monotonic_ns_; }

private:
    bool ValidateFrameForActiveGeneration(const RawFrame& f, uint32_t seq_base, std::string& reason_out) const;
    bool MatchesPreArmBaseline(const BoardShotReport& rep) const;
    void LatchAmbiguity(bool full_reset);

    ICameraCaptureBackend& backend_;
    IBoardControlClient& board_;
    ShotJoinerConfig cfg_;
    ClockMsFn clock_ms_;
    ShouldStopFn should_stop_;

    bool armed_ = false;
    bool recovery_required_ = false;
    bool full_reset_required_ = false;

    uint32_t active_generation_ = 0;
    StrobeMode expected_strobe_mode_ = StrobeMode::kDry;
    std::optional<int> live_applied_beam_duty_pct_;
    uint32_t seq0_base_ = 0;
    uint32_t seq1_base_ = 0;
    int64_t arm_ack_monotonic_ns_ = 0;
    uint32_t last_transport_epoch_ = 0;
    bool has_transport_epoch_ = false;
    std::optional<uint32_t> expected_ticket_session_;
    std::optional<uint32_t> last_known_report_session_;
    std::optional<BoardShotReport> pre_arm_report_;

    // Deduplication memory of already-seen (mcu_session, shot_seq) reports
    std::set<std::pair<uint32_t, uint32_t>> seen_reports_;
};

}  // namespace golf_sim::v4
