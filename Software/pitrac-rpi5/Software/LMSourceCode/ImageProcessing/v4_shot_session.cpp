/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_shot_session.hpp"

#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace golf_sim::v4 {

namespace {

constexpr size_t kMaxPendingPublishes = 32;

int64_t DefaultSessionClockMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t SystemUnixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string FormatUtcIso8601(int64_t unix_ms) {
    const std::time_t tt = static_cast<std::time_t>(unix_ms / 1000LL);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &tt);
#else
    gmtime_r(&tt, &tm_utc);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return std::string(buf);
}

std::string FormatReportTelemetry(const BoardShotReport& r) {
    std::ostringstream oss;
    oss << std::fixed;
    if (!r.mcu_end_name.empty()) {
        oss << " end=" << r.mcu_end_name;
    }
    oss << " t_cam_us=" << std::setprecision(1) << r.t_cam_combined_us
        << " pulses=" << r.scheduled_pulses.size();
    if (r.frame_count > 1u || r.bg_frame_index.has_value()) {
        oss << " frames=" << static_cast<unsigned>(r.frame_count);
        if (r.bg_frame_index.has_value()) {
            oss << "(bg=" << static_cast<unsigned>(*r.bg_frame_index) << ")";
        }
    }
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
    if (r.adc_asym_q8.has_value()) {
        oss << " asym_q8=" << static_cast<int>(*r.adc_asym_q8);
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
    if (r.mic_backup) {
        oss << " mic_backup=1";
    }
    if (r.is_probe) {
        oss << " probe=1";
    }
    if (r.mic.has_value()) {
        const auto& m = *r.mic;
        oss << " mic(v=" << (m.valid ? 1 : 0)
            << " pk=" << m.peak_dev
            << " rms=" << std::setprecision(1) << m.rms
            << " thr=" << m.onset_thresh;
        if (m.onset_valid) {
            oss << " lead=" << m.mic_onset_lead_us << "us";
        }
        if (m.mic_only) {
            oss << " only=1";
        }
        if ((m.mic_backup || m.mic_only) && !m.backup_pat.empty()) {
            oss << " pat=" << m.backup_pat;
        }
        oss << ")";
    }
    if (r.shot_ext.has_value()) {
        const auto& e = *r.shot_ext;
        oss << " ext(src=" << (e.trigger_source_name.empty() ? std::to_string(e.trigger_source_actual) : e.trigger_source_name)
            << " sat=" << (e.sat_history_name.empty() ? std::to_string(e.sat_history) : e.sat_history_name)
            << "(" << (e.sat_samples_truthful ? std::to_string(*e.sat_samples_truthful) : "null") << ")"
            << " prof_exec=" << static_cast<unsigned>(e.profile_executed)
            << " fb=" << static_cast<unsigned>(e.fallback_reason)
            << " beam_pm=" << (e.arm_beam_applied_duty_pm ? std::to_string(*e.arm_beam_applied_duty_pm) : "null")
            << "/" << (e.trig_beam_applied_duty_pm ? std::to_string(*e.trig_beam_applied_duty_pm) : "null")
            << ")";
    }
    return oss.str();
}

}  // namespace

const char* SessionModeName(SessionMode mode) {
    switch (mode) {
        case SessionMode::kStandby: return "standby";
        case SessionMode::kDry: return "dry";
        case SessionMode::kLive: return "live";
        case SessionMode::kLiveOnce: return "live_once";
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
        case SessionState::kSleepingWake: return "SLEEPING_WAKE";
        case SessionState::kWaitingForHandover: return "WAITING_FOR_HANDOVER";
    }
    return "UNKNOWN";
}

bool ReadyBallGateConfig::ApplyEnvironment(const char* ready_gate, const char* legacy_require) {
    if (ready_gate) {
        ReadyGateMode parsed{};
        const bool ok = TryParseReadyGateMode(ready_gate, parsed);
        SetMode(parsed);
        return ok;
    }
    if (!legacy_require) return true;
    std::string value(legacy_require);
    for (char& c : value) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const bool bypass = value == "0" || value == "false" || value == "f";
    SetRequireReadyBall(!bypass);
    return bypass || value == "1" || value == "true" || value == "t";
}

bool IsBallInReadyZone(const BallDetection2D& det,
                       const ReadyBallGateConfig& cfg,
                       uint32_t cam_height) {
    if (!std::isfinite(det.cx_px) || !std::isfinite(det.cy_px) || !std::isfinite(det.radius_px)) {
        return false;
    }
    if (!std::isfinite(det.confidence) || det.confidence < cfg.min_confidence) {
        return false;
    }
    if (det.radius_px < cfg.min_radius_px || det.radius_px > cfg.max_radius_px) {
        return false;
    }
    const uint32_t eff_height = (cam_height > 0u) ? cam_height : kMira220Height;
    // Keep ball wholly inside active Mira220 sensor/ROI FOV.
    if (det.cx_px - det.radius_px < 0.0 ||
        det.cx_px + det.radius_px > static_cast<double>(kMira220Width) ||
        det.cy_px - det.radius_px < 0.0 ||
        det.cy_px + det.radius_px > static_cast<double>(eff_height)) {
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

namespace {

struct SheetWorldBasis {
    bool valid = false;
    Vec3d origin_xy = {0.0, 0.0, 0.0};  // CAM0 world XY, Z = mat top
    Vec3d s_dir = {0.0, 1.0, 0.0};      // Horizontal unit vector from CAM0 along light-sheet plane
    Vec3d s_norm = {1.0, 0.0, 0.0};     // Horizontal unit normal pointing from tee side toward sheet/downrange
    double z_mat = 0.0;
};

SheetWorldBasis BuildSheetWorldBasis(const StereoRigCalibration& rig, const ReadyBallGateConfig& cfg) {
    SheetWorldBasis b{};
    if (!rig.world_registered || !rig.cam0.validated || rig.cam0.fx <= 0.0 || rig.cam0.fy <= 0.0) {
        return b;
    }
    const double sheet_u = (cfg.sheet_x_boundary_px > 0.0) ? cfg.sheet_x_boundary_px : rig.cam0.cx;
    const Vec2d n_sheet = UndistortToNormalized(rig.cam0, {sheet_u, rig.cam0.cy});
    const Vec3d ray_cam0 = VecNormalize({n_sheet[0], 0.0, 1.0});
    const Vec3d ray_w = MatMulVec(rig.R_world_from_cam0, ray_cam0);
    const Vec3d s_horiz = {ray_w[0], ray_w[1], 0.0};
    if (VecNorm(s_horiz) < 1e-6) return b;
    b.s_dir = VecNormalize(s_horiz);

    // Camera-right horizontal vector in world frame defines left vs right side of the sheet.
    const Vec3d cam_right_w = MatMulVec(rig.R_world_from_cam0, {1.0, 0.0, 0.0});
    Vec3d n = {b.s_dir[1], -b.s_dir[0], 0.0};
    if (VecDot(n, cam_right_w) < 0.0) {
        n = {-n[0], -n[1], 0.0};
    }
    if (!cfg.tee_side_is_left) {
        n = {-n[0], -n[1], 0.0};
    }
    b.s_norm = VecNormalize(n);
    b.z_mat = rig.t_world_cam0[2] - cfg.cam0_height_above_mat_m;
    b.origin_xy = {rig.t_world_cam0[0], rig.t_world_cam0[1], b.z_mat};
    b.valid = true;
    return b;
}

bool GetCameraPoseWorld(
    CameraRole role,
    const StereoRigCalibration& rig,
    const CameraIntrinsics*& intr_out,
    Mat3d& R_world_from_cam_out,
    Vec3d& t_world_cam_out) {

    if (role == CameraRole::kCam0) {
        if (!rig.cam0.validated || rig.cam0.fx <= 0.0 || rig.cam0.fy <= 0.0) return false;
        intr_out = &rig.cam0;
        R_world_from_cam_out = rig.R_world_from_cam0;
        t_world_cam_out = rig.t_world_cam0;
        return true;
    }
    if (!rig.cam1.validated || rig.cam1.fx <= 0.0 || rig.cam1.fy <= 0.0) return false;
    intr_out = &rig.cam1;
    R_world_from_cam_out = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    const Vec3d shift = MatMulVec(R_world_from_cam_out, rig.t_10);
    t_world_cam_out = {
        rig.t_world_cam0[0] - shift[0],
        rig.t_world_cam0[1] - shift[1],
        rig.t_world_cam0[2] - shift[2],
    };
    return true;
}

}  // namespace

bool IsBallInReadyZone3D(
    const BallDetection2D& det,
    CameraRole role,
    const StereoRigCalibration& rig,
    const ReadyBallGateConfig& cfg,
    ReadyBall3DInfo* info_out) {

    ReadyBall3DInfo info{};
    const auto finish = [&](bool ok, const std::string& reason) {
        info.in_zone = ok;
        info.reason = reason;
        if (info_out) *info_out = info;
        return ok;
    };

    if (!std::isfinite(det.cx_px) || !std::isfinite(det.cy_px) || !std::isfinite(det.radius_px)) {
        return finish(false, "non-finite");
    }
    if (!std::isfinite(det.confidence) || det.confidence < cfg.min_confidence) {
        return finish(false, "low-conf");
    }
    if (det.radius_px < cfg.min_radius_px || det.radius_px > cfg.max_radius_px) {
        return finish(false, "bad-r");
    }
    const CameraIntrinsics* intr = nullptr;
    Mat3d R_wc{};
    Vec3d t_wc{};
    const double img_w = (role == CameraRole::kCam0 && rig.cam0.width > 0)
                             ? static_cast<double>(rig.cam0.width)
                             : ((role == CameraRole::kCam1 && rig.cam1.width > 0)
                                    ? static_cast<double>(rig.cam1.width)
                                    : static_cast<double>(kMira220Width));
    const double img_h = (role == CameraRole::kCam0 && rig.cam0.height > 0)
                             ? static_cast<double>(rig.cam0.height)
                             : ((role == CameraRole::kCam1 && rig.cam1.height > 0)
                                    ? static_cast<double>(rig.cam1.height)
                                    : static_cast<double>(kMira220Height));
    if (det.cx_px - det.radius_px < 0.0 || det.cx_px + det.radius_px > img_w ||
        det.cy_px - det.radius_px < 0.0 || det.cy_px + det.radius_px > img_h) {
        return finish(false, "edge");
    }

    const uint32_t eff_h_u32 = (img_h > 0.0) ? static_cast<uint32_t>(std::llround(img_h)) : kMira220Height;
    if (!cfg.use_3d_physical_zone || !rig.world_registered ||
        !GetCameraPoseWorld(role, rig, intr, R_wc, t_wc)) {
        const bool ok2d = IsBallInReadyZone(det, cfg, eff_h_u32);
        return finish(ok2d, ok2d ? "READY" : "past-sheet");
    }

    const SheetWorldBasis basis = BuildSheetWorldBasis(rig, cfg);
    if (!basis.valid || det.radius_px <= 1e-3 || cfg.ball_radius_m <= 1e-4) {
        const bool ok2d = IsBallInReadyZone(det, cfg, eff_h_u32);
        return finish(ok2d, ok2d ? "READY" : "past-sheet");
    }

    // Single-camera 3D position estimate from calibrated ray + known physical golf-ball radius:
    //   d_cam = f * R_ball / r_px  (works identically for mat-resting balls and high-teed drivers!)
    const Vec2d n_uv = UndistortToNormalized(*intr, {det.cx_px, det.cy_px});
    const Vec3d u_cam = VecNormalize({n_uv[0], n_uv[1], 1.0});
    const double f_avg = 0.5 * (intr->fx + intr->fy);
    // Perspective foreshortening correction: off-axis angular radius scales with cos(alpha) = u_cam.z.
    const double d_cam_m = (f_avg * cfg.ball_radius_m) / (det.radius_px * std::max(0.5, u_cam[2]));
    const Vec3d ray_w = MatMulVec(R_wc, u_cam);
    const Vec3d pw = {
        t_wc[0] + d_cam_m * ray_w[0],
        t_wc[1] + d_cam_m * ray_w[1],
        t_wc[2] + d_cam_m * ray_w[2],
    };

    const Vec3d rel = {pw[0] - basis.origin_xy[0], pw[1] - basis.origin_xy[1], pw[2] - basis.z_mat};
    info.valid_3d = true;
    info.point_world_m = pw;
    info.depth_m = rel[0] * basis.s_dir[0] + rel[1] * basis.s_dir[1];
    info.behind_sheet_m = -(rel[0] * basis.s_norm[0] + rel[1] * basis.s_norm[1]);
    info.height_above_mat_m = rel[2];

    if (info.depth_m < cfg.min_depth_m) {
        return finish(false, "TOO CLOSE");
    }
    if (info.depth_m > cfg.max_depth_m) {
        return finish(false, "TOO FAR");
    }
    if (cfg.sheet_x_boundary_px > 0.0) {
        if (info.behind_sheet_m < cfg.min_behind_sheet_m) {
            return finish(false, "PAST SHEET");
        }
        if (info.behind_sheet_m > cfg.max_behind_sheet_m) {
            return finish(false, "TOO FAR BACK");
        }
    }
    if (info.height_above_mat_m < cfg.min_height_above_mat_m ||
        info.height_above_mat_m > cfg.max_height_above_mat_m) {
        return finish(false, "OFF MAT Z");
    }
    return finish(true, "READY");
}

std::vector<Vec2d> ProjectReadyZoneMatPolygon(
    CameraRole role,
    const StereoRigCalibration& rig,
    const ReadyBallGateConfig& cfg,
    std::vector<Vec2d>* sheet_line_out) {

    std::vector<Vec2d> poly;
    if (sheet_line_out) sheet_line_out->clear();
    const CameraIntrinsics* intr = nullptr;
    Mat3d R_wc{};
    Vec3d t_wc{};
    if (!rig.world_registered || !GetCameraPoseWorld(role, rig, intr, R_wc, t_wc)) {
        return poly;
    }
    const SheetWorldBasis basis = BuildSheetWorldBasis(rig, cfg);
    if (!basis.valid) return poly;

    const Mat3d R_cw = MatTranspose(R_wc);
    auto proj_pt = [&](double behind_m, double depth_m, Vec2d& out_uv) -> bool {
        const double z = basis.z_mat + cfg.ball_radius_m;
        const Vec3d pw = {
            basis.origin_xy[0] + depth_m * basis.s_dir[0] - behind_m * basis.s_norm[0],
            basis.origin_xy[1] + depth_m * basis.s_dir[1] - behind_m * basis.s_norm[1],
            z,
        };
        const Vec3d pc = MatMulVec(R_cw, {pw[0] - t_wc[0], pw[1] - t_wc[1], pw[2] - t_wc[2]});
        if (pc[2] <= 0.05) return false;
        out_uv = ProjectDistortedPixel(*intr, pc);
        return std::isfinite(out_uv[0]) && std::isfinite(out_uv[1]);
    };

    const double u_front = (cfg.sheet_x_boundary_px > 0.0) ? cfg.min_behind_sheet_m : -0.15;
    const double u_back = (cfg.sheet_x_boundary_px > 0.0) ? cfg.max_behind_sheet_m : 0.15;
    const std::array<std::pair<double, double>, 4> corners = {{
        {u_front, cfg.min_depth_m},
        {u_front, cfg.max_depth_m},
        {u_back,  cfg.max_depth_m},
        {u_back,  cfg.min_depth_m},
    }};
    poly.reserve(4);
    for (const auto& [ub, dep] : corners) {
        Vec2d uv{};
        if (!proj_pt(ub, dep, uv)) {
            poly.clear();
            break;
        }
        poly.push_back(uv);
    }
    if (sheet_line_out && cfg.sheet_x_boundary_px > 0.0) {
        Vec2d p_near{}, p_far{};
        if (proj_pt(0.0, std::max(0.20, cfg.min_depth_m - 0.04), p_near) &&
            proj_pt(0.0, cfg.max_depth_m + 0.06, p_far)) {
            sheet_line_out->push_back(p_near);
            sheet_line_out->push_back(p_far);
        }
    }
    return poly;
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
      joiner_(backend_, board_, cfg_.joiner_cfg, clock_ms_, hooks_.should_stop) {
    cfg_.ready_gate.SetMode(cfg_.ready_gate.EffectiveMode());
}

void BoardV4SessionController::Log(const std::string& level, const std::string& msg) const {
    if (hooks_.log) {
        hooks_.log(level, msg);
    }
}

void BoardV4SessionController::ExpireReadyBallObservation() {
    ready_streak_ = 0;
    last_ready_frame_ms_.reset();
    ready_confirmed_ms_.reset();
    if (cfg_.ready_gate.IsP6Required() && effective_mode_ != SessionMode::kStandby) {
        state_ = SessionState::kWaitingForReadyBall;
    }
}

bool BoardV4SessionController::TryPublish(PendingPublish& item) {
    const int64_t now_mono = clock_ms_();
    const bool age_expired = (cfg_.max_sim_publish_age_ms > 0) &&
        ((now_mono - item.captured_mono_ms) > cfg_.max_sim_publish_age_ms);
    const bool cross_session = !item.shot.session_id.empty() && item.shot.session_id != session_id_;
    if ((age_expired || cross_session) && (!item.shot.stale_for_sim || item.shot.publish_eligible)) {
        item.shot.stale_for_sim = true;
        item.shot.publish_eligible = false;
        item.json_payload = SerializeShotResultJson(item.shot);
    }
    if (!hooks_.publish_result(item.shot, item.json_payload)) return false;
    ++shots_published_;
    return true;
}

bool BoardV4SessionController::FlushPendingPublishes() {
    if (!hooks_.publish_result) return true;
    while (!pending_publishes_.empty()) {
        if (!TryPublish(pending_publishes_.front())) return false;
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
    last_shot_completed_ms_.reset();
    post_shot_cooldown_logged_ = false;
    cfg_.ready_gate.SetMode(cfg_.ready_gate.EffectiveMode());
    cfg_.beam_duty_pct = std::clamp(cfg_.beam_duty_pct, 2, 25);
    cfg_.standby_beam_duty_pct = std::clamp(cfg_.standby_beam_duty_pct, 2, 25);
    cfg_.idle_sleep_sec = std::clamp(cfg_.idle_sleep_sec, 0, 3600);
    last_activity_ms_ = clock_ms_();
    wake_needs_live_rearm_ = false;
    session_id_ = cfg_.session_id.empty() ? ("v4-" + std::to_string(clock_ms_())) : cfg_.session_id;

    effective_mode_ = cfg_.mode;
    if (cfg_.mode == SessionMode::kLiveOnce) {
        cfg_.idle_sleep_sec = 0;
        if (!rig_.world_registered || !rig_.cam0.validated || !rig_.cam1.validated ||
            !st.live_strobe_attestation || st.stale || st.fault_code != 0 || st.reconcile_required) {
            err_out = "One-shot requires a validated stereo rig and fresh, healthy LIVE capability";
            return false;
        }
        if (!board_.RegisterLiveOnce(cfg_.beam_duty_pct, cfg_.ready_gate.IsP6Required(), err_out)) {
            return false;
        }
        started_ = true;
        state_ = SessionState::kWaitingForHandover;
        if (hooks_.on_power_event) hooks_.on_power_event("session_start", session_id_);
        Log("info", "Cameras ready; waiting for supervised calibration and separate single-shot approval");
        return true;
    }
    if (effective_mode_ == SessionMode::kDry && !st.detected_dry_pass_arm) {
        Log("warning", "Board v4 firmware (" + (st.fw_version_str.empty() ? std::string("unknown") : st.fw_version_str) +
            ") lacks Protocol 5 dry-pass arming; falling back to STANDBY.");
        effective_mode_ = SessionMode::kStandby;
    } else if (effective_mode_ == SessionMode::kLive && !st.live_strobe_attestation) {
        Log("warning", "Board v4 firmware (" + (st.fw_version_str.empty() ? std::string("unknown") : st.fw_version_str) +
            ") lacks WP5 live-strobe attestation (requires 1.63+); falling back to STANDBY.");
        effective_mode_ = SessionMode::kStandby;
    }
    if (effective_mode_ == SessionMode::kDry) {
        std::string duty_err;
        if (!board_.SetBeamDutyPct(cfg_.beam_duty_pct, duty_err)) {
            Log("warning", "Board v4 SetBeamDutyPct(" + std::to_string(cfg_.beam_duty_pct) +
                "%) warning: " + duty_err);
        }
    }

    started_ = true;
    if (hooks_.on_power_event) hooks_.on_power_event("session_start", session_id_);
    if (effective_mode_ == SessionMode::kStandby) {
        state_ = SessionState::kStandby;
        Log("info", "Board v4 session READY in STANDBY (fw=" +
            (st.fw_version_str.empty() ? std::string("unknown") : st.fw_version_str) +
            " can_arm_dry=" + std::to_string(st.can_arm_dry) +
            " can_arm_live=" + std::to_string(st.can_arm_live) +
            " detected_dry_pass_arm=" + std::to_string(st.detected_dry_pass_arm) +
            " live_strobe_attestation=" + std::to_string(st.live_strobe_attestation) + ")");
    } else if (cfg_.ready_gate.IsP6Required()) {
        state_ = SessionState::kWaitingForReadyBall;
        Log("info", std::string("Board v4 session started in ") + SessionModeName(effective_mode_) +
            " mode with ready_gate=p6_required (fw=" + st.fw_version_str + ")");
    } else {
        state_ = SessionState::kArmed;
        const int64_t eff_cd = std::max<int64_t>(2000, cfg_.post_live_shot_rearm_cooldown_ms);
        Log("info", std::string("Board v4 session started in ") + SessionModeName(effective_mode_) +
            " mode with ready_gate=mat_mark_bypass (direct arming, mandatory post-shot cooldown=" +
            std::to_string(eff_cd) + " ms, fw=" + st.fw_version_str + ")");
    }
    return true;
}

void BoardV4SessionController::FinishLiveOnce(SessionStepReport& rep) {
    std::string err;
    if (board_.IsLeaseLost() || !board_.DisarmLiveForSleep(err)) {
        Log("error", "Single-shot OFF not verified: " + err);
        state_ = SessionState::kDegraded;
    } else {
        state_ = SessionState::kStandby;
    }
    effective_mode_ = SessionMode::kStandby;
    rep.state = state_;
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

    if (cfg_.mode == SessionMode::kLiveOnce && effective_mode_ != SessionMode::kStandby && !joiner_.IsArmed()) {
        BoardStatusSnapshot hb{};
        if (!board_.PollFreshStatus(hb) || !hb.reachable || hb.reconcile_required || hb.fault_code != 0 ||
            (hb.stale && hb.live_once_phase != "calibrating")) {
            FinishLiveOnce(rep);
            return rep;
        }
        if (state_ == SessionState::kWaitingForHandover &&
            (hb.live_once_phase == "waiting" || hb.live_once_phase == "calibrating" || hb.live_once_phase == "confirm")) {
            rep.state = state_;
            return rep;
        }
        if (hb.live_once_phase != "approved") {
            FinishLiveOnce(rep);
            return rep;
        }
        if (state_ == SessionState::kWaitingForHandover) {
            effective_mode_ = SessionMode::kLive;
            state_ = cfg_.ready_gate.IsP6Required() ? SessionState::kWaitingForReadyBall : SessionState::kArmed;
        }
    }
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
    if (state_ == SessionState::kSleepingWake) {
        return StepSleepingWake();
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
    auto step = StepArmedCycle();
    if (cfg_.mode == SessionMode::kLiveOnce && effective_mode_ != SessionMode::kStandby &&
        !joiner_.IsArmed() && !step.join_outcome) {
        FinishLiveOnce(step);
    }
    return step;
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

    const CameraOperatingMode want_preview_mode =
        (cfg_.ready_gate.preview_format == CapturePixelFormat::kRaw12P)
            ? CameraOperatingMode::kFreeRunningRaw12Cal
            : CameraOperatingMode::kFreeRunningPreview;
    if (backend_.GetMode() != want_preview_mode) {
        std::string err;
        if (!backend_.EnterFreeRunningMode(
                cfg_.ready_gate.preview_format,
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
        if (cfg_.ready_gate.preview_drain_to_latest) {
            for (int drain = 0; drain < 8; ++drain) {
                RawFrame newer{};
                if (!backend_.PollAndDequeue(role, 0, newer)) break;
                if (newer.valid) {
                    frame = std::move(newer);
                }
            }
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
            const bool in_ready = cfg_.ready_gate.use_3d_physical_zone
                                      ? IsBallInReadyZone3D(d, role, rig_, cfg_.ready_gate)
                                      : IsBallInReadyZone(d, cfg_.ready_gate, frame.height);
            if (in_ready) {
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
        last_activity_ms_ = clock_ms_();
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
        if (IsIdleSleepDue(clock_ms_())) {
            (void)EnterSleepingWake(rep);
            return rep;
        }
        rep.detail = saw_invalid_or_stale_frame
            ? "Discarded stale/invalid preview frame; waiting for fresh tee ball"
            : "Waiting for tee ball in ready zone";
    }
    return rep;
}

SessionStepReport BoardV4SessionController::StepArmedCycle() {
    SessionStepReport rep{};
    rep.state = SessionState::kArmed;
    const bool mat_mark_bypass = !cfg_.ready_gate.IsP6Required();
    auto recover = [&](bool full_reset, std::string& err) {
        if (!joiner_.RecoverAfterAmbiguity(full_reset, err)) return false;
        // Even an unacknowledged arm may have fired. Only verified recovery
        // bounds the last possible shot if the report or post-arm status was lost.
        if (mat_mark_bypass) {
            last_shot_completed_ms_ = clock_ms_();
            post_shot_cooldown_logged_ = false;
        }
        return true;
    };

    // 1. Complete any pending ambiguity recovery before arming next generation.
    if (joiner_.IsRecoveryRequired()) {
        std::string rec_err;
        if (!recover(joiner_.IsFullStreamResetRequired(), rec_err)) {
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
        if (cfg_.ready_gate.IsP6Required()) {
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
        if (cfg_.ready_gate.IsP6Required() && ready_confirmed_ms_.has_value()) {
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

        // 1c. Enforce post-shot re-arm cooldown:
        //   - Under mat_mark_bypass: mandatory >= 2000 ms in BOTH LIVE and DRY so DRY never busy-loops
        //     and LIVE photodiode HPF_TRACK (tau ~ 0.65 s) always decays off the 4095 rail.
        //   - Under p6_required: honors configured post_live_shot_rearm_cooldown_ms in LIVE.
        const int64_t effective_cooldown_ms = mat_mark_bypass
            ? std::max<int64_t>(2000, cfg_.post_live_shot_rearm_cooldown_ms)
            : (live_mode ? cfg_.post_live_shot_rearm_cooldown_ms : 0);
        if (effective_cooldown_ms > 0 && last_shot_completed_ms_.has_value()) {
            const int64_t now_ms = clock_ms_();
            const int64_t elapsed_ms = now_ms - *last_shot_completed_ms_;
            if (elapsed_ms >= 0 && elapsed_ms < effective_cooldown_ms) {
                if (!post_shot_cooldown_logged_) {
                    Log("info", std::string("Board v4 post-shot cooldown: waiting ") +
                        std::to_string(effective_cooldown_ms) + " ms before re-arm (" +
                        (mat_mark_bypass ? "mat_mark_bypass" : "photodiode HPF recovery") + ")");
                    post_shot_cooldown_logged_ = true;
                }
                rep.state = state_;
                rep.detail = std::string(live_mode ? "post_live_shot_cooldown_" : "post_shot_cooldown_") +
                    std::to_string(effective_cooldown_ms - elapsed_ms) + "ms";
                return rep;
            }
            last_shot_completed_ms_.reset();
            post_shot_cooldown_logged_ = false;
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
        if (cfg_.ready_gate.IsP6Required()) {
            if (!ready_confirmed_ms_) {
                ExpireReadyBallObservation();
                rep.state = state_;
                return rep;
            }
            ready_until = *ready_confirmed_ms_ + cfg_.ready_gate.ready_observation_ttl_ms;
        }
        const int clamped_duty = std::clamp(cfg_.beam_duty_pct, 2, 25);
        // For DRY, always pass beam_duty_pct (boardd applies `beam duty N` before `beam on`).
        // For LIVE, pass explicit beam_duty_pct whenever a reduced duty (< 25%) is requested
        // so boardd refuses unverified duty sweeps; for default 25%, omit explicit override
        // so externally-armed bench CLI sessions work while boardd still catches any mismatch
        // against a boardd-applied live duty.
        const std::optional<int> req_duty =
            (!live_mode || clamped_duty != 25 || cfg_.mode == SessionMode::kLiveOnce)
                ? std::optional<int>(clamped_duty) : std::nullopt;
        if (!joiner_.ArmNextGeneration(live_mode, gen, arm_err, ready_until, req_duty)) {
            Log("warning", "Board v4 ArmNextGeneration refused: " + arm_err);
            if (joiner_.IsRecoveryRequired() && !board_.IsLeaseLost()) {
                std::string recovery_err;
                rep.recovered_this_step = recover(true, recovery_err);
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

    // 5a. Healthy idle wait slice expired with zero shot activity: check opt-in idle sleep
    // before continuing to wait armed.
    if (bundle.outcome == JoinOutcome::kIdleWaitSliceExpired) {
        if (IsIdleSleepDue(clock_ms_())) {
            (void)EnterSleepingWake(rep);
            return rep;
        }
        rep.state = SessionState::kArmed;
        rep.detail = "idle_wait_still_armed";
        return rep;
    }

    // Capture authoritative timestamps BEFORE image processing/detect/spin so processing latency
    // never erases capture age against the 15 s simulator publish deadline (P2-F4).
    const int64_t cap_mono_ms = clock_ms_();
    const int64_t cap_unix_ms = SystemUnixMs();

    // Retire the calibrated strobe before any image processing, publishing or disk IO.
    if (cfg_.mode == SessionMode::kLiveOnce) FinishLiveOnce(rep);
    if (bundle.outcome == JoinOutcome::kJoinedClean) {
        const auto t_shot_start = std::chrono::steady_clock::now();
        last_activity_ms_ = clock_ms_();
        consecutive_recovery_failures_ = 0;

        // Build non-mutating exposure-scaled BG-subtracted working frames for detection & spin
        // (untouched raw `bundle` stays preserved for save_images & lossless dataset archival).
        const bool do_bg_sub = cfg_.pipeline_cfg.enable_bg_subtraction && bundle.HasBgFrame();
        std::optional<JoinedShotBundle> clean_bundle_storage;
        if (do_bg_sub) {
            clean_bundle_storage = BuildBgSubtractedBundle(bundle, true);
        }
        const JoinedShotBundle& work_bundle = clean_bundle_storage ? *clean_bundle_storage : bundle;
        const std::vector<uint8_t> strobe_frames = GetStrobeFrameIndices(bundle);

        const auto t_detect_start = std::chrono::steady_clock::now();
        std::vector<BallDetection2D> det0;
        std::vector<BallDetection2D> det1;
        if (hooks_.detect_balls) {
            for (uint8_t fi : strobe_frames) {
                if (const RawFrame* f0 = work_bundle.GetCamFrame(CameraRole::kCam0, fi)) {
                    auto fd0 = hooks_.detect_balls(CameraRole::kCam0, *f0);
                    for (auto& d : fd0) {
                        d.frame_index = fi;
                        det0.push_back(std::move(d));
                    }
                }
                if (const RawFrame* f1 = work_bundle.GetCamFrame(CameraRole::kCam1, fi)) {
                    auto fd1 = hooks_.detect_balls(CameraRole::kCam1, *f1);
                    for (auto& d : fd1) {
                        d.frame_index = fi;
                        det1.push_back(std::move(d));
                    }
                }
            }
        }
        const double detect_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_detect_start).count();

        // Plan Shot History filenames AFTER detection (so only ball-bearing frames are listed in DB,
        // with full-frame fallback when 0 detections) and BEFORE publish_result; JPEG encoding in
        // save_images_post_publish stays strictly AFTER publish_result (zero publish latency impact).
        const std::vector<uint8_t> detected_ball_frames =
            CollectDetectedBallFrameIndices(bundle, det0, det1);
        std::vector<std::string> images;
        if (hooks_.save_images && state_ != SessionState::kDegraded) {
            images = hooks_.save_images(bundle, detected_ball_frames);
        }

        double spin_ms = 0.0;
        SameCameraSpinPredictFn raw_spin_cb = hooks_.spin_predict;
        SameCameraSpinPredictFn spin_cb;
        if (raw_spin_cb) {
            spin_cb = [&, raw_spin_cb = std::move(raw_spin_cb)](
                          CameraRole role,
                          const BallDetection2D& d1,
                          const BallDetection2D& d2,
                          const Vec3d& v1_deg,
                          const Vec3d& v2_deg,
                          const SpinShotHint& spin_hint) {
                const auto ts0 = std::chrono::steady_clock::now();
                auto res = raw_spin_cb(role, d1, d2, v1_deg, v2_deg, spin_hint);
                spin_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                return res;
            };
        } else if (hooks_.spin_predict_on_bundle) {
            spin_cb = [&](CameraRole role,
                          const BallDetection2D& d1,
                          const BallDetection2D& d2,
                          const Vec3d& v1_deg,
                          const Vec3d& v2_deg,
                          const SpinShotHint& spin_hint) {
                const auto ts0 = std::chrono::steady_clock::now();
                auto res = hooks_.spin_predict_on_bundle(work_bundle, role, d1, d2, v1_deg, v2_deg, spin_hint);
                spin_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                return res;
            };
        }

        SameCameraSpinWidePredictFn spin_wide_cb;
        if (hooks_.spin_wide_fallback_on_bundle) {
            spin_wide_cb = [&](CameraRole role,
                               const BallDetection2D& d1,
                               const BallDetection2D& d2,
                               const Vec3d& v1_deg,
                               const Vec3d& v2_deg,
                               const Mat3d* seed_R_mid,
                               const SpinShotHint& spin_hint) {
                const auto ts0 = std::chrono::steady_clock::now();
                auto res = hooks_.spin_wide_fallback_on_bundle(
                    work_bundle, role, d1, d2, v1_deg, v2_deg, seed_R_mid, spin_hint);
                spin_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                return res;
            };
        }

        V2SpinExtraCallbacks spin_extra_cbs{};
        if (hooks_.spin_uniqueness_on_bundle) {
            spin_extra_cbs.spin_uniqueness_fn = [&](CameraRole role,
                                                    const BallDetection2D& d1,
                                                    const BallDetection2D& d2,
                                                    const Vec3d& v1_deg,
                                                    const Vec3d& v2_deg,
                                                    const Mat3d& cand_R_mid,
                                                    float cand_score,
                                                    const SpinShotHint& spin_hint) {
                const auto ts0 = std::chrono::steady_clock::now();
                auto res = hooks_.spin_uniqueness_on_bundle(
                    work_bundle, role, d1, d2, v1_deg, v2_deg, cand_R_mid, cand_score, spin_hint);
                spin_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                return res;
            };
        }
        if (hooks_.spin_batch_score_on_bundle) {
            spin_extra_cbs.spin_batch_score_fn = [&](CameraRole role,
                                                     const BallDetection2D& d1,
                                                     const BallDetection2D& d2,
                                                     const Vec3d& v1_deg,
                                                     const Vec3d& v2_deg,
                                                     const std::vector<Mat3d>& R_mid_cands) {
                const auto ts0 = std::chrono::steady_clock::now();
                auto res = hooks_.spin_batch_score_on_bundle(
                    work_bundle, role, d1, d2, v1_deg, v2_deg, R_mid_cands);
                spin_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                return res;
            };
        }

        V2ProcessedShot shot = ProcessJoinedShotBundle(
            bundle, rig_, det0, det1, cfg_.pipeline_cfg, spin_cb, images, spin_wide_cb, spin_extra_cbs);
        shot.session_id = session_id_;
        shot.captured_unix_ms = cap_unix_ms;
        shot.captured_utc = FormatUtcIso8601(cap_unix_ms);
        shot.stale_for_sim = false;
        if (cfg_.mode == SessionMode::kLiveOnce && state_ == SessionState::kDegraded) {
            shot.publish_eligible = false;
            shot.reason = "DISARM_UNVERIFIED: " + shot.reason;
        }
        const std::string json_payload = SerializeShotResultJson(shot);

        ++shots_processed_;
        rep.shot_processed = true;
        if (hooks_.publish_result && state_ != SessionState::kDegraded) {
            // StepOnce already tried the FIFO. A failed older retry must not
            // put JPEG work ahead of this shot's first publish attempt.
            PendingPublish current{shot, json_payload, cap_mono_ms};
            rep.shot_published = TryPublish(current);
            if (!rep.shot_published) {
                if (pending_publishes_.size() >= kMaxPendingPublishes) {
                    Log("warning", "Board v4 pending publish queue full; dropping oldest undelivered event_key=" +
                        pending_publishes_.front().shot.event_key);
                    pending_publishes_.pop_front();
                }
                pending_publishes_.push_back(std::move(current));
                Log("warning", "Board v4 transient HTTP publish failure for event_key=" + shot.event_key +
                    " (queued for retry with identical event_key, pending=" +
                    std::to_string(pending_publishes_.size()) + ")");
            }
        }
        const double total_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_shot_start).count();

        // Encode multi-frame Shot History JPEGs and run opt-in lossless dataset archival
        // strictly AFTER simulator publish so disk I/O never adds latency to live shot delivery.
        if (hooks_.publish_result && hooks_.save_images_post_publish && state_ != SessionState::kDegraded) {
            hooks_.save_images_post_publish(bundle, detected_ball_frames);
        }
        if (hooks_.archive_shot) {
            hooks_.archive_shot(bundle, det0, det1, shot, json_payload);
        }

        std::ostringstream timing_os;
        timing_os << std::fixed << std::setprecision(1)
                  << " detect_ms=" << detect_ms
                  << " spin_ms=" << spin_ms
                  << " total_ms=" << total_ms;

        std::string report_diag;
        if (bundle.report.has_value()) {
            report_diag = FormatReportTelemetry(*bundle.report);
        }
        for (const auto& reason : shot.spin_rejection_reasons) {
            report_diag += " spin_rejection=" + reason;
        }
        Log("info", "Board v4 joined shot " + shot.event_key +
            " admissible=" + std::to_string(shot.admissible) +
            " publish_eligible=" + std::to_string(shot.publish_eligible) +
            " det0=" + std::to_string(det0.size()) +
            " det1=" + std::to_string(det1.size()) +
            " matched_3d=" + std::to_string(shot.matched_stereo_points) +
            timing_os.str() +
            " reason=" + shot.reason + report_diag);
        if (state_ != SessionState::kDegraded) NotifyPowerEvent("shot", shot.event_key);
        rep.processed_shot = std::move(shot);
        rep.detail = "shot_joined_clean";
        if (cfg_.mode == SessionMode::kLiveOnce) return rep;

        // Auto-rearm cycle: reset ready streak if P6 ready gate is active, and record
        // completion time after a LIVE burst or any mat_mark_bypass shot so photodiode HPF
        // recovers and DRY bypass never busy-loops.
        if (live_mode || mat_mark_bypass) {
            last_shot_completed_ms_ = clock_ms_();
            post_shot_cooldown_logged_ = false;
        }
        ExpireReadyBallObservation();
        rep.state = state_;
        return rep;
    }

    // Non-clean join: NEVER publish a hit! Recover immediately unless shutting down or lease lost.
    const bool live_burst_fired = live_mode && bundle.report.has_value() &&
        bundle.report->strobe_mode == StrobeMode::kLive &&
        !bundle.report->scheduled_pulses.empty();
    if (live_burst_fired || mat_mark_bypass) {
        last_shot_completed_ms_ = clock_ms_();
        post_shot_cooldown_logged_ = false;
    }
    std::string non_clean_report_diag;
    if (bundle.report.has_value()) {
        non_clean_report_diag = FormatReportTelemetry(*bundle.report);
    }
    Log("warning", "Board v4 non-clean join (gen=" + std::to_string(gen) +
        " outcome=" + std::to_string(static_cast<int>(bundle.outcome)) +
        " full_reset=" + std::to_string(bundle.requires_full_stream_reset) + "): " +
        bundle.reason + non_clean_report_diag);
    if (hooks_.archive_non_clean_join) {
        hooks_.archive_non_clean_join(bundle);
    }
    rep.detail = bundle.reason;
    if (cfg_.mode == SessionMode::kLiveOnce) return rep;

    if (board_.IsLeaseLost()) {
        state_ = SessionState::kDegraded;
        rep.state = state_;
        rep.lease_lost = true;
        return rep;
    }

    if (hooks_.should_stop && hooks_.should_stop()) {
        return rep;
    }

    // Fallback if firmware's 300 s STROBE_LIVE_IDLE_TIMEOUT_MS dead-man timer disarmed LIVE
    // before host idle_sleep_sec elapsed: transition cleanly to 5% DRY sleep wake instead of
    // spinning indefinitely on verify_live_readiness.
    if (live_mode &&
        bundle.outcome == JoinOutcome::kBoardDisarmedWithoutFrames &&
        cfg_.idle_sleep_sec > 0) {
        BoardStatusSnapshot fresh_st{};
        constexpr uint8_t kStrobeLiveExitIdle = 4;      // strobe.h STROBE_LIVE_EXIT_IDLE
        constexpr uint8_t kShotDisarmArmedHoldLost = 6; // shot.h SHOT_DISARM_ARMED_HOLD_LOST
        if (board_.PollFreshStatus(fresh_st) &&
            fresh_st.reachable && !fresh_st.stale &&
            fresh_st.fault_code == 0 && !fresh_st.reconcile_required &&
            (fresh_st.strobe_live_exit == kStrobeLiveExitIdle ||
             fresh_st.shot_disarm_reason == kShotDisarmArmedHoldLost)) {
            Log("info", "Board v4 MCU exited LIVE on idle timeout (strobe_live_exit=" +
                (fresh_st.strobe_live_exit ? std::to_string(*fresh_st.strobe_live_exit) : "none") +
                ", shot_disarm_reason=" +
                (fresh_st.shot_disarm_reason ? std::to_string(*fresh_st.shot_disarm_reason) : "none") +
                "); transitioning cleanly into 5% DRY wake standby");
            (void)EnterSleepingWake(rep);
            return rep;
        }
    }

    std::string rec_err;
    if (!recover(bundle.requires_full_stream_reset, rec_err)) {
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

void BoardV4SessionController::NotifyPowerEvent(const std::string& event, const std::string& detail) const {
    if (hooks_.on_power_event) {
        hooks_.on_power_event(event, detail);
    }
}

bool BoardV4SessionController::IsIdleSleepDue(int64_t now_ms) const {
    if (cfg_.idle_sleep_sec <= 0 || !last_activity_ms_.has_value()) return false;
    const int64_t threshold_ms = static_cast<int64_t>(cfg_.idle_sleep_sec) * 1000LL;
    return (now_ms - *last_activity_ms_) >= threshold_ms;
}

bool BoardV4SessionController::EnterSleepingWake(SessionStepReport& rep) {
    const bool disarm_live = (effective_mode_ == SessionMode::kLive);
    std::string err;
    if (joiner_.IsArmed() || disarm_live) {
        if (!joiner_.DisarmCleanForSleep(disarm_live, err)) {
            ++consecutive_recovery_failures_;
            Log("error", "Board v4 sleep disarm failed: " + err);
            if (consecutive_recovery_failures_ >= std::max(1, cfg_.max_consecutive_recovery_failures) ||
                board_.IsLeaseLost()) {
                state_ = SessionState::kDegraded;
                rep.lease_lost = board_.IsLeaseLost();
            }
            rep.state = state_;
            rep.detail = "sleep_disarm_failed: " + err;
            return false;
        }
    }
    consecutive_recovery_failures_ = 0;
    ExpireReadyBallObservation();
    state_ = SessionState::kSleepingWake;
    rep.state = state_;
    rep.entered_sleep_this_step = true;
    const int sleep_duty = std::clamp(cfg_.standby_beam_duty_pct, 2, 25);
    const std::string detail =
        "Entered " + std::to_string(sleep_duty) + "% DRY wake standby after " +
        std::to_string(cfg_.idle_sleep_sec) + " s idle" +
        (disarm_live ? " (LIVE strobe disarmed)" : "");
    Log("info", "Board v4 " + detail);
    NotifyPowerEvent("enter_sleep", detail);
    rep.detail = "entered_sleeping_wake";
    return true;
}

SessionStepReport BoardV4SessionController::StepSleepingWake() {
    SessionStepReport rep{};
    rep.state = SessionState::kSleepingWake;

    if (joiner_.IsRecoveryRequired()) {
        std::string rec_err;
        if (!joiner_.RecoverAfterAmbiguity(joiner_.IsFullStreamResetRequired(), rec_err)) {
            ++consecutive_recovery_failures_;
            Log("error", "Board v4 sleep-wake recovery failed: " + rec_err);
            if (consecutive_recovery_failures_ >= std::max(1, cfg_.max_consecutive_recovery_failures) ||
                board_.IsLeaseLost()) {
                state_ = SessionState::kDegraded;
                rep.state = state_;
                rep.lease_lost = board_.IsLeaseLost();
            }
            rep.detail = "sleep_recovery_failed: " + rec_err;
            return rep;
        }
        consecutive_recovery_failures_ = 0;
        rep.recovered_this_step = true;
    }

    const int sleep_duty = std::clamp(cfg_.standby_beam_duty_pct, 2, 25);
    uint32_t gen = joiner_.ActiveGeneration();
    if (!joiner_.IsArmed()) {
        if (backend_.GetMode() != CameraOperatingMode::kSlaveTriggeredRaw8) {
            std::string cam_err;
            if (!backend_.EnterSlaveTriggeredMode(cam_err)) {
                Log("warning", "Board v4 sleep-wake EnterSlaveTriggeredMode failed: " + cam_err);
                rep.detail = "sleep_slave_mode_failed: " + cam_err;
                return rep;
            }
        }
        std::string arm_err;
        if (!joiner_.ArmNextGeneration(false, gen, arm_err, std::nullopt, sleep_duty)) {
            Log("warning", "Board v4 sleep-wake 5% DRY arm refused: " + arm_err);
            if (joiner_.IsRecoveryRequired() && !board_.IsLeaseLost()) {
                std::string rec_err;
                rep.recovered_this_step = joiner_.RecoverAfterAmbiguity(true, rec_err);
            }
            rep.lease_lost = board_.IsLeaseLost();
            if (rep.lease_lost) {
                state_ = SessionState::kDegraded;
            }
            rep.state = state_;
            rep.detail = "sleep_arm_refused: " + arm_err;
            return rep;
        }
        rep.armed_this_step = true;
        Log("info", "Board v4 armed SLEEPING_WAKE generation " + std::to_string(gen) +
            " (DRY, beam=" + std::to_string(sleep_duty) + "%)");
    }

    JoinedShotBundle bundle = joiner_.WaitAndJoinGeneration();
    rep.join_outcome = bundle.outcome;
    if (bundle.outcome == JoinOutcome::kIdleWaitSliceExpired) {
        rep.state = SessionState::kSleepingWake;
        rep.detail = "sleeping_wake_still_armed";
        return rep;
    }

    const bool clean = bundle.outcome == JoinOutcome::kJoinedClean;
    const bool wake_detected = bundle.report && bundle.report->trigger_kind == TriggerKind::kDetected &&
        bundle.report->strobe_mode == StrobeMode::kDry &&
        bundle.outcome != JoinOutcome::kBoardFaultOrSessionReset;
    if (!clean || !wake_detected) {
        if (board_.IsLeaseLost()) {
            state_ = SessionState::kDegraded;
            rep.state = state_;
            rep.lease_lost = true;
            rep.detail = bundle.reason;
            return rep;
        }
        if (hooks_.should_stop && hooks_.should_stop()) {
            return rep;
        }
        std::string rec_err;
        if (!joiner_.RecoverAfterAmbiguity(bundle.requires_full_stream_reset, rec_err)) {
            ++consecutive_recovery_failures_;
            if (consecutive_recovery_failures_ >= std::max(1, cfg_.max_consecutive_recovery_failures) ||
                board_.IsLeaseLost()) {
                state_ = SessionState::kDegraded;
                rep.state = state_;
                rep.lease_lost = board_.IsLeaseLost();
            }
            rep.detail = "sleep_post_wake_recovery_failed: " + rec_err;
            return rep;
        }
        consecutive_recovery_failures_ = 0;
        rep.recovered_this_step = true;
    }

    if (!wake_detected) {
        rep.state = SessionState::kSleepingWake;
        rep.detail = "sleep_non_wake_recovered: " + bundle.reason;
        return rep;
    }

    // Optical wake detected! Never process/publish a shot from the wake gesture
    // and never fire a strobe flash on the wake wave itself.
    last_activity_ms_ = clock_ms_();
    rep.woke_from_sleep_this_step = true;

    const int active_duty = std::clamp(cfg_.beam_duty_pct, 2, 25);

    if (effective_mode_ == SessionMode::kLive) {
        auto park = [&](const std::string& reason) {
            const std::string msg = "LIVE wake blocked (" + reason +
                "); verify OFF before restarting LIVE in /board-v4";
            Log("warning", "Board v4 " + msg);
            wake_needs_live_rearm_ = true;
            rep.wake_needs_live_rearm = true;
            rep.lease_lost = board_.IsLeaseLost();
            state_ = rep.lease_lost ? SessionState::kDegraded : SessionState::kStandby;
            rep.state = state_;
            rep.detail = "woke_from_sleep_live_rearm_failed: " + reason;
            NotifyPowerEvent("wake_live_needs_rearm", msg);
            return rep;
        };
        // A clean join retires only the joiner's arm. boardd retains shot_armed
        // and the DRY beam until disarm_shot, even when SYSTEM_READY went low.
        // Non-clean joins already performed this stop in RecoverAfterAmbiguity.
        std::string rearm_err;
        if (clean && !board_.DisarmAndVerifyIdle(rearm_err)) {
            return park("DRY wake disarm unverified: " + rearm_err);
        }
        if (board_.IsLeaseLost() || (hooks_.should_stop && hooks_.should_stop())) return rep;
        if (cfg_.wake_live_prompt_ui_only) {
            std::string duty_err;
            if (!board_.SetBeamDutyPct(active_duty, duty_err)) {
                Log("warning", "Board v4 restore active beam_duty_pct(" + std::to_string(active_duty) +
                    "%) after wake warning: " + duty_err);
            }
            wake_needs_live_rearm_ = true;
            rep.wake_needs_live_rearm = true;
            state_ = SessionState::kStandby;
            rep.state = state_;
            rep.detail = "woke_from_sleep_live_prompt_ui";
            const std::string msg =
                "Optical wake from " + std::to_string(sleep_duty) +
                "% standby; confirm Live Strobe in /board-v4 to re-arm (no auto 9 A flash)";
            Log("info", "Board v4 " + msg);
            NotifyPowerEvent("wake_live_needs_rearm", msg);
            return rep;
        }

        const double target_amps = cfg_.target_amps;
        if (!std::isfinite(target_amps) || target_amps < 2.0 || target_amps > 9.0) {
            return park("invalid calibration target");
        }
        std::ostringstream amps_os;
        amps_os << std::fixed << std::setprecision(1) << target_amps;
        const std::string rearming_msg =
            "Optical wake from " + std::to_string(sleep_duty) +
            "% standby; warm re-arming LIVE at " + amps_os.str() + " A (" +
            std::to_string(active_duty) + "% beam duty)";
        Log("info", "Board v4 " + rearming_msg);
        NotifyPowerEvent("wake_rearming", rearming_msg);

        // The heartbeat is synchronous HTTP. Stop may have arrived while it was in flight.
        if (board_.IsLeaseLost() || (hooks_.should_stop && hooks_.should_stop())) return rep;
        if (board_.RearmLiveFromSleep(target_amps, active_duty, &rearm_err)) {
            wake_needs_live_rearm_ = false;
            rep.wake_needs_live_rearm = false;
            state_ = cfg_.ready_gate.IsP6Required()
                ? SessionState::kWaitingForReadyBall
                : SessionState::kArmed;
            rep.state = state_;
            rep.detail = "woke_from_sleep_live_resumed";
            const std::string ok_msg =
                "Warm LIVE re-arm succeeded (" + amps_os.str() + " A, " +
                std::to_string(active_duty) + "% beam duty); resumed active LIVE session";
            Log("info", "Board v4 " + ok_msg);
            NotifyPowerEvent("wake_live_resumed", ok_msg);
            return rep;
        }

        // Also cover an ambiguous/malformed IPC acknowledgement after a successful
        // daemon-side arm. On transport loss boardd owns verified disconnect teardown.
        std::string off_err;
        if (!board_.IsLeaseLost() && !board_.DisarmLiveForSleep(off_err)) {
            rearm_err += "; OFF unverified: " + off_err;
        }
        return park(rearm_err.empty() ? "unknown error" : rearm_err);
    }

    std::string duty_err;
    if (!board_.SetBeamDutyPct(active_duty, duty_err)) {
        Log("warning", "Board v4 restore active beam_duty_pct(" + std::to_string(active_duty) +
            "%) after wake warning: " + duty_err);
    }

    state_ = cfg_.ready_gate.IsP6Required()
        ? SessionState::kWaitingForReadyBall
        : SessionState::kArmed;
    rep.state = state_;
    rep.detail = "woke_from_sleep_dry_resumed";
    const std::string msg =
        "Optical wake from " + std::to_string(sleep_duty) +
        "% standby; resumed active session at " + std::to_string(active_duty) + "% beam duty";
    Log("info", "Board v4 " + msg);
    NotifyPowerEvent("wake_dry_resumed", msg);
    return rep;
}

void BoardV4SessionController::Stop() {
    std::string err;
    bool can_flush = !board_.IsLeaseLost() && state_ != SessionState::kDegraded;
    if (!board_.IsLeaseLost()) {
        if (effective_mode_ != SessionMode::kStandby || joiner_.IsRecoveryRequired() || joiner_.IsArmed()) {
            if (!board_.DisarmAndVerifyIdle(err)) {
                Log("warning", "Board v4 stop disarm warning: " + err);
                can_flush = false;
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
    last_shot_completed_ms_.reset();
    post_shot_cooldown_logged_ = false;
    if (cfg_.mode != SessionMode::kLiveOnce || can_flush) (void)FlushPendingPublishes();
}

}  // namespace golf_sim::v4
