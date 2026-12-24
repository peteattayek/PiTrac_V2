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

enum class BounceEvidence { kNone, kInconclusive, kConfirmed };

BounceEvidence EvaluateInteriorBounce(
    const std::vector<Vec3d>& obs,
    const std::vector<double>& dt_s,
    double z0_ballistic,
    double vz0_ballistic,
    double gravity_mps2,
    double position_uncertainty_mm,
    double& z_rms_ballistic_mm_out,
    double& max_upward_vz_jump_mps_out,
    double& z_rms_bounce_mm_out,
    double* max_raw_vz_jump_mps_out = nullptr) {
    const size_t n = obs.size();
    z_rms_ballistic_mm_out = Compute1DZBallisticRmsMm(obs, dt_s, z0_ballistic, vz0_ballistic, gravity_mps2);
    max_upward_vz_jump_mps_out = 0.0;
    if (max_raw_vz_jump_mps_out) *max_raw_vz_jump_mps_out = 0.0;
    z_rms_bounce_mm_out = std::numeric_limits<double>::infinity();
    if (n < 3u) return BounceEvidence::kNone;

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
    if (max_raw_vz_jump_mps_out) *max_raw_vz_jump_mps_out = max_raw_jump;

    double z0_lin = 0.0, vz_lin = 0.0, z_rms_linear_mm = 0.0;
    FitLinearZ(obs, dt_s, z0_lin, vz_lin, z_rms_linear_mm);
    const double pos_unc = std::max(0.0, position_uncertainty_mm);
    // Flat mat-rolling trajectories are linear in Z (curvature comes purely from +0.5*g*t^2);
    // keep them routed to the rolling/ambiguous classifier rather than interior bounce rejection.
    const bool is_flat_roll =
        (z_rms_linear_mm <= std::max(0.4, 0.4 * pos_unc)) && (max_raw_jump < 0.15);
    if (is_flat_roll) {
        return BounceEvidence::kNone;
    }

    const double min_bal_rms_mm = (n >= 4u)
        ? std::max(1.0, 1.2 * pos_unc)
        : std::max(1.5, 1.5 * pos_unc);
    const double min_jump_mps = (z_rms_ballistic_mm_out >= std::max(2.0, 2.0 * pos_unc))
        ? 0.20
        : 0.35;
    const double min_fit_dvz_mps = (n >= 4u) ? 0.55 : min_jump_mps;
    const double min_improve_mm = (n >= 4u) ? 0.6 : 0.8;
    const double min_linear_improve_mm = std::max(0.4, 0.4 * pos_unc);
    z_rms_bounce_mm_out = FitMinUpwardBounceZRmsMm(obs, dt_s, gravity_mps2, min_fit_dvz_mps);

    // A genuine physical upward bounce must beat both the airborne parabola and a straight
    // linear Z(t) roll by a real margin. On 8-12 frame 87 fps rolling movies, sub-mm stereo Z
    // jitter can create >0.15 m/s pairwise raw vz spread while linear Z still fits far better
    // than a single-hinge bounce (which carries -0.5*g*t^2 sag on both halves).
    const bool beats_linear_roll =
        (z_rms_bounce_mm_out < 0.75 * z_rms_linear_mm) &&
        ((z_rms_linear_mm - z_rms_bounce_mm_out) >= min_linear_improve_mm);

    const bool beats_ballistic =
        z_rms_ballistic_mm_out >= min_bal_rms_mm &&
        max_upward_vz_jump_mps_out >= min_jump_mps &&
        z_rms_bounce_mm_out <= 0.35 * z_rms_ballistic_mm_out &&
        (z_rms_ballistic_mm_out - z_rms_bounce_mm_out) >= min_improve_mm;
    if (!beats_ballistic) return BounceEvidence::kNone;
    return beats_linear_roll ? BounceEvidence::kConfirmed : BounceEvidence::kInconclusive;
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

struct RollingDecelFit {
    bool accepted = false;
    Vec3d p0_xy_m = {0.0, 0.0, 0.0};
    Vec3d v0_xy_mps = {0.0, 0.0, 0.0};
    double v0_mps = 0.0;
    double a_along_mps2 = 0.0;
    double xy_rms_mm = std::numeric_limits<double>::infinity();
};

// Constrained along-track constant-deceleration model for long mat-rolling putts:
//   s(t) = s0 + v_s0*t + 0.5*a_along*t^2  with a_along in [-8.0, 0.0] m/s^2, v_s0 > 0, v(T) >= 0
//   c(t) = c0 + v_c*t                      (cross-track linear)
// Recovers initial launch speed v0 at t = 0 and keeps long 100-150 ms putts within residual gates.
RollingDecelFit FitRollingHorizontalDecel(
    const std::vector<Vec3d>& obs,
    const std::vector<double>& dt_s,
    const CandidateFit& linear_fit,
    double xy_rms_const_mm) {

    constexpr double kMinDecelSpanSec = 0.040;
    constexpr double kMinTurfAccelMps2 = -8.0;
    constexpr double kMaxDecelRmsRatio = 0.85;
    constexpr double kMinDecelRmsImproveMm = 0.15;

    RollingDecelFit out{};
    const size_t n = obs.size();
    if (n < 4u || dt_s.size() != n || !std::isfinite(xy_rms_const_mm)) {
        return out;
    }
    const double t0 = dt_s.front();
    const double T_s = dt_s.back() - t0;
    if (!std::isfinite(T_s) || T_s < kMinDecelSpanSec) {
        return out;
    }

    const double vx_lin = linear_fit.v0_mps[0];
    const double vy_lin = linear_fit.v0_mps[1];
    const double horiz_lin = std::hypot(vx_lin, vy_lin);
    if (!std::isfinite(horiz_lin) || horiz_lin <= 1e-6) {
        return out;
    }

    const double ux = vx_lin / horiz_lin;
    const double uy = vy_lin / horiz_lin;
    const double wx = -uy;
    const double wy = ux;

    std::vector<double> s(n, 0.0);
    std::vector<double> c(n, 0.0);
    double ATA[3][3]{};
    double ATb[3]{};
    double sum_t = 0.0, sum_tt = 0.0, sum_c = 0.0, sum_tc = 0.0;

    for (size_t i = 0; i < n; ++i) {
        const double t = dt_s[i] - t0;
        const double tau = t / T_s;
        s[i] = obs[i][0] * ux + obs[i][1] * uy;
        c[i] = obs[i][0] * wx + obs[i][1] * wy;
        const double phi[3] = {1.0, tau, tau * tau};
        for (int r = 0; r < 3; ++r) {
            ATb[r] += phi[r] * s[i];
            for (int col = 0; col < 3; ++col) {
                ATA[r][col] += phi[r] * phi[col];
            }
        }
        sum_t += t;
        sum_tt += t * t;
        sum_c += c[i];
        sum_tc += t * c[i];
    }

    double beta[3]{};
    if (!Solve3x3(ATA, ATb, beta)) {
        return out;
    }
    const double dn = static_cast<double>(n);
    const double det_lin = dn * sum_tt - sum_t * sum_t;
    if (det_lin <= 1e-18) {
        return out;
    }

    double s0 = beta[0];
    double vs0 = beta[1] / T_s;
    double a_along = 2.0 * beta[2] / (T_s * T_s);

    // Unconstrained acceleration (>= 0) is non-physical for turf friction; fall back to constant velocity.
    if (!std::isfinite(a_along) || a_along >= 0.0) {
        return out;
    }
    if (a_along < kMinTurfAccelMps2) {
        a_along = kMinTurfAccelMps2;
        double sum_sa = 0.0, sum_tsa = 0.0;
        for (size_t i = 0; i < n; ++i) {
            const double t = dt_s[i] - t0;
            const double sa = s[i] - 0.5 * a_along * t * t;
            sum_sa += sa;
            sum_tsa += t * sa;
        }
        s0 = (sum_tt * sum_sa - sum_t * sum_tsa) / det_lin;
        vs0 = (dn * sum_tsa - sum_t * sum_sa) / det_lin;
    }
    if (vs0 < -a_along * T_s) {
        // The optimum lies on the stopping boundary v(T) = 0. Refit the
        // intercept and slope on s = s0 + v0 * (t - t^2/(2T)), rather than
        // discarding a near-stop for a tiny negative terminal-speed error.
        double sum_u = 0.0, sum_uu = 0.0, sum_s = 0.0, sum_us = 0.0;
        for (size_t i = 0; i < n; ++i) {
            const double t = dt_s[i] - t0;
            const double u = t * (1.0 - 0.5 * t / T_s);
            sum_u += u;
            sum_uu += u * u;
            sum_s += s[i];
            sum_us += u * s[i];
        }
        const double det_stop = dn * sum_uu - sum_u * sum_u;
        if (det_stop <= 1e-18) return out;
        const double stop_speed = (dn * sum_us - sum_u * sum_s) / det_stop;
        a_along = std::max(kMinTurfAccelMps2, -stop_speed / T_s);
        vs0 = -a_along * T_s;
        s0 = (sum_s - vs0 * sum_u) / dn;
    }

    const double c0 = (sum_tt * sum_c - sum_t * sum_tc) / det_lin;
    const double vc = (dn * sum_tc - sum_t * sum_c) / det_lin;
    const double v0 = std::hypot(vs0, vc);
    if (!std::isfinite(s0) || !std::isfinite(vs0) || !std::isfinite(c0) || !std::isfinite(vc) ||
        !std::isfinite(v0) || vs0 <= 0.0 || v0 <= 0.2 || v0 >= 130.0) {
        return out;
    }

    double sq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double t = dt_s[i] - t0;
        const double s_pred = s0 + vs0 * t + 0.5 * a_along * t * t;
        const double c_pred = c0 + vc * t;
        const double dx = (s_pred * ux + c_pred * wx) - obs[i][0];
        const double dy = (s_pred * uy + c_pred * wy) - obs[i][1];
        sq += dx * dx + dy * dy;
    }
    const double xy_rms_mm = std::sqrt(sq / dn) * 1000.0;
    if (!std::isfinite(xy_rms_mm) ||
        !(xy_rms_mm < kMaxDecelRmsRatio * xy_rms_const_mm &&
          (xy_rms_const_mm - xy_rms_mm) >= kMinDecelRmsImproveMm)) {
        return out;
    }

    out.accepted = true;
    out.p0_xy_m = {s0 * ux + c0 * wx, s0 * uy + c0 * wy, 0.0};
    out.v0_xy_mps = {vs0 * ux + vc * wx, vs0 * uy + vc * wy, 0.0};
    out.v0_mps = v0;
    out.a_along_mps2 = a_along;
    out.xy_rms_mm = xy_rms_mm;
    return out;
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
    out.gravity_drop_mm = gravity_drop_mm;
    const double horiz = std::hypot(best.v0_mps[0], best.v0_mps[1]);
    const bool mat_roll = n >= 3u && gravity_drop_mm >= cfg.min_roll_gravity_drop_mm &&
        out.z_rms_linear_mm <= 0.5 * out.z_rms_ballistic_mm &&
        (out.z_rms_ballistic_mm - out.z_rms_linear_mm) >= 0.4 &&
        std::abs(vz_lin) <= std::max(0.15, 0.05 * horiz);

    const double xy_rms_const_mm = ComputeXYBallisticRmsMm(observations_world_m, dt_s, best);
    const RollingDecelFit roll_decel = mat_roll
        ? FitRollingHorizontalDecel(observations_world_m, dt_s, best, xy_rms_const_mm)
        : RollingDecelFit{};

    // A flat 87 fps putt can exceed 4 mm RMS solely from fitting free fall or constant XY speed.
    // A unique multi-frame assignment or a complete >=4-point pulse train
    // fixes timing independently of the fit. Preserve the conservative gate
    // for competing assignments and the separate bounce veto below.
    const bool resolved_roll = mat_roll && assignments.size() == 1u &&
        (n >= 4u || observations.front().frame_index != observations.back().frame_index);
    const double roll_horiz_speed = roll_decel.accepted ? roll_decel.v0_mps : horiz;
    if (resolved_roll && !(roll_horiz_speed > 0.2 && roll_horiz_speed < 130.0)) {
        // Do not let the gravity term in the discarded airborne fit supply
        // the minimum speed for a stationary object seen in every frame.
        out.status = PulseMatchStatus::kResidualTooHigh;
        out.reason = "No physically plausible rolling speed";
        return out;
    }
    const double xy_rms_roll_mm = roll_decel.accepted ? roll_decel.xy_rms_mm : xy_rms_const_mm;
    const double model_rms_mm = resolved_roll
        ? std::hypot(xy_rms_roll_mm, out.z_rms_linear_mm)
        : best.rms_mm;
    if (model_rms_mm > cfg.max_rms_residual_mm) {
        if (n >= 3u) {
            double z_bal = 0.0, jump = 0.0, z_bounce = 0.0;
            if (xy_rms_const_mm <= cfg.max_rms_residual_mm &&
                EvaluateInteriorBounce(observations_world_m, dt_s, best.p0_m[2], best.v0_mps[2],
                                       cfg.gravity_mps2, cfg.position_uncertainty_mm,
                                       z_bal, jump, z_bounce) == BounceEvidence::kConfirmed &&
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
        out.reason = resolved_roll ? "Rolling 3D RMS residual exceeds gate"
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

    bool uncertain_rebound = false;
    if (n >= 3u) {
        double z_bal = 0.0, jump = 0.0, z_bounce = 0.0, max_raw_jump = 0.0;
        const auto evidence = EvaluateInteriorBounce(
            observations_world_m, dt_s, best.p0_m[2], best.v0_mps[2],
            cfg.gravity_mps2, cfg.position_uncertainty_mm, z_bal, jump, z_bounce, &max_raw_jump);
        out.max_upward_vz_jump_mps = jump;
        out.z_rms_bounce_mm = z_bounce;
        if (evidence == BounceEvidence::kConfirmed) {
            out.trajectory_model = TrajectoryModel::kBounceOrImpulse;
            out.status = PulseMatchStatus::kNonBallisticBounce;
            out.kinematics_valid = false;
            out.vla_supported = false;
            out.rms_residual_mm = best.rms_mm;
            out.reason = "Non-ballistic interior upward bounce/impulse detected";
            return out;
        }
        // Missing the frame of contact can hide a real rebound below the
        // absolute improvement margin. Don't promote a rejected flight fit
        // to a verified putt unless the rolling model fits at least as well.
        uncertain_rebound = evidence == BounceEvidence::kInconclusive &&
            (!mat_roll || z_bounce < out.z_rms_linear_mm);
        // Only exempt a gentle foam-mat trough (185_q1). Inconclusive
        // evidence already failed the confirmed-bounce margin test: don't
        // require that same margin again to veto a measured upward impulse.
        if (uncertain_rebound && mat_roll && n >= 6u && gravity_drop_mm >= 10.0 &&
            max_raw_jump < 0.35) {
            const auto [lo, hi] = std::minmax_element(
                observations_world_m.begin(), observations_world_m.end(),
                [](const Vec3d& a, const Vec3d& b) { return a[2] < b[2]; });
            if (((*hi)[2] - (*lo)[2]) * 1000.0 <= 4.0) uncertain_rebound = false;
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
            // Keep horizontal estimates consistent with the fitted residual
            // even when the vertical evidence is insufficient to publish.
            out.trajectory_model = uncertain_rebound ? TrajectoryModel::kAmbiguousRollVsFlight
                                                    : TrajectoryModel::kMatRolling;
            out.vla_supported = false;
            if (roll_decel.accepted) {
                out.p0_m[0] = roll_decel.p0_xy_m[0];
                out.p0_m[1] = roll_decel.p0_xy_m[1];
                out.velocity_mps[0] = roll_decel.v0_xy_mps[0];
                out.velocity_mps[1] = roll_decel.v0_xy_mps[1];
                out.speed_mps = roll_decel.v0_mps;
                out.along_track_accel_mps2 = roll_decel.a_along_mps2;
                out.rms_residual_mm = std::hypot(roll_decel.xy_rms_mm, out.z_rms_linear_mm);
            } else {
                out.speed_mps = horiz;
            }
            out.velocity_mps[2] = vz_lin;
            out.p0_m[2] = z0_lin;
            out.vla_deg = 0.0;
        } else if (uncertain_rebound ||
                   (std::abs(vz_lin) <= std::max(0.25, 0.06 * horiz) &&
                   (n == 2u || out.z_rms_linear_mm <= std::max(1.5, 1.5 * cfg.position_uncertainty_mm)) &&
                   (n == 2u || (out.z_rms_linear_mm - out.z_rms_ballistic_mm) <
                                   std::max(0.4, 0.5 * cfg.position_uncertainty_mm)) &&
                   vla_gravity_shift_deg >= 0.5)) {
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
    const double vx_init = out.velocity_mps[0];
    const double vy_init = out.velocity_mps[1];
    const double v_fwd = vx_init * fx + vy_init * fy;
    const double v_right = vx_init * fy - vy_init * fx;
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
