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

// Opposite rotations separated by a full turn give identical R in both
// cameras. Compare the actual candidate, not the nominal 65-degree gate.
bool HasOppositePuttBranch(double dt_sec, double candidate_rpm, double limit_rpm) {
    return 6.0 * (candidate_rpm + limit_rpm) * dt_sec >= 360.0 - 1e-9;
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

double So3GeodesicAngleDeg(const Mat3d& a, const Mat3d& b) {
    return So3GeodesicDeg(a, b);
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
    if (gates.is_putt_mode) {
        const double limit = gates.PuttRpmLimit();
        if (!(limit > 0.0) || out.total_spin_rpm > limit + 1e-6) {
            out.reason = "Rotation exceeds putt alias bound";
            return out;
        }
        if (HasOppositePuttBranch(input.dt_sec, out.total_spin_rpm, limit)) {
            out.reason = "Opposite rotation also fits putt alias bound";
            return out;
        }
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
    const double alias_step = std::isfinite(gates.single_interval_alias_step_deg)
        ? std::max(0.0, gates.single_interval_alias_step_deg)
        : 65.0;
    const double max_unwrapped_deg = std::max(0.0, 360.0 - alias_step);
    if (gates.is_putt_mode) {
        if (!std::isfinite(gates.putt_max_plausible_spin_rpm) || gates.putt_max_plausible_spin_rpm <= 0.0) {
            return true;
        }
        const double eff_putt_rpm = gates.PuttRpmLimit();
        const double first_aliased_putt_sec =
            std::ceil(2e6 * max_unwrapped_deg / (6.0 * eff_putt_rpm)) / 2e6;
        return dt_sec >= first_aliased_putt_sec;
    }
    // Midpoints of integer-us pulses live on a half-us grid. The first ambiguous
    // midpoint interval is 3512 us, not the fractional 3511.904... us crossing.
    const double first_aliased_sec =
        std::ceil(2e6 * max_unwrapped_deg / (6.0 * gates.max_plausible_spin_rpm)) / 2e6;
    return dt_sec >= std::min(0.003512, first_aliased_sec);
}

SpinZRangeDeg ComputeCameraSpinZRangeDeg(
    const Mat3d& R_world_from_mid,
    const Vec3d& flight_dir_horiz_world,
    double reverse_deg,
    double forward_deg) {
    const double rev = (std::isfinite(reverse_deg) && reverse_deg >= 0.0) ? reverse_deg : 24.0;
    const double fwd = (std::isfinite(forward_deg) && forward_deg >= 0.0) ? forward_deg : 108.0;
    if (!IsValidProperRotationMatrix(R_world_from_mid)) {
        return SpinZRangeDeg{-fwd, fwd};
    }
    Vec3d v_horiz = {flight_dir_horiz_world[0], flight_dir_horiz_world[1], 0.0};
    if (!std::isfinite(v_horiz[0]) || !std::isfinite(v_horiz[1]) || VecNorm(v_horiz) < 1e-6) {
        return SpinZRangeDeg{-fwd, fwd};
    }
    static constexpr Vec3d kUp = {0.0, 0.0, 1.0};
    const Vec3d v_hat = VecNormalize(v_horiz);
    const Vec3d right_of_target = VecNormalize(VecCross(v_hat, kUp));
    // Column 2 of R_world_from_mid is +z_spin (ball -> camera) in world coordinates.
    const Vec3d z_spin_world = {
        R_world_from_mid[0][2],
        R_world_from_mid[1][2],
        R_world_from_mid[2][2],
    };
    const double align = VecDot(z_spin_world, right_of_target);
    if (!std::isfinite(align) || std::abs(align) <= 0.25) {
        return SpinZRangeDeg{-fwd, fwd};
    }
    if (align > 0.25) {
        return SpinZRangeDeg{-rev, fwd};
    }
    return SpinZRangeDeg{-fwd, rev};
}

bool IsSpinZAngleInRange(double z_deg, const SpinZRangeDeg& range) {
    if (!std::isfinite(z_deg) || !std::isfinite(range.z_min_deg) || !std::isfinite(range.z_max_deg) ||
        range.z_min_deg > range.z_max_deg) {
        return false;
    }
    return z_deg >= range.z_min_deg && z_deg <= range.z_max_deg;
}

std::vector<Vec3d> BuildWideSearchCoarseEulerGridDeg(
    double z_min_deg,
    double z_max_deg,
    double xy_max_deg,
    double z_step_deg,
    double xy_step_deg) {
    std::vector<Vec3d> grid;
    if (!std::isfinite(z_min_deg) || !std::isfinite(z_max_deg) || !std::isfinite(xy_max_deg) ||
        !std::isfinite(z_step_deg) || !std::isfinite(xy_step_deg) ||
        z_step_deg <= 1e-6 || xy_step_deg <= 1e-6 || z_min_deg > z_max_deg || xy_max_deg < 0.0) {
        return grid;
    }
    int iz_min = static_cast<int>(std::ceil(z_min_deg / z_step_deg - 1e-9));
    int iz_max = static_cast<int>(std::floor(z_max_deg / z_step_deg + 1e-9));
    if (iz_min > iz_max) {
        const int mid = static_cast<int>(std::lround(0.5 * (z_min_deg + z_max_deg) / z_step_deg));
        iz_min = mid;
        iz_max = mid;
    }
    const int xy_steps = std::max(0, static_cast<int>(std::floor(xy_max_deg / xy_step_deg + 1e-9)));
    const int z_span = iz_max - iz_min + 1;
    const int xy_span = 2 * xy_steps + 1;
    grid.reserve(static_cast<size_t>(z_span) * static_cast<size_t>(xy_span) * static_cast<size_t>(xy_span));
    for (int iz = iz_min; iz <= iz_max; ++iz) {
        const double z_deg = static_cast<double>(iz) * z_step_deg;
        for (int iy = -xy_steps; iy <= xy_steps; ++iy) {
            const double y_deg = static_cast<double>(iy) * xy_step_deg;
            for (int ix = -xy_steps; ix <= xy_steps; ++ix) {
                const double x_deg = static_cast<double>(ix) * xy_step_deg;
                grid.push_back(Vec3d{x_deg, y_deg, z_deg});
            }
        }
    }
    return grid;
}

SpinEstimateResult BuildSpinEstimateFromWorldOmega(
    CameraRole source_camera,
    const Vec3d& omega_world_rad_s,
    const Vec3d& flight_dir_horiz_world,
    double ref_dt_sec,
    const std::string& reason) {
    SpinEstimateResult out{};
    out.source_camera = source_camera;
    if (!std::isfinite(omega_world_rad_s[0]) ||
        !std::isfinite(omega_world_rad_s[1]) ||
        !std::isfinite(omega_world_rad_s[2])) {
        out.reason = "Non-finite world omega";
        return out;
    }
    out.omega_world_rad_s = omega_world_rad_s;
    out.step_angle_deg = (std::isfinite(ref_dt_sec) && ref_dt_sec > 0.0)
        ? (VecNorm(omega_world_rad_s) * ref_dt_sec * (180.0 / kPi))
        : 0.0;
    DecomposeWorldOmegaToFlight(
        out.omega_world_rad_s,
        flight_dir_horiz_world,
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
    out.reason = reason;
    return out;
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

JointOmegaResult SolveJointWorldOmegaSpin(
    const std::vector<JointOmegaObservation>& observations,
    const std::vector<JointOmegaSeed>& pairwise_seeds,
    const Vec3d& flight_dir_horiz_world,
    const SpinGateConfig& gates,
    const JointOmegaConfig& config,
    const JointOmegaObsScoreBatchFn& score_batch_fn) {

    JointOmegaResult out{};
    if (observations.size() < 2u || !score_batch_fn) {
        out.rejection_reason = "TIER2_INSUFFICIENT_OBSERVATIONS";
        return out;
    }

    bool any_obs_cam0 = false, any_obs_cam1 = false, any_obs_non_aliased = false;
    double obs_dt_min = std::numeric_limits<double>::infinity();
    double obs_dt_max = 0.0;
    for (const auto& obs : observations) {
        if (!std::isfinite(obs.dt_sec) || obs.dt_sec <= 1e-6 || obs.dt_sec > 0.015 ||
            !IsValidProperRotationMatrix(obs.R_world_from_mid)) {
            out.rejection_reason = "TIER2_INVALID_OBSERVATION";
            return out;
        }
        if (obs.role == CameraRole::kCam0) any_obs_cam0 = true;
        if (obs.role == CameraRole::kCam1) any_obs_cam1 = true;
        if (!IsSingleIntervalSpinAliased(obs.dt_sec, gates)) any_obs_non_aliased = true;
        obs_dt_min = std::min(obs_dt_min, obs.dt_sec);
        obs_dt_max = std::max(obs_dt_max, obs.dt_sec);
    }
    // The same inclusive gate applies before scoring and to the agreeing subset.
    // Conversion from nominal microseconds can put e.g. 5600/5000 one ulp below 1.12.
    auto distinct_intervals = [&](double lo, double hi) {
        return lo > 0.0 && hi / lo + 1e-12 >= config.min_dt_ratio;
    };
    const bool obs_has_distinct_dt = distinct_intervals(obs_dt_min, obs_dt_max);
    const bool obs_has_stereo = any_obs_cam0 && any_obs_cam1;
    if ((!any_obs_non_aliased && !obs_has_distinct_dt) || (!obs_has_stereo && !obs_has_distinct_dt)) {
        out.rejection_reason = "TIER2_NO_CORROBORATING_GEOMETRY";
        return out;
    }

    const double configured_max = (std::isfinite(config.max_plausible_spin_rpm) && config.max_plausible_spin_rpm > 0.0)
        ? config.max_plausible_spin_rpm
        : gates.max_plausible_spin_rpm;
    const double max_rpm = gates.is_putt_mode ? std::min(configured_max, gates.PuttRpmLimit()) : configured_max;
    const double rpm_to_rad_s = (2.0 * kPi) / 60.0;

    static constexpr Vec3d kUp = {0.0, 0.0, 1.0};
    Vec3d v_horiz = {flight_dir_horiz_world[0], flight_dir_horiz_world[1], 0.0};
    if (!std::isfinite(v_horiz[0]) || !std::isfinite(v_horiz[1]) || VecNorm(v_horiz) < 1e-6) {
        v_horiz = {1.0, 0.0, 0.0};
    }
    const Vec3d v_hat = VecNormalize(v_horiz);
    const Vec3d right_of_target = VecNormalize(VecCross(v_hat, kUp));

    std::vector<Vec3d> hypotheses;
    const size_t hyp_cap = std::max<size_t>(32u, config.max_hypotheses);
    hypotheses.reserve(std::min<size_t>(hyp_cap, 256u));

    auto omega_diff_rpm = [](const Vec3d& a, const Vec3d& b) -> double {
        return VecNorm({a[0] - b[0], a[1] - b[1], a[2] - b[2]}) * kRadPerSecToRpm;
    };
    // Preserve inclusivity after rad/s conversion and subtraction (e.g. 3500 - 3000 RPM).
    constexpr double kRpmRoundoff = 1e-9;

    auto add_hypothesis = [&](const Vec3d& omega, double dedup_rpm = 100.0) {
        if (hypotheses.size() >= hyp_cap) return;
        if (!std::isfinite(omega[0]) || !std::isfinite(omega[1]) || !std::isfinite(omega[2])) return;
        const double rpm = VecNorm(omega) * kRadPerSecToRpm;
        if (!std::isfinite(rpm) || rpm > max_rpm + kRpmRoundoff) return;
        for (const auto& existing : hypotheses) {
            if (omega_diff_rpm(omega, existing) < dedup_rpm) return;
        }
        hypotheses.push_back(omega);
    };

    // 1. Generate world-omega hypotheses (+ 2*pi*k wrap branches when dt >= 3.512 ms)
    //    from pairwise Pass-1 / Pass-2 peaks (sorted highest score first so strongest
    //    seeds survive dedup/capping).
    std::vector<size_t> seed_order(pairwise_seeds.size());
    for (size_t i = 0; i < pairwise_seeds.size(); ++i) seed_order[i] = i;
    std::sort(seed_order.begin(), seed_order.end(), [&](size_t a, size_t b) {
        const float sa = std::isfinite(pairwise_seeds[a].score) ? pairwise_seeds[a].score : -2.0f;
        const float sb = std::isfinite(pairwise_seeds[b].score) ? pairwise_seeds[b].score : -2.0f;
        if (sa != sb) return sa > sb;
        return a < b;
    });

    for (size_t sidx : seed_order) {
        const auto& seed = pairwise_seeds[sidx];
        if (seed.obs_idx >= observations.size() || !IsValidProperRotationMatrix(seed.R_mid)) continue;
        const auto& obs = observations[seed.obs_idx];
        const Mat3d R_w = MatMul(MatMul(obs.R_world_from_mid, seed.R_mid), MatTranspose(obs.R_world_from_mid));
        const Vec3d rot = RodriguesLog(R_w);
        const double theta = VecNorm(rot);
        add_hypothesis({rot[0] / obs.dt_sec, rot[1] / obs.dt_sec, rot[2] / obs.dt_sec});

        if (IsSingleIntervalSpinAliased(obs.dt_sec, gates)) {
            const double max_revs = (max_rpm / 60.0) * obs.dt_sec;
            const int max_k = std::min(10, std::max(1, static_cast<int>(std::ceil(max_revs)) + 1));
            const Vec3d axis = (theta >= 1e-4)
                ? Vec3d{rot[0] / theta, rot[1] / theta, rot[2] / theta}
                : right_of_target;
            for (int k = -max_k; k <= max_k; ++k) {
                if (k == 0) continue;
                const double mag_k = theta + static_cast<double>(k) * (2.0 * kPi);
                const double scale = mag_k / obs.dt_sec;
                add_hypothesis({axis[0] * scale, axis[1] * scale, axis[2] * scale});
            }
            if (theta >= 1e-4 && theta < 5.0 * (kPi / 180.0) &&
                std::abs(VecDot(axis, right_of_target)) < 0.95) {
                for (int k = -max_k; k <= max_k; ++k) {
                    if (k == 0) continue;
                    const double scale = (static_cast<double>(k) * (2.0 * kPi)) / obs.dt_sec;
                    add_hypothesis({
                        right_of_target[0] * scale,
                        right_of_target[1] * scale,
                        right_of_target[2] * scale,
                    });
                }
            }
        }
    }

    // Add coarse pure-backspin baseline seeds (positive & negative) so distinct competitors
    // are always evaluated even when Pass-1/Pass-2 produced sparse seeds.
    for (double rpm : {-3000.0, -2000.0, -1000.0, -500.0, 0.0, 500.0, 1000.0, 1500.0,
                       2000.0, 2500.0, 3000.0, 3500.0, 4000.0, 4500.0, 5000.0, 5500.0,
                       6000.0, 6500.0, 7000.0, 7500.0, 8000.0, 8500.0, 9000.0, 9500.0,
                       10000.0, 11000.0, 12000.0}) {
        if (std::abs(rpm) > max_rpm) continue;
        const double w = rpm * rpm_to_rad_s;
        add_hypothesis({right_of_target[0] * w, right_of_target[1] * w, right_of_target[2] * w}, 150.0);
    }

    if (hypotheses.empty()) {
        out.rejection_reason = "TIER2_NO_HYPOTHESES";
        return out;
    }

    const size_t n_obs = observations.size();
    auto evaluate_batch = [&](const std::vector<Vec3d>& batch,
                              std::vector<std::vector<float>>& s_mat_out,
                              std::vector<double>& e2_out) {
        const size_t n_h = batch.size();
        s_mat_out.assign(n_h, std::vector<float>(n_obs, -1.0f));
        e2_out.assign(n_h, 0.0);
        if (n_h == 0) return;

        std::vector<Mat3d> r_mid_cands(n_h);
        for (size_t p = 0; p < n_obs; ++p) {
            const auto& obs = observations[p];
            const Mat3d R_mw = MatTranspose(obs.R_world_from_mid);
            for (size_t m = 0; m < n_h; ++m) {
                const Vec3d& w = batch[m];
                const Mat3d R_w = RodriguesExp({w[0] * obs.dt_sec, w[1] * obs.dt_sec, w[2] * obs.dt_sec});
                r_mid_cands[m] = MatMul(MatMul(R_mw, R_w), obs.R_world_from_mid);
            }
            const std::vector<float> scores = score_batch_fn(p, r_mid_cands);
            const size_t n_ret = std::min(n_h, scores.size());
            for (size_t m = 0; m < n_ret; ++m) {
                const float sc = std::isfinite(scores[m]) ? scores[m] : -1.0f;
                s_mat_out[m][p] = sc;
                if (sc > config.score_floor) {
                    const double ex = static_cast<double>(sc) - static_cast<double>(config.score_floor);
                    e2_out[m] += ex * ex;
                }
            }
        }
    };

    std::vector<std::vector<float>> s_mat;
    std::vector<double> e2_vals;
    evaluate_batch(hypotheses, s_mat, e2_vals);

    // 2. Local 1-step 3D world-omega refinement (+/- 150 RPM) around top-2 distinct peaks.
    std::vector<size_t> init_order(hypotheses.size());
    for (size_t i = 0; i < hypotheses.size(); ++i) init_order[i] = i;
    std::sort(init_order.begin(), init_order.end(), [&](size_t a, size_t b) {
        if (e2_vals[a] != e2_vals[b]) return e2_vals[a] > e2_vals[b];
        return a < b;
    });

    std::vector<size_t> refine_centers;
    for (size_t idx : init_order) {
        if (e2_vals[idx] <= 0.0) break;
        bool distinct = true;
        for (size_t chosen : refine_centers) {
            if (omega_diff_rpm(hypotheses[idx], hypotheses[chosen]) + kRpmRoundoff < config.distinct_omega_rpm) {
                distinct = false;
                break;
            }
        }
        if (distinct) {
            refine_centers.push_back(idx);
            if (refine_centers.size() >= 2u) break;
        }
    }

    if (!refine_centers.empty()) {
        std::vector<Vec3d> refined_hyps;
        const double step_rad_s = 150.0 * rpm_to_rad_s;
        for (size_t cidx : refine_centers) {
            const Vec3d& c = hypotheses[cidx];
            for (int dx = -1; dx <= 1; ++dx) {
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dz = -1; dz <= 1; ++dz) {
                        if (dx == 0 && dy == 0 && dz == 0) continue;
                        const Vec3d cand = {
                            c[0] + dx * step_rad_s,
                            c[1] + dy * step_rad_s,
                            c[2] + dz * step_rad_s,
                        };
                        if (VecNorm(cand) * kRadPerSecToRpm <= max_rpm + kRpmRoundoff) {
                            refined_hyps.push_back(cand);
                        }
                    }
                }
            }
        }
        if (!refined_hyps.empty()) {
            std::vector<std::vector<float>> ref_s_mat;
            std::vector<double> ref_e2;
            evaluate_batch(refined_hyps, ref_s_mat, ref_e2);
            hypotheses.insert(hypotheses.end(), refined_hyps.begin(), refined_hyps.end());
            s_mat.insert(s_mat.end(), ref_s_mat.begin(), ref_s_mat.end());
            e2_vals.insert(e2_vals.end(), ref_e2.begin(), ref_e2.end());
        }
    }

    // 3. Pick global maximum E2(omega) and strongest distinct competitor (>= 500 RPM away).
    size_t best_idx = 0;
    for (size_t m = 1; m < hypotheses.size(); ++m) {
        if (e2_vals[m] > e2_vals[best_idx]) {
            best_idx = m;
        }
    }
    const Vec3d& best_omega = hypotheses[best_idx];
    const double best_e2 = e2_vals[best_idx];
    out.best_e2 = best_e2;

    double second_best_e2 = 0.0;
    int distinct_count = 0;
    for (size_t m = 0; m < hypotheses.size(); ++m) {
        if (m == best_idx) continue;
        if (omega_diff_rpm(hypotheses[m], best_omega) + kRpmRoundoff >= config.distinct_omega_rpm) {
            ++distinct_count;
            if (e2_vals[m] > second_best_e2) {
                second_best_e2 = e2_vals[m];
            }
        }
    }
    out.second_best_e2 = second_best_e2;
    out.e2_margin = best_e2 - second_best_e2;
    out.distinct_competitors_evaluated = distinct_count;

    // 4. Evaluate strict Tier-2 acceptance gates.
    const double best_total_rpm = VecNorm(best_omega) * kRadPerSecToRpm;
    bool has_cam0 = false, has_cam1 = false, any_non_aliased = false;
    float max_agree_score = -1.0f;
    CameraRole best_obs_cam = CameraRole::kCam0;
    double agree_dt_min = std::numeric_limits<double>::infinity();
    double agree_dt_max = 0.0;
    double ref_dt = 0.0;
    size_t agree_count = 0;

    for (size_t p = 0; p < n_obs; ++p) {
        const float sc = s_mat[best_idx][p];
        const int ci = (observations[p].role == CameraRole::kCam0) ? 0 : 1;
        if (sc >= config.score_floor) {
            ++agree_count;
            if (ci == 0) has_cam0 = true;
            else has_cam1 = true;
            if (!IsSingleIntervalSpinAliased(observations[p].dt_sec, gates) &&
                !(gates.is_putt_mode && HasOppositePuttBranch(observations[p].dt_sec, best_total_rpm, max_rpm))) {
                any_non_aliased = true;
            }
            agree_dt_min = std::min(agree_dt_min, observations[p].dt_sec);
            agree_dt_max = std::max(agree_dt_max, observations[p].dt_sec);
            if (sc > max_agree_score) {
                max_agree_score = sc;
                best_obs_cam = observations[p].role;
                ref_dt = observations[p].dt_sec;
            }
        }
    }
    out.agreeing_observations = agree_count;

    if (agree_count < 2u || best_e2 <= 0.0) {
        out.rejection_reason = "TIER2_INSUFFICIENT_CORROBORATION";
        return out;
    }

    const double stereo_tol_rpm = std::max(
        config.stereo_min_diff_rpm,
        config.stereo_rel_diff_frac * best_total_rpm);

    bool stereo_corrob = false;
    if (has_cam0 && has_cam1) {
        // A shoulder above the floor on the other camera is not stereo agreement.
        // Find each camera's independent E2 peak and compare actual 3D velocities.
        // Break zero-excess ties by score (the floor itself is inclusive), but
        // never treat indistinguishable distant branches as a strict stereo lock.
        using CameraScore = std::pair<double, float>;
        CameraScore peak[2] = {{-1.0, -1.0f}, {-1.0, -1.0f}};
        size_t peak_idx[2] = {};
        bool ambiguous[2] = {};
        const double tolerance = stereo_tol_rpm + kRpmRoundoff;
        for (size_t m = 0; m < hypotheses.size(); ++m) {
            CameraScore scores[2] = {{0.0, -1.0f}, {0.0, -1.0f}};
            for (size_t p = 0; p < n_obs; ++p) {
                auto& score = scores[observations[p].role == CameraRole::kCam0 ? 0 : 1];
                const float sc = s_mat[m][p];
                const double excess = std::max(0.0, static_cast<double>(sc) - config.score_floor);
                score.first += excess * excess;
                score.second = std::max(score.second, sc);
            }
            for (int ci = 0; ci < 2; ++ci) {
                if (scores[ci] > peak[ci]) {
                    peak[ci] = scores[ci];
                    peak_idx[ci] = m;
                    ambiguous[ci] = false;
                } else if (scores[ci] == peak[ci] &&
                           omega_diff_rpm(hypotheses[m], hypotheses[peak_idx[ci]]) > tolerance) {
                    ambiguous[ci] = true;
                }
            }
        }
        const auto& w0 = hypotheses[peak_idx[0]];
        const auto& w1 = hypotheses[peak_idx[1]];
        out.stereo_diff_rpm = omega_diff_rpm(w0, w1);
        stereo_corrob = !ambiguous[0] && !ambiguous[1] && *out.stereo_diff_rpm <= tolerance &&
                        omega_diff_rpm(w0, best_omega) <= tolerance && omega_diff_rpm(w1, best_omega) <= tolerance;
    }

    const bool multi_interval_corrob = distinct_intervals(agree_dt_min, agree_dt_max);
    out.stereo_corroborated = stereo_corrob;
    out.multi_interval_corroborated = multi_interval_corrob;
    out.unwrapped_aliased = !any_non_aliased;

    // Gate 1: Corroboration (and strict multi-dt requirement when all agreeing intervals are aliased).
    bool gate1_ok = false;
    if (!any_non_aliased) {
        gate1_ok = multi_interval_corrob &&
                   (stereo_corrob || max_agree_score >= config.min_multi_interval_max_score);
    } else {
        gate1_ok = stereo_corrob ||
                   (multi_interval_corrob && max_agree_score >= config.min_multi_interval_max_score);
    }
    if (!gate1_ok) {
        out.rejection_reason = !any_non_aliased
            ? "TIER2_ALIASED_SINGLE_DT_REJECTED"
            : "TIER2_INSUFFICIENT_CORROBORATION";
        return out;
    }

    // Gate 2: Distinct-peak margin mE2 >= 0.03 (>= 500 RPM away).
    if (distinct_count <= 0 || !std::isfinite(out.e2_margin) || out.e2_margin < config.min_e2_margin) {
        out.rejection_reason = "TIER2_WEAK_PEAK_MARGIN";
        return out;
    }

    // Gate 3: Finite/plausible spin decomposition + forward-shot backspin sign sanity.
    SpinEstimateResult est = BuildSpinEstimateFromWorldOmega(
        best_obs_cam, best_omega, flight_dir_horiz_world, ref_dt, "TIER2_JOINT_OMEGA");
    if (!est.valid || !std::isfinite(est.total_spin_rpm) || est.total_spin_rpm > max_rpm + kRpmRoundoff) {
        out.rejection_reason = "TIER2_SPIN_RANGE_INVALID";
        return out;
    }
    if (config.forward_airborne_shot && est.back_spin_rpm < 0.0 && !stereo_corrob) {
        out.rejection_reason = "TIER2_NEGATIVE_BACKSPIN";
        return out;
    }

    out.valid = true;
    out.estimate = est;
    return out;
}

}  // namespace golf_sim::v4
