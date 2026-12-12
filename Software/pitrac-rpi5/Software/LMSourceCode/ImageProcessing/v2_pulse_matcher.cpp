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
    size_t n_obs,
    size_t n_pulses,
    int max_interior_skips,
    size_t start_idx,
    std::vector<size_t>& current,
    std::vector<std::vector<size_t>>& out) {

    if (current.size() == n_obs) {
        out.push_back(current);
        return;
    }
    const size_t remaining_obs = n_obs - current.size();
    const size_t max_next = current.empty()
        ? (n_pulses - remaining_obs)
        : std::min<size_t>(n_pulses - remaining_obs, current.back() + 1u + static_cast<size_t>(max_interior_skips));

    for (size_t i = start_idx; i <= max_next; ++i) {
        current.push_back(i);
        EnumerateAssignments(n_obs, n_pulses, max_interior_skips, i + 1u, current, out);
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

}  // namespace

PulseMatchResult MatchPulsesPhysical3D(
    const std::vector<Vec3d>& observations_world_m,
    const std::vector<ScheduledPulse>& scheduled_pulses,
    const PulseMatchConfig& cfg,
    std::optional<double> v_beam_diagnostic_mps) {

    PulseMatchResult out{};
    const size_t n_obs = observations_world_m.size();
    const size_t n_pulses = scheduled_pulses.size();

    if (n_obs < 2 || n_pulses < n_obs) {
        out.status = PulseMatchStatus::kInsufficientData;
        out.reason = "Need >= 2 3D observations and at least as many scheduled pulses";
        return out;
    }

    // Verify scheduled pulse midpoints are strictly increasing
    for (size_t i = 1; i < n_pulses; ++i) {
        if (scheduled_pulses[i].NominalMidpointUs() <= scheduled_pulses[i - 1].NominalMidpointUs()) {
            out.status = PulseMatchStatus::kInsufficientData;
            out.reason = "Scheduled pulse midpoints are not strictly increasing";
            return out;
        }
    }

    std::vector<std::vector<size_t>> assignments;
    std::vector<size_t> cur;
    cur.reserve(n_obs);
    EnumerateAssignments(n_obs, n_pulses, cfg.max_interior_skips, 0, cur, assignments);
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
    if (best.rms_mm > cfg.max_rms_residual_mm) {
        out.status = PulseMatchStatus::kResidualTooHigh;
        out.rms_residual_mm = best.rms_mm;
        out.reason = "Best ballistic 3D RMS residual exceeds gate";
        return out;
    }

    // Apply exact Rev 3.1 §7 D3 tie rule across all candidates within tie_residual_margin_mm
    bool has_equal_dt_tie = false;
    bool has_different_dt_tie = false;
    for (size_t i = 1; i < fits.size(); ++i) {
        if (fits[i].rms_mm - best.rms_mm > cfg.tie_residual_margin_mm) break;
        if (SameRelativeIntervals(best.rel_dt_us, fits[i].rel_dt_us, cfg.dt_equality_tol_us)) {
            has_equal_dt_tie = true;
        } else {
            has_different_dt_tie = true;
            break;
        }
    }

    if (has_different_dt_tie) {
        out.status = PulseMatchStatus::kAmbiguousTiming;
        out.kinematics_valid = false;
        out.rms_residual_mm = best.rms_mm;
        out.reason = "Competing pulse assignments with differing relative dt_ij have indistinguishable residuals";
        return out;
    }

    out.kinematics_valid = true;
    out.relative_dt_us = best.rel_dt_us;
    out.p0_m = best.p0_m;
    out.velocity_mps = best.v0_mps;
    out.rms_residual_mm = best.rms_mm;

    const double vx = best.v0_mps[0];
    const double vy = best.v0_mps[1];
    const double vz = best.v0_mps[2];
    const double horiz = std::hypot(vx, vy);
    out.speed_mps = std::sqrt(vx * vx + vy * vy + vz * vz);
    out.vla_deg = std::atan2(vz, horiz) * (180.0 / kPi);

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

    const double span_us = best.rel_dt_us.back() - best.rel_dt_us.front();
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
    }
    return out;
}

}  // namespace golf_sim::v4
