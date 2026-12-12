/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_shot_session.hpp -- Board v4 M4/M5 Shot-Session Controller (P6 + P10).
 *
 * Orchestrates the continuous fail-closed session loop on top of:
 *   - IBoardControlClient (pitrac-boardd Protocol 5: set_cameras_ready,
 *     verify_live_readiness, arm_shot, disarm_shot, get_shot_report)
 *   - ICameraCaptureBackend (dual Mira220 free-running Ready-for-Hit check
 *     and slave-triggered shot capture)
 *   - ShotJoiner (cross-generation isolation & ambiguity recovery)
 *   - V2ShotPipeline (multi-pulse stereo metrology + honest MetricValidity)
 *
 * Pure C++20 with injectable detection/saving/publishing callbacks so the
 * full state machine compiles and runs deterministically in host unit tests.
 */

#pragma once

#include "camera_backend.hpp"
#include "shot_joiner.hpp"
#include "v2_shot_pipeline.hpp"
#include "v4_board_client.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace golf_sim::v4 {

enum class SessionMode {
    kStandby = 0,
    kDry = 1,
    kLive = 2,
};

enum class SessionState {
    kInit = 0,
    kStandby = 1,
    kWaitingForReadyBall = 2,
    kArmed = 3,
    kDegraded = 4,
};

const char* SessionModeName(SessionMode mode);
const char* SessionStateName(SessionState state);
SessionMode ParseSessionMode(const std::string& raw);

struct ReadyBallGateConfig {
    bool require_ready_ball = true;
    float min_confidence = 0.55f;
    double min_radius_px = 20.0;
    double max_radius_px = 180.0;
    // Optional light-sheet X boundary in native 1600 px coordinates (0 = disabled).
    double sheet_x_boundary_px = 0.0;
    bool tee_side_is_left = true;
    int consecutive_hits_required = 2;
    int64_t ready_observation_ttl_ms = 5000;
    uint32_t preview_exposure_us = 25000;
    uint32_t preview_analogue_gain = 0;
    CapturePixelFormat preview_format = CapturePixelFormat::kGrey8;
    int preview_poll_timeout_ms = 200;
    // Drain older queued V4L2 FIFO frames during free-running preview so P6 & live feed stay real-time.
    bool preview_drain_to_latest = false;

    // Optional sensor-agnostic 3D physical hitting-zone gate (requires world-registered rig).
    // Estimates 3D ball position from calibrated intrinsics + R_ball = 21.335 mm and enforces
    // depth bounds and the true diagonal 3D light-sheet plane in both cameras.
    bool use_3d_physical_zone = false;
    double ball_radius_m = 0.021335;
    double cam0_height_above_mat_m = 0.0616;
    double min_depth_m = 0.27;
    double max_depth_m = 0.53;
    double min_behind_sheet_m = 0.042;
    double max_behind_sheet_m = 0.22;
    double min_height_above_mat_m = -0.025;
    double max_height_above_mat_m = 0.12;
};

struct ReadyBall3DInfo {
    bool valid_3d = false;
    bool in_zone = false;
    Vec3d point_world_m = {0.0, 0.0, 0.0};
    double depth_m = 0.0;           // Distance out from CAM0 along light-sheet plane
    double behind_sheet_m = 0.0;    // Distance behind light-sheet center on tee side (>0 = behind)
    double height_above_mat_m = 0.0;
    std::string reason;
};

// P6 Ready-for-Hit geometric check: ball in FOV with valid confidence, radius,
// sensor-border clearance, and (when configured) positioned behind the light sheet.
bool IsBallInReadyZone(const BallDetection2D& det, const ReadyBallGateConfig& cfg);

// Sensor-agnostic 3D physical Ready-for-Hit check using calibrated rig intrinsics/extrinsics
// and known physical ball radius (falls back to 2D IsBallInReadyZone if rig is uncalibrated).
bool IsBallInReadyZone3D(
    const BallDetection2D& det,
    CameraRole role,
    const StereoRigCalibration& rig,
    const ReadyBallGateConfig& cfg,
    ReadyBall3DInfo* info_out = nullptr);

// Project the 3D mat-plane hitting-zone polygon (4 corners at resting ball center height)
// and optional 2-point light-sheet centerline segment into the requested camera's pixel frame.
std::vector<Vec2d> ProjectReadyZoneMatPolygon(
    CameraRole role,
    const StereoRigCalibration& rig,
    const ReadyBallGateConfig& cfg,
    std::vector<Vec2d>* sheet_line_out = nullptr);

struct BoardV4SessionConfig {
    SessionMode mode = SessionMode::kStandby;
    ReadyBallGateConfig ready_gate{};
    ShotJoinerConfig joiner_cfg{};
    V2ShotPipelineConfig pipeline_cfg{};
    // Shot digital gain (1 = native RAW8; 2..8 = native RAW12 Y12P black-subtracted linear gain).
    // Board 5 empirical sweep (9 A x 9-15 us motion-frozen flashes): 4x maximizes SpinPredictor
    // match score (0.96-0.97) and bright-limb precision with zero clipping across 9-20 us.
    uint32_t shot_analogue_gain = 4;
    // Swap physical CSI port / I2C bus assignment between logical CAM0 (Lower/Level) and CAM1 (Upper/-22 deg).
    bool swap_cameras = false;
    int max_consecutive_recovery_failures = 3;
    // Minimum elapsed time after a LIVE strobe burst completes before re-arming the MCU.
    // Gives the Board v4 photodiode HPF_TRACK (tau ~ 0.65 s) ~3 time constants to decay off
    // the 4095 rail so SHOT_SETTLING does not trip SETTLE_ADC_INIT when P6 is disabled.
    // Default 0 preserves zero-wait unit tests; lm_main sets 2000 ms for live sessions.
    int64_t post_live_shot_rearm_cooldown_ms = 0;
};

struct BoardV4SessionHooks {
    using DetectBallsFn = std::function<std::vector<BallDetection2D>(CameraRole, const RawFrame&)>;
    using SaveImagesFn = std::function<std::vector<std::string>(const JoinedShotBundle&)>;
    using PublishResultFn = std::function<bool(const V2ProcessedShot&, const std::string& json_payload)>;
    using ArchiveShotFn = std::function<void(
        const JoinedShotBundle&,
        const std::vector<BallDetection2D>& det0,
        const std::vector<BallDetection2D>& det1,
        const V2ProcessedShot&,
        const std::string& json_payload)>;
    using ArchiveNonCleanJoinFn = std::function<void(const JoinedShotBundle&)>;
    using LogFn = std::function<void(const std::string& level, const std::string& message)>;
    using BundleSpinPredictFn = std::function<SpinPredictionOutput(
        const JoinedShotBundle&,
        CameraRole,
        const BallDetection2D&,
        const BallDetection2D&,
        const Vec3d& view_offset_1_deg,
        const Vec3d& view_offset_2_deg)>;
    using BundleSpinWidePredictFn = std::function<SpinPredictionOutput(
        const JoinedShotBundle&,
        CameraRole,
        const BallDetection2D&,
        const BallDetection2D&,
        const Vec3d& view_offset_1_deg,
        const Vec3d& view_offset_2_deg,
        const Mat3d* seed_R_mid)>;

    DetectBallsFn detect_balls;
    SaveImagesFn save_images;
    PublishResultFn publish_result;
    ArchiveShotFn archive_shot;
    ArchiveNonCleanJoinFn archive_non_clean_join;
    SameCameraSpinPredictFn spin_predict;
    BundleSpinPredictFn spin_predict_on_bundle;
    BundleSpinWidePredictFn spin_wide_fallback_on_bundle;
    ShotJoiner::ShouldStopFn should_stop;
    LogFn log;
};

struct SessionStepReport {
    SessionState state = SessionState::kInit;
    bool ready_ball_seen = false;
    bool armed_this_step = false;
    bool shot_processed = false;
    bool shot_published = false;
    bool recovered_this_step = false;
    bool lease_lost = false;
    std::optional<JoinOutcome> join_outcome;
    std::optional<V2ProcessedShot> processed_shot;
    std::string detail;
};

class BoardV4SessionController {
public:
    BoardV4SessionController(
        ICameraCaptureBackend& backend,
        IBoardControlClient& board,
        StereoRigCalibration rig,
        BoardV4SessionConfig cfg = {},
        BoardV4SessionHooks hooks = {},
        ShotJoiner::ClockMsFn clock_ms = nullptr);

    // Notify boardd cameras_ready=true, inspect capabilities, and enter initial state.
    bool Start(std::string& err_out);

    // Execute one bounded iteration of the session state machine.
    SessionStepReport StepOnce();

    // Disarm MCU if needed and mark cameras_ready=false cleanly.
    void Stop();

    SessionMode RequestedMode() const { return cfg_.mode; }
    SessionMode EffectiveMode() const { return effective_mode_; }
    SessionState State() const { return state_; }
    bool IsJoinerArmed() const { return joiner_.IsArmed(); }
    uint64_t ShotsProcessed() const { return shots_processed_; }
    uint64_t ShotsPublished() const { return shots_published_; }
    size_t PendingPublishCount() const { return pending_publishes_.size(); }
    int ConsecutiveRecoveryFailures() const { return consecutive_recovery_failures_; }
    const BoardStatusSnapshot& LastStatus() const { return last_status_; }

private:
    struct PendingPublish {
        V2ProcessedShot shot;
        std::string json_payload;
    };

    void Log(const std::string& level, const std::string& msg) const;
    void ExpireReadyBallObservation();
    bool FlushPendingPublishes();
    SessionStepReport StepStandby();
    SessionStepReport StepWaitingForReadyBall();
    SessionStepReport StepArmedCycle();

    ICameraCaptureBackend& backend_;
    IBoardControlClient& board_;
    StereoRigCalibration rig_;
    BoardV4SessionConfig cfg_;
    BoardV4SessionHooks hooks_;
    ShotJoiner::ClockMsFn clock_ms_;
    ShotJoiner joiner_;

    bool started_ = false;
    bool cameras_ready_sent_ = false;
    SessionMode effective_mode_ = SessionMode::kStandby;
    SessionState state_ = SessionState::kInit;
    BoardStatusSnapshot last_status_{};

    std::optional<int64_t> last_preview_heartbeat_ms_;
    int ready_streak_ = 0;
    std::optional<int64_t> last_ready_frame_ms_;
    std::optional<int64_t> ready_confirmed_ms_;
    int consecutive_recovery_failures_ = 0;
    uint64_t shots_processed_ = 0;
    uint64_t shots_published_ = 0;
    std::optional<int64_t> last_live_blocked_log_ms_;
    std::string last_live_blocked_detail_;
    std::optional<int64_t> last_live_shot_completed_ms_;
    bool post_live_cooldown_logged_ = false;
    std::deque<PendingPublish> pending_publishes_;
};

}  // namespace golf_sim::v4
