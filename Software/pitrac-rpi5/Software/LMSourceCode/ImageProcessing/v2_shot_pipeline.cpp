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

const char* TrajectoryModelToStr(TrajectoryModel m) {
    switch (m) {
        case TrajectoryModel::kAirborneBallistic:     return "AIRBORNE_BALLISTIC";
        case TrajectoryModel::kMatRolling:            return "MAT_ROLLING";
        case TrajectoryModel::kBounceOrImpulse:       return "BOUNCE_OR_IMPULSE";
        case TrajectoryModel::kAmbiguousRollVsFlight: return "AMBIGUOUS_ROLL_VS_FLIGHT";
    }
    return "AIRBORNE_BALLISTIC";
}

bool CheckPhysicalBallRadiusRatio(
    const BallDetection2D& det,
    const CameraIntrinsics& cam,
    const Vec3d& pos_cam_m,
    const V2ShotPipelineConfig& cfg) {
    if (!cfg.enable_physical_radius_gate || det.radius_px <= 0.0 || cam.fx <= 0.0) {
        return true;
    }
    if (!std::isfinite(pos_cam_m[2]) || pos_cam_m[2] <= 0.05) {
        return false;
    }
    constexpr double kGolfBallRadiusM = 0.021335;
    const double r_exp = cam.fx * kGolfBallRadiusM / pos_cam_m[2];
    if (!std::isfinite(r_exp) || r_exp <= 1e-3) return false;
    const double ratio = det.radius_px / r_exp;
    return std::isfinite(ratio) && ratio >= cfg.min_physical_radius_ratio && ratio <= cfg.max_physical_radius_ratio;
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

// Max 1D overlap of either ball in a same-camera pair (idx1, idx2) against any OTHER
// detection k on the same multi-exposure frame (catches double-exposed Ball 1 from Ball 0).
double MaxSameFrameNeighborOverlap(
    const std::vector<BallDetection2D>& all_dets,
    size_t idx1,
    size_t idx2) {
    double max_ov = 0.0;
    const size_t n = all_dets.size();
    if (idx1 >= n || idx2 >= n) return 0.0;
    for (size_t k = 0; k < n; ++k) {
        if (k == idx1 || k == idx2) continue;
        max_ov = std::max(max_ov, CircleOverlapFraction(all_dets[idx1], all_dets[k]));
        max_ov = std::max(max_ov, CircleOverlapFraction(all_dets[idx2], all_dets[k]));
    }
    return max_ov;
}

struct MatchedStereoObs {
    size_t idx0 = 0;
    size_t idx1 = 0;
    TriangulatedPoint pt{};
};

struct BipartiteMatchResult {
    size_t cardinality = 0;
    double total_cost = 0.0;
    std::vector<std::pair<size_t, size_t>> pairs;
};

// Exact permutation-invariant maximum-cardinality minimum-cost bipartite matching
// via Successive Shortest Path (Bellman-Ford over residual graph).
// Optionally forbids one specific edge (forbid_i, forbid_j) for Murty 2nd-best ambiguity check.
BipartiteMatchResult SolveMinCostMaxMatching(
    size_t n0,
    size_t n1,
    const std::vector<std::vector<bool>>& valid_edge,
    const std::vector<std::vector<double>>& edge_cost,
    size_t forbid_i = std::numeric_limits<size_t>::max(),
    size_t forbid_j = std::numeric_limits<size_t>::max()) {

    struct Edge {
        int to = 0;
        int rev = 0;
        int cap = 0;
        double cost = 0.0;
    };

    const int src = 0;
    const int left_off = 1;
    const int right_off = 1 + static_cast<int>(n0);
    const int snk = 1 + static_cast<int>(n0 + n1);
    const int num_nodes = snk + 1;

    std::vector<std::vector<Edge>> adj(static_cast<size_t>(num_nodes));
    auto add_edge = [&](int u, int v, int cap, double cost) {
        Edge fwd{v, static_cast<int>(adj[static_cast<size_t>(v)].size()), cap, cost};
        Edge bwd{u, static_cast<int>(adj[static_cast<size_t>(u)].size()), 0, -cost};
        adj[static_cast<size_t>(u)].push_back(fwd);
        adj[static_cast<size_t>(v)].push_back(bwd);
    };

    for (size_t i = 0; i < n0; ++i) {
        add_edge(src, left_off + static_cast<int>(i), 1, 0.0);
    }
    for (size_t i = 0; i < n0; ++i) {
        for (size_t j = 0; j < n1; ++j) {
            if (!valid_edge[i][j]) continue;
            if (i == forbid_i && j == forbid_j) continue;
            add_edge(left_off + static_cast<int>(i), right_off + static_cast<int>(j), 1, edge_cost[i][j]);
        }
    }
    for (size_t j = 0; j < n1; ++j) {
        add_edge(right_off + static_cast<int>(j), snk, 1, 0.0);
    }

    BipartiteMatchResult res{};
    constexpr double kInf = std::numeric_limits<double>::infinity();
    constexpr double kEps = 1e-12;
    std::vector<double> dist(static_cast<size_t>(num_nodes), kInf);
    std::vector<int> prev_node(static_cast<size_t>(num_nodes), -1);
    std::vector<int> prev_edge(static_cast<size_t>(num_nodes), -1);

    while (true) {
        std::fill(dist.begin(), dist.end(), kInf);
        std::fill(prev_node.begin(), prev_node.end(), -1);
        std::fill(prev_edge.begin(), prev_edge.end(), -1);
        dist[static_cast<size_t>(src)] = 0.0;

        for (int iter = 0; iter < num_nodes - 1; ++iter) {
            bool updated = false;
            for (int u = 0; u < num_nodes; ++u) {
                if (!std::isfinite(dist[static_cast<size_t>(u)])) continue;
                const auto& edges = adj[static_cast<size_t>(u)];
                for (size_t ei = 0; ei < edges.size(); ++ei) {
                    const Edge& e = edges[ei];
                    if (e.cap <= 0) continue;
                    const double nd = dist[static_cast<size_t>(u)] + e.cost;
                    if (nd + kEps < dist[static_cast<size_t>(e.to)]) {
                        dist[static_cast<size_t>(e.to)] = nd;
                        prev_node[static_cast<size_t>(e.to)] = u;
                        prev_edge[static_cast<size_t>(e.to)] = static_cast<int>(ei);
                        updated = true;
                    }
                }
            }
            if (!updated) break;
        }

        if (!std::isfinite(dist[static_cast<size_t>(snk)])) {
            break;
        }
        // Augment 1 unit along shortest path
        for (int v = snk; v != src; v = prev_node[static_cast<size_t>(v)]) {
            const int u = prev_node[static_cast<size_t>(v)];
            const int ei = prev_edge[static_cast<size_t>(v)];
            Edge& e = adj[static_cast<size_t>(u)][static_cast<size_t>(ei)];
            e.cap -= 1;
            adj[static_cast<size_t>(v)][static_cast<size_t>(e.rev)].cap += 1;
        }
        res.cardinality += 1;
        res.total_cost += dist[static_cast<size_t>(snk)];
    }

    for (size_t i = 0; i < n0; ++i) {
        const int u = left_off + static_cast<int>(i);
        for (const Edge& e : adj[static_cast<size_t>(u)]) {
            if (e.to >= right_off && e.to < snk && e.cap == 0) {
                res.pairs.emplace_back(i, static_cast<size_t>(e.to - right_off));
                break;
            }
        }
    }
    return res;
}

}  // namespace

V2ProcessedShot ProcessJoinedShotBundle(
    const JoinedShotBundle& bundle,
    const StereoRigCalibration& rig,
    const std::vector<BallDetection2D>& cam0_detections,
    const std::vector<BallDetection2D>& cam1_detections,
    const V2ShotPipelineConfig& cfg,
    const SameCameraSpinPredictFn& spin_predict_fn,
    const std::vector<std::string>& image_filenames,
    const SameCameraSpinWidePredictFn& spin_wide_fallback_fn) {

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
    if (report.is_probe) {
        out.admissible = false;
        out.publish_eligible = false;
        out.reason = "Ready-ball probe frame (not a golf shot)";
        return out;
    }
    if (report.scheduled_pulses.size() < 2) {
        out.admissible = false;
        out.reason = "Fewer than 2 scheduled pulses in BoardShotReport";
        return out;
    }

    PulseMatchConfig pcfg = cfg.pulse_cfg;
    pcfg.flight_dir_horiz_world = cfg.flight_dir_horiz_world;

    const bool stereo_calibrated = rig.cam0.validated && rig.cam1.validated && rig.world_registered;

    if (stereo_calibrated && cam0_detections.size() >= 2 && cam1_detections.size() >= 2) {
        const size_t n0 = cam0_detections.size();
        const size_t n1 = cam1_detections.size();

        // Protocol 5 permits 16 flashes. Allow another full burst of distractors,
        // but never allocate a quadratic table for an unbounded cluttered frame.
        if (n0 > 32 || n1 > 32) {
            out.reason = "Too many stereo candidates for bounded assignment";
            return out;
        }

        // Build complete pairwise triangulation & cost table (100% permutation-invariant)
        std::vector<std::vector<bool>> valid_edge(n0, std::vector<bool>(n1, false));
        std::vector<std::vector<double>> edge_cost(n0, std::vector<double>(n1, 0.0));
        std::vector<std::vector<TriangulatedPoint>> tri_table(n0, std::vector<TriangulatedPoint>(n1));

        for (size_t i = 0; i < n0; ++i) {
            const Vec2d uv0 = ToNativeUv(cam0_detections[i], rig.cam0);
            for (size_t j = 0; j < n1; ++j) {
                const Vec2d uv1 = ToNativeUv(cam1_detections[j], rig.cam1);
                TriangulatedPoint tp = TriangulateStereoPoint(
                    rig, uv0, uv1, cfg.triangulation_mode, cfg.max_sampson_px, cfg.max_reproj_px);
                if (tp.valid &&
                    CheckPhysicalBallRadiusRatio(cam0_detections[i], rig.cam0, tp.point_cam0_m, cfg) &&
                    CheckPhysicalBallRadiusRatio(cam1_detections[j], rig.cam1, tp.point_cam1_m, cfg)) {
                    valid_edge[i][j] = true;
                    edge_cost[i][j] = tp.sampson_px + 0.5 * (tp.reproj_cam0_px + tp.reproj_cam1_px);
                    tri_table[i][j] = std::move(tp);
                }
            }
        }

        // Exact maximum-cardinality minimum-cost bipartite matching
        const BipartiteMatchResult best_match = SolveMinCostMaxMatching(n0, n1, valid_edge, edge_cost);

        if (best_match.cardinality >= 2) {
            // Murty 1-step second-best check: if ANY distinct cardinality-K matching achieves
            // cost within stereo_ambiguity_margin_px, fail closed (never flip speed on reordering!).
            for (const auto& [mi, mj] : best_match.pairs) {
                const BipartiteMatchResult alt =
                    SolveMinCostMaxMatching(n0, n1, valid_edge, edge_cost, mi, mj);
                if (alt.cardinality == best_match.cardinality &&
                    (alt.total_cost - best_match.total_cost) <= cfg.stereo_ambiguity_margin_px) {
                    out.admissible = false;
                    out.publish_eligible = false;
                    out.matched_stereo_points = 0;
                    out.reason = "Ambiguous stereo correspondence (competing 1-to-1 epipolar assignments)";
                    return out;
                }
            }

            std::vector<MatchedStereoObs> matched;
            matched.reserve(best_match.pairs.size());
            for (const auto& [mi, mj] : best_match.pairs) {
                matched.push_back(MatchedStereoObs{mi, mj, tri_table[mi][mj]});
            }

            // Order matched 3D observations monotonically along horizontal flight direction
            // (+X for RH, -X for LH), with deterministic geometric tie-breaking.
            std::sort(matched.begin(), matched.end(), [&](const MatchedStereoObs& a, const MatchedStereoObs& b) {
                const double pa = a.pt.point_world_m[0] * cfg.flight_dir_horiz_world[0] +
                                  a.pt.point_world_m[1] * cfg.flight_dir_horiz_world[1];
                const double pb = b.pt.point_world_m[0] * cfg.flight_dir_horiz_world[0] +
                                  b.pt.point_world_m[1] * cfg.flight_dir_horiz_world[1];
                if (pa != pb) return pa < pb;
                if (a.pt.point_world_m[2] != b.pt.point_world_m[2]) {
                    return a.pt.point_world_m[2] < b.pt.point_world_m[2];
                }
                return a.pt.point_world_m[1] < b.pt.point_world_m[1];
            });

            out.matched_stereo_points = matched.size();
            std::vector<Vec3d> world_pts;
            world_pts.reserve(matched.size());
            for (const auto& m : matched) world_pts.push_back(m.pt.point_world_m);

            PulseMatchResult pm = MatchPulsesPhysical3D(
                world_pts, report.scheduled_pulses, pcfg, report.v_beam_mps);
            out.pulse_status = pm.status;
            out.trajectory_model = pm.trajectory_model;
            out.absolute_slot_resolved = pm.absolute_slot_resolved;
            out.velocity_reference = pm.velocity_reference;
            out.first_observed_pulse_slot = pm.first_observed_pulse_slot;
            out.first_observed_midpoint_us = pm.first_observed_midpoint_us;
            out.observed_span_us = pm.observed_span_us;
            if (pm.kinematics_valid) {
                out.p0_world_m = pm.p0_m;
            }

            if (!pm.kinematics_valid) {
                out.admissible = false;
                out.publish_eligible = false;
                out.reason = "Physical pulse matching rejected shot: " + pm.reason;
                return out;
            }

            out.admissible = true;
            out.reconstruction_mode = ReconstructionMode::kStereo;
            out.speed_mps = pm.speed_mps;
            out.hla_deg = pm.hla_deg;
            out.validity.speed = true;
            out.validity.hla = true;
            if (pm.vla_supported) {
                out.vla_deg = pm.vla_deg;
                out.validity.vla = true;
            } else {
                out.vla_deg = std::nullopt;
                out.validity.vla = false;
            }

            // Finding 10 + F8: Decompose spin along actual measured horizontal flight velocity
            // whenever speed is >= 0.2 m/s so off-axis HLA shots never leak rifle spin into backspin.
            Vec3d spin_flight_dir = cfg.flight_dir_horiz_world;
            std::string spin_basis = "TARGET_HEADING_FALLBACK";
            const double vh_norm = std::hypot(pm.velocity_mps[0], pm.velocity_mps[1]);
            if (std::isfinite(vh_norm) && vh_norm >= 0.2) {
                spin_flight_dir = {pm.velocity_mps[0] / vh_norm, pm.velocity_mps[1] / vh_norm, 0.0};
                spin_basis = "MEASURED_HORIZONTAL_VELOCITY";
            }
            out.spin_projection_basis = spin_basis;

            // Same-camera spin estimation (strictly CAM0-CAM0 or CAM1-CAM1 — NEVER cross-camera!).
            // Enforces full 3D SO(3) stereo agreement (Finding 04), single-interval aliasing guard &
            // multi-interval unwrapping (Finding 03), and rotation/range guards (Finding 11).
            if (spin_predict_fn && matched.size() >= 2 && pm.relative_dt_us.size() == matched.size()) {
                const Mat3d R_world_from_cam1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
                struct CamSpinCand {
                    CameraRole role;
                    size_t idx1;
                    size_t idx2;
                    const std::vector<BallDetection2D>& all_dets;
                    const BallDetection2D& det1;
                    const BallDetection2D& det2;
                    Vec3d pos1_m;
                    Vec3d pos2_m;
                    Mat3d R_world_from_cam;
                };
                auto build_spin_input = [&](const CamSpinCand& c, double dt_sec) {
                    SameCameraSpinInput spin_in{};
                    spin_in.role_1 = c.role;
                    spin_in.role_2 = c.role;
                    spin_in.R_world_from_camera = c.R_world_from_cam;
                    spin_in.ball_pos_cam_1_m = c.pos1_m;
                    spin_in.ball_pos_cam_2_m = c.pos2_m;
                    spin_in.dt_sec = dt_sec;
                    spin_in.flight_dir_horiz_world = spin_flight_dir;
                    spin_in.quality.texture_score =
                        (!std::isfinite(c.det1.texture_score) || !std::isfinite(c.det2.texture_score))
                            ? std::numeric_limits<double>::quiet_NaN()
                            : std::min(c.det1.texture_score, c.det2.texture_score);
                    spin_in.quality.overlap_fraction = CircleOverlapFraction(c.det1, c.det2);
                    spin_in.quality.neighbor_overlap_fraction =
                        MaxSameFrameNeighborOverlap(c.all_dets, c.idx1, c.idx2);
                    spin_in.quality.clipped = c.det1.clipped || c.det2.clipped;
                    // Propagate NaN (unknown blur) fail-closed instead of letting std::max swallow it.
                    spin_in.quality.blur_px =
                        (!std::isfinite(c.det1.blur_px) || !std::isfinite(c.det2.blur_px))
                            ? std::numeric_limits<double>::quiet_NaN()
                            : std::max(c.det1.blur_px, c.det2.blur_px);
                    return spin_in;
                };

                auto stereo_omega_agree = [&](const SpinEstimateResult& a,
                                              const SpinEstimateResult& b,
                                              double& diff_rpm_out) -> bool {
                    diff_rpm_out = SpinOmegaDifferenceRpm3D(a, b);
                    const double max_tot = std::max(a.total_spin_rpm, b.total_spin_rpm);
                    const double tol_rpm = std::max(
                        cfg.spin_stereo_min_diff_rpm,
                        cfg.spin_stereo_rel_diff_frac * max_tot);
                    return std::isfinite(diff_rpm_out) && diff_rpm_out <= tol_rpm;
                };

                struct ValidPass1Record {
                    size_t pair_idx = 0;
                    CameraRole role = CameraRole::kCam0;
                    double dt_sec = 0.0;
                    float match_score = -2.0f;
                    SameCameraSpinInput in{};
                    SpinEstimateResult est{};
                };
                std::vector<ValidPass1Record> valid_records;
                std::vector<ValidPass1Record> usable_records;

                bool have_best = false;
                SpinEstimateResult best_est{};
                bool have_conflict = false;
                SpinEstimateResult conflict_a{}, conflict_b{};
                float conflict_score_a = -2.0f, conflict_score_b = -2.0f;
                double conflict_diff_rpm = 0.0;

                for (size_t pair_idx = 0; pair_idx + 1 < matched.size(); ++pair_idx) {
                    const auto& mA = matched[pair_idx];
                    const auto& mB = matched[pair_idx + 1];
                    const double dt_sec = (pm.relative_dt_us[pair_idx + 1] - pm.relative_dt_us[pair_idx]) * 1e-6;
                    if (!std::isfinite(dt_sec) || dt_sec <= 1e-6) continue;
                    const bool aliased_dt = IsSingleIntervalSpinAliased(dt_sec, cfg.spin_cfg);

                    const CamSpinCand cands[2] = {
                        {CameraRole::kCam0, mA.idx0, mB.idx0, cam0_detections,
                         cam0_detections[mA.idx0], cam0_detections[mB.idx0],
                         mA.pt.point_cam0_m, mB.pt.point_cam0_m, rig.R_world_from_cam0},
                        {CameraRole::kCam1, mA.idx1, mB.idx1, cam1_detections,
                         cam1_detections[mA.idx1], cam1_detections[mB.idx1],
                         mA.pt.point_cam1_m, mB.pt.point_cam1_m, R_world_from_cam1},
                    };

                    bool cam_valid[2] = {false, false};
                    SameCameraSpinInput ins[2]{};
                    SpinPredictionOutput sps[2]{};
                    SpinEstimateResult ests[2]{};
                    for (int ci = 0; ci < 2; ++ci) {
                        ins[ci] = build_spin_input(cands[ci], dt_sec);
                        if (!PassesSpinPreGates(ins[ci], cfg.spin_cfg)) continue;

                        const auto [v1_deg, v2_deg] =
                            ComputeContinuousMidpointViewOffsetsDeg(cands[ci].pos1_m, cands[ci].pos2_m);
                        sps[ci] = spin_predict_fn(cands[ci].role, cands[ci].det1, cands[ci].det2, v1_deg, v2_deg);
                        if (!sps[ci].ok) continue;

                        ins[ci].R_mid = sps[ci].R_mid;
                        ins[ci].quality.match_score = sps[ci].match_score;
                        if (std::isfinite(sps[ci].match_score) &&
                            sps[ci].match_score >= cfg.spin_cfg.min_match_score &&
                            IsValidProperRotationMatrix(ins[ci].R_mid) &&
                            IsValidProperRotationMatrix(ins[ci].R_world_from_camera)) {
                            usable_records.push_back(ValidPass1Record{
                                pair_idx, cands[ci].role, dt_sec, sps[ci].match_score, ins[ci], SpinEstimateResult{}});
                        }
                        ests[ci] = EstimateSameCameraSpin(ins[ci], cfg.spin_cfg);
                        if (ests[ci].valid) {
                            cam_valid[ci] = true;
                            valid_records.push_back(ValidPass1Record{
                                pair_idx, cands[ci].role, dt_sec, sps[ci].match_score, ins[ci], ests[ci]});
                        }
                    }

                    if (cam_valid[0] && cam_valid[1]) {
                        double diff_3d = 0.0;
                        if (stereo_omega_agree(ests[0], ests[1], diff_3d)) {
                            const int winner = (sps[0].match_score >= sps[1].match_score) ? 0 : 1;
                            if (!aliased_dt) {
                                have_best = true;
                                best_est = ests[winner];
                                out.spin_stereo_diff_3d_rpm = diff_3d;
                                out.spin_source = have_conflict ? "PASS1_INTERVAL_RESOLVED" : "PASS1_STEREO_AGREED";
                                break;
                            }
                        } else if (!have_conflict) {
                            have_conflict = true;
                            conflict_a = ests[0];
                            conflict_b = ests[1];
                            conflict_score_a = sps[0].match_score;
                            conflict_score_b = sps[1].match_score;
                            conflict_diff_rpm = diff_3d;
                            out.spin_rejection_reasons.push_back("PASS1_STEREO_DISAGREEMENT");
                        }
                    } else if (cam_valid[0] || cam_valid[1]) {
                        const int ci = cam_valid[0] ? 0 : 1;
                        if (have_conflict) {
                            double da = 0.0, db = 0.0;
                            const bool match_a = stereo_omega_agree(ests[ci], conflict_a, da);
                            const bool match_b = stereo_omega_agree(ests[ci], conflict_b, db);
                            if ((match_a != match_b) && !aliased_dt) {
                                have_best = true;
                                best_est = ests[ci];
                                out.spin_stereo_diff_3d_rpm = match_a ? da : db;
                                out.spin_source = "PASS1_INTERVAL_RESOLVED";
                                break;
                            }
                        } else if (!aliased_dt) {
                            have_best = true;
                            best_est = ests[ci];
                            out.spin_source = "PASS1_SINGLE_VIEW";
                            break;
                        }
                    }
                }

                // Attempt multi-interval SO(3) wrap resolution ONLY when Pass 1 yielded valid
                // aliased lock(s) without an unresolved stereo conflict, requiring agreement
                // across ALL independently unwrapped hypotheses and usable observations.
                bool pass1_aliased_withheld = false;
                if (!have_best && !have_conflict && !valid_records.empty()) {
                    struct UnwrappedHyp {
                        SpinEstimateResult est{};
                        float avg_sc = -3.0f;
                    };
                    std::vector<UnwrappedHyp> hyps;
                    for (size_t i = 0; i < valid_records.size(); ++i) {
                        for (size_t j = 0; j < usable_records.size(); ++j) {
                            if (valid_records[i].pair_idx == usable_records[j].pair_idx) continue;
                            const SpinEstimateResult unwrapped = ResolveMultiIntervalSpinWrap(
                                valid_records[i].in, valid_records[i].est,
                                usable_records[j].in, usable_records[j].est,
                                cfg.spin_cfg);
                            if (unwrapped.valid) {
                                hyps.push_back(UnwrappedHyp{
                                    unwrapped,
                                    0.5f * (valid_records[i].match_score + usable_records[j].match_score)});
                            }
                        }
                    }

                    bool unwrap_disagreed = false;
                    double max_unwrap_diff = 0.0;
                    for (size_t a = 0; a < hyps.size(); ++a) {
                        for (size_t b = a + 1; b < hyps.size(); ++b) {
                            double diff_rpm = 0.0;
                            if (!stereo_omega_agree(hyps[a].est, hyps[b].est, diff_rpm)) {
                                unwrap_disagreed = true;
                                max_unwrap_diff = std::max(max_unwrap_diff, diff_rpm);
                            }
                        }
                    }

                    if (!hyps.empty() && !unwrap_disagreed) {
                        size_t best_h = 0;
                        for (size_t k = 1; k < hyps.size(); ++k) {
                            if (hyps[k].avg_sc > hyps[best_h].avg_sc) {
                                best_h = k;
                            }
                        }
                        bool consistent_with_all = true;
                        for (const auto& urec : usable_records) {
                            const double geo_err = So3SpinPredictionErrorDeg(
                                urec.in, hyps[best_h].est.omega_world_rad_s);
                            if (!std::isfinite(geo_err) || geo_err > 20.0) {
                                consistent_with_all = false;
                                break;
                            }
                        }
                        if (consistent_with_all) {
                            have_best = true;
                            best_est = hyps[best_h].est;
                            out.spin_stereo_diff_3d_rpm = max_unwrap_diff;
                            out.spin_source = "MULTI_INTERVAL_UNWRAPPED";
                        } else {
                            unwrap_disagreed = true;
                        }
                    }

                    if (unwrap_disagreed) {
                        have_conflict = true;
                        conflict_diff_rpm = max_unwrap_diff;
                        out.spin_rejection_reasons.push_back("MULTI_INTERVAL_UNWRAP_DISAGREEMENT");
                        out.spin_source = "WITHHELD_STEREO_DISAGREEMENT";
                    } else if (!have_best) {
                        pass1_aliased_withheld = true;
                        out.spin_rejection_reasons.push_back("SINGLE_INTERVAL_SPIN_ALIASED");
                        out.spin_source = "WITHHELD_SPIN_ALIASED";
                    }
                }

                if (!have_best && have_conflict) {
                    out.spin_stereo_diff_3d_rpm = conflict_diff_rpm;
                    out.spin_source = "WITHHELD_STEREO_DISAGREEMENT";
                }

                // C4 Pass-2 stereo-corroborated wide spherical fallback: invoked ONLY when
                // Pass-1 Stage-1 CNN found NO usable lock (and did not detect a strong conflict or
                // aliased-only interval), enforcing full 3D angular-velocity agreement & aliasing checks.
                if (!have_best && !have_conflict && !pass1_aliased_withheld && spin_wide_fallback_fn) {
                    constexpr float kMinWideMargin = 0.08f;
                    constexpr float kMinCorrobScore = 0.35f;
                    constexpr float kMinSoloScore = 0.55f;
                    constexpr float kMinSoloMargin = 0.09f;

                    bool tried_solo_pair = false;
                    bool tried_stereo_pair = false;

                    for (size_t pair_idx = 0; pair_idx + 1 < matched.size(); ++pair_idx) {
                        if (tried_solo_pair && tried_stereo_pair) break;
                        const auto& mA = matched[pair_idx];
                        const auto& mB = matched[pair_idx + 1];
                        const double dt_sec = (pm.relative_dt_us[pair_idx + 1] - pm.relative_dt_us[pair_idx]) * 1e-6;
                        if (!std::isfinite(dt_sec) || dt_sec <= 1e-6) continue;
                        if (IsSingleIntervalSpinAliased(dt_sec, cfg.spin_cfg)) continue;

                        const CamSpinCand cands[2] = {
                            {CameraRole::kCam0, mA.idx0, mB.idx0, cam0_detections,
                             cam0_detections[mA.idx0], cam0_detections[mB.idx0],
                             mA.pt.point_cam0_m, mB.pt.point_cam0_m, rig.R_world_from_cam0},
                            {CameraRole::kCam1, mA.idx1, mB.idx1, cam1_detections,
                             cam1_detections[mA.idx1], cam1_detections[mB.idx1],
                             mA.pt.point_cam1_m, mB.pt.point_cam1_m, R_world_from_cam1},
                        };

                        bool pre_ok[2] = {false, false};
                        SameCameraSpinInput ins[2]{};
                        for (int ci = 0; ci < 2; ++ci) {
                            ins[ci] = build_spin_input(cands[ci], dt_sec);
                            pre_ok[ci] = PassesSpinPreGates(ins[ci], cfg.spin_cfg);
                        }
                        if (!pre_ok[0] && !pre_ok[1]) continue;

                        const bool is_stereo_pair = pre_ok[0] && pre_ok[1];
                        if (is_stereo_pair && tried_stereo_pair) continue;
                        if (!is_stereo_pair && tried_solo_pair) continue;

                        SpinPredictionOutput sps[2]{};
                        SpinEstimateResult ests[2]{};
                        std::pair<Vec3d, Vec3d> views[2]{};
                        SpinGateConfig corrob_cfg = cfg.spin_cfg;
                        corrob_cfg.min_match_score = std::min(cfg.spin_cfg.min_match_score, kMinCorrobScore);
                        auto eval_cam = [&](int ci, const Mat3d* seed_mid) {
                            sps[ci] = spin_wide_fallback_fn(
                                cands[ci].role, cands[ci].det1, cands[ci].det2,
                                views[ci].first, views[ci].second, seed_mid);
                            ests[ci] = {};
                            if (sps[ci].ok) {
                                ins[ci].R_mid = sps[ci].R_mid;
                                ins[ci].quality.match_score = sps[ci].match_score;
                                ests[ci] = EstimateSameCameraSpin(ins[ci], corrob_cfg);
                            }
                        };
                        for (int ci = 0; ci < 2; ++ci) {
                            if (!pre_ok[ci]) continue;
                            views[ci] = ComputeContinuousMidpointViewOffsetsDeg(
                                cands[ci].pos1_m, cands[ci].pos2_m);
                            eval_cam(ci, nullptr);
                        }

                        if (is_stereo_pair) {
                            tried_stereo_pair = true;
                            double last_diff_3d = 0.0;
                            bool used_seed = false;
                            auto check_stereo_agree = [&]() -> bool {
                                const bool both_valid = ests[0].valid && ests[1].valid &&
                                    std::isfinite(sps[0].peak_margin) && sps[0].peak_margin >= kMinWideMargin &&
                                    std::isfinite(sps[1].peak_margin) && sps[1].peak_margin >= kMinWideMargin &&
                                    std::max(sps[0].match_score, sps[1].match_score) >= cfg.spin_cfg.min_match_score;
                                if (!both_valid) return false;
                                return stereo_omega_agree(ests[0], ests[1], last_diff_3d);
                            };

                            // Sensor-agnostic 3D stereo seed transfer: if one camera locked a distinct peak
                            // (margin >= 0.08) and the peer camera's coarse grid missed it, project the locked
                            // camera's exact 3D world rotation into the peer camera's midpoint frame as one seed.
                            if (!check_stereo_agree()) {
                                const Mat3d R_wm[2] = {
                                    MatMul(cands[0].R_world_from_cam, BuildCameraFromMidSpinBasis(cands[0].pos1_m, cands[0].pos2_m)),
                                    MatMul(cands[1].R_world_from_cam, BuildCameraFromMidSpinBasis(cands[1].pos1_m, cands[1].pos2_m)),
                                };
                                for (int src = 0; src < 2; ++src) {
                                    const int dst = 1 - src;
                                    if (ests[src].valid && std::isfinite(sps[src].peak_margin) &&
                                        sps[src].peak_margin >= kMinWideMargin &&
                                        (!ests[dst].valid || sps[dst].peak_margin < kMinWideMargin)) {
                                        const Mat3d R_world_src = MatMul(MatMul(R_wm[src], sps[src].R_mid), MatTranspose(R_wm[src]));
                                        const Mat3d seed_dst = MatMul(MatMul(MatTranspose(R_wm[dst]), R_world_src), R_wm[dst]);
                                        used_seed = true;
                                        eval_cam(dst, &seed_dst);
                                        if (check_stereo_agree()) break;
                                    }
                                }
                            }

                            if (check_stereo_agree()) {
                                const int winner = (sps[0].match_score >= sps[1].match_score) ? 0 : 1;
                                have_best = true;
                                best_est = ests[winner];
                                out.spin_stereo_diff_3d_rpm = last_diff_3d;
                                out.spin_used_peer_seed = used_seed;
                                out.spin_source = used_seed ? "PASS2_C4_STEREO_SEEDED" : "PASS2_C4_STEREO_AGREED";
                            }
                        } else {
                            // Only one camera passed pre-gates: enforce stricter solo score & margin.
                            tried_solo_pair = true;
                            const int ci = pre_ok[0] ? 0 : 1;
                            if (ests[ci].valid &&
                                sps[ci].match_score >= kMinSoloScore &&
                                std::isfinite(sps[ci].peak_margin) && sps[ci].peak_margin >= kMinSoloMargin) {
                                have_best = true;
                                best_est = ests[ci];
                                out.spin_source = "PASS2_C4_SOLO";
                            }
                        }
                        if (have_best) break;
                    }
                }

                if (have_best) {
                    const bool rpm_ok =
                        std::isfinite(best_est.back_spin_rpm) && std::abs(best_est.back_spin_rpm) <= 50000.0 &&
                        std::isfinite(best_est.side_spin_rpm) && std::abs(best_est.side_spin_rpm) <= 50000.0 &&
                        std::isfinite(best_est.rifle_spin_rpm) && std::abs(best_est.rifle_spin_rpm) <= 50000.0 &&
                        std::isfinite(best_est.total_spin_rpm) && best_est.total_spin_rpm <= 50000.0;
                    if (rpm_ok) {
                        out.validity.spin = true;
                        out.back_spin_rpm = static_cast<int>(std::llround(best_est.back_spin_rpm));
                        out.side_spin_rpm = static_cast<int>(std::llround(best_est.side_spin_rpm));
                        out.rifle_spin_rpm = static_cast<int>(std::llround(best_est.rifle_spin_rpm));
                        out.total_spin_rpm = best_est.total_spin_rpm;
                        out.effective_2d_spin_rpm = std::hypot(best_est.back_spin_rpm, best_est.side_spin_rpm);
                        out.omega_world_rad_s = best_est.omega_world_rad_s;
                    } else {
                        out.spin_rejection_reasons.push_back("SPIN_RPM_RANGE_INVALID");
                        out.spin_source = "WITHHELD_RPM_RANGE";
                    }
                }
            }

            // Simulator publish eligibility requires clean LIVE DETECTED bundle + full airborne stereo kinematics
            out.publish_eligible = bundle.publish_eligible &&
                                   out.trajectory_model == TrajectoryModel::kAirborneBallistic &&
                                   out.validity.speed && out.validity.vla && out.validity.hla;
            if (out.trajectory_model == TrajectoryModel::kMatRolling) {
                out.reason = "MAT_ROLLING_VLA_WITHHELD";
            } else if (out.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight) {
                out.reason = "AMBIGUOUS_ROLL_VS_FLIGHT_VLA_WITHHELD";
            } else {
                out.reason = "STEREO_SOLVED";
            }
            return out;
        }
    }

    // Honest Stage-1 Monocular fallback (when stereo rig uncalibrated or only CAM0 saw >= 2 balls):
    // Order detections spatially on the nominal flight plane and match pulses physically (NEVER pair
    // confidence-sorted NMS directly to pulse k!), reject zero CAM0 origin, NEVER fabricate HLA = 0.0,
    // and NEVER mark publish_eligible = true for simulators!
    if (cam0_detections.size() >= 2 && rig.cam0.validated &&
        rig.cam0.fx > 0.0 && rig.cam0.fy > 0.0 &&
        VecNorm(rig.t_world_cam0) >= 1e-4 &&
        std::abs(cfg.nominal_flight_plane_y_m - rig.t_world_cam0[1]) >= 1e-3) {

        struct MonoPlaneObs {
            Vec2d uv_native{};
            Vec3d pt_world{};
        };
        std::vector<MonoPlaneObs> projected;
        projected.reserve(cam0_detections.size());
        for (const auto& det : cam0_detections) {
            const Vec2d uv = ToNativeUv(det, rig.cam0);
            const Vec2d n_ray = UndistortToNormalized(rig.cam0, uv);
            const Vec3d ray_world = MatMulVec(rig.R_world_from_cam0, {n_ray[0], n_ray[1], 1.0});
            if (std::abs(ray_world[1]) < 1e-6) continue;
            const double lam = (cfg.nominal_flight_plane_y_m - rig.t_world_cam0[1]) / ray_world[1];
            if (lam <= 1e-4 || !std::isfinite(lam)) continue;
            const Vec3d pw = {
                rig.t_world_cam0[0] + lam * ray_world[0],
                cfg.nominal_flight_plane_y_m,
                rig.t_world_cam0[2] + lam * ray_world[2],
            };
            projected.push_back(MonoPlaneObs{uv, pw});
        }

        if (projected.size() >= 2 && projected.size() <= report.scheduled_pulses.size()) {
            // Order spatially along horizontal flight direction (invariant to NMS confidence order).
            std::sort(projected.begin(), projected.end(), [&](const MonoPlaneObs& a, const MonoPlaneObs& b) {
                const double pa = a.pt_world[0] * cfg.flight_dir_horiz_world[0] +
                                  a.pt_world[1] * cfg.flight_dir_horiz_world[1];
                const double pb = b.pt_world[0] * cfg.flight_dir_horiz_world[0] +
                                  b.pt_world[1] * cfg.flight_dir_horiz_world[1];
                if (pa != pb) return pa < pb;
                return a.pt_world[2] < b.pt_world[2];
            });

            std::vector<Vec3d> plane_pts;
            std::vector<Vec2d> uv_obs;
            plane_pts.reserve(projected.size());
            uv_obs.reserve(projected.size());
            for (const auto& p : projected) {
                plane_pts.push_back(p.pt_world);
                uv_obs.push_back(p.uv_native);
            }

            PulseMatchResult pm = MatchPulsesPhysical3D(
                plane_pts, report.scheduled_pulses, pcfg, report.v_beam_mps);
            out.pulse_status = pm.status;
            out.trajectory_model = pm.trajectory_model;
            out.absolute_slot_resolved = pm.absolute_slot_resolved;
            out.velocity_reference = pm.velocity_reference;
            out.first_observed_pulse_slot = pm.first_observed_pulse_slot;
            out.first_observed_midpoint_us = pm.first_observed_midpoint_us;
            out.observed_span_us = pm.observed_span_us;
            if (pm.kinematics_valid) {
                out.p0_world_m = pm.p0_m;
            }
            if (!pm.kinematics_valid) {
                out.admissible = false;
                out.reason = "Monocular physical pulse matching rejected shot: " + pm.reason;
                return out;
            }

            MonocularStage1Estimate mono = ReconstructMonocularStage1(
                rig.cam0, rig.R_world_from_cam0, rig.t_world_cam0,
                uv_obs, pm.relative_dt_us, cfg.nominal_flight_plane_y_m, cfg.pulse_cfg.gravity_mps2);
            if (mono.valid) {
                out.admissible = true;
                out.reconstruction_mode = ReconstructionMode::kMonoEstimate;
                out.speed_mps = pm.vla_supported ? mono.speed_mps : pm.speed_mps;
                if (pm.vla_supported && mono.vla_valid) {
                    out.vla_deg = mono.vla_deg;
                    out.validity.vla = true;
                } else {
                    out.vla_deg = std::nullopt;
                    out.validity.vla = false;
                }
                out.hla_deg = std::nullopt;  // Strictly withheld on constant-Y plane!
                out.validity.speed = mono.speed_valid;
                out.validity.hla = false;
                out.validity.spin = false;
                out.publish_eligible = false;  // Simulator firewall blocks uncalibrated MONO_ESTIMATE!
                out.reason = pm.vla_supported
                    ? "MONO_STAGE1_FALLBACK (HLA withheld; stereo calibration required for simulator publish)"
                    : "MONO_STAGE1_FALLBACK (rolling/ambiguous VLA & HLA withheld)";
                return out;
            }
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
       << ",\"session_id\":\"" << JsonEscapeStr(shot.session_id) << "\""
       << ",\"captured_unix_ms\":" << shot.captured_unix_ms
       << ",\"captured_utc\":\"" << JsonEscapeStr(shot.captured_utc) << "\""
       << ",\"stale_for_sim\":" << (shot.stale_for_sim ? "true" : "false")
       << ",\"trigger_kind\":\"" << TriggerKindToStr(shot.trigger_kind) << "\""
       << ",\"strobe_mode\":\"" << StrobeModeToStr(shot.strobe_mode) << "\""
       << ",\"reconstruction_mode\":\"" << ReconModeToStr(shot.reconstruction_mode) << "\""
       << ",\"trajectory_model\":\"" << TrajectoryModelToStr(shot.trajectory_model) << "\""
       << ",\"publish_eligible\":" << (shot.publish_eligible ? "true" : "false")
       << ",\"velocity_reference\":\"" << JsonEscapeStr(shot.velocity_reference) << "\""
       << ",\"observed_span_us\":" << shot.observed_span_us;

    if (shot.first_observed_pulse_slot.has_value()) {
        os << ",\"first_observed_pulse_slot\":" << static_cast<unsigned int>(*shot.first_observed_pulse_slot);
    } else {
        os << ",\"first_observed_pulse_slot\":null";
    }
    if (shot.first_observed_midpoint_us.has_value()) {
        os << ",\"first_observed_midpoint_us\":" << *shot.first_observed_midpoint_us;
    } else {
        os << ",\"first_observed_midpoint_us\":null";
    }
    if (shot.p0_world_m.has_value()) {
        os << ",\"p0_world_m\":[" << (*shot.p0_world_m)[0] << ","
           << (*shot.p0_world_m)[1] << "," << (*shot.p0_world_m)[2] << "]";
    } else {
        os << ",\"p0_world_m\":null";
    }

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
        if (shot.rifle_spin_rpm.has_value()) {
            os << ",\"rifle_spin\":" << *shot.rifle_spin_rpm;
        } else {
            os << ",\"rifle_spin\":null";
        }
        if (shot.total_spin_rpm.has_value()) {
            os << ",\"total_spin\":" << *shot.total_spin_rpm;
        } else {
            os << ",\"total_spin\":null";
        }
        if (shot.effective_2d_spin_rpm.has_value()) {
            os << ",\"effective_2d_spin\":" << *shot.effective_2d_spin_rpm;
        } else {
            os << ",\"effective_2d_spin\":null";
        }
        if (shot.omega_world_rad_s.has_value()) {
            os << ",\"omega_world_rad_s\":[" << (*shot.omega_world_rad_s)[0] << ","
               << (*shot.omega_world_rad_s)[1] << "," << (*shot.omega_world_rad_s)[2] << "]";
        } else {
            os << ",\"omega_world_rad_s\":null";
        }
    } else {
        os << ",\"back_spin\":null,\"side_spin\":null,\"rifle_spin\":null"
           << ",\"total_spin\":null,\"effective_2d_spin\":null,\"omega_world_rad_s\":null";
    }
    os << ",\"spin_projection_basis\":\"" << JsonEscapeStr(shot.spin_projection_basis) << "\""
       << ",\"spin_source\":\"" << JsonEscapeStr(shot.spin_source) << "\"";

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
