/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v2_shot_pipeline.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>

namespace golf_sim::v4 {

namespace {

std::string JsonEscapeStr(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

const char* TriggerKindToStr(TriggerKind k) {
    switch (k) {
        case TriggerKind::kDetected: return "DETECTED";
        case TriggerKind::kTest:     return "TEST";
        case TriggerKind::kDark:     return "DARK";
    }
    return "TEST";
}

const char* StrobeModeToStr(StrobeMode m) {
    return (m == StrobeMode::kLive) ? "LIVE" : "DRY";
}

const char* ReconModeToStr(ReconstructionMode m) {
    return (m == ReconstructionMode::kStereo) ? "STEREO" : "MONO_ESTIMATE";
}

Vec2d ToNativeUv(const BallDetection2D& d, const CameraIntrinsics& intr) {
    Vec2d uv = {d.cx_px, d.cy_px};
    if (d.display_rotated_180) {
        uv = DisplayRotated180ToNative(uv, intr.width, intr.height);
    }
    return uv;
}

double CircleOverlapFraction(const BallDetection2D& a, const BallDetection2D& b) {
    const double dx = b.cx_px - a.cx_px;
    const double dy = b.cy_px - a.cy_px;
    const double dist = std::hypot(dx, dy);
    const double rsum = a.radius_px + b.radius_px;
    if (rsum <= 1e-6 || dist >= rsum) return 0.0;
    return std::clamp((rsum - dist) / rsum, 0.0, 1.0);
}

struct MatchedStereoObs {
    size_t idx0 = 0;
    size_t idx1 = 0;
    TriangulatedPoint pt{};
};

}  // namespace

V2ProcessedShot ProcessJoinedShotBundle(
    const JoinedShotBundle& bundle,
    const StereoRigCalibration& rig,
    const std::vector<BallDetection2D>& cam0_detections,
    const std::vector<BallDetection2D>& cam1_detections,
    const V2ShotPipelineConfig& cfg,
    const SameCameraSpinPredictFn& spin_predict_fn,
    const std::vector<std::string>& image_filenames) {

    V2ProcessedShot out{};
    out.event_key = bundle.event_key;
    out.trigger_kind = bundle.trigger_kind;
    out.strobe_mode = bundle.strobe_mode;
    out.images = image_filenames;

    if (bundle.outcome != JoinOutcome::kJoinedClean || !bundle.report.has_value()) {
        out.admissible = false;
        out.reason = "Shot bundle not cleanly joined: " + bundle.reason;
        return out;
    }

    const BoardShotReport& report = *bundle.report;
    if (report.scheduled_pulses.size() < 2) {
        out.admissible = false;
        out.reason = "Fewer than 2 scheduled pulses in BoardShotReport";
        return out;
    }

    const bool stereo_calibrated = rig.cam0.validated && rig.cam1.validated && rig.world_registered;

    if (stereo_calibrated && cam0_detections.size() >= 2 && cam1_detections.size() >= 2) {
        // Greedy minimum-Sampson epipolar 1-to-1 stereo pairing + triangulation
        std::vector<bool> used1(cam1_detections.size(), false);
        std::vector<MatchedStereoObs> matched;
        matched.reserve(std::min(cam0_detections.size(), cam1_detections.size()));

        for (size_t i = 0; i < cam0_detections.size(); ++i) {
            const Vec2d uv0 = ToNativeUv(cam0_detections[i], rig.cam0);
            size_t best_j = std::numeric_limits<size_t>::max();
            TriangulatedPoint best_pt{};
            double best_cost = std::numeric_limits<double>::infinity();

            for (size_t j = 0; j < cam1_detections.size(); ++j) {
                if (used1[j]) continue;
                const Vec2d uv1 = ToNativeUv(cam1_detections[j], rig.cam1);
                TriangulatedPoint tp = TriangulateStereoPoint(
                    rig, uv0, uv1, cfg.triangulation_mode, cfg.max_sampson_px, cfg.max_reproj_px);
                if (!tp.valid) continue;
                const double cost = tp.sampson_px + 0.5 * (tp.reproj_cam0_px + tp.reproj_cam1_px);
                if (cost < best_cost) {
                    best_cost = cost;
                    best_j = j;
                    best_pt = tp;
                }
            }
            if (best_j != std::numeric_limits<size_t>::max()) {
                used1[best_j] = true;
                matched.push_back(MatchedStereoObs{i, best_j, best_pt});
            }
        }

        // Order matched 3D observations monotonically along horizontal flight direction (+X for RH)
        std::sort(matched.begin(), matched.end(), [&](const MatchedStereoObs& a, const MatchedStereoObs& b) {
            const double pa = a.pt.point_world_m[0] * cfg.flight_dir_horiz_world[0] +
                              a.pt.point_world_m[1] * cfg.flight_dir_horiz_world[1];
            const double pb = b.pt.point_world_m[0] * cfg.flight_dir_horiz_world[0] +
                              b.pt.point_world_m[1] * cfg.flight_dir_horiz_world[1];
            return pa < pb;
        });

        out.matched_stereo_points = matched.size();
        if (matched.size() >= 2) {
            std::vector<Vec3d> world_pts;
            world_pts.reserve(matched.size());
            for (const auto& m : matched) world_pts.push_back(m.pt.point_world_m);

            PulseMatchResult pm = MatchPulsesPhysical3D(
                world_pts, report.scheduled_pulses, cfg.pulse_cfg, report.v_beam_mps);
            out.pulse_status = pm.status;
            out.absolute_slot_resolved = pm.absolute_slot_resolved;

            if (!pm.kinematics_valid) {
                out.admissible = false;
                out.reason = "Physical pulse matching rejected shot: " + pm.reason;
                return out;
            }

            out.admissible = true;
            out.reconstruction_mode = ReconstructionMode::kStereo;
            out.speed_mps = pm.speed_mps;
            out.vla_deg = pm.vla_deg;
            out.hla_deg = pm.hla_deg;
            out.validity.speed = true;
            out.validity.vla = true;
            out.validity.hla = true;

            // Same-camera spin estimation (strictly CAM0-CAM0 or CAM1-CAM1 — NEVER cross-camera!).
            // Evaluates CAM0 and CAM1 independently and picks the valid same-camera estimate with
            // the higher match_score so a glare/clipped view on one camera does not drop spin.
            if (spin_predict_fn && matched.size() >= 2 && pm.relative_dt_us.size() >= 2) {
                const auto& mA = matched[0];
                const auto& mB = matched[1];
                const double dt_sec = (pm.relative_dt_us[1] - pm.relative_dt_us[0]) * 1e-6;
                if (dt_sec > 1e-6) {
                    const Mat3d R_world_from_cam1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
                    struct CamSpinCand {
                        CameraRole role;
                        const BallDetection2D& det1;
                        const BallDetection2D& det2;
                        Vec3d pos1_m;
                        Vec3d pos2_m;
                        Mat3d R_world_from_cam;
                    };
                    const CamSpinCand cands[2] = {
                        {CameraRole::kCam0, cam0_detections[mA.idx0], cam0_detections[mB.idx0],
                         mA.pt.point_cam0_m, mB.pt.point_cam0_m, rig.R_world_from_cam0},
                        {CameraRole::kCam1, cam1_detections[mA.idx1], cam1_detections[mB.idx1],
                         mA.pt.point_cam1_m, mB.pt.point_cam1_m, R_world_from_cam1},
                    };

                    bool have_best = false;
                    float best_score = -2.0f;
                    SpinEstimateResult best_est{};

                    for (const auto& c : cands) {
                        const auto [v1_deg, v2_deg] = ComputeContinuousMidpointViewOffsetsDeg(c.pos1_m, c.pos2_m);
                        SpinPredictionOutput sp = spin_predict_fn(c.role, c.det1, c.det2, v1_deg, v2_deg);
                        if (!sp.ok) continue;

                        SameCameraSpinInput spin_in{};
                        spin_in.role_1 = c.role;
                        spin_in.role_2 = c.role;
                        spin_in.R_world_from_camera = c.R_world_from_cam;
                        spin_in.ball_pos_cam_1_m = c.pos1_m;
                        spin_in.ball_pos_cam_2_m = c.pos2_m;
                        spin_in.dt_sec = dt_sec;
                        spin_in.R_mid = sp.R_mid;
                        spin_in.flight_dir_horiz_world = cfg.flight_dir_horiz_world;
                        spin_in.quality.match_score = sp.match_score;
                        spin_in.quality.texture_score = std::min(c.det1.texture_score, c.det2.texture_score);
                        spin_in.quality.overlap_fraction = CircleOverlapFraction(c.det1, c.det2);
                        spin_in.quality.clipped = c.det1.clipped || c.det2.clipped;
                        spin_in.quality.blur_px = std::max(c.det1.blur_px, c.det2.blur_px);

                        SpinEstimateResult est = EstimateSameCameraSpin(spin_in, cfg.spin_cfg);
                        if (est.valid && (!have_best || sp.match_score > best_score)) {
                            have_best = true;
                            best_score = sp.match_score;
                            best_est = est;
                        }
                    }

                    if (have_best) {
                        out.validity.spin = true;
                        out.back_spin_rpm = static_cast<int>(std::llround(best_est.back_spin_rpm));
                        out.side_spin_rpm = static_cast<int>(std::llround(best_est.side_spin_rpm));
                        out.total_spin_rpm = best_est.total_spin_rpm;
                    }
                }
            }

            // Simulator publish eligibility requires clean LIVE DETECTED bundle + full stereo kinematics
            out.publish_eligible = bundle.publish_eligible &&
                                   out.validity.speed && out.validity.vla && out.validity.hla;
            out.reason = "STEREO_SOLVED";
            return out;
        }
    }

    // Honest Stage-1 Monocular fallback (when stereo rig uncalibrated or only one camera saw >= 2 balls):
    // NEVER fabricate HLA = 0.0 deg and NEVER mark publish_eligible = true for simulators!
    if (cam0_detections.size() >= 2 && rig.cam0.fx > 0.0) {
        const size_t n = std::min(cam0_detections.size(), report.scheduled_pulses.size());
        std::vector<Vec2d> uv_obs;
        std::vector<double> rel_dt_us;
        uv_obs.reserve(n);
        rel_dt_us.reserve(n);
        const double t0 = report.scheduled_pulses[0].NominalMidpointUs();
        for (size_t k = 0; k < n; ++k) {
            uv_obs.push_back(ToNativeUv(cam0_detections[k], rig.cam0));
            rel_dt_us.push_back(report.scheduled_pulses[k].NominalMidpointUs() - t0);
        }
        MonocularStage1Estimate mono = ReconstructMonocularStage1(
            rig.cam0, rig.R_world_from_cam0, rig.t_world_cam0,
            uv_obs, rel_dt_us, 0.0, cfg.pulse_cfg.gravity_mps2);
        if (mono.valid) {
            out.admissible = true;
            out.reconstruction_mode = ReconstructionMode::kMonoEstimate;
            out.speed_mps = mono.speed_mps;
            out.vla_deg = mono.vla_deg;
            out.hla_deg = std::nullopt;  // Strictly withheld on constant-Y plane!
            out.validity.speed = mono.speed_valid;
            out.validity.vla = mono.vla_valid;
            out.validity.hla = false;
            out.validity.spin = false;
            out.publish_eligible = false;  // Simulator firewall blocks uncalibrated MONO_ESTIMATE!
            out.reason = "MONO_STAGE1_FALLBACK (HLA withheld; stereo calibration required for simulator publish)";
            return out;
        }
    }

    out.admissible = false;
    out.reason = "Insufficient detections for stereo or Stage-1 monocular reconstruction";
    return out;
}

std::string SerializeShotResultJson(const V2ProcessedShot& shot) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(4);
    os << "{"
       << "\"result_type\":7"
       << ",\"event_key\":\"" << JsonEscapeStr(shot.event_key) << "\""
       << ",\"trigger_kind\":\"" << TriggerKindToStr(shot.trigger_kind) << "\""
       << ",\"strobe_mode\":\"" << StrobeModeToStr(shot.strobe_mode) << "\""
       << ",\"reconstruction_mode\":\"" << ReconModeToStr(shot.reconstruction_mode) << "\""
       << ",\"publish_eligible\":" << (shot.publish_eligible ? "true" : "false");

    if (shot.validity.speed && shot.speed_mps.has_value()) {
        os << ",\"speed_mps\":" << *shot.speed_mps;
    } else {
        os << ",\"speed_mps\":null";
    }
    if (shot.validity.vla && shot.vla_deg.has_value()) {
        os << ",\"launch_angle\":" << *shot.vla_deg;
    } else {
        os << ",\"launch_angle\":null";
    }
    if (shot.validity.hla && shot.hla_deg.has_value()) {
        os << ",\"side_angle\":" << *shot.hla_deg;
    } else {
        os << ",\"side_angle\":null";
    }
    if (shot.validity.spin && shot.back_spin_rpm.has_value() && shot.side_spin_rpm.has_value()) {
        os << ",\"back_spin\":" << *shot.back_spin_rpm
           << ",\"side_spin\":" << *shot.side_spin_rpm;
    } else {
        os << ",\"back_spin\":null,\"side_spin\":null";
    }

    os << ",\"metric_validity\":{"
       << "\"speed\":" << (shot.validity.speed ? "true" : "false")
       << ",\"vla\":" << (shot.validity.vla ? "true" : "false")
       << ",\"hla\":" << (shot.validity.hla ? "true" : "false")
       << ",\"spin\":" << (shot.validity.spin ? "true" : "false")
       << "}";

    os << ",\"images\":[";
    for (size_t i = 0; i < shot.images.size(); ++i) {
        if (i > 0) os << ",";
        os << "\"" << JsonEscapeStr(shot.images[i]) << "\"";
    }
    os << "],\"message\":\"" << JsonEscapeStr(shot.reason) << "\"}";
    return os.str();
}

}  // namespace golf_sim::v4
