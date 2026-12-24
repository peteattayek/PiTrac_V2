/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * stereo_reconstructor.hpp -- Metrology-honest dual-Mira220 3D triangulation &
 * Stage-1 monocular fallback (Rev 3.1 §7 D4).
 *
 * Enforces:
 * - Explicit native sensor coordinate inversion for 180-deg rotated display crops
 *   (x_native = 1599 - x_disp, y_native = 1399 - y_disp) BEFORE undistortion.
 * - Consistent triangulation pairings:
 *   1) Normalized-ray path: undistorted normalized rays with E = [t]_x R and [R|t].
 *   2) Ideal-pixel path: undistorted ideal pixels with F = K1^-T E K0^-1 and K[R|t],
 *      evaluating pixel-unit Sampson distance STRICTLY in pixel space (< 2.5 px).
 * - Independent rig-to-world registration (X_world = R_world_from_cam0 * X_cam0 + t_world_cam0)
 *   separate from relative stereo pose (R_10, T_10).
 * - Positive depth in BOTH cameras and bounded 2D reprojection residual.
 * - Stage-1 monocular fallback explicitly tagged MONO_ESTIMATE with hla_valid = false
 *   (NEVER fabricating HLA = 0.0 deg!).
 */

#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace golf_sim::v4 {

using Vec2d = std::array<double, 2>;
using Vec3d = std::array<double, 3>;
using Mat3d = std::array<std::array<double, 3>, 3>;  // row-major 3x3

struct CameraIntrinsics {
    int width = 1600;
    int height = 1400;
    double fx = 2380.0;
    double fy = 2380.0;
    double cx = 800.0;
    double cy = 700.0;
    // OpenCV Brown-Conrady distortion (k1, k2, p1, p2, k3)
    std::array<double, 5> dist = {0.0, 0.0, 0.0, 0.0, 0.0};
    bool validated = false;

    Mat3d K() const;
    Mat3d KInv() const;
};

struct StereoRigCalibration {
    CameraIntrinsics cam0;
    CameraIntrinsics cam1;
    // Relative pose mapping CAM0 optical coordinates -> CAM1 optical coordinates:
    //   X_cam1 = R_10 * X_cam0 + t_10
    Mat3d R_10 = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    Vec3d t_10 = {0.0, 0.0, 0.0};

    // Independent surveyed world registration mapping CAM0 optical -> World (+X target, +Y depth, +Z up):
    //   X_world = R_world_from_cam0 * X_cam0 + t_world_cam0
    Mat3d R_world_from_cam0 = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    Vec3d t_world_cam0 = {0.0, 0.0, 0.0};
    bool world_registered = false;
    // Optional rig-configured 3D IR strobe world position (m); when unset, derived from
    // camera midpoint shifted +27 mm along mean camera +Z optical axis.
    std::optional<Vec3d> strobe_world_m;

    Mat3d EssentialMatrix() const;
    Mat3d FundamentalMatrix() const;
};

enum class TriangulationMode {
    kNormalizedRay = 0,  // Undistorted rays + E + [R|t]
    kIdealPixel = 1,     // Undistorted ideal pixels + F + K[R|t]
};

struct TriangulatedPoint {
    bool valid = false;
    Vec3d point_cam0_m = {0.0, 0.0, 0.0};
    Vec3d point_cam1_m = {0.0, 0.0, 0.0};
    Vec3d point_world_m = {0.0, 0.0, 0.0};
    double sampson_px = 0.0;
    double reproj_cam0_px = 0.0;
    double reproj_cam1_px = 0.0;
    std::string reason;
};

enum class ReconstructionMode {
    kMonoEstimate = 1,
    kStereo = 2,
};

struct MonocularStage1Estimate {
    bool valid = false;
    ReconstructionMode mode = ReconstructionMode::kMonoEstimate;
    bool speed_valid = false;
    bool vla_valid = false;
    bool hla_valid = false;  // ALWAYS false on constant-Y nominal flight plane!
    std::optional<double> speed_mps;
    std::optional<double> vla_deg;
    std::optional<double> hla_deg;  // ALWAYS std::nullopt on constant-Y plane (never 0.0!)
    std::string reason;
};

// Invert 180-degree display rotation back to native Mira220 sensor coordinates (POINT_COORDINATES.md)
Vec2d DisplayRotated180ToNative(const Vec2d& uv_display, int width = 1600, int height = 1400);

// Project 3D optical camera point -> distorted native pixel (forward Brown-Conrady model)
Vec2d ProjectDistortedPixel(const CameraIntrinsics& cam, const Vec3d& p_cam);

// Undistort native pixel -> normalized optical ray (x_n, y_n, 1) via iterative inversion
Vec2d UndistortToNormalized(const CameraIntrinsics& cam, const Vec2d& uv_native);

// Undistort native pixel -> ideal pinhole pixel (u_ideal, v_ideal) with P = K
Vec2d UndistortToIdealPixel(const CameraIntrinsics& cam, const Vec2d& uv_native);

// Pixel-unit Sampson epipolar distance sqrt(d_Sampson^2) evaluated strictly in ideal-pixel space with F
double ComputeSampsonDistancePx(const Mat3d& F, const Vec2d& uv0_ideal, const Vec2d& uv1_ideal);

// Triangulate one matched ball center pair (native sensor pixel coords) using either consistent pairing.
TriangulatedPoint TriangulateStereoPoint(
    const StereoRigCalibration& rig,
    const Vec2d& uv0_native,
    const Vec2d& uv1_native,
    TriangulationMode mode = TriangulationMode::kNormalizedRay,
    double max_sampson_px = 2.5,
    double max_reproj_px = 2.5);

// Stage-1 monocular constant-Y plane fallback: estimates speed & VLA, explicitly withholds HLA!
MonocularStage1Estimate ReconstructMonocularStage1(
    const CameraIntrinsics& cam0,
    const Mat3d& R_world_from_cam0,
    const Vec3d& t_world_cam0,
    const std::vector<Vec2d>& uv0_native_obs,
    const std::vector<double>& rel_dt_us,
    double nominal_flight_plane_y_m,
    double gravity_mps2 = 9.80665);

// Small linear-algebra helpers shared with v2_spin_estimator
Vec3d MatMulVec(const Mat3d& M, const Vec3d& v);
Mat3d MatMul(const Mat3d& A, const Mat3d& B);
Mat3d MatTranspose(const Mat3d& A);
double VecDot(const Vec3d& a, const Vec3d& b);
Vec3d VecCross(const Vec3d& a, const Vec3d& b);
double VecNorm(const Vec3d& v);
Vec3d VecNormalize(const Vec3d& v);

}  // namespace golf_sim::v4
