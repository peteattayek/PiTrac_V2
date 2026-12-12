/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v2_spin_estimator.hpp -- Same-camera finite-rotation spin estimation with full
 * R_world_from_mid change-of-basis and Rodrigues SO(3) log(R)/dt (Rev 3.1 §7 D5).
 *
 * Key invariants:
 * - Same-camera pairs ONLY (CAM0-CAM0 or CAM1-CAM1; NEVER cross-camera CAM0-CAM1).
 * - Continuous double-precision viewing-ray angles (eliminates spin_predictor.cpp:71
 *   and ball_image_proc.cpp:2847 integer rounding before prediction!).
 * - Exact proper right-handed basis composition applied ONCE:
 *     R_cam_from_spin = [[0, 1, 0], [1, 0, 0], [0, 0, -1]]  (matches spin_surface.cpp:220-225, det=+1)
 *     R_camera_from_mid = R_cam_from_mid_opt * R_cam_from_spin
 *     R_world_from_mid  = R_world_from_camera * R_camera_from_mid
 *     R_world           = R_world_from_mid * R_mid * R_world_from_mid^T
 *     omega_world       = log_SO3(R_world) / dt
 * - Exact quality gates: wrap-ambiguity angle cap, match_score, texture, overlap, clipping, blur.
 */

#pragma once

#include "camera_backend.hpp"
#include "stereo_reconstructor.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace golf_sim::v4 {

struct SpinQualityMetrics {
    float match_score = 1.0f;
    double texture_score = 1.0;
    double overlap_fraction = 0.0;
    bool clipped = false;
    double blur_px = 0.0;
    // Max 1D overlap of either ball with any OTHER detection on the same multi-exposure frame.
    double neighbor_overlap_fraction = 0.0;
};

struct SpinGateConfig {
    double max_step_angle_deg = 65.0;   // Reject rotational wrap ambiguity (> ~60-75 deg/step)
    float min_match_score = 0.50f;
    double min_texture_score = 0.15;
    double max_overlap_fraction = 0.10;
    double max_blur_px = 6.0;
    // Reject balls double-exposed by a 3rd flash penetrating >25% of r+r_other (inside 0.86R disk).
    double max_neighbor_overlap_fraction = 0.25;
};

struct SameCameraSpinInput {
    CameraRole role_1 = CameraRole::kCam0;
    CameraRole role_2 = CameraRole::kCam0;
    // Calibrated optical-camera-to-world rotation for this camera
    Mat3d R_world_from_camera = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    // Ball 3D positions in this camera's optical frame (+x right, +y down, +z forward)
    Vec3d ball_pos_cam_1_m = {0.0, 0.0, 1.0};
    Vec3d ball_pos_cam_2_m = {0.0, 0.0, 1.0};
    // Nominal scheduled midpoint interval dt = t_nom[k2] - t_nom[k1] (seconds, > 0)
    double dt_sec = 0.0;
    // Perspective-corrected rotation R_mid in the spin_surface midpoint frame
    // (as returned by SpinPredictor::PredictContinuous after view2 * refined * view1^T)
    Mat3d R_mid = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    // Horizontal flight direction in world frame (e.g. (+1,0,0) RH or (-1,0,0) LH; +Z is up)
    Vec3d flight_dir_horiz_world = {1.0, 0.0, 0.0};
    SpinQualityMetrics quality{};
};

struct SpinEstimateResult {
    bool valid = false;
    CameraRole source_camera = CameraRole::kCam0;
    double step_angle_deg = 0.0;
    Vec3d omega_world_rad_s = {0.0, 0.0, 0.0};
    double total_spin_rpm = 0.0;
    double back_spin_rpm = 0.0;     // + = lifts ball UP (dot(omega, v_hat x up))
    double side_spin_rpm = 0.0;     // + = clockwise from above / curves right of target (-dot(omega, up))
    double rifle_spin_rpm = 0.0;    // dot(omega, v_hat)
    std::string reason;
};

// Exact right-handed permutation from spin_surface basis (+x rows down, +y cols right, +z toward cam)
// to optical camera basis (+x right, +y down, +z away from cam). det == +1.
Mat3d SpinSurfaceToOpticalBasis();

// Exact spin_surface Euler convention helpers matching spin_surface::EulerToMatrix / MatrixToEuler:
//   R = Rz(z_deg) * Ry(y_deg) * Rx(-x_deg)
Mat3d SpinEulerDegToMatrix(const Vec3d& euler_deg);
Mat3d ComposeSpinAtMidpoint(const Mat3d& refined, const Vec3d& view1_deg, const Vec3d& view2_deg);
Vec3d SpinMatrixToEulerDeg(const Mat3d& R);

// Exact continuous viewing-ray perspective rotation angles (deg) relative to midpoint ray
// constructed directly from local-to-midpoint spin_surface bases R_M_from_Si = R_cam_from_M^T * R_cam_from_Si.
std::pair<Vec3d, Vec3d> ComputeContinuousMidpointViewOffsetsDeg(
    const Vec3d& ball_pos_cam_1_m,
    const Vec3d& ball_pos_cam_2_m);

// Construct full R_camera_from_mid = R_cam_from_mid_opt * R_cam_from_spin.
// Reduces to R_cam_from_spin on the optical axis (u_mid = (0, 0, 1)).
Mat3d BuildCameraFromMidSpinBasis(const Vec3d& ball_pos_cam_1_m, const Vec3d& ball_pos_cam_2_m);

// Exact SO(3) exponential map (Rodrigues) and matrix logarithm log(R) -> rotation vector (rad).
Mat3d RodriguesExp(const Vec3d& rot_vec_rad);
Vec3d RodriguesLog(const Mat3d& R);

// O(1) predictor-independent eligibility pre-gates (same-camera, dt, clipped, texture,
// overlap, finite/bounded blur). Shared between V2ShotPipeline (before NCNN inference)
// and EstimateSameCameraSpin so pre-gate and post-gate logic cannot diverge.
bool PassesSpinPreGates(
    const SameCameraSpinInput& input,
    const SpinGateConfig& gates = {},
    std::string* reason_out = nullptr);

// Estimate world-frame spin from one same-camera ball pair.
SpinEstimateResult EstimateSameCameraSpin(
    const SameCameraSpinInput& input,
    const SpinGateConfig& gates = {});

}  // namespace golf_sim::v4
