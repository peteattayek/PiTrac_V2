/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "shot_joiner.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>

namespace golf_sim::v4 {

namespace {

constexpr int kFaultCamTimeout = 9;  // LINK_STATUS fault_code (safe_state.h)
constexpr char kMissingCameraTimeout[] = "MCU reported CAM_TIMEOUT with missing camera frame(s)";

int64_t DefaultMonotonicMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

ShotJoiner::ShotJoiner(
    ICameraCaptureBackend& backend,
    IBoardControlClient& board,
    ShotJoinerConfig cfg,
    ClockMsFn clock_ms,
    ShouldStopFn should_stop)
    : backend_(backend),
      board_(board),
      cfg_(cfg),
      clock_ms_(clock_ms ? std::move(clock_ms) : DefaultMonotonicMs),
      should_stop_(std::move(should_stop)) {}

void ShotJoiner::LatchAmbiguity(bool full_reset) {
    armed_ = false;
    recovery_required_ = true;
    full_reset_required_ = full_reset_required_ || full_reset;
}

bool ShotJoiner::RecoverAfterAmbiguity(bool full_stream_reset, std::string& error_out) {
    // Step 1: Explicitly disarm MCU and VERIFY disarmed/idle state.
    if (!board_.DisarmAndVerifyIdle(error_out)) {
        // Stay latched! Never rearm with an unverified MCU.
        recovery_required_ = true;
        return false;
    }

    // Step 2: Verify and record any retained MCU shot report from the ambiguous generation
    // so it can never be mistaken for generation B's report! Fail closed if query fails.
    std::optional<BoardShotReport> stale_report;
    std::string fetch_err;
    if (!board_.FetchRetainedReport(stale_report, fetch_err)) {
        error_out = "Failed to verify retained shot report during recovery: " + fetch_err;
        recovery_required_ = true;
        return false;
    }
    if (stale_report.has_value()) {
        seen_reports_.insert({stale_report->mcu_session, stale_report->shot_seq});
        pre_arm_report_ = stale_report;
    }

    // Step 3: Resynchronize both cameras to known-idle (full STREAMOFF->STREAMON->I2C slave
    // reset on CAM_TIMEOUT, frame error, or sequence anomaly; drain past max readout otherwise).
    const bool do_full_reset = full_stream_reset || full_reset_required_;
    if (!backend_.ResynchronizeToKnownIdle(do_full_reset, error_out)) {
        recovery_required_ = true;
        return false;
    }

    // Step 4: Capture fresh known-idle (seq0_base, seq1_base).
    if (!backend_.DrainToIdle(100, seq0_base_, seq1_base_, error_out)) {
        recovery_required_ = true;
        return false;
    }

    armed_ = false;
    recovery_required_ = false;
    full_reset_required_ = false;
    return true;
}

bool ShotJoiner::DisarmCleanForSleep(bool disarm_live_strobe, std::string& error_out) {
    error_out.clear();
    const bool ok = disarm_live_strobe
        ? board_.DisarmLiveForSleep(error_out)
        : board_.DisarmAndVerifyIdle(error_out);
    if (!ok) {
        LatchAmbiguity(true);
        return false;
    }
    if (!backend_.DrainToIdle(50, seq0_base_, seq1_base_, error_out)) {
        LatchAmbiguity(false);
        return false;
    }
    armed_ = false;
    recovery_required_ = false;
    full_reset_required_ = false;
    return true;
}

bool ShotJoiner::MatchesPreArmBaseline(const BoardShotReport& rep) const {
    if (!pre_arm_report_.has_value()) return false;
    const auto& base = *pre_arm_report_;
    if (rep.shot_seq != base.shot_seq || rep.mcu_end_name != base.mcu_end_name) return false;
    if (base.board_uid.has_value() && rep.board_uid.has_value() && *base.board_uid != *rep.board_uid) {
        return false;
    }
    if (base.mcu_timestamp_ms.has_value() && rep.mcu_timestamp_ms.has_value() &&
        *base.mcu_timestamp_ms != *rep.mcu_timestamp_ms) {
        return false;
    }
    if (rep.mcu_session == base.mcu_session) {
        return true;
    }
    // Before boardd's first ticketed CLI command, last_ticket_session is 0. Once `arm_shot`
    // issues `shot arm`, boardd populates ticket_session while the MCU's non-destructive
    // LINK_SHOT_REPORT register still holds the pre-arm shot_seq & payload.
    if (base.mcu_session == 0 &&
        (!expected_ticket_session_.has_value() || rep.mcu_session == *expected_ticket_session_)) {
        return rep.trigger_kind == base.trigger_kind &&
               rep.strobe_mode == base.strobe_mode &&
               rep.cam_outcome == base.cam_outcome &&
               rep.completion_state == base.completion_state &&
               std::abs(rep.t_cam_combined_us - base.t_cam_combined_us) <= 1e-6;
    }
    return false;
}

bool ShotJoiner::ArmNextGeneration(bool strobe_live, uint32_t& generation_out, std::string& error_out,
                                   std::optional<int64_t> ready_until_ms,
                                   std::optional<int> beam_duty_pct) {
    if (recovery_required_) {
        error_out = "BLOCKED: RecoverAfterAmbiguity() (MCU disarm verify + camera resync) required before rearming";
        return false;
    }
    if (armed_) {
        error_out = "A shot generation is already armed";
        return false;
    }
    if (board_.IsLeaseLost()) {
        error_out = "SHOT_SESSION lease lost; cannot arm generation";
        return false;
    }

    // Step 1: Verify known-idle camera baseline BEFORE arming MCU.
    if (!backend_.DrainToIdle(50, seq0_base_, seq1_base_, error_out)) {
        return false;
    }

    // Step 2: Require verified, fresh, fault-free board status BEFORE arming MCU.
    BoardStatusSnapshot st{};
    if (!board_.PollFreshStatus(st) || !st.reachable || st.stale) {
        error_out = "Pre-arm board status verification failed or stale: " + st.error;
        return false;
    }
    if (st.reconcile_required || st.fault_code != 0) {
        error_out = "Board faulted or requires reconciliation before arming";
        return false;
    }
    if (has_transport_epoch_ && st.transport_epoch != last_transport_epoch_) {
        // Transport epoch advanced cleanly between recovered generations: reset session tracking.
        last_known_report_session_.reset();
        seen_reports_.clear();
    }
    has_transport_epoch_ = true;
    last_transport_epoch_ = st.transport_epoch;
    expected_ticket_session_ = st.ticket_session;

    // Step 3: Snapshot any pre-existing retained MCU shot report BEFORE arming.
    // MUST succeed (fail closed if RPC fails) so an unverified pre-arm register
    // can never leak into the new generation.
    std::optional<BoardShotReport> pre_rep;
    std::string pre_err;
    if (!board_.FetchRetainedReport(pre_rep, pre_err)) {
        error_out = "Pre-arm retained shot report baseline query failed: " + pre_err;
        return false;
    }
    if (pre_rep && pre_rep->mcu_session && expected_ticket_session_.value_or(0) &&
        pre_rep->mcu_session != *expected_ticket_session_) {
        error_out = "Pre-arm report does not belong to current ticket session";
        return false;
    }
    pre_arm_report_ = pre_rep;
    if (pre_rep.has_value()) {
        seen_reports_.insert({pre_rep->mcu_session, pre_rep->shot_seq});
    }

    // Step 4: Arm one-shot generation on MCU.
    uint32_t gen = 0;
    int64_t arm_ack_ns = 0;
    if ((ready_until_ms && clock_ms_() >= *ready_until_ms) || (should_stop_ && should_stop_())) {
        error_out = "Ready observation expired or shutdown requested before arm";
        return false;
    }
    const bool arm_ok = beam_duty_pct.has_value()
        ? board_.ArmOneShotWithBeamDuty(strobe_live, *beam_duty_pct, gen, arm_ack_ns, error_out)
        : board_.ArmOneShot(strobe_live, gen, arm_ack_ns, error_out);
    if (!arm_ok) {
        // A failed or malformed reply is not proof the MCU failed to arm.
        LatchAmbiguity(true);
        return false;
    }

    // Step 5: Verify post-arm status on the same transport epoch and capture stable
    // ticket_session identity (populated by boardd on first `shot arm` ticket).
    BoardStatusSnapshot post_st{};
    if (!board_.PollFreshStatus(post_st) || !post_st.reachable || post_st.stale ||
        post_st.reconcile_required || post_st.fault_code != 0) {
        LatchAmbiguity(true);
        error_out = "Post-arm board status verification failed: " + post_st.error;
        return false;
    }
    if (post_st.transport_epoch != last_transport_epoch_) {
        LatchAmbiguity(true);
        error_out = "Board transport epoch changed during arm";
        return false;
    }
    if (!post_st.ticket_session.value_or(0) ||
        (expected_ticket_session_.value_or(0) && post_st.ticket_session != expected_ticket_session_)) {
        LatchAmbiguity(true);
        error_out = "Board ticket session changed during arm";
        return false;
    }
    if (post_st.ticket_session.has_value() && *post_st.ticket_session != 0) {
        expected_ticket_session_ = post_st.ticket_session;
        if (pre_arm_report_.has_value() && pre_arm_report_->mcu_session == 0) {
            seen_reports_.insert({*expected_ticket_session_, pre_arm_report_->shot_seq});
        }
    }

    expected_strobe_mode_ = strobe_live ? StrobeMode::kLive : StrobeMode::kDry;
    live_applied_beam_duty_pct_ = strobe_live ? post_st.live_applied_beam_duty_pct : std::nullopt;
    // The LIVE session retains its calibrated optical duty across mic-only
    // generations. The affirmative beam-off arm receipt overrides it for this shot.
    if (strobe_live && beam_duty_pct == 0) live_applied_beam_duty_pct_ = 0;
    active_generation_ = gen;
    arm_ack_monotonic_ns_ = arm_ack_ns;
    armed_ = true;
    generation_out = gen;
    return true;
}

bool ShotJoiner::ValidateFrameForActiveGeneration(
    const RawFrame& f,
    uint32_t seq_base,
    std::string& reason_out) const {

    if (!f.valid) {
        reason_out = "Frame integrity error: " + f.error;
        return false;
    }
    if (f.sequence <= seq_base) {
        reason_out = "Stale/non-monotonic frame sequence <= pre-arm baseline";
        return false;
    }
    if (f.timestamp_monotonic_ns < arm_ack_monotonic_ns_) {
        reason_out = "Late frame from prior generation (timestamp < arm_ack_monotonic_ns)";
        return false;
    }
    return true;
}

JoinedShotBundle ShotJoiner::WaitAndJoinGeneration() {
    JoinedShotBundle bundle{};
    bundle.generation = active_generation_;

    if (recovery_required_ || !armed_) {
        bundle.outcome = JoinOutcome::kRecoveryRequiredBlocked;
        bundle.reason = "ShotJoiner not cleanly armed or recovery required";
        return bundle;
    }
    bundle.strobe_mode = expected_strobe_mode_;
    bundle.live_applied_beam_duty_pct = live_applied_beam_duty_pct_;
    if (board_.IsLeaseLost()) {
        bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
        bundle.reason = "SHOT_SESSION lease lost before armed join";
        bundle.requires_full_stream_reset = true;
        LatchAmbiguity(true);
        return bundle;
    }

    const int64_t start_ms = clock_ms_();
    int64_t last_heartbeat_ms = start_ms;
    std::optional<int64_t> first_arrival_ms;
    uint32_t expected_frames = 1u;
    constexpr size_t kMaxBurstFrames = static_cast<size_t>(kMaxShotBurstFrames);

    auto start_deadline_if_unset = [&]() {
        if (!first_arrival_ms.has_value()) {
            first_arrival_ms = clock_ms_();
        }
    };

    auto current_deadline_ms = [&]() -> std::optional<int64_t> {
        if (!first_arrival_ms.has_value()) return std::nullopt;
        // The retained report may only appear after the entire movie. Until
        // then the longest continuous camera train is a lower bound, never
        // authority to commit. A smaller eventual report still fails closed.
        const size_t count = bundle.report ? expected_frames : std::max<size_t>(1u, bundle.FrameCount());
        const int64_t extra_frames = static_cast<int64_t>(count - 1u);
        const int64_t eff_window_ms = std::max<int64_t>(
            cfg_.join_deadline_ms,
            cfg_.join_deadline_ms + extra_frames * 25LL);
        return *first_arrival_ms + eff_window_ms;
    };

    auto clear_bundle_frames = [&]() {
        bundle.cam0_frame.reset();
        bundle.cam1_frame.reset();
        bundle.cam0_frames.clear();
        bundle.cam1_frames.clear();
    };

    auto ingest_camera_frame = [&](RawFrame&& f,
                                   uint32_t seq_base,
                                   const char* cam_name,
                                   std::vector<RawFrame>& dst_frames) -> bool {
        start_deadline_if_unset();
        if (dst_frames.size() >= kMaxBurstFrames ||
            (bundle.report.has_value() && dst_frames.size() >= static_cast<size_t>(expected_frames))) {
            bundle.outcome = JoinOutcome::kExtraFrameAnomaly;
            bundle.reason = std::string("Extra ") + cam_name + " frame received beyond expected burst count";
            bundle.requires_full_stream_reset = true;
            clear_bundle_frames();
            LatchAmbiguity(true);
            return true;
        }
        std::string err;
        if (!ValidateFrameForActiveGeneration(f, seq_base, err)) {
            bundle.outcome = f.valid ? JoinOutcome::kStaleOrOutOfEpochFrame : JoinOutcome::kFrameIntegrityError;
            bundle.reason = std::string(cam_name) + " rejected: " + err;
            bundle.requires_full_stream_reset = true;
            clear_bundle_frames();
            LatchAmbiguity(true);
            return true;
        }
        if (!dst_frames.empty()) {
            const RawFrame& prev = dst_frames.back();
            if (f.sequence != prev.sequence + 1u) {
                bundle.outcome = JoinOutcome::kStaleOrOutOfEpochFrame;
                bundle.reason = std::string(cam_name) + " rejected: non-monotonic or skipped frame sequence in burst";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return true;
            }
            if (f.timestamp_monotonic_ns <= prev.timestamp_monotonic_ns) {
                bundle.outcome = JoinOutcome::kStaleOrOutOfEpochFrame;
                bundle.reason = std::string(cam_name) + " rejected: non-monotonic frame timestamp in burst";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return true;
            }
        }
        dst_frames.push_back(std::move(f));
        return false;
    };

    auto accept_polled_report = [&](BoardShotReport&& rep, JoinedShotBundle& err_bundle) -> bool {
        // Unchanged non-destructive pre-arm retained report: keep waiting!
        if (MatchesPreArmBaseline(rep)) {
            return false;
        }
        // Require stable non-zero (mcu_session, shot_seq) identity for any new shot report.
        if (rep.shot_seq == 0 || rep.mcu_session == 0) {
            err_bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
            err_bundle.reason = "MCU shot report lacks stable non-zero (mcu_session, shot_seq) identity";
            err_bundle.requires_full_stream_reset = true;
            clear_bundle_frames();
            LatchAmbiguity(true);
            return true;
        }
        const auto rep_key = std::make_pair(rep.mcu_session, rep.shot_seq);
        if (seen_reports_.count(rep_key) != 0) {
            err_bundle.outcome = JoinOutcome::kDuplicateReport;
            err_bundle.reason = "Duplicate/replayed MCU shot report (already seen in prior generation)";
            err_bundle.requires_full_stream_reset = true;
            clear_bundle_frames();
            LatchAmbiguity(true);
            return true;
        }
        if (!rep.HasConsistentFrameLayout() ||
            (rep.frame_count == 0u && rep.cam_outcome == CamHandshakeOutcome::kDone)) {
            err_bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
            err_bundle.reason = "MCU shot report violates frame layout or 16-frame burst limit";
            err_bundle.requires_full_stream_reset = true;
            clear_bundle_frames();
            LatchAmbiguity(true);
            return true;
        }
        start_deadline_if_unset();
        seen_reports_.insert(rep_key);
        rep.host_generation = active_generation_;
        expected_frames = std::max<uint32_t>(1u, rep.frame_count);
        bundle.event_key = rep.BuildEventKey();
        bundle.trigger_kind = rep.trigger_kind;
        bundle.strobe_mode = rep.strobe_mode;
        bundle.report = std::move(rep);
        if (bundle.cam0_frames.size() > static_cast<size_t>(expected_frames) ||
            bundle.cam1_frames.size() > static_cast<size_t>(expected_frames)) {
            err_bundle.outcome = JoinOutcome::kExtraFrameAnomaly;
            err_bundle.reason = "Camera frames already exceeded report expected frame_count";
            err_bundle.requires_full_stream_reset = true;
            clear_bundle_frames();
            LatchAmbiguity(true);
            return true;
        }
        return false;
    };

    while (true) {
        if (!first_arrival_ms.has_value() && should_stop_ && should_stop_()) {
            bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
            bundle.reason = "Shutdown requested while armed";
            LatchAmbiguity(false);
            return bundle;
        }
        // 1. Poll CAM0
        const int cam0_poll_ms =
            (bundle.report.has_value() && bundle.cam0_frames.size() >= static_cast<size_t>(expected_frames))
                ? 0
                : cfg_.poll_step_ms;
        RawFrame f0{};
        if (backend_.PollAndDequeue(CameraRole::kCam0, cam0_poll_ms, f0)) {
            if (ingest_camera_frame(std::move(f0), seq0_base_, "CAM0", bundle.cam0_frames)) {
                return bundle;
            }
        }

        // 2. Poll CAM1
        const int cam1_poll_ms =
            (bundle.report.has_value() && bundle.cam1_frames.size() >= static_cast<size_t>(expected_frames))
                ? 0
                : cfg_.poll_step_ms;
        RawFrame f1{};
        if (backend_.PollAndDequeue(CameraRole::kCam1, cam1_poll_ms, f1)) {
            if (ingest_camera_frame(std::move(f1), seq1_base_, "CAM1", bundle.cam1_frames)) {
                return bundle;
            }
        }

        // 3. Poll retained board shot report (non-destructive register: pre-arm baseline
        //    report means no NEW shot has completed yet — keep waiting).
        if (!bundle.report.has_value()) {
            std::optional<BoardShotReport> rep;
            std::string fetch_err;
            if (!board_.FetchRetainedReport(rep, fetch_err)) {
                if (board_.IsLeaseLost()) {
                    bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                    bundle.reason = "Board SHOT_SESSION lease lost during report poll: " + fetch_err;
                    bundle.requires_full_stream_reset = true;
                    clear_bundle_frames();
                    LatchAmbiguity(true);
                    return bundle;
                }
            } else if (rep.has_value()) {
                if (accept_polled_report(std::move(*rep), bundle)) {
                    return bundle;
                }
            }
        }

        // 4. Check if all expected frames on CAM0/CAM1 and the report have arrived!
        //    Enforce absolute deadline, mode/session identity, per-frame skew, epoch heartbeat,
        //    and no-extra-queued-frames BEFORE returning kJoinedClean!
        if (bundle.report.has_value() &&
            bundle.cam0_frames.size() == static_cast<size_t>(expected_frames) &&
            bundle.cam1_frames.size() == static_cast<size_t>(expected_frames)) {
            const auto& r = *bundle.report;
            const auto commit_deadline_ms = current_deadline_ms();

            // 4a. A late DONE tuple cannot commit. A late non-DONE tuple still
            // needs the stronger reset in 4b, not a generic drain-only timeout.
            const int64_t commit_now_ms = clock_ms_();
            if (r.cam_outcome == CamHandshakeOutcome::kDone &&
                commit_deadline_ms.has_value() && commit_now_ms >= *commit_deadline_ms) {
                bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
                bundle.reason = "Bounded join deadline expired before 3-input tuple completed";
                clear_bundle_frames();
                LatchAmbiguity(false);
                return bundle;
            }

            // 4b. Never publish if report recorded non-DONE cam_outcome, even if frames arrived!
            if (r.cam_outcome != CamHandshakeOutcome::kDone) {
                if (r.cam_outcome == CamHandshakeOutcome::kTimeout) {
                    bundle.outcome = JoinOutcome::kCameraTimeoutReported;
                    bundle.reason = "MCU reported CAM_TIMEOUT despite camera frames arriving";
                } else {
                    bundle.outcome = JoinOutcome::kShotRefusedOrAborted;
                    const std::string end_label =
                        r.mcu_end_name.empty() ? "REFUSED/ABORTED/ENGINE" : r.mcu_end_name;
                    bundle.reason = "MCU reported " + end_label + " despite camera frames arriving";
                }
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }
            if (r.completion_state != BurstCompletionState::kComplete || r.overcurrent_or_clamp_fault) {
                bundle.outcome = JoinOutcome::kBurstNotComplete;
                bundle.reason = "MCU burst did not complete cleanly or latched strobe fault";
                clear_bundle_frames();
                LatchAmbiguity(false);
                return bundle;
            }

            // 4c. Reject mismatched strobe_mode or session/board identity!
            if (r.strobe_mode != expected_strobe_mode_) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "MCU shot report strobe_mode does not match armed mode";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }
            if (r.echoed_host_generation.has_value() && *r.echoed_host_generation != active_generation_) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "MCU shot report echoed_host_generation mismatch";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }
            if (expected_ticket_session_.has_value()) {
                if (r.mcu_session != *expected_ticket_session_) {
                    bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                    bundle.reason = "MCU shot report session does not match armed ticket_session";
                    bundle.requires_full_stream_reset = true;
                    clear_bundle_frames();
                    LatchAmbiguity(true);
                    return bundle;
                }
            } else {
                if (pre_arm_report_.has_value() && pre_arm_report_->mcu_session != 0 &&
                    r.mcu_session != pre_arm_report_->mcu_session) {
                    bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                    bundle.reason = "MCU shot report session changed relative to pre-arm baseline";
                    bundle.requires_full_stream_reset = true;
                    clear_bundle_frames();
                    LatchAmbiguity(true);
                    return bundle;
                }
                if (last_known_report_session_.has_value() && r.mcu_session != *last_known_report_session_) {
                    bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                    bundle.reason = "MCU shot report session changed within same transport epoch";
                    bundle.requires_full_stream_reset = true;
                    clear_bundle_frames();
                    LatchAmbiguity(true);
                    return bundle;
                }
            }
            if (pre_arm_report_.has_value() && pre_arm_report_->board_uid.has_value() &&
                r.board_uid.has_value() && *r.board_uid != *pre_arm_report_->board_uid) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "MCU shot report board_uid changed relative to pre-arm baseline";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }

            // 4d. Per-frame pairing timestamp sanity window across all 0..expected_frames-1
            for (size_t fi = 0; fi < static_cast<size_t>(expected_frames); ++fi) {
                const int64_t skew_ns = std::llabs(
                    bundle.cam0_frames[fi].timestamp_monotonic_ns -
                    bundle.cam1_frames[fi].timestamp_monotonic_ns);
                if (skew_ns > cfg_.max_pair_skew_ns) {
                    bundle.outcome = JoinOutcome::kStaleOrOutOfEpochFrame;
                    bundle.reason = "CAM0/CAM1 monotonic timestamp skew exceeds pairing sanity window (frame " +
                                    std::to_string(fi) + ")";
                    bundle.requires_full_stream_reset = true;
                    clear_bundle_frames();
                    LatchAmbiguity(true);
                    return bundle;
                }
            }

            // 4e. Verify transport epoch, fault-free status, and session heartbeat BEFORE kJoinedClean!
            BoardStatusSnapshot commit_st{};
            if (board_.IsLeaseLost() || !board_.PollFreshStatus(commit_st) ||
                !commit_st.reachable || commit_st.stale ||
                commit_st.fault_code != 0 || commit_st.reconcile_required) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "Pre-commit board heartbeat failed, stale, faulted, or lease lost";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }
            if (has_transport_epoch_ && commit_st.transport_epoch != last_transport_epoch_) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "Board transport epoch changed before join commit";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }
            if (!commit_st.ticket_session || r.mcu_session != *commit_st.ticket_session) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "Board ticket_session does not match shot report mcu_session";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }

            // 4f. Check both queues immediately, then enforce optional quiescence.
            // CAM0 can acquire a frame while we block on CAM1, so check it again.
            const int q_ms = std::max(0, cfg_.extra_frame_check_ms);
            RawFrame extra0{}, extra1{};
            if (backend_.PollAndDequeue(CameraRole::kCam0, 0, extra0) ||
                backend_.PollAndDequeue(CameraRole::kCam1, 0, extra1) ||
                (q_ms > 0 && (backend_.PollAndDequeue(CameraRole::kCam0, q_ms, extra0) ||
                              backend_.PollAndDequeue(CameraRole::kCam1, q_ms, extra1) ||
                              backend_.PollAndDequeue(CameraRole::kCam0, 0, extra0)))) {
                bundle.outcome = JoinOutcome::kExtraFrameAnomaly;
                bundle.reason = "Extra frame queued in CAM0/CAM1 beyond expected burst frame count";
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }

            // The status RPC and both queue probes can themselves consume the join budget.
            if (commit_deadline_ms.has_value() && clock_ms_() >= *commit_deadline_ms) {
                bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
                bundle.reason = "Join deadline expired during final verification";
                clear_bundle_frames();
                LatchAmbiguity(false);
                return bundle;
            }

            // Clean multi-frame join! Sync Frame 0 to legacy cam0_frame/cam1_frame and advance seq bases.
            seq0_base_ = bundle.cam0_frames.back().sequence;
            seq1_base_ = bundle.cam1_frames.back().sequence;
            bundle.cam0_frame = bundle.cam0_frames[0];
            bundle.cam1_frame = bundle.cam1_frames[0];
            last_known_report_session_ = r.mcu_session;
            pre_arm_report_ = r;
            armed_ = false;
            bundle.outcome = JoinOutcome::kJoinedClean;
            bundle.publish_eligible = r.IsLiveEligibleByReport();
            return bundle;
        }

        // 5. Low-rate reconciliation heartbeat (closes missed-IRQ + zero-frames gap!)
        const int64_t now2_ms = clock_ms_();
        const auto cur_deadline_ms = current_deadline_ms();
        // Don't infer a harmless refusal from a previous transport epoch. Check
        // immediately before the final queue probes, even on short join budgets.
        const bool verify_refusal = cur_deadline_ms.has_value() && now2_ms >= *cur_deadline_ms &&
            bundle.cam0_frames.empty() && bundle.cam1_frames.empty() && bundle.report &&
            bundle.report->cam_outcome == CamHandshakeOutcome::kAborted;
        if (verify_refusal || now2_ms - last_heartbeat_ms >= cfg_.heartbeat_interval_ms) {
            last_heartbeat_ms = now2_ms;
            BoardStatusSnapshot st{};
            const bool fresh = !board_.IsLeaseLost() && board_.PollFreshStatus(st) && st.reachable && !st.stale;
            if (!fresh || st.fault_code != 0 || st.reconcile_required ||
                (has_transport_epoch_ && st.transport_epoch != last_transport_epoch_) ||
                st.ticket_session != expected_ticket_session_) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                if (fresh && has_transport_epoch_ && st.transport_epoch != last_transport_epoch_) {
                    bundle.reason = "Daemon/UART transport epoch changed (restart) while armed";
                } else if (fresh && st.ticket_session != expected_ticket_session_) {
                    bundle.reason = "Board ticket_session changed while armed";
                } else if (fresh && st.fault_code == kFaultCamTimeout && bundle.report &&
                           bundle.report->cam_outcome == CamHandshakeOutcome::kTimeout &&
                           st.ticket_session == bundle.report->mcu_session) {
                    // Firmware latches this fault before posting CAM_TIMEOUT.
                    // Keep that diagnosis without bypassing disarm or reconciliation.
                    bundle.outcome = JoinOutcome::kCameraTimeoutReported;
                    bundle.reason = kMissingCameraTimeout;
                } else {
                    bundle.reason = "Board unreachable, stale, faulted, or requires reconcile during armed wait";
                }
                bundle.requires_full_stream_reset = true;
                clear_bundle_frames();
                LatchAmbiguity(true);
                return bundle;
            }
            // If MCU is no longer armed and no report/frames arrived, start join deadline
            // (catching a missed IRQ_OUT where both cameras also missed the trigger!).
            if (!st.mcu_armed && !bundle.report.has_value()) {
                std::optional<BoardShotReport> late_rep;
                std::string ferr;
                if (board_.FetchRetainedReport(late_rep, ferr) && late_rep.has_value()) {
                    if (accept_polled_report(std::move(*late_rep), bundle)) {
                        return bundle;
                    }
                }
                if (!first_arrival_ms.has_value()) {
                    first_arrival_ms = now2_ms;
                }
            }
        }

        // 6. Check bounded join deadline (once ANY arrival or MCU disarm happened)
        const auto post_hb_deadline_ms = current_deadline_ms();
        if (post_hb_deadline_ms.has_value() && now2_ms >= *post_hb_deadline_ms) {
            // Distinguish missed-IRQ + 0 frames vs partial arrival
            if (bundle.cam0_frames.empty() && bundle.cam1_frames.empty() && !bundle.report.has_value()) {
                bundle.outcome = JoinOutcome::kBoardDisarmedWithoutFrames;
                bundle.reason = "Reconciliation heartbeat observed MCU disarmed with zero frames and no report";
            } else if (bundle.report.has_value() && bundle.report->cam_outcome != CamHandshakeOutcome::kDone) {
                const auto& r = *bundle.report;
                bool has_any_frame = !bundle.cam0_frames.empty() || !bundle.cam1_frames.empty();
                if (!has_any_frame && r.cam_outcome == CamHandshakeOutcome::kAborted) {
                    // Non-blocking final probe so a frame arriving right at deadline still escalates fail-safe.
                    RawFrame stray0{}, stray1{};
                    const bool stray0_ok = backend_.PollAndDequeue(CameraRole::kCam0, 0, stray0);
                    const bool stray1_ok = backend_.PollAndDequeue(CameraRole::kCam1, 0, stray1);
                    if (stray0_ok || stray1_ok) {
                        has_any_frame = true;
                    }
                }
                if (r.cam_outcome == CamHandshakeOutcome::kTimeout) {
                    bundle.outcome = JoinOutcome::kCameraTimeoutReported;
                    bundle.reason = kMissingCameraTimeout;
                    bundle.requires_full_stream_reset = true;
                } else if (r.cam_outcome == CamHandshakeOutcome::kAborted) {
                    bundle.outcome = JoinOutcome::kShotRefusedOrAborted;
                    const std::string end_label =
                        r.mcu_end_name.empty() ? "REFUSED/ABORTED" : r.mcu_end_name;
                    // LINK_SHOT_F_LIVE is emission evidence, not the requested
                    // mode. Unfired LIVE arms legitimately return live=false.
                    const bool identity_mismatch =
                        (expected_ticket_session_.has_value() && r.mcu_session != *expected_ticket_session_) ||
                        (r.echoed_host_generation && *r.echoed_host_generation != active_generation_) ||
                        (r.shot_ext && r.shot_ext->boot_session_id != r.mcu_session) ||
                        (pre_arm_report_ && pre_arm_report_->board_uid && r.board_uid &&
                         r.board_uid != pre_arm_report_->board_uid) ||
                        (expected_strobe_mode_ == StrobeMode::kDry && r.strobe_mode == StrobeMode::kLive);
                    if (!has_any_frame && !identity_mismatch) {
                        bundle.reason = "MCU reported " + end_label + " without camera frames";
                        bundle.requires_full_stream_reset = false;
                    } else {
                        bundle.reason = "MCU reported " + end_label +
                                        (has_any_frame ? " with partial camera frame(s)"
                                                       : " without camera frames (identity mismatch)");
                        bundle.requires_full_stream_reset = true;
                    }
                } else {
                    bundle.outcome = JoinOutcome::kShotRefusedOrAborted;
                    const std::string end_label =
                        r.mcu_end_name.empty()
                            ? (r.cam_outcome == CamHandshakeOutcome::kEngineError ? "ENGINE" : "UNKNOWN")
                            : r.mcu_end_name;
                    bundle.reason = "MCU reported " + end_label +
                                    (has_any_frame ? " with partial camera frame(s)" : " without camera frames");
                    bundle.requires_full_stream_reset = true;
                }
            } else {
                bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
                bundle.reason = "Bounded join deadline expired with incomplete {CAM0, CAM1, Report} tuple";
            }
            // Never leak partial stale images out of a failed join!
            clear_bundle_frames();
            LatchAmbiguity(bundle.requires_full_stream_reset);
            return bundle;
        }

        // 7. Overall idle slice expiry (allows caller loop to service shutdown / lease health /
        //    HTTP retries WITHOUT disarming a healthy armed golfer address > 15 s!).
        if (!first_arrival_ms.has_value() && now2_ms - start_ms >= cfg_.max_idle_wait_ms) {
            bundle.outcome = JoinOutcome::kIdleWaitSliceExpired;
            bundle.reason = "Armed wait slice expired with no shot activity (still armed)";
            return bundle;
        }
    }
}

JoinedShotBundle ShotJoiner::FireAndJoinProbe(uint32_t width_us, uint32_t& wait_ms_out) {
    wait_ms_out = 0u;
    JoinedShotBundle bundle{};
    bundle.strobe_mode = StrobeMode::kLive;
    bundle.publish_eligible = false;

    if (recovery_required_ || armed_) {
        bundle.outcome = JoinOutcome::kRecoveryRequiredBlocked;
        bundle.reason = "ShotJoiner busy or recovery required before probe";
        return bundle;
    }
    if (board_.IsLeaseLost()) {
        bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
        bundle.reason = "SHOT_SESSION lease lost before probe";
        LatchAmbiguity(true);
        return bundle;
    }

    std::string err;
    if (!backend_.DrainToIdle(50, seq0_base_, seq1_base_, err)) {
        bundle.outcome = JoinOutcome::kFrameIntegrityError;
        bundle.reason = "Pre-probe DrainToIdle failed: " + err;
        LatchAmbiguity(false);
        return bundle;
    }

    BoardStatusSnapshot st{};
    if (!board_.PollFreshStatus(st) || !st.reachable || st.stale ||
        st.reconcile_required || st.fault_code != 0) {
        bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
        bundle.reason = "Pre-probe board status verification failed: " + st.error;
        return bundle;
    }
    if (has_transport_epoch_ && st.transport_epoch != last_transport_epoch_) {
        last_known_report_session_.reset();
        seen_reports_.clear();
    }
    has_transport_epoch_ = true;
    last_transport_epoch_ = st.transport_epoch;
    expected_ticket_session_ = st.ticket_session;

    std::optional<BoardShotReport> pre_rep;
    if (!board_.FetchRetainedReport(pre_rep, err)) {
        bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
        bundle.reason = "Pre-probe retained report baseline query failed: " + err;
        return bundle;
    }
    pre_arm_report_ = pre_rep;
    if (pre_rep.has_value()) {
        seen_reports_.insert({pre_rep->mcu_session, pre_rep->shot_seq});
    }

    uint32_t gen = 0;
    int64_t probe_ack_ns = 0;
    if (should_stop_ && should_stop_()) {
        bundle.outcome = JoinOutcome::kShotRefusedOrAborted;
        bundle.reason = "Shutdown requested before probe";
        return bundle;
    }
    if (!board_.FireShotProbe(width_us, gen, probe_ack_ns, wait_ms_out, err)) {
        if (wait_ms_out > 0u) {
            bundle.outcome = JoinOutcome::kShotRefusedOrAborted;
            bundle.reason = "probe_rate_limited";
            return bundle;
        }
        bundle.outcome = JoinOutcome::kShotRefusedOrAborted;
        bundle.reason = "FireShotProbe failed: " + err;
        // Unlike a rate-limit refusal, a failed RPC may still have fired.
        LatchAmbiguity(true);
        return bundle;
    }

    active_generation_ = gen;
    arm_ack_monotonic_ns_ = probe_ack_ns;
    bundle.generation = gen;

    const int64_t start_ms = clock_ms_();
    const int64_t deadline_ms = start_ms + std::max<int64_t>(200, cfg_.join_deadline_ms);

    while (true) {
        if (!bundle.cam0_frame.has_value()) {
            RawFrame f0{};
            if (backend_.PollAndDequeue(CameraRole::kCam0, cfg_.poll_step_ms, f0)) {
                std::string verr;
                if (!ValidateFrameForActiveGeneration(f0, seq0_base_, verr)) {
                    bundle.outcome = f0.valid ? JoinOutcome::kStaleOrOutOfEpochFrame : JoinOutcome::kFrameIntegrityError;
                    bundle.reason = "Probe CAM0 rejected: " + verr;
                    bundle.requires_full_stream_reset = true;
                    LatchAmbiguity(true);
                    return bundle;
                }
                bundle.cam0_frame = std::move(f0);
            }
        }
        if (!bundle.cam1_frame.has_value()) {
            RawFrame f1{};
            if (backend_.PollAndDequeue(CameraRole::kCam1, cfg_.poll_step_ms, f1)) {
                std::string verr;
                if (!ValidateFrameForActiveGeneration(f1, seq1_base_, verr)) {
                    bundle.outcome = f1.valid ? JoinOutcome::kStaleOrOutOfEpochFrame : JoinOutcome::kFrameIntegrityError;
                    bundle.reason = "Probe CAM1 rejected: " + verr;
                    bundle.requires_full_stream_reset = true;
                    LatchAmbiguity(true);
                    return bundle;
                }
                bundle.cam1_frame = std::move(f1);
            }
        }
        if (!bundle.report.has_value()) {
            std::optional<BoardShotReport> rep;
            std::string ferr;
            if (board_.FetchRetainedReport(rep, ferr) && rep.has_value() && !MatchesPreArmBaseline(*rep)) {
                const auto rep_key = std::make_pair(rep->mcu_session, rep->shot_seq);
                if (rep->shot_seq == 0 || rep->mcu_session == 0 || seen_reports_.count(rep_key) != 0) {
                    bundle.outcome = JoinOutcome::kDuplicateReport;
                    bundle.reason = "Invalid or duplicate probe report";
                    bundle.requires_full_stream_reset = true;
                    LatchAmbiguity(true);
                    return bundle;
                }
                seen_reports_.insert(rep_key);
                rep->host_generation = gen;
                bundle.event_key = rep->BuildEventKey();
                bundle.trigger_kind = rep->trigger_kind;
                bundle.strobe_mode = rep->strobe_mode;
                bundle.report = std::move(*rep);
            } else if (board_.IsLeaseLost()) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "SHOT_SESSION lease lost during probe report poll";
                bundle.requires_full_stream_reset = true;
                LatchAmbiguity(true);
                return bundle;
            }
        }

        if (bundle.cam0_frame.has_value() && bundle.cam1_frame.has_value() && bundle.report.has_value()) {
            const auto& r = *bundle.report;
            if (!r.is_probe || r.strobe_mode != StrobeMode::kLive ||
                !r.HasConsistentFrameLayout() || r.frame_count != 1u || r.strobe_frames != 1u ||
                r.scheduled_pulses.size() != 1u || r.scheduled_pulses.front().width_us != width_us ||
                r.cam_outcome != CamHandshakeOutcome::kDone ||
                r.completion_state != BurstCompletionState::kComplete || r.overcurrent_or_clamp_fault) {
                bundle.outcome = JoinOutcome::kShotRefusedOrAborted;
                bundle.reason = "Probe report was not a clean completed is_probe frame";
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }
            BoardStatusSnapshot commit_st{};
            if (board_.IsLeaseLost() || !board_.PollFreshStatus(commit_st) ||
                !commit_st.reachable || commit_st.stale || commit_st.reconcile_required ||
                commit_st.fault_code != 0 || commit_st.transport_epoch != last_transport_epoch_ ||
                commit_st.ticket_session != r.mcu_session ||
                (expected_ticket_session_.value_or(0) != 0u && r.mcu_session != *expected_ticket_session_)) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "Probe commit failed board status, epoch or ticket session check";
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }
            const int64_t skew_ns = std::llabs(
                bundle.cam0_frame->timestamp_monotonic_ns -
                bundle.cam1_frame->timestamp_monotonic_ns);
            if (skew_ns > cfg_.max_pair_skew_ns) {
                bundle.outcome = JoinOutcome::kStaleOrOutOfEpochFrame;
                bundle.reason = "Probe CAM0/CAM1 skew exceeded sanity window";
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }
            RawFrame extra{};
            if (backend_.PollAndDequeue(CameraRole::kCam0, 0, extra) ||
                backend_.PollAndDequeue(CameraRole::kCam1, 0, extra) || clock_ms_() >= deadline_ms) {
                bundle.outcome = JoinOutcome::kFrameIntegrityError;
                bundle.reason = "Extra or late frame during probe join";
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }
            seq0_base_ = bundle.cam0_frame->sequence;
            seq1_base_ = bundle.cam1_frame->sequence;
            bundle.cam0_frames = {*bundle.cam0_frame};
            bundle.cam1_frames = {*bundle.cam1_frame};
            last_known_report_session_ = r.mcu_session;
            pre_arm_report_ = r;
            bundle.outcome = JoinOutcome::kJoinedClean;
            bundle.publish_eligible = false;  // Probes NEVER publish!
            return bundle;
        }

        if (clock_ms_() >= deadline_ms) {
            bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
            bundle.reason = "Probe join deadline expired before {CAM0, CAM1, Report} arrived";
            bundle.cam0_frame.reset();
            bundle.cam1_frame.reset();
            LatchAmbiguity(false);
            return bundle;
        }
    }
}

}  // namespace golf_sim::v4
