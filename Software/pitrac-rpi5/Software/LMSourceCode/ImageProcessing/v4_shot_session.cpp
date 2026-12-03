/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_shot_session.hpp"

#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace golf_sim::v4 {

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
    if (det.confidence < cfg.min_confidence) {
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
      joiner_(backend_, board_, cfg_.joiner_cfg, std::move(clock_ms), hooks_.should_stop) {}

void BoardV4SessionController::Log(const std::string& level, const std::string& msg) const {
    if (hooks_.log) {
        hooks_.log(level, msg);
    }
}

bool BoardV4SessionController::Start(std::string& err_out) {
    err_out.clear();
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
    if (state_ == SessionState::kDegraded) {
        BoardStatusSnapshot hb{};
        if (board_.PollFreshStatus(hb)) {
            last_status_ = hb;
        }
        rep.state = state_;
        rep.detail = "DEGRADED: manual intervention or restart required after repeated recovery failures";
        return rep;
    }
    if (effective_mode_ == SessionMode::kStandby || state_ == SessionState::kStandby) {
        return StepStandby();
    }
    if (state_ == SessionState::kWaitingForReadyBall) {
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
            rep.detail = "preview_entry_failed: " + err;
            return rep;
        }
    }

    bool found_ready = false;
    for (CameraRole role : {CameraRole::kCam0, CameraRole::kCam1}) {
        RawFrame frame{};
        if (!backend_.PollAndDequeue(role, cfg_.ready_gate.preview_poll_timeout_ms, frame) || !frame.valid) {
            continue;
        }
        if (!hooks_.detect_balls) continue;
        const auto dets = hooks_.detect_balls(role, frame);
        for (const auto& d : dets) {
            if (IsBallInReadyZone(d, cfg_.ready_gate)) {
                found_ready = true;
                break;
            }
        }
        if (found_ready) break;
    }

    rep.ready_ball_seen = found_ready;
    if (found_ready) {
        ++ready_streak_;
        if (ready_streak_ >= std::max(1, cfg_.ready_gate.consecutive_hits_required)) {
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
        rep.detail = "Waiting for tee ball in ready zone";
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
            if (consecutive_recovery_failures_ >= std::max(1, cfg_.max_consecutive_recovery_failures)) {
                state_ = SessionState::kDegraded;
                rep.state = state_;
            }
            rep.detail = "recovery_failed: " + rec_err;
            return rep;
        }
        consecutive_recovery_failures_ = 0;
        rep.recovered_this_step = true;
    }

    const bool live_mode = (effective_mode_ == SessionMode::kLive);

    // 2. Live mode requires fresh board attestation on the current transport epoch (fail-closed).
    if (live_mode) {
        bool attested = false;
        std::string att_detail;
        if (!board_.VerifyLiveReadiness(attested, att_detail) || !attested) {
            Log("warning", "Board v4 LIVE arm blocked (verify_live_readiness): " + att_detail);
            rep.detail = "live_not_attested: " + att_detail;
            return rep;
        }
    }

    // 3. Ensure both Mira220 cameras are in hardware slave-triggered mode before arming MCU.
    if (backend_.GetMode() != CameraOperatingMode::kSlaveTriggeredRaw8) {
        std::string cam_err;
        if (!backend_.EnterSlaveTriggeredMode(cam_err)) {
            Log("error", "Board v4 EnterSlaveTriggeredMode failed: " + cam_err);
            rep.detail = "slave_mode_failed: " + cam_err;
            return rep;
        }
    }

    // 4. Arm next generation cleanly via ShotJoiner (verifies cameras idle + fresh MCU status).
    uint32_t gen = 0;
    std::string arm_err;
    if (!joiner_.ArmNextGeneration(live_mode, gen, arm_err)) {
        Log("warning", "Board v4 ArmNextGeneration refused: " + arm_err);
        rep.detail = "arm_refused: " + arm_err;
        return rep;
    }
    rep.armed_this_step = true;
    Log("info", "Board v4 armed generation " + std::to_string(gen) + " (" +
        (live_mode ? "LIVE" : "DRY") + ")");

    // 5. Wait for 3-input join {CAM0, CAM1, BoardShotReport}.
    JoinedShotBundle bundle = joiner_.WaitAndJoinGeneration();
    rep.join_outcome = bundle.outcome;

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
            rep.shot_published = hooks_.publish_result(shot, json_payload);
            if (rep.shot_published) {
                ++shots_published_;
            }
        }

        Log("info", "Board v4 joined shot " + shot.event_key +
            " admissible=" + std::to_string(shot.admissible) +
            " publish_eligible=" + std::to_string(shot.publish_eligible) +
            " matched_3d=" + std::to_string(shot.matched_stereo_points) +
            " reason=" + shot.reason);
        rep.processed_shot = std::move(shot);
        rep.detail = "shot_joined_clean";

        // Auto-rearm cycle: reset ready streak if P6 ready gate is active.
        ready_streak_ = 0;
        if (cfg_.ready_gate.require_ready_ball) {
            state_ = SessionState::kWaitingForReadyBall;
        }
        rep.state = state_;
        return rep;
    }

    // Non-clean join: NEVER publish a hit! Recover immediately unless shutting down.
    Log("warning", "Board v4 non-clean join (gen=" + std::to_string(gen) +
        " outcome=" + std::to_string(static_cast<int>(bundle.outcome)) +
        " full_reset=" + std::to_string(bundle.requires_full_stream_reset) + "): " + bundle.reason);
    rep.detail = bundle.reason;

    if (hooks_.should_stop && hooks_.should_stop()) {
        return rep;
    }

    std::string rec_err;
    if (!joiner_.RecoverAfterAmbiguity(bundle.requires_full_stream_reset, rec_err)) {
        ++consecutive_recovery_failures_;
        Log("error", "Board v4 post-join recovery failed (" +
            std::to_string(consecutive_recovery_failures_) + "/" +
            std::to_string(cfg_.max_consecutive_recovery_failures) + "): " + rec_err);
        if (consecutive_recovery_failures_ >= std::max(1, cfg_.max_consecutive_recovery_failures)) {
            state_ = SessionState::kDegraded;
            rep.state = state_;
        }
    } else {
        consecutive_recovery_failures_ = 0;
        rep.recovered_this_step = true;
        ready_streak_ = 0;
        if (cfg_.ready_gate.require_ready_ball) {
            state_ = SessionState::kWaitingForReadyBall;
            rep.state = state_;
        }
    }
    return rep;
}

void BoardV4SessionController::Stop() {
    std::string err;
    if (effective_mode_ != SessionMode::kStandby || joiner_.IsRecoveryRequired()) {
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
    started_ = false;
}

}  // namespace golf_sim::v4
