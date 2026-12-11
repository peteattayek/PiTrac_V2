/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_shot_session.hpp"

#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace golf_sim::v4 {

namespace {

constexpr size_t kMaxPendingPublishes = 32;

int64_t DefaultSessionClockMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string FormatReportTelemetry(const BoardShotReport& r) {
    std::ostringstream oss;
    oss << std::fixed;
    oss << " t_cam_us=" << std::setprecision(1) << r.t_cam_combined_us
        << " pulses=" << r.scheduled_pulses.size();
    if (r.cmp_transit_us.has_value()) {
        oss << " cmp_us=" << *r.cmp_transit_us;
    }
    if (r.adc_transit_ns.has_value()) {
        oss << " adc_us=" << std::setprecision(1) << (static_cast<double>(*r.adc_transit_ns) / 1000.0);
    }
    if (r.adc_peak.has_value()) {
        oss << " peak=" << *r.adc_peak;
    }
    if (r.adc_baseline.has_value()) {
        oss << " base=" << *r.adc_baseline;
    }
    if (r.adc_sat_samples.has_value()) {
        oss << " sat=" << static_cast<unsigned>(*r.adc_sat_samples);
    }
    if (r.detect_quality.has_value()) {
        oss << " q=0x" << std::hex << std::setfill('0') << std::setw(4) << *r.detect_quality
            << std::dec << std::setfill(' ');
    }
    if (r.v_beam_mps.has_value()) {
        oss << " v_beam=" << std::setprecision(2) << *r.v_beam_mps << "m/s";
    } else {
        oss << " v_beam=invalid";
    }
    if (r.lut_bin.has_value()) {
        oss << " bin=" << static_cast<unsigned>(*r.lut_bin);
    } else {
        oss << " bin=none";
    }
    oss << " fb=" << (r.used_fallback ? 1 : 0)
        << " unc=" << (r.interval_uncertain ? 1 : 0);
    if (r.late_trigger) {
        oss << " late=1";
    }
    return oss.str();
}

}  // namespace

const char* SessionModeName(SessionMode mode) {
    switch (mode) {
        case SessionMode::kStandby: return "standby";
        case SessionMode::kDry: return "dry";
        case SessionMode::kLive: return "live";
    }
    return "standby";
}

const char* SessionStateName(SessionState state) {
    switch (state) {
        case SessionState::kInit: return "INIT";
        case SessionState::kStandby: return "STANDBY";
        case SessionState::kWaitingForReadyBall: return "WAITING_FOR_BALL";
        case SessionState::kArmed: return "ARMED";
        case SessionState::kDegraded: return "DEGRADED";
    }
    return "UNKNOWN";
}

SessionMode ParseSessionMode(const std::string& raw) {
    std::string lower;
    lower.reserve(raw.size());
    for (unsigned char c : raw) {
        if (!std::isspace(c)) {
            lower.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    if (lower == "dry" || lower == "detected_dry") return SessionMode::kDry;
    if (lower == "live" || lower == "detected_live" || lower == "wp5") return SessionMode::kLive;
    return SessionMode::kStandby;
}

bool IsBallInReadyZone(const BallDetection2D& det, const ReadyBallGateConfig& cfg) {
    if (!std::isfinite(det.cx_px) || !std::isfinite(det.cy_px) || !std::isfinite(det.radius_px)) {
        return false;
    }
    if (!std::isfinite(det.confidence) || det.confidence < cfg.min_confidence) {
        return false;
    }
    if (det.radius_px < cfg.min_radius_px || det.radius_px > cfg.max_radius_px) {
        return false;
    }
    // Keep ball wholly inside native Mira220 1600x1400 sensor FOV.
    if (det.cx_px - det.radius_px < 0.0 ||
        det.cx_px + det.radius_px > static_cast<double>(kMira220Width) ||
        det.cy_px - det.radius_px < 0.0 ||
        det.cy_px + det.radius_px > static_cast<double>(kMira220Height)) {
        return false;
    }
    // Optional P6 light-sheet boundary check: ball must sit behind the light sheet on the tee side.
    if (cfg.sheet_x_boundary_px > 0.0) {
        if (cfg.tee_side_is_left) {
            if (det.cx_px + det.radius_px > cfg.sheet_x_boundary_px) return false;
        } else {
            if (det.cx_px - det.radius_px < cfg.sheet_x_boundary_px) return false;
        }
    }
    return true;
}

BoardV4SessionController::BoardV4SessionController(
    ICameraCaptureBackend& backend,
    IBoardControlClient& board,
    StereoRigCalibration rig,
    BoardV4SessionConfig cfg,
    BoardV4SessionHooks hooks,
    ShotJoiner::ClockMsFn clock_ms)
    : backend_(backend),
      board_(board),
      rig_(std::move(rig)),
      cfg_(std::move(cfg)),
      hooks_(std::move(hooks)),
      clock_ms_(clock_ms ? std::move(clock_ms) : DefaultSessionClockMs),
      joiner_(backend_, board_, cfg_.joiner_cfg, clock_ms_, hooks_.should_stop) {}

void BoardV4SessionController::Log(const std::string& level, const std::string& msg) const {
    if (hooks_.log) {
        hooks_.log(level, msg);
    }
}

void BoardV4SessionController::ExpireReadyBallObservation() {
    ready_streak_ = 0;
    last_ready_frame_ms_.reset();
    ready_confirmed_ms_.reset();
    if (cfg_.ready_gate.require_ready_ball && effective_mode_ != SessionMode::kStandby) {
        state_ = SessionState::kWaitingForReadyBall;
    }
}

bool BoardV4SessionController::FlushPendingPublishes() {
    if (!hooks_.publish_result) return true;
    while (!pending_publishes_.empty()) {
        const auto& front = pending_publishes_.front();
        if (!hooks_.publish_result(front.shot, front.json_payload)) {
            return false;
        }
        ++shots_published_;
        pending_publishes_.pop_front();
    }
    return true;
}

bool BoardV4SessionController::Start(std::string& err_out) {
    err_out.clear();

    // Verify valid frames from BOTH CAM0 and CAM1 BEFORE asserting cameras_ready=true
    // to pitrac-boardd so boardd never opens arm gates for a dead/misconfigured camera.
    if (backend_.GetMode() != CameraOperatingMode::kFreeRunningPreview) {
        if (!backend_.EnterFreeRunningMode(
                CapturePixelFormat::kGrey8,
                cfg_.ready_gate.preview_exposure_us,
                cfg_.ready_gate.preview_analogue_gain,
                err_out)) {
            Log("error", "Board v4 camera readiness probe stream entry failed: " + err_out);
            return false;
        }
    }
    RawFrame probe0{}, probe1{};
    const int probe_timeout_ms = std::max(500, cfg_.ready_gate.preview_poll_timeout_ms);
    if (!backend_.PollAndDequeue(CameraRole::kCam0, probe_timeout_ms, probe0) || !probe0.valid) {
        err_out = "CAM0 failed camera readiness probe (no valid frame): " + probe0.error;
        Log("error", "Board v4 " + err_out);
        return false;
    }
    if (!backend_.PollAndDequeue(CameraRole::kCam1, probe_timeout_ms, probe1) || !probe1.valid) {
        err_out = "CAM1 failed camera readiness probe (no valid frame): " + probe1.error;
        Log("error", "Board v4 " + err_out);
        return false;
    }

    if (!board_.SetCamerasReady(true, err_out)) {
        Log("error", "Board v4 failed to set cameras_ready=true on pitrac-boardd: " + err_out);
        return false;
    }
    cameras_ready_sent_ = true;

    BoardStatusSnapshot st{};
    if (!board_.PollFreshStatus(st) || !st.reachable) {
        err_out = st.error.empty() ? "Board v4 unreachable after cameras_ready" : st.error;
        Log("error", "Board v4 status refresh failed after cameras_ready: " + err_out);
        std::string ignore_err;
        (void)board_.SetCamerasReady(false, ignore_err);
        cameras_ready_sent_ = false;
        return false;
    }
    last_status_ = st;
    started_ = true;

    effective_mode_ = cfg_.mode;
    if (effective_mode_ == SessionMode::kDry && !st.detected_dry_pass_arm) {
        Log("warning", "Board v4 firmware (" + (st.fw_version_str.empty() ? std::string("unknown") : st.fw_version_str) +
            ") lacks Protocol 5 dry-pass arming; falling back to STANDBY.");
        effective_mode_ = SessionMode::kStandby;
    } else if (effective_mode_ == SessionMode::kLive && !st.live_strobe_attestation) {
        Log("warning", "Board v4 firmware (" + (st.fw_version_str.empty() ? std::string("unknown") : st.fw_version_str) +
            ") lacks WP5 live-strobe attestation (requires 1.63+); falling back to STANDBY.");
        effective_mode_ = SessionMode::kStandby;
    }

    if (effective_mode_ == SessionMode::kStandby) {
        state_ = SessionState::kStandby;
        Log("info", "Board v4 session READY in STANDBY (fw=" +
            (st.fw_version_str.empty() ? std::string("unknown") : st.fw_version_str) +
            " can_arm_dry=" + std::to_string(st.can_arm_dry) +
            " can_arm_live=" + std::to_string(st.can_arm_live) +
            " detected_dry_pass_arm=" + std::to_string(st.detected_dry_pass_arm) +
            " live_strobe_attestation=" + std::to_string(st.live_strobe_attestation) + ")");
    } else if (cfg_.ready_gate.require_ready_ball) {
        state_ = SessionState::kWaitingForReadyBall;
        Log("info", std::string("Board v4 session started in ") + SessionModeName(effective_mode_) +
            " mode with P6 Ready-for-Hit ball gate enabled (fw=" + st.fw_version_str + ")");
    } else {
        state_ = SessionState::kArmed;
        Log("info", std::string("Board v4 session started in ") + SessionModeName(effective_mode_) +
            " mode (direct arming, fw=" + st.fw_version_str + ")");
    }
    return true;
}

SessionStepReport BoardV4SessionController::StepOnce() {
    SessionStepReport rep{};
    rep.state = state_;
    if (!started_) {
        rep.detail = "Session controller not started";
        return rep;
    }

    if (board_.IsLeaseLost()) {
        state_ = SessionState::kDegraded;
        rep.state = state_;
        rep.lease_lost = true;
        rep.detail = "SHOT_SESSION lease lost on pitrac-boardd disconnect";
        return rep;
    }

    if (!joiner_.IsRecoveryRequired()) (void)FlushPendingPublishes();

    if (state_ == SessionState::kDegraded) {
        BoardStatusSnapshot hb{};
        if (board_.PollFreshStatus(hb)) {
            last_status_ = hb;
        }
        rep.state = state_;
        rep.lease_lost = board_.IsLeaseLost();
        rep.detail = "DEGRADED: manual intervention or restart required after repeated recovery failures";
        return rep;
    }
    if (effective_mode_ == SessionMode::kStandby || state_ == SessionState::kStandby) {
        return StepStandby();
    }
    // A failed post-arm RPC may leave the MCU armed. Recover before switching
    // back to free-running preview, even when the ready observation expired.
    if (joiner_.IsRecoveryRequired()) return StepArmedCycle();
    if (state_ == SessionState::kWaitingForReadyBall) {
        const int64_t now_ms = clock_ms_();
        if (!last_preview_heartbeat_ms_ || now_ms - *last_preview_heartbeat_ms_ >= cfg_.joiner_cfg.heartbeat_interval_ms) {
            last_preview_heartbeat_ms_ = now_ms;
            BoardStatusSnapshot hb{};
            if (!board_.PollFreshStatus(hb) || !hb.reachable || hb.stale || hb.reconcile_required ||
                hb.fault_code != 0 || board_.IsLeaseLost()) {
                ExpireReadyBallObservation();
                rep.lease_lost = board_.IsLeaseLost();
                if (rep.lease_lost) state_ = SessionState::kDegraded;
                rep.state = state_;
                rep.detail = "Preview heartbeat failed";
                return rep;
            }
            last_status_ = hb;
        }
        return StepWaitingForReadyBall();
    }
    return StepArmedCycle();
}

SessionStepReport BoardV4SessionController::StepStandby() {
    SessionStepReport rep{};
    rep.state = SessionState::kStandby;
    BoardStatusSnapshot hb{};
    if (!board_.PollFreshStatus(hb) || !hb.reachable || hb.reconcile_required) {
        Log("warning", "Board v4 heartbeat degraded (reachable=" + std::to_string(hb.reachable) +
            " fault=" + std::to_string(hb.fault_code) +
            " reconcile_required=" + std::to_string(hb.reconcile_required) + ")");
        rep.detail = "standby heartbeat degraded";
    } else {
        last_status_ = hb;
        rep.detail = "standby healthy";
    }
    rep.lease_lost = board_.IsLeaseLost();
    if (rep.lease_lost) {
        state_ = SessionState::kDegraded;
        rep.state = state_;
    }
    return rep;
}

SessionStepReport BoardV4SessionController::StepWaitingForReadyBall() {
    SessionStepReport rep{};
    rep.state = SessionState::kWaitingForReadyBall;

    if (backend_.GetMode() != CameraOperatingMode::kFreeRunningPreview) {
        std::string err;
        if (!backend_.EnterFreeRunningMode(
                CapturePixelFormat::kGrey8,
                cfg_.ready_gate.preview_exposure_us,
                cfg_.ready_gate.preview_analogue_gain,
                err)) {
            Log("warning", "Board v4 Ready-for-Hit free-running preview entry failed: " + err);
            ready_streak_ = 0;
            last_ready_frame_ms_.reset();
            ready_confirmed_ms_.reset();
            rep.detail = "preview_entry_failed: " + err;
            return rep;
        }
    }

    constexpr int64_t kMaxFutureCaptureSkewMs = 50;
    const int64_t ttl_ms = std::max<int64_t>(1, cfg_.ready_gate.ready_observation_ttl_ms);

    bool found_ready = false;
    bool saw_invalid_or_stale_frame = false;
    int64_t ready_frame_ms = 0;
    for (CameraRole role : {CameraRole::kCam0, CameraRole::kCam1}) {
        RawFrame frame{};
        if (!backend_.PollAndDequeue(role, cfg_.ready_gate.preview_poll_timeout_ms, frame) || !frame.valid) {
            continue;
        }
        // Require a valid monotonic capture timestamp in the shared clock domain and
        // reject already-expired queued V4L2 buffers before counting ready-ball evidence.
        if (frame.timestamp_monotonic_ns <= 0) {
            saw_invalid_or_stale_frame = true;
            continue;
        }
        const int64_t frame_ms = frame.timestamp_monotonic_ns / 1000000LL;
        const int64_t now_ms = clock_ms_();
        if (frame_ms > now_ms + kMaxFutureCaptureSkewMs || (now_ms - frame_ms) >= ttl_ms) {
            saw_invalid_or_stale_frame = true;
            continue;
        }
        if (!hooks_.detect_balls) continue;
        const auto dets = hooks_.detect_balls(role, frame);
        for (const auto& d : dets) {
            if (IsBallInReadyZone(d, cfg_.ready_gate)) {
                found_ready = true;
                ready_frame_ms = frame_ms;
                break;
            }
        }
        if (found_ready) break;
    }

    if (found_ready) {
        // Re-check capture freshness after detection latency in case inference exceeded TTL.
        const int64_t post_detect_now_ms = clock_ms_();
        if (ready_frame_ms > post_detect_now_ms + kMaxFutureCaptureSkewMs ||
            (post_detect_now_ms - ready_frame_ms) >= ttl_ms) {
            ready_streak_ = 0;
            last_ready_frame_ms_.reset();
            ready_confirmed_ms_.reset();
            rep.ready_ball_seen = false;
            rep.detail = "Ready-ball preview frame expired during detection";
            return rep;
        }
        // Reset an expired or non-monotonic prior streak before counting this fresh frame.
        if (ready_streak_ > 0 && last_ready_frame_ms_.has_value() &&
            (ready_frame_ms < *last_ready_frame_ms_ || (ready_frame_ms - *last_ready_frame_ms_) >= ttl_ms)) {
            ready_streak_ = 0;
        }
        rep.ready_ball_seen = true;
        ++ready_streak_;
        last_ready_frame_ms_ = ready_frame_ms;
        if (ready_streak_ >= std::max(1, cfg_.ready_gate.consecutive_hits_required)) {
            // Anchor readiness TTL to the contributing frame's capture timestamp, NOT detection completion time.
            ready_confirmed_ms_ = ready_frame_ms;
            state_ = SessionState::kArmed;
            rep.state = state_;
            rep.detail = "Ready ball confirmed (" + std::to_string(ready_streak_) + " frames); transitioning to ARMED";
            Log("info", "Board v4 P6 Ready-for-Hit confirmed -> switching cameras to slave mode to arm");
        } else {
            rep.detail = "Ready ball candidate (" + std::to_string(ready_streak_) + "/" +
                         std::to_string(std::max(1, cfg_.ready_gate.consecutive_hits_required)) + ")";
        }
    } else {
        ready_streak_ = 0;
        last_ready_frame_ms_.reset();
        ready_confirmed_ms_.reset();
        rep.ready_ball_seen = false;
        rep.detail = saw_invalid_or_stale_frame
            ? "Discarded stale/invalid preview frame; waiting for fresh tee ball"
            : "Waiting for tee ball in ready zone";
    }
    return rep;
}

SessionStepReport BoardV4SessionController::StepArmedCycle() {
    SessionStepReport rep{};
    rep.state = SessionState::kArmed;

    // 1. Complete any pending ambiguity recovery before arming next generation.
    if (joiner_.IsRecoveryRequired()) {
        std::string rec_err;
        if (!joiner_.RecoverAfterAmbiguity(joiner_.IsFullStreamResetRequired(), rec_err)) {
            ++consecutive_recovery_failures_;
            Log("error", "Board v4 ambiguity recovery failed (" +
                std::to_string(consecutive_recovery_failures_) + "/" +
                std::to_string(cfg_.max_consecutive_recovery_failures) + "): " + rec_err);
            if (consecutive_recovery_failures_ >= std::max(1, cfg_.max_consecutive_recovery_failures) ||
                board_.IsLeaseLost()) {
                state_ = SessionState::kDegraded;
                rep.state = state_;
                rep.lease_lost = board_.IsLeaseLost();
            }
            rep.detail = "recovery_failed: " + rec_err;
            return rep;
        }
        consecutive_recovery_failures_ = 0;
        rep.recovered_this_step = true;
        // Expire any pre-recovery ready-ball observation so we re-verify a ball is on the tee.
        if (cfg_.ready_gate.require_ready_ball) {
            ExpireReadyBallObservation();
            rep.state = state_;
            rep.detail = "recovered_reverify_ready_ball";
            return rep;
        }
    }

    const bool live_mode = (effective_mode_ == SessionMode::kLive);
    uint32_t gen = joiner_.ActiveGeneration();

    // Only check ready-ball expiry, attest live, switch to slave, and arm when NOT already
    // cleanly armed (an idle wait slice expiry keeps the MCU armed for >15 s golfer addresses!).
    if (!joiner_.IsArmed()) {
        // 1b. Expire stale ready-ball observation if arming was delayed past TTL.
        if (cfg_.ready_gate.require_ready_ball && ready_confirmed_ms_.has_value()) {
            const int64_t age_ms = clock_ms_() - *ready_confirmed_ms_;
            if (age_ms >= cfg_.ready_gate.ready_observation_ttl_ms) {
                Log("info", "Board v4 ready-ball observation expired before arm (" +
                    std::to_string(age_ms) + " ms >= " +
                    std::to_string(cfg_.ready_gate.ready_observation_ttl_ms) + " ms); re-verifying tee ball");
                ExpireReadyBallObservation();
                rep.state = state_;
                rep.detail = "ready_ball_expired";
                return rep;
            }
        }

        // 2. Live mode requires fresh board attestation on the current transport epoch (fail-closed).
        if (live_mode) {
            bool attested = false;
            std::string att_detail;
            if (!board_.VerifyLiveReadiness(attested, att_detail) || !attested) {
                const int64_t now_ms = clock_ms_();
                constexpr int64_t kLiveBlockedLogThrottleMs = 10000;
                if (!last_live_blocked_log_ms_.has_value() ||
                    att_detail != last_live_blocked_detail_ ||
                    (now_ms - *last_live_blocked_log_ms_) >= kLiveBlockedLogThrottleMs) {
                    Log("warning", "Board v4 LIVE arm blocked (verify_live_readiness): " + att_detail);
                    last_live_blocked_log_ms_ = now_ms;
                    last_live_blocked_detail_ = att_detail;
                }
                ExpireReadyBallObservation();
                rep.state = state_;
                rep.lease_lost = board_.IsLeaseLost();
                if (rep.lease_lost) {
                    state_ = SessionState::kDegraded;
                    rep.state = state_;
                }
                rep.detail = "live_not_attested: " + att_detail;
                return rep;
            }
            last_live_blocked_log_ms_.reset();
            last_live_blocked_detail_.clear();
        }

        // 3. Ensure both Mira220 cameras are in hardware slave-triggered mode before arming MCU.
        if (backend_.GetMode() != CameraOperatingMode::kSlaveTriggeredRaw8) {
            std::string cam_err;
            if (!backend_.EnterSlaveTriggeredMode(cam_err)) {
                Log("error", "Board v4 EnterSlaveTriggeredMode failed: " + cam_err);
                ExpireReadyBallObservation();
                rep.state = state_;
                rep.detail = "slave_mode_failed: " + cam_err;
                return rep;
            }
        }

        // 4. Arm next generation cleanly via ShotJoiner (verifies cameras idle + fresh MCU status + baseline).
        std::string arm_err;
        std::optional<int64_t> ready_until;
        if (cfg_.ready_gate.require_ready_ball) {
            if (!ready_confirmed_ms_) {
                ExpireReadyBallObservation();
                rep.state = state_;
                return rep;
            }
            ready_until = *ready_confirmed_ms_ + cfg_.ready_gate.ready_observation_ttl_ms;
        }
        if (!joiner_.ArmNextGeneration(live_mode, gen, arm_err, ready_until)) {
            Log("warning", "Board v4 ArmNextGeneration refused: " + arm_err);
            if (joiner_.IsRecoveryRequired() && !board_.IsLeaseLost()) {
                std::string recovery_err;
                rep.recovered_this_step = joiner_.RecoverAfterAmbiguity(true, recovery_err);
                if (!rep.recovered_this_step) Log("error", "Unverified arm; recovery pending: " + recovery_err);
            }
            ExpireReadyBallObservation();
            rep.state = state_;
            rep.lease_lost = board_.IsLeaseLost();
            if (rep.lease_lost) {
                state_ = SessionState::kDegraded;
                rep.state = state_;
            }
            rep.detail = "arm_refused: " + arm_err;
            return rep;
        }
        ready_confirmed_ms_.reset();
        rep.armed_this_step = true;
        Log("info", "Board v4 armed generation " + std::to_string(gen) + " (" +
            (live_mode ? "LIVE" : "DRY") + ")");
    }

    // 5. Wait for 3-input join {CAM0, CAM1, BoardShotReport}.
    JoinedShotBundle bundle = joiner_.WaitAndJoinGeneration();
    rep.join_outcome = bundle.outcome;

    // 5a. Healthy idle wait slice expired with zero shot activity: keep MCU & cameras armed!
    if (bundle.outcome == JoinOutcome::kIdleWaitSliceExpired) {
        rep.state = SessionState::kArmed;
        rep.detail = "idle_wait_still_armed";
        return rep;
    }

    if (bundle.outcome == JoinOutcome::kJoinedClean) {
        consecutive_recovery_failures_ = 0;
        std::vector<std::string> images;
        if (hooks_.save_images) {
            images = hooks_.save_images(bundle);
        }

        std::vector<BallDetection2D> det0;
        std::vector<BallDetection2D> det1;
        if (hooks_.detect_balls && bundle.cam0_frame.has_value()) {
            det0 = hooks_.detect_balls(CameraRole::kCam0, *bundle.cam0_frame);
        }
        if (hooks_.detect_balls && bundle.cam1_frame.has_value()) {
            det1 = hooks_.detect_balls(CameraRole::kCam1, *bundle.cam1_frame);
        }

        SameCameraSpinPredictFn spin_cb = hooks_.spin_predict;
        if (!spin_cb && hooks_.spin_predict_on_bundle) {
            spin_cb = [&](CameraRole role,
                          const BallDetection2D& d1,
                          const BallDetection2D& d2,
                          const Vec3d& v1_deg,
                          const Vec3d& v2_deg) {
                return hooks_.spin_predict_on_bundle(bundle, role, d1, d2, v1_deg, v2_deg);
            };
        }

        V2ProcessedShot shot = ProcessJoinedShotBundle(
            bundle, rig_, det0, det1, cfg_.pipeline_cfg, spin_cb, images);
        const std::string json_payload = SerializeShotResultJson(shot);

        ++shots_processed_;
        rep.shot_processed = true;
        if (hooks_.publish_result) {
            if (pending_publishes_.size() >= kMaxPendingPublishes) {
                Log("warning", "Board v4 pending publish queue full; dropping oldest undelivered event_key=" +
                    pending_publishes_.front().shot.event_key);
                pending_publishes_.pop_front();
            }
            pending_publishes_.push_back(PendingPublish{shot, json_payload});
            rep.shot_published = FlushPendingPublishes();
            if (!rep.shot_published) {
                Log("warning", "Board v4 transient HTTP publish failure for event_key=" + shot.event_key +
                    " (queued for retry with identical event_key, pending=" +
                    std::to_string(pending_publishes_.size()) + ")");
            }
        }

        // Run opt-in lossless dataset archival strictly AFTER simulator publish so
        // disk I/O never adds latency to the live shot-result path.
        if (hooks_.archive_shot) {
            hooks_.archive_shot(bundle, det0, det1, shot, json_payload);
        }

        std::string report_diag;
        if (bundle.report.has_value()) {
            report_diag = FormatReportTelemetry(*bundle.report);
        }
        Log("info", "Board v4 joined shot " + shot.event_key +
            " admissible=" + std::to_string(shot.admissible) +
            " publish_eligible=" + std::to_string(shot.publish_eligible) +
            " det0=" + std::to_string(det0.size()) +
            " det1=" + std::to_string(det1.size()) +
            " matched_3d=" + std::to_string(shot.matched_stereo_points) +
            " reason=" + shot.reason + report_diag);
        rep.processed_shot = std::move(shot);
        rep.detail = "shot_joined_clean";

        // Auto-rearm cycle: reset ready streak if P6 ready gate is active.
        ExpireReadyBallObservation();
        rep.state = state_;
        return rep;
    }

    // Non-clean join: NEVER publish a hit! Recover immediately unless shutting down or lease lost.
    Log("warning", "Board v4 non-clean join (gen=" + std::to_string(gen) +
        " outcome=" + std::to_string(static_cast<int>(bundle.outcome)) +
        " full_reset=" + std::to_string(bundle.requires_full_stream_reset) + "): " + bundle.reason);
    if (hooks_.archive_non_clean_join) {
        hooks_.archive_non_clean_join(bundle);
    }
    rep.detail = bundle.reason;

    if (board_.IsLeaseLost()) {
        state_ = SessionState::kDegraded;
        rep.state = state_;
        rep.lease_lost = true;
        return rep;
    }

    if (hooks_.should_stop && hooks_.should_stop()) {
        return rep;
    }

    std::string rec_err;
    if (!joiner_.RecoverAfterAmbiguity(bundle.requires_full_stream_reset, rec_err)) {
        ++consecutive_recovery_failures_;
        Log("error", "Board v4 post-join recovery failed (" +
            std::to_string(consecutive_recovery_failures_) + "/" +
            std::to_string(cfg_.max_consecutive_recovery_failures) + "): " + rec_err);
        if (consecutive_recovery_failures_ >= std::max(1, cfg_.max_consecutive_recovery_failures) ||
            board_.IsLeaseLost()) {
            state_ = SessionState::kDegraded;
            rep.state = state_;
            rep.lease_lost = board_.IsLeaseLost();
        }
    } else {
        consecutive_recovery_failures_ = 0;
        rep.recovered_this_step = true;
        ExpireReadyBallObservation();
        rep.state = state_;
    }
    return rep;
}

void BoardV4SessionController::Stop() {
    std::string err;
    if (!board_.IsLeaseLost()) {
        if (effective_mode_ != SessionMode::kStandby || joiner_.IsRecoveryRequired() || joiner_.IsArmed()) {
            if (!board_.DisarmAndVerifyIdle(err)) {
                Log("warning", "Board v4 stop disarm warning: " + err);
            }
        }
        if (cameras_ready_sent_) {
            std::string cr_err;
            if (!board_.SetCamerasReady(false, cr_err)) {
                Log("warning", "Board v4 set_cameras_ready(false) warning: " + cr_err);
            }
            cameras_ready_sent_ = false;
        }
    } else {
        cameras_ready_sent_ = false;
    }
    started_ = false;
    (void)FlushPendingPublishes();  // Only after disarming and clearing cameras_ready.
}

}  // namespace golf_sim::v4
