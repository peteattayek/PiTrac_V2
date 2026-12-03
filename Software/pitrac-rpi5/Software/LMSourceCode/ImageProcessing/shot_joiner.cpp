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

    // Step 2: Drain/discard any retained MCU shot report from the ambiguous generation
    // so it can never be mistaken for generation B's report!
    std::optional<BoardShotReport> stale_report;
    std::string fetch_err;
    if (board_.FetchRetainedReport(stale_report, fetch_err) && stale_report.has_value()) {
        seen_reports_.insert({stale_report->mcu_session, stale_report->shot_seq});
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

bool ShotJoiner::ArmNextGeneration(bool strobe_live, uint32_t& generation_out, std::string& error_out) {
    if (recovery_required_) {
        error_out = "BLOCKED: RecoverAfterAmbiguity() (MCU disarm verify + camera resync) required before rearming";
        return false;
    }
    if (armed_) {
        error_out = "A shot generation is already armed";
        return false;
    }

    // Verify known-idle camera baseline BEFORE arming MCU.
    if (!backend_.DrainToIdle(50, seq0_base_, seq1_base_, error_out)) {
        return false;
    }

    // Snapshot any pre-existing retained MCU shot report BEFORE arming so a
    // non-destructive-read LINK_SHOT_REPORT register from an earlier shot can
    // never be mistaken for this newly armed generation.
    {
        std::optional<BoardShotReport> pre_rep;
        std::string pre_err;
        if (board_.FetchRetainedReport(pre_rep, pre_err) && pre_rep.has_value()) {
            seen_reports_.insert({pre_rep->mcu_session, pre_rep->shot_seq});
        }
    }

    BoardStatusSnapshot st{};
    if (board_.PollFreshStatus(st)) {
        if (st.reconcile_required || st.fault_code != 0) {
            error_out = "Board faulted or requires reconciliation before arming";
            return false;
        }
        has_transport_epoch_ = true;
        last_transport_epoch_ = st.transport_epoch;
    }

    uint32_t gen = 0;
    int64_t arm_ack_ns = 0;
    if (!board_.ArmOneShot(strobe_live, gen, arm_ack_ns, error_out)) {
        return false;
    }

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

    const int64_t start_ms = clock_ms_();
    int64_t last_heartbeat_ms = start_ms;
    std::optional<int64_t> join_deadline_ms;

    auto start_deadline_if_unset = [&](int64_t now_ms) {
        if (!join_deadline_ms.has_value()) {
            join_deadline_ms = now_ms + cfg_.join_deadline_ms;
        }
    };

    while (true) {
        if (!join_deadline_ms.has_value() && should_stop_ && should_stop_()) {
            bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
            bundle.reason = "Shutdown requested while armed";
            LatchAmbiguity(false);
            return bundle;
        }
        // 1. Poll CAM0
        RawFrame f0{};
        if (backend_.PollAndDequeue(CameraRole::kCam0, cfg_.poll_step_ms, f0)) {
            start_deadline_if_unset(clock_ms_());
            std::string err;
            if (!ValidateFrameForActiveGeneration(f0, seq0_base_, err)) {
                bundle.outcome = f0.valid ? JoinOutcome::kStaleOrOutOfEpochFrame : JoinOutcome::kFrameIntegrityError;
                bundle.reason = "CAM0 rejected: " + err;
                bundle.requires_full_stream_reset = true;
                LatchAmbiguity(true);
                return bundle;
            }
            if (bundle.cam0_frame.has_value()) {
                bundle.outcome = JoinOutcome::kExtraFrameAnomaly;
                bundle.reason = "Extra CAM0 frame received in single armed generation";
                bundle.requires_full_stream_reset = true;
                LatchAmbiguity(true);
                return bundle;
            }
            bundle.cam0_frame = std::move(f0);
        }

        // 2. Poll CAM1
        RawFrame f1{};
        if (backend_.PollAndDequeue(CameraRole::kCam1, cfg_.poll_step_ms, f1)) {
            start_deadline_if_unset(clock_ms_());
            std::string err;
            if (!ValidateFrameForActiveGeneration(f1, seq1_base_, err)) {
                bundle.outcome = f1.valid ? JoinOutcome::kStaleOrOutOfEpochFrame : JoinOutcome::kFrameIntegrityError;
                bundle.reason = "CAM1 rejected: " + err;
                bundle.requires_full_stream_reset = true;
                LatchAmbiguity(true);
                return bundle;
            }
            if (bundle.cam1_frame.has_value()) {
                bundle.outcome = JoinOutcome::kExtraFrameAnomaly;
                bundle.reason = "Extra CAM1 frame received in single armed generation";
                bundle.requires_full_stream_reset = true;
                LatchAmbiguity(true);
                return bundle;
            }
            bundle.cam1_frame = std::move(f1);
        }

        // 3. Poll retained board shot report (non-destructive register: already-seen
        //    (mcu_session, shot_seq) means no NEW shot has completed yet — keep waiting).
        if (!bundle.report.has_value()) {
            std::optional<BoardShotReport> rep;
            std::string fetch_err;
            if (board_.FetchRetainedReport(rep, fetch_err) && rep.has_value()) {
                const auto rep_key = std::make_pair(rep->mcu_session, rep->shot_seq);
                if (seen_reports_.count(rep_key) == 0) {
                    start_deadline_if_unset(clock_ms_());
                    seen_reports_.insert(rep_key);
                    rep->host_generation = active_generation_;
                    bundle.report = std::move(rep);
                }
            }
        }

        // 4. Check if all 3 inputs have arrived!
        if (bundle.cam0_frame.has_value() && bundle.cam1_frame.has_value() && bundle.report.has_value()) {
            const auto& r = *bundle.report;
            bundle.trigger_kind = r.trigger_kind;
            bundle.strobe_mode = r.strobe_mode;
            bundle.event_key = r.BuildEventKey();

            // Never publish if report recorded CAM_TIMEOUT, even if frames arrived!
            if (r.cam_outcome != CamHandshakeOutcome::kDone) {
                bundle.outcome = JoinOutcome::kCameraTimeoutReported;
                bundle.reason = "MCU report recorded non-DONE cam_outcome (CAM_TIMEOUT/ABORT/ENGINE)";
                bundle.requires_full_stream_reset = true;
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }
            if (r.completion_state != BurstCompletionState::kComplete || r.overcurrent_or_clamp_fault) {
                bundle.outcome = JoinOutcome::kBurstNotComplete;
                bundle.reason = "MCU burst did not complete cleanly or latched strobe fault";
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(false);
                return bundle;
            }

            const int64_t skew_ns = std::llabs(
                bundle.cam0_frame->timestamp_monotonic_ns - bundle.cam1_frame->timestamp_monotonic_ns);
            if (skew_ns > cfg_.max_pair_skew_ns) {
                bundle.outcome = JoinOutcome::kStaleOrOutOfEpochFrame;
                bundle.reason = "CAM0/CAM1 monotonic timestamp skew exceeds pairing sanity window";
                bundle.requires_full_stream_reset = true;
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }

            // Clean 3-input join! Update sequence baselines and disarm state (MCU is one-shot).
            seq0_base_ = bundle.cam0_frame->sequence;
            seq1_base_ = bundle.cam1_frame->sequence;
            armed_ = false;
            bundle.outcome = JoinOutcome::kJoinedClean;
            bundle.publish_eligible = r.IsLiveEligibleByReport();
            return bundle;
        }

        // 5. Low-rate reconciliation heartbeat (closes missed-IRQ + zero-frames gap!)
        const int64_t now2_ms = clock_ms_();
        if (now2_ms - last_heartbeat_ms >= cfg_.heartbeat_interval_ms) {
            last_heartbeat_ms = now2_ms;
            BoardStatusSnapshot st{};
            if (!board_.PollFreshStatus(st) || !st.reachable || st.fault_code != 0 || st.reconcile_required) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "Board unreachable, faulted, or requires reconcile during armed wait";
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }
            if (has_transport_epoch_ && st.transport_epoch != last_transport_epoch_) {
                bundle.outcome = JoinOutcome::kBoardFaultOrSessionReset;
                bundle.reason = "Daemon/UART transport epoch changed (restart) while armed";
                bundle.cam0_frame.reset();
                bundle.cam1_frame.reset();
                LatchAmbiguity(true);
                return bundle;
            }
            // If MCU is no longer armed and no report/frames arrived, start join deadline
            // (catching a missed IRQ_OUT where both cameras also missed the trigger!).
            if (!st.mcu_armed && !bundle.report.has_value()) {
                std::optional<BoardShotReport> late_rep;
                std::string ferr;
                if (board_.FetchRetainedReport(late_rep, ferr) && late_rep.has_value()) {
                    const auto rep_key = std::make_pair(late_rep->mcu_session, late_rep->shot_seq);
                    if (seen_reports_.count(rep_key) == 0) {
                        seen_reports_.insert(rep_key);
                        late_rep->host_generation = active_generation_;
                        bundle.report = std::move(late_rep);
                    }
                }
                start_deadline_if_unset(now2_ms);
            }
        }

        // 6. Check bounded join deadline (once ANY arrival or MCU disarm happened)
        if (join_deadline_ms.has_value() && now2_ms >= *join_deadline_ms) {
            // Distinguish missed-IRQ + 0 frames vs partial arrival
            if (!bundle.cam0_frame.has_value() && !bundle.cam1_frame.has_value() && !bundle.report.has_value()) {
                bundle.outcome = JoinOutcome::kBoardDisarmedWithoutFrames;
                bundle.reason = "Reconciliation heartbeat observed MCU disarmed with zero frames and no report";
            } else if (bundle.report.has_value() && bundle.report->cam_outcome != CamHandshakeOutcome::kDone) {
                bundle.outcome = JoinOutcome::kCameraTimeoutReported;
                bundle.reason = "MCU reported CAM_TIMEOUT with missing camera frame(s)";
                bundle.requires_full_stream_reset = true;
            } else {
                bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
                bundle.reason = "Bounded join deadline expired with incomplete {CAM0, CAM1, Report} tuple";
            }
            // Never leak partial stale images out of a failed join!
            bundle.cam0_frame.reset();
            bundle.cam1_frame.reset();
            LatchAmbiguity(bundle.requires_full_stream_reset);
            return bundle;
        }

        // 7. Overall idle slice expiry (allows caller loop to service shutdown / mode switch)
        if (!join_deadline_ms.has_value() && now2_ms - start_ms >= cfg_.max_idle_wait_ms) {
            bundle.outcome = JoinOutcome::kTimeoutMissingInputs;
            bundle.reason = "Armed wait slice timed out with no shot activity";
            LatchAmbiguity(false);
            return bundle;
        }
    }
}

}  // namespace golf_sim::v4
