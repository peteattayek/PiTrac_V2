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

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace golf_sim::v4 {

enum class SessionMode {
    kStandby = 0,
    kDry = 1,
    kLive = 2,
    kLiveOnce = 3,
};

enum class SessionState {
    kInit = 0,
    kStandby = 1,
    kWaitingForReadyBall = 2,
    kArmed = 3,
    kDegraded = 4,
    kSleepingWake = 5,
    kWaitingForHandover = 6,
};

enum class ReadyGateMode {
    kP6Required = 0,
    kMatMarkBypass = 1,
};

enum class EffectivePlayMode {
    kFullSwing = 0,
    kPutt = 1,
};

const char* SessionModeName(SessionMode mode);
const char* SessionStateName(SessionState state);
// Shared with v4_rig_loader (linked by pitrac_v4_replay without v4_shot_session.cpp).
inline SessionMode ParseSessionMode(const std::string& raw) {
    std::string lower;
    lower.reserve(raw.size());
    for (unsigned char c : raw) {
        if (!std::isspace(c)) {
            lower.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    if (lower == "dry" || lower == "detected_dry") return SessionMode::kDry;
    if (lower == "live" || lower == "detected_live" || lower == "wp5") return SessionMode::kLive;
    if (lower == "live_once") return SessionMode::kLiveOnce;
    return SessionMode::kStandby;
}
// Shared with the offline archive parser, which does not link the session controller.
constexpr const char* ReadyGateModeName(ReadyGateMode mode) {
    return mode == ReadyGateMode::kMatMarkBypass ? "mat_mark_bypass" : "p6_required";
}

constexpr bool TryParseReadyGateMode(std::string_view raw, ReadyGateMode& out) {
    out = ReadyGateMode::kP6Required;
    if (raw == ReadyGateModeName(out)) return true;
    if (raw != ReadyGateModeName(ReadyGateMode::kMatMarkBypass)) return false;
    out = ReadyGateMode::kMatMarkBypass;
    return true;
}
// The Board v4 LM unit lists 78 in RestartPreventExitStatus: report the
// failure, but never request a replacement for a supervised attempt.
constexpr int SessionFailureExitCode(SessionMode mode) {
    return mode == SessionMode::kLiveOnce ? 78 : 2;
}

struct ReadyBallGateConfig {
    ReadyGateMode mode = ReadyGateMode::kP6Required;
    bool require_ready_ball = true;

    void SetMode(ReadyGateMode m) {
        SetRequireReadyBall(m != ReadyGateMode::kMatMarkBypass);
    }
    // nullptr means unset. An explicit invalid value forces P6, even if legacy says otherwise.
    bool ApplyEnvironment(const char* ready_gate, const char* legacy_require);
    // Valid range for physical CAM0 optical-axis height above hitting mat (meters).
    static constexpr double kMinCam0HeightAboveMatM = 0.005;
    static constexpr double kMaxCam0HeightAboveMatM = 0.50;
    // nullptr or empty string leaves cam0_height_above_mat_m unchanged and returns true.
    // Valid finite value in [0.005, 0.50] updates cam0_height_above_mat_m; invalid returns false and keeps prior value.
    bool ApplyCam0HeightEnvironment(const char* cam0_height_env);
    void SetRequireReadyBall(bool req) {
        require_ready_ball = req;
        mode = req ? ReadyGateMode::kP6Required : ReadyGateMode::kMatMarkBypass;
    }
    ReadyGateMode EffectiveMode() const {
        return (mode == ReadyGateMode::kMatMarkBypass || !require_ready_ball)
            ? ReadyGateMode::kMatMarkBypass
            : ReadyGateMode::kP6Required;
    }
    bool IsP6Required() const {
        return EffectiveMode() == ReadyGateMode::kP6Required;
    }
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
bool IsBallInReadyZone(const BallDetection2D& det,
                       const ReadyBallGateConfig& cfg,
                       uint32_t cam_height = 1400u);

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
    // Match boardd and the cockpit when no explicit gain has been saved.
    uint32_t shot_analogue_gain = 8;
    // Swap physical CSI port / I2C bus assignment between logical CAM0 (Lower/Level) and CAM1 (Upper/-22 deg).
    bool swap_cameras = false;
    int max_consecutive_recovery_failures = 3;
    // Minimum elapsed time after a LIVE strobe burst completes before re-arming the MCU.
    // Gives the Board v4 photodiode HPF_TRACK (tau ~ 0.65 s) ~3 time constants to decay off
    // the 4095 rail so SHOT_SETTLING does not trip SETTLE_ADC_INIT when P6 is disabled.
    // Default 0 preserves zero-wait unit tests; lm_main sets 2000 ms for live sessions.
    int64_t post_live_shot_rearm_cooldown_ms = 0;
    // Active light-sheet duty cycle (2..25 %, hard-capped at CR-12 25 % operating limit).
    int beam_duty_pct = 25;
    // Target strobe calibration current (2.0..9.0 A) used for same-boot warm LIVE re-arm after wake.
    double target_amps = 9.0;
    // Opt-in idle sleep timeout (seconds, 0 = disabled). When idle for this duration,
    // disarms LIVE strobe (if active) and arms DRY at standby_beam_duty_pct (e.g. 5 %)
    // so waving a club across the light sheet wakes the session without publishing a shot.
    int idle_sleep_sec = 0;
    int standby_beam_duty_pct = 5;
    // Safety policy when waking from sleep during a LIVE session: when false (default),
    // waves automatically trigger verified same-boot warm LIVE re-arm (rearm_live_from_sleep),
    // falling back to STANDBY + wake_needs_live_rearm on any error. When true, always parks
    // in STANDBY and prompts in /board-v4.
    bool wake_live_prompt_ui_only = false;
    // Finding 14 session ID & simulator publish staleness ceiling (ms).
    std::string session_id;
    int64_t max_sim_publish_age_ms = 15000;
    // SW-1 Putt Mode polling, low-rate resting-ball probe & NO_MOVEMENT discard thresholds.
    int64_t play_mode_poll_interval_ms = 500;
    int64_t putt_probe_interval_ms = 1600;
    uint32_t putt_probe_width_us = 15;
    int64_t putt_rest_lock_ttl_ms = 120000;
    double putt_no_movement_threshold_mm = 25.0;
};

struct SaveImagesCallback {
    std::function<std::vector<std::string>(const JoinedShotBundle&, const std::vector<uint8_t>&)> fn;

    SaveImagesCallback() = default;
    SaveImagesCallback(std::nullptr_t) {}

    template <
        typename F,
        std::enable_if_t<
            !std::is_same_v<std::decay_t<F>, SaveImagesCallback> &&
                std::is_invocable_r_v<std::vector<std::string>, F&, const JoinedShotBundle&, const std::vector<uint8_t>&>,
            int> = 0>
    SaveImagesCallback(F f) : fn(std::move(f)) {}

    template <
        typename F,
        std::enable_if_t<
            !std::is_same_v<std::decay_t<F>, SaveImagesCallback> &&
                !std::is_invocable_r_v<std::vector<std::string>, F&, const JoinedShotBundle&, const std::vector<uint8_t>&> &&
                std::is_invocable_r_v<std::vector<std::string>, F&, const JoinedShotBundle&>,
            int> = 0>
    SaveImagesCallback(F f)
        : fn([cb = std::move(f)](const JoinedShotBundle& bundle, const std::vector<uint8_t>&) {
              return cb(bundle);
          }) {}

    explicit operator bool() const { return static_cast<bool>(fn); }
    std::vector<std::string> operator()(const JoinedShotBundle& bundle,
                                        const std::vector<uint8_t>& detected_frames) const {
        return fn(bundle, detected_frames);
    }
};

struct SaveImagesPostPublishCallback {
    std::function<void(const JoinedShotBundle&, const std::vector<uint8_t>&)> fn;

    SaveImagesPostPublishCallback() = default;
    SaveImagesPostPublishCallback(std::nullptr_t) {}

    template <
        typename F,
        std::enable_if_t<
            !std::is_same_v<std::decay_t<F>, SaveImagesPostPublishCallback> &&
                std::is_invocable_r_v<void, F&, const JoinedShotBundle&, const std::vector<uint8_t>&>,
            int> = 0>
    SaveImagesPostPublishCallback(F f) : fn(std::move(f)) {}

    template <
        typename F,
        std::enable_if_t<
            !std::is_same_v<std::decay_t<F>, SaveImagesPostPublishCallback> &&
                !std::is_invocable_r_v<void, F&, const JoinedShotBundle&, const std::vector<uint8_t>&> &&
                std::is_invocable_r_v<void, F&, const JoinedShotBundle&>,
            int> = 0>
    SaveImagesPostPublishCallback(F f)
        : fn([cb = std::move(f)](const JoinedShotBundle& bundle, const std::vector<uint8_t>&) {
              cb(bundle);
          }) {}

    explicit operator bool() const { return static_cast<bool>(fn); }
    void operator()(const JoinedShotBundle& bundle, const std::vector<uint8_t>& detected_frames) const {
        fn(bundle, detected_frames);
    }
};

struct BoardV4SessionHooks {
    using DetectBallsFn = std::function<std::vector<BallDetection2D>(CameraRole, const RawFrame&)>;
    using DetectBallsClassicalFn = std::function<bool(
        const JoinedShotBundle& raw_bundle,
        const JoinedShotBundle& work_bundle,
        std::vector<BallDetection2D>& det0_out,
        std::vector<BallDetection2D>& det1_out)>;
    using PlayModePollFn = std::function<std::optional<EffectivePlayMode>()>;
    using SaveImagesFn = SaveImagesCallback;
    using SaveImagesPostPublishFn = SaveImagesPostPublishCallback;
    using PublishResultFn = std::function<bool(const V2ProcessedShot&, const std::string& json_payload)>;
    using ArchiveShotFn = std::function<void(
        const JoinedShotBundle&,
        const std::vector<BallDetection2D>& det0,
        const std::vector<BallDetection2D>& det1,
        const V2ProcessedShot&,
        const std::string& json_payload)>;
    using ArchiveNonCleanJoinFn = std::function<void(const JoinedShotBundle&)>;
    using LogFn = std::function<void(const std::string& level, const std::string& message)>;
    using PowerEventFn = std::function<void(const std::string& event, const std::string& detail)>;
    using BundleSpinPredictFn = SpinHintCallback<
        SpinPredictionOutput,
        const JoinedShotBundle&,
        CameraRole,
        const BallDetection2D&,
        const BallDetection2D&,
        const Vec3d&,
        const Vec3d&>;
    using BundleSpinWidePredictFn = SpinHintCallback<
        SpinPredictionOutput,
        const JoinedShotBundle&,
        CameraRole,
        const BallDetection2D&,
        const BallDetection2D&,
        const Vec3d&,
        const Vec3d&,
        const Mat3d*>;
    using BundleSpinUniquenessFn = SpinHintCallback<
        SpinUniquenessOutput,
        const JoinedShotBundle&,
        CameraRole,
        const BallDetection2D&,
        const BallDetection2D&,
        const Vec3d&,
        const Vec3d&,
        const Mat3d&,
        float>;
    using BundleSpinBatchScoreFn = std::function<std::vector<float>(
        const JoinedShotBundle&,
        CameraRole,
        const BallDetection2D&,
        const BallDetection2D&,
        const Vec3d& view_offset_1_deg,
        const Vec3d& view_offset_2_deg,
        const std::vector<Mat3d>& R_mid_candidates)>;

    DetectBallsFn detect_balls;
    // Optional shot-only variant: YOLO sees work, but the cone refiner
    // needs the original pixels to recognize saturation before subtraction.
    std::function<std::vector<BallDetection2D>(
        CameraRole, const RawFrame& work, const RawFrame& raw, const RawFrame& bg, double bg_scale)>
        detect_balls_with_bg;
    DetectBallsClassicalFn detect_balls_classical;
    std::function<double()> take_stage1_refine_ms;
    PlayModePollFn poll_play_mode;
    SaveImagesFn save_images;
    SaveImagesPostPublishFn save_images_post_publish;
    PublishResultFn publish_result;
    ArchiveShotFn archive_shot;
    ArchiveNonCleanJoinFn archive_non_clean_join;
    SameCameraSpinPredictFn spin_predict;
    BundleSpinPredictFn spin_predict_on_bundle;
    BundleSpinWidePredictFn spin_wide_fallback_on_bundle;
    BundleSpinUniquenessFn spin_uniqueness_on_bundle;
    BundleSpinBatchScoreFn spin_batch_score_on_bundle;
    ShotJoiner::ShouldStopFn should_stop;
    LogFn log;
    PowerEventFn on_power_event;
};

struct SessionStepReport {
    SessionState state = SessionState::kInit;
    bool ready_ball_seen = false;
    bool armed_this_step = false;
    bool shot_processed = false;
    bool shot_published = false;
    bool recovered_this_step = false;
    bool lease_lost = false;
    bool entered_sleep_this_step = false;
    bool woke_from_sleep_this_step = false;
    bool wake_needs_live_rearm = false;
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
    bool WakeNeedsLiveRearm() const { return wake_needs_live_rearm_; }
    EffectivePlayMode ActivePlayMode() const { return active_play_mode_; }
    LiveTriggerMode ActiveTriggerMode() const { return active_trigger_mode_; }
    const std::optional<Vec3d>& PuttRestingBallWorldM() const { return putt_rest_world_m_; }
    const std::string& SessionId() const { return session_id_; }
    const BoardStatusSnapshot& LastStatus() const { return last_status_; }

private:
    struct PendingPublish {
        V2ProcessedShot shot;
        std::string json_payload;
        int64_t captured_mono_ms = 0;
    };

    void Log(const std::string& level, const std::string& msg) const;
    void NotifyPowerEvent(const std::string& event, const std::string& detail) const;
    bool IsIdleSleepDue(int64_t now_ms) const;
    bool EnterSleepingWake(SessionStepReport& rep);
    void ExpireReadyBallObservation();
    bool PollAndApplyPlayModeChange(SessionStepReport& rep);
    bool TryAcquirePuttRestingBallLock(bool live_mode, SessionStepReport& rep);
    bool TryPublish(PendingPublish& item);
    bool FlushPendingPublishes();
    SessionStepReport StepStandby();
    SessionStepReport StepWaitingForReadyBall();
    SessionStepReport StepArmedCycle();
    void FinishLiveOnce(SessionStepReport& rep);
    SessionStepReport StepSleepingWake();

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
    std::optional<int64_t> last_shot_completed_ms_;
    bool post_shot_cooldown_logged_ = false;
    std::optional<int64_t> last_activity_ms_;
    bool wake_needs_live_rearm_ = false;
    EffectivePlayMode active_play_mode_ = EffectivePlayMode::kFullSwing;
    LiveTriggerMode active_trigger_mode_ = LiveTriggerMode::kOpticalShort;
    std::optional<int64_t> last_play_mode_poll_ms_;
    bool play_mode_pending_ = false;
    bool trigger_mode_uncertain_ = false;
    std::optional<Vec3d> putt_rest_world_m_;
    std::optional<int64_t> putt_rest_locked_ms_;
    std::optional<int64_t> last_putt_probe_ms_;
    std::optional<int64_t> putt_probe_not_before_ms_;
    std::string session_id_;
    std::deque<PendingPublish> pending_publishes_;
};

}  // namespace golf_sim::v4
