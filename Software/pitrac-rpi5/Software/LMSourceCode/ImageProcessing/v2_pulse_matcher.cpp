/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v2_pulse_matcher.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace golf_sim::v4 {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct CandidateFit {
    std::vector<size_t> indices;
    std::vector<double> rel_dt_us;
    std::vector<double> midpoints_us;
    Vec3d p0_m{};
    Vec3d v0_mps{};
    double rms_mm = 0.0;
};

void EnumerateAssignments(
    const std::vector<PulseMatchObservation>& observations,
    const std::vector<ScheduledPulse>& scheduled_pulses,
    int max_interior_skips,
    int max_total_interior_skips,
    int total_skips_used,
    size_t start_idx,
    std::vector<size_t>& current,
    std::vector<std::vector<size_t>>& out) {

    const size_t n_obs = observations.size();
    const size_t n_pulses = scheduled_pulses.size();
    if (current.size() == n_obs) {
        out.push_back(current);
        return;
    }
    const size_t obs_pos = current.size();
    const uint8_t want_frame = observations[obs_pos].frame_index;
    const size_t remaining_obs = n_obs - obs_pos;
    size_t max_next = n_pulses - remaining_obs;
    if (!current.empty()) {
        const int gap_cap = std::max(0, max_interior_skips);
        const int remaining_total_skips = (max_total_interior_skips >= 0)
            ? std::max(0, max_total_interior_skips - total_skips_used)
            : gap_cap;
        const int max_gap_skips = std::min(gap_cap, remaining_total_skips);
        const size_t room = max_next - (current.back() + 1u);
        max_next = current.back() + 1u + std::min(room, static_cast<size_t>(max_gap_skips));
    }

    for (size_t i = start_idx; i <= max_next; ++i) {
        if (scheduled_pulses[i].frame_index != want_frame) {
            continue;
        }
        const int skips_here = current.empty()
            ? 0
            : static_cast<int>(i - current.back() - 1u);
        current.push_back(i);
        EnumerateAssignments(
            observations, scheduled_pulses, max_interior_skips, max_total_interior_skips,
            total_skips_used + skips_here, i + 1u, current, out);
        current.pop_back();
    }
}

CandidateFit FitBallistic3D(
    const std::vector<Vec3d>& obs,
    const std::vector<ScheduledPulse>& pulses,
    const std::vector<size_t>& indices,
    double gravity_mps2) {

    CandidateFit fit{};
    fit.indices = indices;
    const size_t n = obs.size();
    fit.midpoints_us.resize(n);
    fit.rel_dt_us.resize(n);

    const double t0_us = pulses[indices[0]].NominalMidpointUs();
    std::vector<double> dt_s(n, 0.0);
    for (size_t i = 0; i < n; ++i) {
        fit.midpoints_us[i] = pulses[indices[i]].NominalMidpointUs();
        fit.rel_dt_us[i] = fit.midpoints_us[i] - t0_us;
        dt_s[i] = fit.rel_dt_us[i] * 1e-6;
    }

    // Closed-form linear least squares for P(t) + 0.5*g*t^2*e_z = p0 + v0 * t
    double sum_t = 0.0, sum_tt = 0.0;
    Vec3d sum_y = {0.0, 0.0, 0.0};
    Vec3d sum_ty = {0.0, 0.0, 0.0};
    for (size_t i = 0; i < n; ++i) {
        const double t = dt_s[i];
        const Vec3d y = {
            obs[i][0],
            obs[i][1],
            obs[i][2] + 0.5 * gravity_mps2 * t * t,  // remove gravity drop along -Z
        };
        sum_t += t;
        sum_tt += t * t;
        for (int a = 0; a < 3; ++a) {
            sum_y[a] += y[a];
            sum_ty[a] += t * y[a];
        }
    }

    const double dn = static_cast<double>(n);
    const double det = dn * sum_tt - sum_t * sum_t;
    if (det <= 1e-18) {
        fit.rms_mm = std::numeric_limits<double>::infinity();
        return fit;
    }

    for (int a = 0; a < 3; ++a) {
        fit.p0_m[a] = (sum_tt * sum_y[a] - sum_t * sum_ty[a]) / det;
        fit.v0_mps[a] = (dn * sum_ty[a] - sum_t * sum_y[a]) / det;
    }

    double sq_err_sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double t = dt_s[i];
        const Vec3d pred = {
            fit.p0_m[0] + fit.v0_mps[0] * t,
            fit.p0_m[1] + fit.v0_mps[1] * t,
            fit.p0_m[2] + fit.v0_mps[2] * t - 0.5 * gravity_mps2 * t * t,
        };
        for (int a = 0; a < 3; ++a) {
            const double d = pred[a] - obs[i][a];
            sq_err_sum += d * d;
        }
    }
    fit.rms_mm = std::sqrt(sq_err_sum / dn) * 1000.0;
    return fit;
}

bool SameRelativeIntervals(const std::vector<double>& a, const std::vector<double>& b, double tol_us) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::abs(a[i] - b[i]) > tol_us) return false;
    }
    return true;
}

PulseMatchCandidate ToCandidateSummary(const CandidateFit& f, const PulseMatchConfig& cfg) {
    PulseMatchCandidate c{};
    c.pulse_indices = f.indices;
    c.rel_dt_us = f.rel_dt_us;
    c.rms_mm = f.rms_mm;
    const double vx = f.v0_mps[0];
    const double vy = f.v0_mps[1];
    const double vz = f.v0_mps[2];
    const double horiz = std::hypot(vx, vy);
    c.speed_mps = std::sqrt(vx * vx + vy * vy + vz * vz);
    c.vla_deg = std::atan2(vz, horiz) * (180.0 / kPi);
    double fx = cfg.flight_dir_horiz_world[0];
    double fy = cfg.flight_dir_horiz_world[1];
    const double fnorm = std::hypot(fx, fy);
    if (!std::isfinite(fnorm) || fnorm < 1e-9) {
        fx = 1.0;
        fy = 0.0;
    } else {
        fx /= fnorm;
        fy /= fnorm;
    }
    const double v_fwd = vx * fx + vy * fy;
    const double v_right = vx * fy - vy * fx;
    c.hla_deg = std::atan2(v_right, v_fwd) * (180.0 / kPi);
    return c;
}

double Compute1DZBallisticRmsMm(
    const std::vector<Vec3d>& obs,
    const std::vector<double>& dt_s,
    double z0,
    double vz0,
    double g) {
    const size_t n = obs.size();
    double sq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double t = dt_s[i];
        const double zp = z0 + vz0 * t - 0.5 * g * t * t;
        const double d = zp - obs[i][2];
        sq += d * d;
    }
    return std::sqrt(sq / static_cast<double>(n)) * 1000.0;
}

void FitLinearZ(
    const std::vector<Vec3d>& obs,
    const std::vector<double>& dt_s,
    double& z0_out,
    double& vz_out,
    double& rms_mm_out) {
    const size_t n = obs.size();
    double sum_t = 0.0, sum_tt = 0.0, sum_z = 0.0, sum_tz = 0.0;
    for (size_t i = 0; i < n; ++i) {
        sum_t += dt_s[i];
        sum_tt += dt_s[i] * dt_s[i];
        sum_z += obs[i][2];
        sum_tz += dt_s[i] * obs[i][2];
    }
    const double dn = static_cast<double>(n);
    const double det = dn * sum_tt - sum_t * sum_t;
    if (det <= 1e-18) {
        z0_out = obs[0][2];
        vz_out = 0.0;
        rms_mm_out = std::numeric_limits<double>::infinity();
        return;
    }
    z0_out = (sum_tt * sum_z - sum_t * sum_tz) / det;
    vz_out = (dn * sum_tz - sum_t * sum_z) / det;
    double sq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double d = (z0_out + vz_out * dt_s[i]) - obs[i][2];
        sq += d * d;
    }
    rms_mm_out = std::sqrt(sq / dn) * 1000.0;
}

bool Solve3x3(double A[3][3], double b[3], double x[3]) {
    for (int i = 0; i < 3; ++i) {
        int piv = i;
        for (int r = i + 1; r < 3; ++r) {
            if (std::abs(A[r][i]) > std::abs(A[piv][i])) piv = r;
        }
        if (std::abs(A[piv][i]) < 1e-18) return false;
        if (piv != i) {
            for (int c = i; c < 3; ++c) std::swap(A[i][c], A[piv][c]);
            std::swap(b[i], b[piv]);
        }
        const double inv = 1.0 / A[i][i];
        for (int c = i; c < 3; ++c) A[i][c] *= inv;
        b[i] *= inv;
        for (int r = 0; r < 3; ++r) {
            if (r == i) continue;
            const double f = A[r][i];
            for (int c = i; c < 3; ++c) A[r][c] -= f * A[i][c];
            b[r] -= f * b[i];
        }
    }
    x[0] = b[0];
    x[1] = b[1];
    x[2] = b[2];
    return true;
}

double FitMinUpwardBounceZRmsMm(
    const std::vector<Vec3d>& obs,
    const std::vector<double>& dt_s,
    double g,
    double min_dvz_mps) {
    const size_t n = obs.size();
    if (n < 3) return std::numeric_limits<double>::infinity();
    double best_rms = std::numeric_limits<double>::infinity();
    const double t_end = dt_s.back();
    if (t_end <= 1e-6) return best_rms;

    for (size_t j = 0; j + 1 < n; ++j) {
        const double ta = dt_s[j];
        const double tb_hi = dt_s[j + 1];
        for (int s = 0; s <= 20; ++s) {
            const double tb = ta + (static_cast<double>(s) / 20.0) * (tb_hi - ta);
            if (tb <= dt_s[0] + 1e-7 || tb >= t_end - 1e-7) continue;

            double ATA[3][3]{};
            double ATb[3]{};
            for (size_t i = 0; i < n; ++i) {
                const double t = dt_s[i];
                const double h = (t > tb) ? (t - tb) : 0.0;
                const double phi[3] = {1.0, t, h};
                const double y = obs[i][2] + 0.5 * g * t * t;
                for (int r = 0; r < 3; ++r) {
                    ATb[r] += phi[r] * y;
                    for (int c = 0; c < 3; ++c) {
                        ATA[r][c] += phi[r] * phi[c];
                    }
                }
            }
            double sol[3]{};
            if (!Solve3x3(ATA, ATb, sol)) continue;
            if (!std::isfinite(sol[2]) || sol[2] < min_dvz_mps) continue;
            double sq = 0.0;
            for (size_t i = 0; i < n; ++i) {
                const double t = dt_s[i];
                const double h = (t > tb) ? (t - tb) : 0.0;
                const double pred = sol[0] + sol[1] * t - 0.5 * g * t * t + sol[2] * h;
                const double d = pred - obs[i][2];
                sq += d * d;
            }
    best_rms = std::min(best_rms, std::sqrt(sq / static_cast<double>(n)) * 1000.0);
        }
    }
    return best_rms;
}

bool EvaluateInteriorBounce(
    const std::vector<Vec3d>& obs,
    const std::vector<double>& dt_s,
    double z0_ballistic,
    double vz0_ballistic,
    double gravity_mps2,
    double position_uncertainty_mm,
    double& z_rms_ballistic_mm_out,
    double& max_upward_vz_jump_mps_out,
    double& z_rms_bounce_mm_out) {
    const size_t n = obs.size();
    z_rms_ballistic_mm_out = Compute1DZBallisticRmsMm(obs, dt_s, z0_ballistic, vz0_ballistic, gravity_mps2);
    max_upward_vz_jump_mps_out = 0.0;
    z_rms_bounce_mm_out = std::numeric_limits<double>::infinity();
    if (n < 3u) return false;

    std::vector<double> vz_corr;
    std::vector<double> vz_raw;
    vz_corr.reserve(n - 1u);
    vz_raw.reserve(n - 1u);
    for (size_t j = 0; j + 1u < n; ++j) {
        const double dt_j = dt_s[j + 1u] - dt_s[j];
        if (dt_j > 1e-7) {
            const double vz_avg = (obs[j + 1u][2] - obs[j][2]) / dt_j;
            vz_raw.push_back(vz_avg);
            vz_corr.push_back(vz_avg + 0.5 * gravity_mps2 * (dt_s[j] + dt_s[j + 1u]));
        }
    }
    double max_jump = 0.0;
    double max_raw_jump = 0.0;
    for (size_t a = 0; a < vz_corr.size(); ++a) {
        for (size_t b = a + 1u; b < vz_corr.size(); ++b) {
            max_jump = std::max(max_jump, vz_corr[b] - vz_corr[a]);
            max_raw_jump = std::max(max_raw_jump, vz_raw[b] - vz_raw[a]);
        }
    }
    max_upward_vz_jump_mps_out = max_jump;

    double z0_lin = 0.0, vz_lin = 0.0, z_rms_linear_mm = 0.0;
    FitLinearZ(obs, dt_s, z0_lin, vz_lin, z_rms_linear_mm);
    const double pos_unc = std::max(0.0, position_uncertainty_mm);
    // Flat mat-rolling trajectories are linear in Z (curvature comes purely from +0.5*g*t^2);
    // keep them routed to the rolling/ambiguous classifier rather than interior bounce rejection.
    const bool is_flat_roll =
        (z_rms_linear_mm <= std::max(0.4, 0.4 * pos_unc)) && (max_raw_jump < 0.15);
    if (is_flat_roll) {
        return false;
    }

    const double min_bal_rms_mm = (n >= 4u)
        ? std::max(1.0, 1.2 * pos_unc)
        : std::max(1.5, 1.5 * pos_unc);
    const double min_jump_mps = (z_rms_ballistic_mm_out >= std::max(2.0, 2.0 * pos_unc))
        ? 0.20
        : 0.35;
    const double min_fit_dvz_mps = (n >= 4u) ? 0.55 : min_jump_mps;
    const double min_improve_mm = (n >= 4u) ? 0.6 : 0.8;
    z_rms_bounce_mm_out = FitMinUpwardBounceZRmsMm(obs, dt_s, gravity_mps2, min_fit_dvz_mps);

    return z_rms_ballistic_mm_out >= min_bal_rms_mm &&
           max_upward_vz_jump_mps_out >= min_jump_mps &&
           z_rms_bounce_mm_out <= 0.35 * z_rms_ballistic_mm_out &&
           (z_rms_ballistic_mm_out - z_rms_bounce_mm_out) >= min_improve_mm;
}

double ComputeXYBallisticRmsMm(
    const std::vector<Vec3d>& obs,
    const std::vector<double>& dt_s,
    const CandidateFit& fit) {
    const size_t n = obs.size();
    if (n == 0u) return std::numeric_limits<double>::infinity();
    double sq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double dx = (fit.p0_m[0] + fit.v0_mps[0] * dt_s[i]) - obs[i][0];
        const double dy = (fit.p0_m[1] + fit.v0_mps[1] * dt_s[i]) - obs[i][1];
        sq += dx * dx + dy * dy;
    }
    return std::sqrt(sq / static_cast<double>(n)) * 1000.0;
}

}  // namespace

PulseMatchResult MatchPulsesPhysical3D(
    const std::vector<PulseMatchObservation>& observations,
    const std::vector<ScheduledPulse>& scheduled_pulses,
    const PulseMatchConfig& cfg,
    std::optional<double> v_beam_diagnostic_mps) {

    PulseMatchResult out{};
    const size_t n_obs = observations.size();
    const size_t n_pulses = scheduled_pulses.size();

    if (n_obs < 2 || n_pulses < n_obs) {
        out.status = PulseMatchStatus::kInsufficientData;
        out.reason = "Need >= 2 3D observations and at least as many scheduled pulses";
        return out;
    }

    // Verify scheduled pulse midpoints are strictly increasing and frame indices non-decreasing
    for (size_t i = 1; i < n_pulses; ++i) {
        if (scheduled_pulses[i].NominalMidpointUs() <= scheduled_pulses[i - 1].NominalMidpointUs()) {
            out.status = PulseMatchStatus::kInsufficientData;
            out.reason = "Scheduled pulse midpoints are not strictly increasing";
            return out;
        }
        if (scheduled_pulses[i].frame_index < scheduled_pulses[i - 1].frame_index) {
            out.status = PulseMatchStatus::kInsufficientData;
            out.reason = "Scheduled pulse frame indices are not non-decreasing";
            return out;
        }
    }
    for (size_t i = 1; i < n_obs; ++i) {
        if (observations[i].frame_index < observations[i - 1].frame_index) {
            out.status = PulseMatchStatus::kInsufficientData;
            out.reason = "Observation frame indices are not non-decreasing";
            return out;
        }
    }

    std::vector<Vec3d> observations_world_m;
    observations_world_m.reserve(n_obs);
    for (const auto& ob : observations) {
        observations_world_m.push_back(ob.world_m);
    }

    std::vector<std::vector<size_t>> assignments;
    std::vector<size_t> cur;
    cur.reserve(n_obs);
    EnumerateAssignments(
        observations, scheduled_pulses, cfg.max_interior_skips, cfg.max_total_interior_skips, 0, 0, cur, assignments);
    if (assignments.empty()) {
        out.status = PulseMatchStatus::kInsufficientData;
        out.reason = "No feasible pulse-to-observation assignment";
        return out;
    }

    std::vector<CandidateFit> fits;
    fits.reserve(assignments.size());
    for (const auto& idx : assignments) {
        CandidateFit f = FitBallistic3D(observations_world_m, scheduled_pulses, idx, cfg.gravity_mps2);
        // Reject unphysical negative/zero forward speed along +X target or excessive speed > 130 m/s
        const double spd = std::sqrt(f.v0_mps[0] * f.v0_mps[0] + f.v0_mps[1] * f.v0_mps[1] + f.v0_mps[2] * f.v0_mps[2]);
        if (std::isfinite(f.rms_mm) && spd > 0.2 && spd < 130.0) {
            fits.push_back(std::move(f));
        }
    }

    if (fits.empty()) {
        out.status = PulseMatchStatus::kResidualTooHigh;
        out.reason = "No physically plausible ballistic fit found";
        return out;
    }

    std::sort(fits.begin(), fits.end(), [](const CandidateFit& a, const CandidateFit& b) {
        return a.rms_mm < b.rms_mm;
    });

    const CandidateFit& best = fits.front();
    out.competing_candidates.push_back(ToCandidateSummary(best, cfg));
    for (size_t i = 1; i < fits.size(); ++i) {
        if (!SameRelativeIntervals(best.rel_dt_us, fits[i].rel_dt_us, cfg.dt_equality_tol_us)) {
            if (!out.second_best_distinct_rms_mm.has_value()) {
                out.second_best_distinct_rms_mm = fits[i].rms_mm;
            }
            if (out.competing_candidates.size() < 5u) {
                out.competing_candidates.push_back(ToCandidateSummary(fits[i], cfg));
            }
        }
    }

    const size_t n = best.rel_dt_us.size();
    std::vector<double> dt_s(n, 0.0);
    for (size_t i = 0; i < n; ++i) dt_s[i] = best.rel_dt_us[i] * 1e-6;
    const double span_us = best.rel_dt_us.back() - best.rel_dt_us.front();
    out.observed_span_us = span_us;

    out.z_rms_ballistic_mm = Compute1DZBallisticRmsMm(
        observations_world_m, dt_s, best.p0_m[2], best.v0_mps[2], cfg.gravity_mps2);
    double z0_lin = 0.0, vz_lin = 0.0;
    FitLinearZ(observations_world_m, dt_s, z0_lin, vz_lin, out.z_rms_linear_mm);
    const double T_s = span_us * 1e-6;
    const double gravity_drop_mm = 0.5 * cfg.gravity_mps2 * T_s * T_s * 1000.0;
    const double horiz = std::hypot(best.v0_mps[0], best.v0_mps[1]);
    const bool mat_roll = n >= 3u && gravity_drop_mm >= cfg.min_roll_gravity_drop_mm &&
        out.z_rms_linear_mm <= 0.5 * out.z_rms_ballistic_mm &&
        (out.z_rms_ballistic_mm - out.z_rms_linear_mm) >= 0.4 &&
        std::abs(vz_lin) <= std::max(0.15, 0.05 * horiz);

    // A flat 87 fps putt can exceed 4 mm RMS solely from fitting free fall.
    // Only when the frames fix the assignment independently of that fit, gate
    // the rolling model's actual 3D residual. Keep the bounce veto below.
    const bool frame_resolved_roll = mat_roll && assignments.size() == 1u &&
        observations.front().frame_index != observations.back().frame_index;
    if (frame_resolved_roll && !(horiz > 0.2 && horiz < 130.0)) {
        // Do not let the gravity term in the discarded airborne fit supply
        // the minimum speed for a stationary object seen in every frame.
        out.status = PulseMatchStatus::kResidualTooHigh;
        out.reason = "No physically plausible rolling speed";
        return out;
    }
    const double model_rms_mm = frame_resolved_roll
        ? std::hypot(ComputeXYBallisticRmsMm(observations_world_m, dt_s, best), out.z_rms_linear_mm)
        : best.rms_mm;
    if (model_rms_mm > cfg.max_rms_residual_mm) {
        if (n >= 3u) {
            const double xy_rms_mm = ComputeXYBallisticRmsMm(observations_world_m, dt_s, best);
            double z_bal = 0.0, jump = 0.0, z_bounce = 0.0;
            if (xy_rms_mm <= cfg.max_rms_residual_mm &&
                EvaluateInteriorBounce(observations_world_m, dt_s, best.p0_m[2], best.v0_mps[2],
                                       cfg.gravity_mps2, cfg.position_uncertainty_mm,
                                       z_bal, jump, z_bounce) &&
                z_bounce <= cfg.max_rms_residual_mm) {
                out.z_rms_ballistic_mm = z_bal;
                out.max_upward_vz_jump_mps = jump;
                out.z_rms_bounce_mm = z_bounce;
                out.trajectory_model = TrajectoryModel::kBounceOrImpulse;
                out.status = PulseMatchStatus::kNonBallisticBounce;
                out.kinematics_valid = false;
                out.vla_supported = false;
                out.rms_residual_mm = best.rms_mm;
                out.reason = "Non-ballistic interior upward bounce/impulse detected";
                return out;
            }
        }
        out.status = PulseMatchStatus::kResidualTooHigh;
        out.rms_residual_mm = model_rms_mm;
        out.reason = frame_resolved_roll ? "Rolling 3D RMS residual exceeds gate"
                                         : "Best ballistic 3D RMS residual exceeds gate";
        return out;
    }

    // Apply Finding 17 noise-aware tie/ambiguity rule:
    // Competing distinct-timing hypotheses within effective_tie_margin_mm OR both inside
    // the statistical 3D observation noise floor fail closed as kAmbiguousTiming (never weighted by v_beam).
    const double pos_unc = std::max(0.0, cfg.position_uncertainty_mm);
    const double effective_tie_margin_mm = (n_obs <= 3u)
        ? std::max(cfg.tie_residual_margin_mm, 1.0 * pos_unc)
        : std::max(cfg.tie_residual_margin_mm, 0.75 * pos_unc);
    const double noise_floor_mm = (n_obs <= 3u)
        ? (cfg.ambiguous_noise_floor_scale_n3 * pos_unc)
        : (cfg.ambiguous_noise_floor_scale_n4plus * pos_unc);

    bool has_equal_dt_tie = false;
    bool has_different_dt_tie = false;
    for (size_t i = 1; i < fits.size(); ++i) {
        const bool same_dt = SameRelativeIntervals(best.rel_dt_us, fits[i].rel_dt_us, cfg.dt_equality_tol_us);
        const bool within_margin = (fits[i].rms_mm - best.rms_mm) <= effective_tie_margin_mm;
        const bool both_in_noise_floor =
            !same_dt && (pos_unc > 0.0) && (best.rms_mm <= noise_floor_mm) && (fits[i].rms_mm <= noise_floor_mm);
        if (same_dt) {
            if ((fits[i].rms_mm - best.rms_mm) <= cfg.tie_residual_margin_mm) {
                has_equal_dt_tie = true;
            }
        } else if (within_margin || both_in_noise_floor) {
            has_different_dt_tie = true;
            break;
        }
    }

    if (has_different_dt_tie) {
        out.status = PulseMatchStatus::kAmbiguousTiming;
        out.kinematics_valid = false;
        out.rms_residual_mm = best.rms_mm;
        out.reason = "Competing pulse assignments with differing relative dt_ij lie within timing ambiguity/noise tolerance";
        return out;
    }

    if (n >= 3u) {
        double z_bal = 0.0, jump = 0.0, z_bounce = 0.0;
        const bool bounced = EvaluateInteriorBounce(
            observations_world_m, dt_s, best.p0_m[2], best.v0_mps[2],
            cfg.gravity_mps2, cfg.position_uncertainty_mm, z_bal, jump, z_bounce);
        out.max_upward_vz_jump_mps = jump;
        out.z_rms_bounce_mm = z_bounce;
        if (bounced) {
            out.trajectory_model = TrajectoryModel::kBounceOrImpulse;
            out.status = PulseMatchStatus::kNonBallisticBounce;
            out.kinematics_valid = false;
            out.vla_supported = false;
            out.rms_residual_mm = best.rms_mm;
            out.reason = "Non-ballistic interior upward bounce/impulse detected";
            return out;
        }
    }

    out.kinematics_valid = true;
    out.relative_dt_us = best.rel_dt_us;
    out.p0_m = best.p0_m;
    out.velocity_mps = best.v0_mps;
    out.rms_residual_mm = model_rms_mm;

    const double vx = best.v0_mps[0];
    const double vy = best.v0_mps[1];
    const double vz = best.v0_mps[2];
    out.speed_mps = std::sqrt(vx * vx + vy * vy + vz * vz);
    out.vla_deg = std::atan2(vz, horiz) * (180.0 / kPi);

    if (n >= 2u) {
        const double vla_lin_deg = std::atan2(vz_lin, horiz) * (180.0 / kPi);
        const double vla_gravity_shift_deg = std::abs(out.vla_deg - vla_lin_deg);
        if (mat_roll) {
            out.trajectory_model = TrajectoryModel::kMatRolling;
            out.vla_supported = false;
            out.speed_mps = horiz;
            out.velocity_mps[2] = vz_lin;
            if (frame_resolved_roll) out.p0_m[2] = z0_lin;
            out.vla_deg = 0.0;
        } else if (std::abs(vz_lin) <= std::max(0.25, 0.06 * horiz) &&
                   (n == 2u || out.z_rms_linear_mm <= std::max(1.5, 1.5 * cfg.position_uncertainty_mm)) &&
                   (n == 2u || (out.z_rms_linear_mm - out.z_rms_ballistic_mm) <
                                   std::max(0.4, 0.5 * cfg.position_uncertainty_mm)) &&
                   vla_gravity_shift_deg >= 0.5) {
            out.trajectory_model = TrajectoryModel::kAmbiguousRollVsFlight;
            out.vla_supported = false;
            out.speed_mps = horiz;
        }
    }

    // Compute HLA in the right-handed horizontal target frame {fwd, right = fwd x up}
    // matching v2_spin_estimator.cpp and raw12_charuco_calibrator.py (+X target, +Y away
    // from LM, +Z up): right_of_target = (fy, -fx, 0), so positive HLA is rightward/push
    // and negative HLA is leftward/pull for both RH (+X) and LH (-X) golfers, while
    // straight shots report 0.0 deg (never +/-180 deg).
    double fx = cfg.flight_dir_horiz_world[0];
    double fy = cfg.flight_dir_horiz_world[1];
    const double fnorm = std::hypot(fx, fy);
    if (!std::isfinite(fnorm) || fnorm < 1e-9) {
        fx = 1.0;
        fy = 0.0;
    } else {
        fx /= fnorm;
        fy /= fnorm;
    }
    const double v_fwd = vx * fx + vy * fy;
    const double v_right = vx * fy - vy * fx;
    out.hla_deg = std::atan2(v_right, v_fwd) * (180.0 / kPi);

    if (span_us > 1.0) {
        out.speed_sigma_mps = out.speed_mps * (std::sqrt(2.0) * cfg.timing_uncertainty_us / span_us);
    }

    if (v_beam_diagnostic_mps.has_value() && *v_beam_diagnostic_mps > 0.1) {
        out.v_beam_consistency_ratio = out.speed_mps / (*v_beam_diagnostic_mps);
    }

    if (has_equal_dt_tie) {
        out.status = PulseMatchStatus::kMatchedRelativeOnly;
        out.absolute_slot_resolved = false;
        out.reason = "Uniform-interval shift tie: relative kinematics retained without fabricating absolute slot k0";
    } else {
        out.status = PulseMatchStatus::kMatchedExact;
        out.absolute_slot_resolved = true;
        out.matched_pulse_indices = best.indices;
        out.nominal_scheduled_midpoints_us = best.midpoints_us;
        out.first_observed_pulse_slot = scheduled_pulses[best.indices.front()].slot_index;
        out.first_observed_midpoint_us = best.midpoints_us.front();
        if (out.trajectory_model == TrajectoryModel::kMatRolling) {
            out.reason = "Matched exact pulse indices (mat rolling trajectory; VLA withheld)";
        } else if (out.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight) {
            out.reason = "Matched exact pulse indices (ambiguous roll vs flight; VLA withheld)";
        } else {
            out.reason = "Matched exact pulse indices";
        }
    }
    return out;
}

PulseMatchResult MatchPulsesPhysical3D(
    const std::vector<Vec3d>& observations_world_m,
    const std::vector<ScheduledPulse>& scheduled_pulses,
    const PulseMatchConfig& cfg,
    std::optional<double> v_beam_diagnostic_mps) {

    std::vector<PulseMatchObservation> obs;
    obs.reserve(observations_world_m.size());
    for (const auto& pt : observations_world_m) {
        obs.push_back(PulseMatchObservation{pt, 0});
    }
    return MatchPulsesPhysical3D(obs, scheduled_pulses, cfg, v_beam_diagnostic_mps);
}

}  // namespace golf_sim::v4
