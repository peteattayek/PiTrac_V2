/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_shot_session.hpp"

#include "v4_classical_ball_detector.hpp"
#include <mutex>
#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace golf_sim::v4 {

namespace {

constexpr size_t kMaxPendingPublishes = 32;
constexpr double kGolfBallRadiusM = 0.021335;

bool FindBestStereoBall3D(
    const StereoRigCalibration& rig,
    const std::vector<BallDetection2D>& det0,
    const std::vector<BallDetection2D>& det1,
    double max_sampson_px,
    double max_reproj_px,
    bool require_mat_plane,
    Vec3d& pt_world_out,
    double z_mat_m = 0.0) {
    if (!rig.world_registered || !rig.cam0.validated || !rig.cam1.validated ||
        det0.empty() || det1.empty()) {
        return false;
    }
    const double f0_px = 0.5 * (rig.cam0.fx + rig.cam0.fy);
    const double f1_px = 0.5 * (rig.cam1.fx + rig.cam1.fy);
    if (!std::isfinite(f0_px) || f0_px <= 1.0 || !std::isfinite(f1_px) || f1_px <= 1.0) {
        return false;
    }
    double best_sampson = std::numeric_limits<double>::infinity();
    bool found = false;
    for (const auto& d0 : det0) {
        for (const auto& d1 : det1) {
            const TriangulatedPoint tp = TriangulateStereoPoint(
                rig,
                Vec2d{d0.cx_px, d0.cy_px},
                Vec2d{d1.cx_px, d1.cy_px},
                TriangulationMode::kIdealPixel,
                max_sampson_px,
                max_reproj_px);
            if (!tp.valid) continue;
            const double z0 = tp.point_cam0_m[2];
            const double z1 = tp.point_cam1_m[2];
            if (z0 < 0.18 || z0 > 0.85 || z1 < 0.18 || z1 > 0.85) continue;
            const double r_exp0 = f0_px * kGolfBallRadiusM / z0;
            const double r_exp1 = f1_px * kGolfBallRadiusM / z1;
            if (r_exp0 <= 0.0 || r_exp1 <= 0.0) continue;
            const double rat0 = d0.radius_px / r_exp0;
            const double rat1 = d1.radius_px / r_exp1;
            if (!(rat0 >= 0.74 && rat0 <= 1.30 && rat1 >= 0.74 && rat1 <= 1.30)) continue;
            if (require_mat_plane &&
                (!std::isfinite(z_mat_m) ||
                 std::abs(tp.point_world_m[2] - (z_mat_m + kGolfBallRadiusM)) > 0.080)) {
                continue;
            }
            if (tp.sampson_px < best_sampson) {
                best_sampson = tp.sampson_px;
                pt_world_out = tp.point_world_m;
                found = true;
            }
        }
    }
    return found;
}

double Vec3DistMm(const Vec3d& a, const Vec3d& b) {
    const double dx = a[0] - b[0];
    const double dy = a[1] - b[1];
    const double dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0;
}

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

bool ReadyBallGateConfig::ApplyCam0HeightEnvironment(const char* cam0_height_env) {
    if (!cam0_height_env || *cam0_height_env == '\0') {
        return true;
    }
    const char* p = cam0_height_env;
    while (*p != '\0' && std::isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    if (*p == '\0') {
        return false;
    }
    char* endp = nullptr;
    const double parsed = std::strtod(p, &endp);
    if (endp == p) {
        return false;
    }
    while (*endp != '\0' && std::isspace(static_cast<unsigned char>(*endp))) {
        ++endp;
    }
    if (*endp != '\0' || !std::isfinite(parsed) ||
        parsed < kMinCam0HeightAboveMatM || parsed > kMaxCam0HeightAboveMatM) {
        return false;
    }
    cam0_height_above_mat_m = parsed;
    return true;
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
    if (active_play_mode_ == EffectivePlayMode::kPutt && effective_mode_ != SessionMode::kStandby) {
        state_ = SessionState::kArmed;
        return;
    }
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
    active_play_mode_ = EffectivePlayMode::kFullSwing;
    active_trigger_mode_ = st.live_trigger_mode == "mic_putter"
        ? LiveTriggerMode::kMicPutter : LiveTriggerMode::kOpticalShort;
    last_play_mode_poll_ms_.reset();
    // Only inhibit arming before the first poll if the MCU is already in mic_putter
    // (disagreeing with default kFullSwing); otherwise fail safe to unchanged on poll outage.
    play_mode_pending_ = (active_trigger_mode_ != LiveTriggerMode::kOpticalShort);
    trigger_mode_uncertain_ = false;
    putt_rest_world_m_.reset();
    putt_rest_locked_ms_.reset();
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

    // SW-1 Play Mode polling (full_swing <-> putt) without strobe recalibration.
    if (hooks_.poll_play_mode && cfg_.mode != SessionMode::kLiveOnce) {
        if (PollAndApplyPlayModeChange(rep)) {
            return rep;
        }
    }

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

bool BoardV4SessionController::PollAndApplyPlayModeChange(SessionStepReport& rep) {
    if (!hooks_.poll_play_mode) return false;
    const int64_t now_ms = clock_ms_();
    const int64_t interval_ms = std::max<int64_t>(0, cfg_.play_mode_poll_interval_ms);
    if (last_play_mode_poll_ms_.has_value() && (now_ms - *last_play_mode_poll_ms_) < interval_ms) {
        return play_mode_pending_;
    }
    last_play_mode_poll_ms_ = now_ms;
    const std::optional<EffectivePlayMode> polled = hooks_.poll_play_mode();
    if (!polled.has_value()) {
        return play_mode_pending_;
    }
    const EffectivePlayMode desired = *polled;
    const LiveTriggerMode want_trig =
        (desired == EffectivePlayMode::kPutt) ? LiveTriggerMode::kMicPutter : LiveTriggerMode::kOpticalShort;
    if (desired == active_play_mode_ && want_trig == active_trigger_mode_ && !trigger_mode_uncertain_) {
        play_mode_pending_ = false;
        return false;
    }

    play_mode_pending_ = true;
    // Disarm MCU shot cleanly without tearing down calibrated strobe live.
    if (joiner_.IsArmed()) {
        std::string disarm_err;
        if (!joiner_.RecoverAfterAmbiguity(false, disarm_err)) {
            Log("warning", "Board v4 play-mode switch disarm failed (staying in current mode): " + disarm_err);
            rep.state = state_;
            rep.lease_lost = board_.IsLeaseLost();
            if (rep.lease_lost) {
                state_ = SessionState::kDegraded;
                rep.state = state_;
            }
            rep.detail = "play_mode_switch_disarm_failed: " + disarm_err;
            return true;
        }
    }

    putt_rest_world_m_.reset();
    putt_rest_locked_ms_.reset();
    std::string trig_err;
    if (!board_.SetLiveTriggerMode(want_trig, trig_err)) {
        trigger_mode_uncertain_ = true;
        Log("warning", "Board v4 SetLiveTriggerMode failed (arm inhibited): " + trig_err);
        rep.state = state_;
        rep.lease_lost = board_.IsLeaseLost();
        if (rep.lease_lost) {
            state_ = SessionState::kDegraded;
            rep.state = state_;
        }
        rep.detail = "play_mode_switch_refused: " + trig_err;
        return true;
    }

    active_play_mode_ = desired;
    active_trigger_mode_ = want_trig;
    trigger_mode_uncertain_ = false;
    play_mode_pending_ = false;
    last_activity_ms_ = clock_ms_();
    if (desired == EffectivePlayMode::kPutt) {
        ready_streak_ = 0;
        last_ready_frame_ms_.reset();
        ready_confirmed_ms_.reset();
        state_ = SessionState::kArmed;
        Log("info", "Board v4 switched play mode -> PUTT (mic_putter, beam=off) with zero strobe recalibration");
        rep.detail = "switched_to_putt_mode";
    } else {
        ExpireReadyBallObservation();
        Log("info", "Board v4 switched play mode -> FULL_SWING (optical_short) with zero strobe recalibration");
        rep.detail = "switched_to_full_swing_mode";
    }
    rep.state = state_;
    return true;
}

bool BoardV4SessionController::TryAcquirePuttRestingBallLock(bool live_mode, SessionStepReport& rep) {
    if (!live_mode) {
        // Never fire live strobe probe flashes in DRY mode.
        return true;
    }
    const int64_t now_ms = clock_ms_();
    if (putt_rest_world_m_.has_value() && putt_rest_locked_ms_.has_value()) {
        if ((now_ms - *putt_rest_locked_ms_) >= std::max<int64_t>(1000, cfg_.putt_rest_lock_ttl_ms)) {
            Log("info", "Board v4 Putt Mode resting-ball lock expired; re-verifying ball via probe");
            putt_rest_world_m_.reset();
            putt_rest_locked_ms_.reset();
        }
    }
    if (putt_rest_world_m_.has_value()) {
        // Resting ball already locked: stop probing immediately and arm mic_putter.
        return true;
    }

    if (IsIdleSleepDue(now_ms)) {
        (void)EnterSleepingWake(rep);
        return false;
    }

    if (putt_probe_not_before_ms_.has_value() && now_ms < *putt_probe_not_before_ms_) {
        rep.state = state_;
        rep.detail = "putt_probe_rate_limit_wait";
        return false;
    }
    if (last_putt_probe_ms_.has_value() &&
        (now_ms - *last_putt_probe_ms_) < std::max<int64_t>(1600, cfg_.putt_probe_interval_ms)) {
        rep.state = state_;
        rep.detail = "putt_probe_cooldown";
        return false;
    }

    bool attested = false;
    std::string att_detail;
    if (!board_.VerifyLiveReadiness(attested, att_detail) || !attested) {
        rep.state = state_;
        rep.lease_lost = board_.IsLeaseLost();
        if (rep.lease_lost) {
            state_ = SessionState::kDegraded;
            rep.state = state_;
        }
        rep.detail = "live_not_attested: " + att_detail;
        return false;
    }

    if (backend_.GetMode() != CameraOperatingMode::kSlaveTriggeredRaw8) {
        std::string cam_err;
        if (!backend_.EnterSlaveTriggeredMode(cam_err)) {
            Log("error", "Board v4 Putt Mode probe EnterSlaveTriggeredMode failed: " + cam_err);
            rep.state = state_;
            rep.detail = "slave_mode_failed: " + cam_err;
            return false;
        }
    }

    uint32_t wait_ms = 0;
    const uint32_t width_us = std::clamp<uint32_t>(cfg_.putt_probe_width_us, 10u, 15u);
    JoinedShotBundle probe = joiner_.FireAndJoinProbe(width_us, wait_ms);
    const int64_t after_ms = clock_ms_();
    last_putt_probe_ms_ = after_ms;

    if (wait_ms > 0u) {
        putt_probe_not_before_ms_ = after_ms + static_cast<int64_t>(wait_ms);
        rep.state = state_;
        rep.detail = "putt_probe_rate_limited_" + std::to_string(wait_ms) + "ms";
        return false;
    }
    putt_probe_not_before_ms_.reset();

    if (probe.outcome != JoinOutcome::kJoinedClean ||
        !probe.cam0_frame.has_value() || !probe.cam1_frame.has_value()) {
        Log("warning", "Board v4 Putt Mode resting-ball probe did not join cleanly: " + probe.reason);
        rep.state = state_;
        rep.lease_lost = board_.IsLeaseLost();
        if (rep.lease_lost) {
            state_ = SessionState::kDegraded;
            rep.state = state_;
        }
        rep.detail = "putt_probe_failed: " + probe.reason;
        return false;
    }

    if (!hooks_.detect_balls) {
        rep.state = state_;
        rep.detail = "putt_probe_no_detector";
        return false;
    }
    const auto det0 = hooks_.detect_balls(CameraRole::kCam0, *probe.cam0_frame);
    const auto det1 = hooks_.detect_balls(CameraRole::kCam1, *probe.cam1_frame);
    const double z_mat_m =
        (rig_.world_registered && std::isfinite(rig_.t_world_cam0[2]) &&
         std::isfinite(cfg_.ready_gate.cam0_height_above_mat_m))
            ? (rig_.t_world_cam0[2] - cfg_.ready_gate.cam0_height_above_mat_m)
            : 0.0;
    Vec3d pt_world{};
    if (FindBestStereoBall3D(
            rig_, det0, det1,
            cfg_.pipeline_cfg.max_sampson_px, cfg_.pipeline_cfg.max_reproj_px,
            /*require_mat_plane=*/true, pt_world, z_mat_m)) {
        putt_rest_world_m_ = pt_world;
        putt_rest_locked_ms_ = after_ms;
        last_activity_ms_ = after_ms;
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(4)
            << "Board v4 Putt Mode resting-ball 3D lock acquired at ("
            << pt_world[0] << ", " << pt_world[1] << ", " << pt_world[2]
            << ") m — stopping probe flashes and arming mic_putter";
        Log("info", oss.str());
        return true;
    }

    rep.state = state_;
    rep.detail = "putt_probe_no_ball";
    return false;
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
    const bool in_putt_mode = (active_play_mode_ == EffectivePlayMode::kPutt);
    uint32_t gen = joiner_.ActiveGeneration();

    // Only check ready-ball expiry, attest live, switch to slave, and arm when NOT already
    // cleanly armed (an idle wait slice expiry keeps the MCU armed for >15 s golfer addresses!).
    if (!joiner_.IsArmed()) {
        // 1b. Expire stale ready-ball observation if arming was delayed past TTL (Full Swing only).
        if (!in_putt_mode && cfg_.ready_gate.IsP6Required() && ready_confirmed_ms_.has_value()) {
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
        // A trigger change must not erase the preceding burst's cooldown.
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

        // 1d. SW-1 Putt Mode resting-ball stereo lock (low-rate probe, stops immediately once locked!).
        if (in_putt_mode) {
            if (!TryAcquirePuttRestingBallLock(live_mode, rep)) {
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
        if (!in_putt_mode && cfg_.ready_gate.IsP6Required()) {
            if (!ready_confirmed_ms_) {
                ExpireReadyBallObservation();
                rep.state = state_;
                return rep;
            }
            ready_until = *ready_confirmed_ms_ + cfg_.ready_gate.ready_observation_ttl_ms;
        }
        const int clamped_duty = std::clamp(cfg_.beam_duty_pct, 2, 25);
        // In Putt Mode (mic_putter), pass beam_duty_pct=0 so boardd keeps beam OFF!
        // For DRY full-swing, pass beam_duty_pct (boardd applies `beam duty N` before `beam on`).
        // For LIVE full-swing, pass explicit beam_duty_pct whenever a reduced duty (< 25%) is requested
        // so boardd refuses unverified duty sweeps; for default 25%, omit explicit override.
        const std::optional<int> req_duty = in_putt_mode
            ? std::optional<int>(0)
            : ((!live_mode || clamped_duty != 25 || cfg_.mode == SessionMode::kLiveOnce)
                   ? std::optional<int>(clamped_duty)
                   : std::nullopt);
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
            (live_mode ? "LIVE" : "DRY") + (in_putt_mode ? ", mic_putter beam=off" : "") + ")");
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
        auto retire_post_shot_arm = [&]() {
            // A completed shot retires the joiner's generation, not boardd's arm/beam
            // obligation. Verify IDLE strictly AFTER publish (zero publish latency cost)
            // and before the next step can probe or switch play mode. Leaves LIVE strobe intact.
            if (hooks_.poll_play_mode && cfg_.mode != SessionMode::kLiveOnce) {
                std::string stop_err;
                if (!joiner_.DisarmCleanForSleep(false, stop_err)) {
                    Log("error", "Board v4 post-shot IDLE not verified: " + stop_err);
                }
            }
        };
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
        auto detect_yolo = [&](CameraRole role, uint8_t fi, const RawFrame& work) {
            if (do_bg_sub && hooks_.detect_balls_with_bg) {
                const RawFrame* raw = bundle.GetCamFrame(role, fi);
                const RawFrame* bg = bundle.GetCamFrame(role, *bundle.BgFrameIndex());
                if (raw && bg && raw->valid && bg->valid && (!HasValidRaw12(*raw) || HasValidRaw12(*bg))) {
                    const auto& report = *bundle.report;
                    const double scale = ComputeBgSubtractionScale(fi, report.hold0_us, report.hold_rest_us);
                    return hooks_.detect_balls_with_bg(role, work, *raw, *bg, scale);
                }
            }
            return hooks_.detect_balls(role, work);
        };
        auto run_yolo_frames = [&](const std::vector<uint8_t>& frame_indices,
                                   std::vector<BallDetection2D>& out0,
                                   std::vector<BallDetection2D>& out1) {
            if (!hooks_.detect_balls) return;
            for (uint8_t fi : frame_indices) {
                if (const RawFrame* f0 = work_bundle.GetCamFrame(CameraRole::kCam0, fi)) {
                    auto fd0 = detect_yolo(CameraRole::kCam0, fi, *f0);
                    for (auto& d : fd0) {
                        d.frame_index = fi;
                        out0.push_back(std::move(d));
                    }
                }
                if (const RawFrame* f1 = work_bundle.GetCamFrame(CameraRole::kCam1, fi)) {
                    auto fd1 = detect_yolo(CameraRole::kCam1, fi, *f1);
                    for (auto& d : fd1) {
                        d.frame_index = fi;
                        out1.push_back(std::move(d));
                    }
                }
            }
        };

        // Hybrid/Classical/YOLO detection dispatch: run hardened st >= 2 classical strobe_bg
        // when eligible; in hybrid mode, fall back to YOLO26 if < 2 frames have stereo pairs.
        if (hooks_.take_stage1_refine_ms) {
            (void)hooks_.take_stage1_refine_ms();
        }
        const bool allow_classical =
            cfg_.pipeline_cfg.enable_classical_strobe_bg &&
            cfg_.pipeline_cfg.detector_mode != DetectorMode::kYolo;
        const bool allow_yolo_fallback =
            (cfg_.pipeline_cfg.detector_mode == DetectorMode::kHybrid);
        bool putt_stationary_shortcircuit = false;
        bool used_yolo = false;
        bool classical_unavailable = false;
        if (allow_classical &&
            hooks_.detect_balls_classical &&
            CanRunClassicalStrobeBg(bundle)) {
            const bool detected = hooks_.detect_balls_classical(bundle, work_bundle, det0, det1);
            const size_t stereo_frames = detected ? CountStereoConsistentBallFrames(det0, det1) : 0u;
            if (allow_yolo_fallback && stereo_frames < 2u) {
                Log("info", "classical strobe_bg found <2 stereo frames (" +
                    std::to_string(stereo_frames) + "); falling back to YOLO26");
                det0.clear();
                det1.clear();
                used_yolo = true;
                if (in_putt_mode && stereo_frames == 0u && strobe_frames.size() >= 2u && hooks_.detect_balls) {
                    // Only matching stationary endpoints can skip the interior.
                    // A missed f0 and a ball outside the last frame do not prove an empty burst.
                    const uint8_t fi_first = strobe_frames.front();
                    const uint8_t fi_last = strobe_frames.back();
                    run_yolo_frames({fi_first, fi_last}, det0, det1);

                    std::vector<BallDetection2D> f0_d0, f0_d1, fl_d0, fl_d1;
                    for (const auto& d : det0) {
                        if (d.frame_index == fi_first) f0_d0.push_back(d);
                        else if (d.frame_index == fi_last) fl_d0.push_back(d);
                    }
                    for (const auto& d : det1) {
                        if (d.frame_index == fi_first) f0_d1.push_back(d);
                        else if (d.frame_index == fi_last) fl_d1.push_back(d);
                    }
                    Vec3d p_first{}, p_last{};
                    const bool ok_first = FindBestStereoBall3D(
                        rig_, f0_d0, f0_d1, cfg_.pipeline_cfg.max_sampson_px, cfg_.pipeline_cfg.max_reproj_px, false, p_first);
                    const bool ok_last = FindBestStereoBall3D(
                        rig_, fl_d0, fl_d1, cfg_.pipeline_cfg.max_sampson_px, cfg_.pipeline_cfg.max_reproj_px, false, p_last);
                    const double thr_mm = cfg_.putt_no_movement_threshold_mm;
                    if (ok_first && ok_last &&
                               Vec3DistMm(p_first, p_last) < thr_mm &&
                               (!putt_rest_world_m_.has_value() ||
                                (Vec3DistMm(p_first, *putt_rest_world_m_) < thr_mm &&
                                 Vec3DistMm(p_last, *putt_rest_world_m_) < thr_mm))) {
                        putt_stationary_shortcircuit = true;
                    } else {
                        std::vector<uint8_t> mid_frames;
                        mid_frames.reserve(strobe_frames.size() > 2u ? strobe_frames.size() - 2u : 0u);
                        for (size_t k = 1u; k + 1u < strobe_frames.size(); ++k) {
                            mid_frames.push_back(strobe_frames[k]);
                        }
                        run_yolo_frames(mid_frames, det0, det1);
                    }
                } else {
                    run_yolo_frames(strobe_frames, det0, det1);
                }
            }
        } else {
            if (allow_classical && cfg_.pipeline_cfg.detector_mode == DetectorMode::kClassical) {
                // An unsupported burst is not a YOLO measurement or an empty putt.
                classical_unavailable = true;
            } else {
                used_yolo = true;
                run_yolo_frames(strobe_frames, det0, det1);
            }
        }
        double detect_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_detect_start).count();

        // SW-1 Putt Mode NO_MOVEMENT & empty-frame discard (practice strokes / floor bumps / mic false triggers).
        if (in_putt_mode && !classical_unavailable) {
            std::vector<Vec3d> putt_pts;
            for (uint8_t fi : strobe_frames) {
                std::vector<BallDetection2D> fd0, fd1;
                for (const auto& d : det0) if (d.frame_index == fi) fd0.push_back(d);
                for (const auto& d : det1) if (d.frame_index == fi) fd1.push_back(d);
                Vec3d pt{};
                if (FindBestStereoBall3D(
                        rig_, fd0, fd1,
                        cfg_.pipeline_cfg.max_sampson_px, cfg_.pipeline_cfg.max_reproj_px,
                        false, pt)) {
                    putt_pts.push_back(pt);
                }
            }
            double max_disp_mm = 0.0;
            for (size_t i = 0; i < putt_pts.size(); ++i) {
                if (i > 0u) {
                    max_disp_mm = std::max(max_disp_mm, Vec3DistMm(putt_pts[i], putt_pts[0]));
                }
                if (putt_rest_world_m_.has_value()) {
                    max_disp_mm = std::max(max_disp_mm, Vec3DistMm(putt_pts[i], *putt_rest_world_m_));
                }
            }
            const bool is_no_movement =
                putt_stationary_shortcircuit ||
                (!putt_pts.empty() && max_disp_mm < cfg_.putt_no_movement_threshold_mm);
            const bool is_empty_trigger = putt_pts.empty() && det0.empty() && det1.empty();

            if (is_no_movement || is_empty_trigger) {
                V2ProcessedShot discard{};
                discard.admissible = false;
                discard.publish_eligible = false;
                discard.event_key = bundle.event_key;
                discard.trigger_kind = bundle.trigger_kind;
                discard.strobe_mode = bundle.strobe_mode;
                discard.is_putt_mode = true;
                discard.resting_ball_world_m = putt_rest_world_m_;
                discard.session_id = session_id_;
                discard.captured_unix_ms = cap_unix_ms;
                discard.captured_utc = FormatUtcIso8601(cap_unix_ms);
                discard.reason = is_no_movement ? "NO_MOVEMENT" : "PUTT_EMPTY_TRIGGER";
                const std::string discard_json = SerializeShotResultJson(discard);
                if (hooks_.archive_shot) {
                    hooks_.archive_shot(bundle, det0, det1, discard, discard_json);
                }
                ++shots_processed_;
                rep.shot_processed = true;
                rep.shot_published = false;
                rep.processed_shot = discard;
                if (live_mode || mat_mark_bypass) {
                    last_shot_completed_ms_ = clock_ms_();
                    post_shot_cooldown_logged_ = false;
                }
                if (is_no_movement) {
                    // Retain the resting lock across cooldown; no new probe is needed.
                    if (!putt_rest_world_m_.has_value() && !putt_pts.empty()) {
                        putt_rest_world_m_ = putt_pts.front();
                    }
                    if (putt_rest_world_m_.has_value()) {
                        putt_rest_locked_ms_ = clock_ms_();
                    }
                    std::ostringstream oss;
                    oss << std::fixed << std::setprecision(1)
                        << "Board v4 Putt Mode NO_MOVEMENT discarded (max_disp=" << max_disp_mm
                        << " mm < " << cfg_.putt_no_movement_threshold_mm
                        << " mm, detect_ms=" << detect_ms << "); retaining resting lock and re-arming mic_putter";
                    Log("info", oss.str());
                    rep.detail = "putt_no_movement_discarded";
                } else {
                    putt_rest_world_m_.reset();
                    putt_rest_locked_ms_.reset();
                    Log("info", "Board v4 Putt Mode empty trigger discarded (0 balls detected); re-verifying resting ball");
                    rep.detail = "putt_empty_trigger_discarded";
                }
                retire_post_shot_arm();
                rep.state = SessionState::kArmed;
                return rep;
            }
        }

        struct SpinWallTimer {
            std::mutex mu;
            int active = 0;
            std::chrono::steady_clock::time_point t0{};
            double total_ms = 0.0;
            struct Guard {
                SpinWallTimer& t;
                explicit Guard(SpinWallTimer& timer) : t(timer) {
                    std::lock_guard<std::mutex> lk(t.mu);
                    if (t.active++ == 0) t.t0 = std::chrono::steady_clock::now();
                }
                ~Guard() {
                    std::lock_guard<std::mutex> lk(t.mu);
                    if (--t.active == 0) {
                        t.total_ms += std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t.t0).count();
                    }
                }
            };
        };
        SpinWallTimer spin_timer;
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
                SpinWallTimer::Guard g(spin_timer);
                return raw_spin_cb(role, d1, d2, v1_deg, v2_deg, spin_hint);
            };
        } else if (hooks_.spin_predict_on_bundle) {
            spin_cb = [&](CameraRole role,
                          const BallDetection2D& d1,
                          const BallDetection2D& d2,
                          const Vec3d& v1_deg,
                          const Vec3d& v2_deg,
                          const SpinShotHint& spin_hint) {
                SpinWallTimer::Guard g(spin_timer);
                return hooks_.spin_predict_on_bundle(work_bundle, role, d1, d2, v1_deg, v2_deg, spin_hint);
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
                SpinWallTimer::Guard g(spin_timer);
                return hooks_.spin_wide_fallback_on_bundle(
                    work_bundle, role, d1, d2, v1_deg, v2_deg, seed_R_mid, spin_hint);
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
                SpinWallTimer::Guard g(spin_timer);
                return hooks_.spin_uniqueness_on_bundle(
                    work_bundle, role, d1, d2, v1_deg, v2_deg, cand_R_mid, cand_score, spin_hint);
            };
        }
        if (hooks_.spin_batch_score_on_bundle) {
            spin_extra_cbs.spin_batch_score_fn = [&](CameraRole role,
                                                     const BallDetection2D& d1,
                                                     const BallDetection2D& d2,
                                                     const Vec3d& v1_deg,
                                                     const Vec3d& v2_deg,
                                                     const std::vector<Mat3d>& R_mid_cands) {
                SpinWallTimer::Guard g(spin_timer);
                return hooks_.spin_batch_score_on_bundle(
                    work_bundle, role, d1, d2, v1_deg, v2_deg, R_mid_cands);
            };
        }

        V2ShotPipelineConfig shot_pcfg = cfg_.pipeline_cfg;
        shot_pcfg.is_putt_mode = in_putt_mode;
        shot_pcfg.resting_ball_world_m = in_putt_mode ? putt_rest_world_m_ : std::nullopt;
        const size_t n_sched_pulses = bundle.report ? bundle.report->scheduled_pulses.size() : 0u;
        bool skipped_classical_spin = false;
        V2ShotPipelineConfig first_pcfg = shot_pcfg;
        if (allow_yolo_fallback && !used_yolo && hooks_.detect_balls && strobe_frames.size() == 2u) {
            first_pcfg.skip_spin_if = [&](const V2ProcessedShot& s) {
                const bool need_fb = ShouldAttemptPostPipelineYoloFallback(
                    s, strobe_frames.size(), n_sched_pulses);
                if (need_fb) skipped_classical_spin = true;
                return need_fb;
            };
        }
        V2ProcessedShot shot = ProcessJoinedShotBundle(
            bundle, rig_, det0, det1, first_pcfg, spin_cb, {}, spin_wide_cb, spin_extra_cbs);
        if (classical_unavailable) shot.reason = "CLASSICAL_STROBE_BG_UNAVAILABLE";
        // Honest fallback latency accounting: accumulate Stage-2 refiner and Zero-ML spin ms
        // across ALL attempted detector passes (including early & unsuccessful fallbacks).
        double total_s2_ref_ms = shot.refine_stage2_ms;
        double total_zspin_ms = shot.spin_solve_ms;

        // Post-pipeline Hybrid safety net: run YOLO26 and promote when YOLO strictly
        // improves the outcome (or vetoes a steep-downward D001 bounce).
        if (allow_yolo_fallback && !used_yolo && hooks_.detect_balls &&
            ShouldAttemptPostPipelineYoloFallback(shot, strobe_frames.size(), n_sched_pulses)) {
            Log("info", "classical strobe_bg post-pipeline fallback triggered (admissible=" +
                std::to_string(shot.admissible) + " publish_eligible=" +
                std::to_string(shot.publish_eligible) + " matched_3d=" +
                std::to_string(shot.matched_stereo_points) + "); running YOLO26");
            const auto t_fb_det0 = std::chrono::steady_clock::now();
            std::vector<BallDetection2D> yolo_det0, yolo_det1;
            run_yolo_frames(strobe_frames, yolo_det0, yolo_det1);
            detect_ms += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t_fb_det0).count();
            V2ProcessedShot yolo_shot = ProcessJoinedShotBundle(
                bundle, rig_, yolo_det0, yolo_det1, shot_pcfg, spin_cb, {}, spin_wide_cb, spin_extra_cbs);
            total_s2_ref_ms += yolo_shot.refine_stage2_ms;
            total_zspin_ms += yolo_shot.spin_solve_ms;
            if (ShouldPromoteYoloFallbackShot(shot, yolo_shot, strobe_frames.size(), n_sched_pulses)) {
                Log("info", "classical strobe_bg post-pipeline YOLO26 fallback promoted (admissible=" +
                    std::to_string(yolo_shot.admissible) + " publish_eligible=" +
                    std::to_string(yolo_shot.publish_eligible) + " matched_3d=" +
                    std::to_string(yolo_shot.matched_stereo_points) + ")");
                det0 = std::move(yolo_det0);
                det1 = std::move(yolo_det1);
                shot = std::move(yolo_shot);
            } else {
                if (skipped_classical_spin && shot.admissible) {
                    shot = ProcessJoinedShotBundle(
                        bundle, rig_, det0, det1, shot_pcfg, spin_cb, {}, spin_wide_cb, spin_extra_cbs);
                    total_s2_ref_ms += shot.refine_stage2_ms;
                    total_zspin_ms += shot.spin_solve_ms;
                }
                Log("info", "classical strobe_bg post-pipeline YOLO26 fallback did not improve outcome; keeping classical result");
            }
        }
        const double total_s1_ref_ms = hooks_.take_stage1_refine_ms ? hooks_.take_stage1_refine_ms() : 0.0;
        shot.refine_stage2_ms = total_s2_ref_ms;
        shot.spin_solve_ms = total_zspin_ms;

        // Plan Shot History filenames AFTER any post-pipeline YOLO fallback completes (so DB lists
        // the final winning detector's ball-bearing frames, with full-frame fallback on 0 dets)
        // and strictly BEFORE publish_result; JPEG encoding in save_images_post_publish stays
        // strictly AFTER publish_result (zero publish latency impact).
        const std::vector<uint8_t> detected_ball_frames =
            CollectDetectedBallFrameIndices(bundle, det0, det1);
        std::vector<std::string> images;
        if (hooks_.save_images && state_ != SessionState::kDegraded) {
            images = hooks_.save_images(bundle, detected_ball_frames);
        }
        shot.images = std::move(images);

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
        retire_post_shot_arm();

        const double spin_ms = spin_timer.total_ms + total_zspin_ms;
        std::ostringstream timing_os;
        timing_os << std::fixed << std::setprecision(1)
                  << " detect_ms=" << detect_ms
                  << " s1_ref_ms=" << total_s1_ref_ms
                  << " s2_ref_ms=" << total_s2_ref_ms
                  << " ref_ms=" << (total_s1_ref_ms + total_s2_ref_ms)
                  << " spin_ms=" << spin_ms
                  << " total_ms=" << total_ms;
        if (shot.v_first_image_mps.has_value() && shot.v_impact_mps.has_value()) {
            timing_os << std::setprecision(3)
                      << " v_f0=" << *shot.v_first_image_mps
                      << " v_impact=" << *shot.v_impact_mps;
        }
        if (shot.putt_roll_spin_ratio.has_value()) {
            timing_os << std::setprecision(3)
                      << " putt_roll_spin_ratio=" << *shot.putt_roll_spin_ratio;
        }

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

        // Auto-rearm cycle: after a real moving putt, clear resting-ball lock so the next ball
        // is verified via probe before re-arming mic_putter. For full swing, reset ready streak
        // and record completion time so photodiode HPF recovers and DRY bypass never busy-loops.
        if (in_putt_mode) {
            putt_rest_world_m_.reset();
            putt_rest_locked_ms_.reset();
        }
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
    last_play_mode_poll_ms_.reset();
    play_mode_pending_ = true;
    putt_rest_world_m_.reset();
    putt_rest_locked_ms_.reset();
    if (active_trigger_mode_ == LiveTriggerMode::kMicPutter) {
        std::string trig_err;
        if (board_.SetLiveTriggerMode(LiveTriggerMode::kOpticalShort, trig_err)) {
            active_trigger_mode_ = LiveTriggerMode::kOpticalShort;
        } else {
            state_ = SessionState::kDegraded;
            rep.state = state_;
            rep.lease_lost = board_.IsLeaseLost();
            rep.detail = "sleep_trigger_restore_failed: " + trig_err;
            Log("error", rep.detail);
            return false;
        }
    }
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
