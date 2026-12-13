/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v2_spin_estimator.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace golf_sim::v4 {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kRadPerSecToRpm = 60.0 / (2.0 * kPi);
constexpr double kMaxValidSpinRpm = 50000.0;

void DecomposeWorldOmegaToFlight(
    const Vec3d& omega_world_rad_s,
    const Vec3d& flight_dir_horiz_world,
    double& back_spin_rpm_out,
    double& side_spin_rpm_out,
    double& rifle_spin_rpm_out,
    double& total_spin_rpm_out) {
    static constexpr Vec3d kUp = {0.0, 0.0, 1.0};
    Vec3d v_horiz = {flight_dir_horiz_world[0], flight_dir_horiz_world[1], 0.0};
    if (VecNorm(v_horiz) < 1e-6) {
        v_horiz = {1.0, 0.0, 0.0};
    }
    const Vec3d v_hat = VecNormalize(v_horiz);
    const Vec3d right_of_target = VecNormalize(VecCross(v_hat, kUp));

    back_spin_rpm_out = VecDot(omega_world_rad_s, right_of_target) * kRadPerSecToRpm;
    side_spin_rpm_out = -VecDot(omega_world_rad_s, kUp) * kRadPerSecToRpm;
    rifle_spin_rpm_out = VecDot(omega_world_rad_s, v_hat) * kRadPerSecToRpm;
    total_spin_rpm_out = VecNorm(omega_world_rad_s) * kRadPerSecToRpm;
}

double So3GeodesicDeg(const Mat3d& a, const Mat3d& b) {
    const Mat3d rel = MatMul(MatTranspose(a), b);
    const double tr = rel[0][0] + rel[1][1] + rel[2][2];
    const double cos_theta = std::clamp(0.5 * (tr - 1.0), -1.0, 1.0);
    return std::acos(cos_theta) * (180.0 / kPi);
}

// Build right-handed optical basis centered on unit viewing ray u_mid:
// +z = u_mid, +x aligned as closely as possible with camera +x (1,0,0), +y = z x x.
Mat3d BuildOpticalMidpointBasis(const Vec3d& u_mid_in) {
    const Vec3d z = VecNormalize(u_mid_in);
    // Project camera +x=(1,0,0) orthogonal to z (fallback to (0,1,0) if z parallel to x)
    Vec3d ref_x = {1.0, 0.0, 0.0};
    if (std::abs(VecDot(ref_x, z)) > 0.99) {
        ref_x = {0.0, 1.0, 0.0};
    }
    const double d = VecDot(ref_x, z);
    const Vec3d x = VecNormalize({ref_x[0] - d * z[0], ref_x[1] - d * z[1], ref_x[2] - d * z[2]});
    const Vec3d y = VecCross(z, x);  // right-handed: x x y = z
    return {{
        {x[0], y[0], z[0]},
        {x[1], y[1], z[1]},
        {x[2], y[2], z[2]},
    }};
}

}  // namespace

Mat3d SpinSurfaceToOpticalBasis() {
    // spin_surface.cpp:220-225:
    //   +x_spin = rows down   = +y_opt = (0, 1, 0)^T
    //   +y_spin = cols right  = +x_opt = (1, 0, 0)^T
    //   +z_spin = toward cam  = -z_opt = (0, 0, -1)^T
    // det = +1, R^T * R = I.
    return {{
        {0.0, 1.0, 0.0},
        {1.0, 0.0, 0.0},
        {0.0, 0.0, -1.0},
    }};
}

Mat3d SpinEulerDegToMatrix(const Vec3d& euler_deg) {
    constexpr double kDegToRad = kPi / 180.0;
    const double x = -euler_deg[0] * kDegToRad;
    const double y = euler_deg[1] * kDegToRad;
    const double z = euler_deg[2] * kDegToRad;
    const Mat3d rx = {{
        {1.0, 0.0, 0.0},
        {0.0, std::cos(x), -std::sin(x)},
        {0.0, std::sin(x), std::cos(x)},
    }};
    const Mat3d ry = {{
        {std::cos(y), 0.0, std::sin(y)},
        {0.0, 1.0, 0.0},
        {-std::sin(y), 0.0, std::cos(y)},
    }};
    const Mat3d rz = {{
        {std::cos(z), -std::sin(z), 0.0},
        {std::sin(z), std::cos(z), 0.0},
        {0.0, 0.0, 1.0},
    }};
    return MatMul(MatMul(rz, ry), rx);
}

Mat3d ComposeSpinAtMidpoint(const Mat3d& refined, const Vec3d& view1_deg, const Vec3d& view2_deg) {
    return MatMul(MatMul(SpinEulerDegToMatrix(view2_deg), refined), MatTranspose(SpinEulerDegToMatrix(view1_deg)));
}

Vec3d SpinMatrixToEulerDeg(const Mat3d& R) {
    const double sy = std::clamp(-R[2][0], -1.0, 1.0);
    const double y_rad = std::asin(sy);
    double x_neg_rad = 0.0;
    double z_rad = 0.0;
    if (std::abs(std::cos(y_rad)) > 1e-6) {
        x_neg_rad = std::atan2(R[2][1], R[2][2]);
        z_rad = std::atan2(R[1][0], R[0][0]);
    } else {
        x_neg_rad = 0.0;
        z_rad = std::atan2(-R[0][1], R[1][1]);
    }
    constexpr double kRadToDeg = 180.0 / kPi;
    return {-x_neg_rad * kRadToDeg, y_rad * kRadToDeg, z_rad * kRadToDeg};
}

std::pair<Vec3d, Vec3d> ComputeContinuousMidpointViewOffsetsDeg(
    const Vec3d& ball_pos_cam_1_m,
    const Vec3d& ball_pos_cam_2_m) {

    const Vec3d u1 = VecNormalize(ball_pos_cam_1_m);
    const Vec3d u2 = VecNormalize(ball_pos_cam_2_m);
    const Vec3d u_mid = VecNormalize({u1[0] + u2[0], u1[1] + u2[1], u1[2] + u2[2]});
    const Mat3d R_opt_from_spin = SpinSurfaceToOpticalBasis();

    // Local-to-midpoint spin_surface basis transforms:
    //   R_cam_from_M  = B_opt(u_mid) * R_opt_from_spin
    //   R_cam_from_Si = B_opt(u_i)   * R_opt_from_spin
    //   view_i = R_M_from_Si = R_cam_from_M^T * R_cam_from_Si
    // so that SpinPredictor::PredictContinuous's composition:
    //   R_mid = view2 * R_refined * view1^T
    //         = (R_cam_from_M^T * R_cam_from_S2) * (R_cam_from_S2^T * R_phys_cam * R_cam_from_S1)
    //           * (R_cam_from_S1^T * R_cam_from_M)
    //         = R_cam_from_M^T * R_phys_cam * R_cam_from_M
    // holds identically (0 RPM for any translating non-spinning sphere).
    const Mat3d R_cam_from_M = MatMul(BuildOpticalMidpointBasis(u_mid), R_opt_from_spin);
    const Mat3d R_M_from_cam = MatTranspose(R_cam_from_M);
    const Mat3d R_cam_from_S1 = MatMul(BuildOpticalMidpointBasis(u1), R_opt_from_spin);
    const Mat3d R_cam_from_S2 = MatMul(BuildOpticalMidpointBasis(u2), R_opt_from_spin);

    const Mat3d R_M_from_S1 = MatMul(R_M_from_cam, R_cam_from_S1);
    const Mat3d R_M_from_S2 = MatMul(R_M_from_cam, R_cam_from_S2);
    return {SpinMatrixToEulerDeg(R_M_from_S1), SpinMatrixToEulerDeg(R_M_from_S2)};
}

Mat3d BuildCameraFromMidSpinBasis(const Vec3d& ball_pos_cam_1_m, const Vec3d& ball_pos_cam_2_m) {
    const Vec3d u1 = VecNormalize(ball_pos_cam_1_m);
    const Vec3d u2 = VecNormalize(ball_pos_cam_2_m);
    const Vec3d u_mid = VecNormalize({u1[0] + u2[0], u1[1] + u2[1], u1[2] + u2[2]});
    const Mat3d R_cam_from_mid_opt = BuildOpticalMidpointBasis(u_mid);
    return MatMul(R_cam_from_mid_opt, SpinSurfaceToOpticalBasis());
}

Mat3d RodriguesExp(const Vec3d& rot_vec_rad) {
    const double theta = VecNorm(rot_vec_rad);
    if (theta < 1e-12) {
        return {{
            {1.0, -rot_vec_rad[2], rot_vec_rad[1]},
            {rot_vec_rad[2], 1.0, -rot_vec_rad[0]},
            {-rot_vec_rad[1], rot_vec_rad[0], 1.0},
        }};
    }
    const Vec3d k = {rot_vec_rad[0] / theta, rot_vec_rad[1] / theta, rot_vec_rad[2] / theta};
    const double c = std::cos(theta);
    const double s = std::sin(theta);
    const double v = 1.0 - c;
    return {{
        {c + k[0] * k[0] * v,         k[0] * k[1] * v - k[2] * s, k[0] * k[2] * v + k[1] * s},
        {k[1] * k[0] * v + k[2] * s,  c + k[1] * k[1] * v,        k[1] * k[2] * v - k[0] * s},
        {k[2] * k[0] * v - k[1] * s,  k[2] * k[1] * v + k[0] * s, c + k[2] * k[2] * v},
    }};
}

Vec3d RodriguesLog(const Mat3d& R) {
    const double trace = R[0][0] + R[1][1] + R[2][2];
    const double cos_theta = std::clamp(0.5 * (trace - 1.0), -1.0, 1.0);
    const double theta = std::acos(cos_theta);

    const Vec3d vee = {
        0.5 * (R[2][1] - R[1][2]),
        0.5 * (R[0][2] - R[2][0]),
        0.5 * (R[1][0] - R[0][1]),
    };

    if (theta < 1e-7) {
        // First-order Taylor: theta / sin(theta) = 1 + theta^2 / 6
        const double scale = 1.0 + (theta * theta) / 6.0;
        return {vee[0] * scale, vee[1] * scale, vee[2] * scale};
    }
    if (kPi - theta < 1e-5) {
        // Near pi: extract unit axis from largest diagonal of (R + I) / 2
        Vec3d axis = {
            std::sqrt(std::max(0.0, 0.5 * (R[0][0] + 1.0))),
            std::sqrt(std::max(0.0, 0.5 * (R[1][1] + 1.0))),
            std::sqrt(std::max(0.0, 0.5 * (R[2][2] + 1.0))),
        };
        if (axis[0] >= axis[1] && axis[0] >= axis[2]) {
            if (R[0][1] + R[1][0] < 0.0) axis[1] = -axis[1];
            if (R[0][2] + R[2][0] < 0.0) axis[2] = -axis[2];
        } else if (axis[1] >= axis[2]) {
            if (R[0][1] + R[1][0] < 0.0) axis[0] = -axis[0];
            if (R[1][2] + R[2][1] < 0.0) axis[2] = -axis[2];
        } else {
            if (R[0][2] + R[2][0] < 0.0) axis[0] = -axis[0];
            if (R[1][2] + R[2][1] < 0.0) axis[1] = -axis[1];
        }
        axis = VecNormalize(axis);
        return {axis[0] * theta, axis[1] * theta, axis[2] * theta};
    }

    const double scale = theta / std::sin(theta);
    return {vee[0] * scale, vee[1] * scale, vee[2] * scale};
}

bool PassesSpinPreGates(
    const SameCameraSpinInput& input,
    const SpinGateConfig& gates,
    std::string* reason_out) {

    auto fail = [&](const char* msg) {
        if (reason_out) *reason_out = msg;
        return false;
    };

    // 1. Strict same-camera-only invariant (Rev 3.1 §7 D5)
    if (input.role_1 != input.role_2) {
        return fail("Cross-camera spin pair forbidden (must be CAM0-CAM0 or CAM1-CAM1)");
    }
    if (input.dt_sec <= 1e-6 || !std::isfinite(input.dt_sec)) {
        return fail("Invalid positive time interval dt_sec");
    }

    // 2. Predictor-independent quality gates (strictly fail-closed on NaN/Inf or unknown measurements)
    if (input.quality.clipped) {
        return fail("Ball crop clipped at image boundary");
    }
    if (!std::isfinite(input.quality.texture_score) || input.quality.texture_score < gates.min_texture_score) {
        return fail("Ball texture score below quality threshold");
    }
    if (!std::isfinite(input.quality.overlap_fraction) || input.quality.overlap_fraction > gates.max_overlap_fraction) {
        return fail("Overlapping multi-exposure ball images exceed overlap gate");
    }
    if (!std::isfinite(input.quality.neighbor_overlap_fraction) ||
        input.quality.neighbor_overlap_fraction > gates.max_neighbor_overlap_fraction) {
        return fail("Multi-exposure neighbor ball overlap exceeds double-exposure gate");
    }
    if (!std::isfinite(input.quality.blur_px) || input.quality.blur_px < 0.0) {
        return fail("Motion blur unknown/unmeasurable (fail-closed spin gate)");
    }
    if (input.quality.blur_px > gates.max_blur_px) {
        return fail("Motion blur exceeds spin estimation gate");
    }
    return true;
}

SpinEstimateResult EstimateSameCameraSpin(
    const SameCameraSpinInput& input,
    const SpinGateConfig& gates) {

    SpinEstimateResult out{};
    out.source_camera = input.role_1;

    if (!PassesSpinPreGates(input, gates, &out.reason)) {
        return out;
    }
    if (!std::isfinite(input.quality.match_score) || input.quality.match_score < gates.min_match_score) {
        out.reason = "Spin match_score below quality threshold";
        return out;
    }
    if (!IsValidProperRotationMatrix(input.R_mid)) {
        out.reason = "Invalid non-SO(3) or non-finite R_mid";
        return out;
    }
    if (!IsValidProperRotationMatrix(input.R_world_from_camera)) {
        out.reason = "Invalid non-SO(3) or non-finite R_world_from_camera";
        return out;
    }

    // 3. Full change of basis applied ONCE:
    //    R_world_from_mid = R_world_from_camera * R_camera_from_mid
    //    R_world          = R_world_from_mid * R_mid * R_world_from_mid^T
    const Mat3d R_camera_from_mid = BuildCameraFromMidSpinBasis(input.ball_pos_cam_1_m, input.ball_pos_cam_2_m);
    const Mat3d R_world_from_mid = MatMul(input.R_world_from_camera, R_camera_from_mid);
    const Mat3d R_world = MatMul(MatMul(R_world_from_mid, input.R_mid), MatTranspose(R_world_from_mid));

    // 4. Exact finite rotation log(R_world) / dt via Rodrigues
    const Vec3d rot_vec_world = RodriguesLog(R_world);
    const double step_angle_rad = VecNorm(rot_vec_world);
    out.step_angle_deg = step_angle_rad * (180.0 / kPi);

    if (!std::isfinite(out.step_angle_deg) || out.step_angle_deg > gates.max_step_angle_deg) {
        out.reason = "Rotation step exceeds wrap-ambiguity threshold";
        return out;
    }

    out.omega_world_rad_s = {
        rot_vec_world[0] / input.dt_sec,
        rot_vec_world[1] / input.dt_sec,
        rot_vec_world[2] / input.dt_sec,
    };

    // 5. Project omega_world onto orthonormal flight triad {v_hat, right_of_target = v_hat x up, up}
    //    Exact Magnus-force sign convention for BOTH RH and LH golfers:
    //      back_spin > 0 -> Magnus lift UP (+Z)
    //      side_spin > 0 -> clockwise viewed from above (Magnus force toward right_of_target)
    DecomposeWorldOmegaToFlight(
        out.omega_world_rad_s,
        input.flight_dir_horiz_world,
        out.back_spin_rpm,
        out.side_spin_rpm,
        out.rifle_spin_rpm,
        out.total_spin_rpm);

    if (!std::isfinite(out.back_spin_rpm) || !std::isfinite(out.side_spin_rpm) ||
        !std::isfinite(out.rifle_spin_rpm) || !std::isfinite(out.total_spin_rpm) ||
        out.total_spin_rpm > kMaxValidSpinRpm) {
        out.reason = "Non-finite or out-of-range spin RPM";
        return out;
    }
    out.valid = true;
    return out;
}

bool IsValidProperRotationMatrix(const Mat3d& R, double ortho_tol, double det_tol) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (!std::isfinite(R[static_cast<size_t>(r)][static_cast<size_t>(c)])) {
                return false;
            }
        }
    }
    const Mat3d rtr = MatMul(MatTranspose(R), R);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            const double target = (i == j) ? 1.0 : 0.0;
            if (std::abs(rtr[static_cast<size_t>(i)][static_cast<size_t>(j)] - target) > ortho_tol) {
                return false;
            }
        }
    }
    const double det =
        R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) -
        R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
        R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
    return std::isfinite(det) && std::abs(det - 1.0) <= det_tol;
}

bool IsSingleIntervalSpinAliased(double dt_sec, const SpinGateConfig& gates) {
    if (!std::isfinite(dt_sec) || dt_sec <= 0.0 ||
        !std::isfinite(gates.max_plausible_spin_rpm) || gates.max_plausible_spin_rpm <= 0.0) {
        return true;
    }
    const double max_unwrapped_deg = std::max(0.0, 360.0 - std::max(0.0, gates.max_step_angle_deg));
    return (6.0 * gates.max_plausible_spin_rpm * dt_sec) >= max_unwrapped_deg;
}

SpinEstimateResult ResolveMultiIntervalSpinWrap(
    const SameCameraSpinInput& primary_in,
    const SpinEstimateResult& primary_est,
    const SameCameraSpinInput& secondary_in,
    const SpinEstimateResult& /*secondary_est*/,
    const SpinGateConfig& gates,
    double max_geodesic_err_deg) {

    SpinEstimateResult out{};
    out.source_camera = primary_in.role_1;
    if (!primary_est.valid ||
        !PassesSpinPreGates(primary_in, gates, &out.reason) ||
        !PassesSpinPreGates(secondary_in, gates, &out.reason)) {
        return out;
    }
    if (!std::isfinite(primary_in.quality.match_score) || primary_in.quality.match_score < gates.min_match_score ||
        !std::isfinite(secondary_in.quality.match_score) || secondary_in.quality.match_score < gates.min_match_score) {
        out.reason = "Multi-interval unwrap candidate below min_match_score";
        return out;
    }
    if (!IsValidProperRotationMatrix(primary_in.R_mid) ||
        !IsValidProperRotationMatrix(primary_in.R_world_from_camera) ||
        !IsValidProperRotationMatrix(secondary_in.R_mid) ||
        !IsValidProperRotationMatrix(secondary_in.R_world_from_camera)) {
        out.reason = "Invalid SO(3) rotation in multi-interval unwrap";
        return out;
    }
    const double dt1 = primary_in.dt_sec;
    const double dt2 = secondary_in.dt_sec;
    if (std::abs(dt1 - dt2) < 0.05 * std::max(dt1, dt2)) {
        out.reason = "Secondary interval too close to primary dt for multi-interval wrap resolution";
        return out;
    }

    const Mat3d R_wm1 = MatMul(
        primary_in.R_world_from_camera,
        BuildCameraFromMidSpinBasis(primary_in.ball_pos_cam_1_m, primary_in.ball_pos_cam_2_m));
    const Mat3d R_w1 = MatMul(MatMul(R_wm1, primary_in.R_mid), MatTranspose(R_wm1));
    const Vec3d rot1 = RodriguesLog(R_w1);
    const double theta1 = VecNorm(rot1);

    const Mat3d R_wm2 = MatMul(
        secondary_in.R_world_from_camera,
        BuildCameraFromMidSpinBasis(secondary_in.ball_pos_cam_1_m, secondary_in.ball_pos_cam_2_m));
    const Mat3d R_w2 = MatMul(MatMul(R_wm2, secondary_in.R_mid), MatTranspose(R_wm2));
    const Vec3d rot2 = RodriguesLog(R_w2);
    const double theta2 = VecNorm(rot2);
    auto eval_direction = [&](
        const Mat3d& R_a, const Vec3d& rot_a, double theta_a, double dt_a,
        const Mat3d& R_b, const Vec3d& rot_b, double theta_b, double dt_b,
        Vec3d& best_omega_out, double& best_err_out, double& second_err_out) -> bool {
        const double max_revs = (gates.max_plausible_spin_rpm / 60.0) * dt_a;
        if (!std::isfinite(max_revs) || max_revs > 100.0) {
            return false;
        }
        const int max_k = std::max(3, static_cast<int>(std::ceil(max_revs)) + 1);
        const Vec3d fb_axis = (theta_b >= 1e-6)
            ? Vec3d{rot_b[0] / theta_b, rot_b[1] / theta_b, rot_b[2] / theta_b}
            : Vec3d{0.0, 1.0, 0.0};
        const Vec3d primary_axis = (theta_a >= 1e-4)
            ? Vec3d{rot_a[0] / theta_a, rot_a[1] / theta_a, rot_a[2] / theta_a}
            : fb_axis;

        double best_err = std::numeric_limits<double>::infinity();
        double second_err = std::numeric_limits<double>::infinity();
        Vec3d best_omega{};
        bool found = false;

        auto consider_omega = [&](const Vec3d& omega_k) {
            const double rpm_k = VecNorm(omega_k) * kRadPerSecToRpm;
            if (!std::isfinite(rpm_k) || rpm_k > gates.max_plausible_spin_rpm) {
                return;
            }
            const double err_a = So3GeodesicDeg(
                RodriguesExp({omega_k[0] * dt_a, omega_k[1] * dt_a, omega_k[2] * dt_a}), R_a);
            const double err_b = So3GeodesicDeg(
                RodriguesExp({omega_k[0] * dt_b, omega_k[1] * dt_b, omega_k[2] * dt_b}), R_b);
            if (!std::isfinite(err_a) || !std::isfinite(err_b)) return;
            const double err_deg = std::max(err_a, err_b);
            if (!found || err_deg < best_err) {
                if (found) {
                    second_err = std::min(second_err, best_err);
                }
                best_err = err_deg;
                best_omega = omega_k;
                found = true;
            } else {
                second_err = std::min(second_err, err_deg);
            }
        };

        for (int k = -max_k; k <= max_k; ++k) {
            Vec3d rot_k = rot_a;
            if (k != 0) {
                const double mag_k = theta_a + static_cast<double>(k) * (2.0 * kPi);
                rot_k = {primary_axis[0] * mag_k, primary_axis[1] * mag_k, primary_axis[2] * mag_k};
            }
            consider_omega({rot_k[0] / dt_a, rot_k[1] / dt_a, rot_k[2] / dt_a});
        }

        // If primary rotation is near-identity (< 5 deg) with a noisy axis misaligned from
        // secondary's axis, also test full-turn branches along secondary's well-conditioned axis.
        if (theta_a >= 1e-4 && theta_a < 5.0 * (kPi / 180.0) && theta_b >= 1e-4 &&
            std::abs(VecDot(primary_axis, fb_axis)) < 0.95) {
            for (int k = -max_k; k <= max_k; ++k) {
                if (k == 0) continue;
                const double mag_k = static_cast<double>(k) * (2.0 * kPi);
                consider_omega({fb_axis[0] * mag_k / dt_a,
                                fb_axis[1] * mag_k / dt_a,
                                fb_axis[2] * mag_k / dt_a});
            }
        }

        const double min_second_err = std::max(20.0, 2.0 * max_geodesic_err_deg);
        if (!found || best_err > max_geodesic_err_deg || second_err < min_second_err) {
            return false;
        }
        best_omega_out = best_omega;
        best_err_out = best_err;
        second_err_out = second_err;
        return true;
    };

    Vec3d omega_12{}, omega_21{};
    double best_12 = 0.0, sec_12 = 0.0, best_21 = 0.0, sec_21 = 0.0;
    const bool ok_12 = eval_direction(R_w1, rot1, theta1, dt1, R_w2, rot2, theta2, dt2, omega_12, best_12, sec_12);
    const bool ok_21 = eval_direction(R_w2, rot2, theta2, dt2, R_w1, rot1, theta1, dt1, omega_21, best_21, sec_21);
    if (!ok_12 || !ok_21) {
        out.reason = "Ambiguous or inconsistent multi-interval spin wrap branches";
        return out;
    }
    const double rpm_12 = VecNorm(omega_12) * kRadPerSecToRpm;
    const double rpm_21 = VecNorm(omega_21) * kRadPerSecToRpm;
    const double diff_rpm = VecNorm({
        omega_12[0] - omega_21[0],
        omega_12[1] - omega_21[1],
        omega_12[2] - omega_21[2],
    }) * kRadPerSecToRpm;
    if (!std::isfinite(diff_rpm) || diff_rpm > std::max(500.0, 0.15 * std::max(rpm_12, rpm_21))) {
        out.reason = "Asymmetric multi-interval spin wrap branches disagreed";
        return out;
    }
    const Vec3d best_omega = omega_12;

    out.omega_world_rad_s = best_omega;
    out.step_angle_deg = VecNorm(best_omega) * dt1 * (180.0 / kPi);
    DecomposeWorldOmegaToFlight(
        out.omega_world_rad_s,
        primary_in.flight_dir_horiz_world,
        out.back_spin_rpm,
        out.side_spin_rpm,
        out.rifle_spin_rpm,
        out.total_spin_rpm);
    if (!std::isfinite(out.back_spin_rpm) || !std::isfinite(out.side_spin_rpm) ||
        !std::isfinite(out.rifle_spin_rpm) || !std::isfinite(out.total_spin_rpm) ||
        out.total_spin_rpm > kMaxValidSpinRpm) {
        out.reason = "Unwrapped spin RPM out of valid range";
        return out;
    }
    out.valid = true;
    out.reason = "MULTI_INTERVAL_UNWRAPPED";
    return out;
}

double SpinOmegaDifferenceRpm3D(const SpinEstimateResult& a, const SpinEstimateResult& b) {
    return VecNorm({
        a.omega_world_rad_s[0] - b.omega_world_rad_s[0],
        a.omega_world_rad_s[1] - b.omega_world_rad_s[1],
        a.omega_world_rad_s[2] - b.omega_world_rad_s[2],
    }) * kRadPerSecToRpm;
}

double So3SpinPredictionErrorDeg(const SameCameraSpinInput& input, const Vec3d& omega_world_rad_s) {
    if (!std::isfinite(input.dt_sec) || input.dt_sec <= 1e-6 ||
        !IsValidProperRotationMatrix(input.R_mid) ||
        !IsValidProperRotationMatrix(input.R_world_from_camera)) {
        return std::numeric_limits<double>::infinity();
    }
    const Mat3d R_wm = MatMul(
        input.R_world_from_camera,
        BuildCameraFromMidSpinBasis(input.ball_pos_cam_1_m, input.ball_pos_cam_2_m));
    const Mat3d R_w_obs = MatMul(MatMul(R_wm, input.R_mid), MatTranspose(R_wm));
    const Mat3d R_pred = RodriguesExp({
        omega_world_rad_s[0] * input.dt_sec,
        omega_world_rad_s[1] * input.dt_sec,
        omega_world_rad_s[2] * input.dt_sec,
    });
    return So3GeodesicDeg(R_pred, R_w_obs);
}

WideUniquenessResult EvaluateWidePeakUniqueness(
    const std::vector<WidePeakCandidate>& refined_peaks,
    const std::vector<WidePeakCandidate>& coarse_candidates,
    float min_score,
    float min_margin,
    double distinct_peak_deg) {

    WideUniquenessResult out{};
    if (refined_peaks.empty()) {
        return out;
    }

    size_t best_idx = 0;
    for (size_t i = 1; i < refined_peaks.size(); ++i) {
        if (refined_peaks[i].score > refined_peaks[best_idx].score) {
            best_idx = i;
        }
    }
    const WidePeakCandidate& best = refined_peaks[best_idx];
    out.best_R = best.R;
    out.best_score = best.score;
    out.winner_from_extra_seed = best.is_extra_seed;

    float second_best = -std::numeric_limits<float>::infinity();
    int distinct_count = 0;
    auto consider = [&](const WidePeakCandidate& c) {
        if (!std::isfinite(c.score) || c.score <= -1.0f) return;
        if (So3GeodesicDeg(best.R, c.R) >= distinct_peak_deg) {
            ++distinct_count;
            if (c.score > second_best) {
                second_best = c.score;
            }
        }
    };

    for (size_t i = 0; i < refined_peaks.size(); ++i) {
        if (i == best_idx) continue;
        consider(refined_peaks[i]);
    }
    for (const auto& cc : coarse_candidates) {
        consider(cc);
    }

    out.distinct_competitors_evaluated = distinct_count;
    if (distinct_count > 0 && std::isfinite(second_best)) {
        out.second_best_score = second_best;
        out.peak_margin = best.score - second_best;
    } else {
        out.second_best_score = -1.0f;
        out.peak_margin = 0.0f;
    }
    out.unique_lock = (distinct_count > 0) &&
                      std::isfinite(out.best_score) &&
                      out.best_score >= min_score &&
                      std::isfinite(out.peak_margin) &&
                      out.peak_margin >= min_margin;
    return out;
}

}  // namespace golf_sim::v4
