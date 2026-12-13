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
#include <vector>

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
    double max_plausible_spin_rpm = 14000.0;  // Single-interval aliasing bound (Finding 03)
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

// Exact proper SO(3) matrix invariant check (finite entries, R^T*R == I, det == +1).
bool IsValidProperRotationMatrix(
    const Mat3d& R,
    double ortho_tol = 1e-3,
    double det_tol = 1e-3);

// Estimate world-frame spin from one same-camera ball pair.
SpinEstimateResult EstimateSameCameraSpin(
    const SameCameraSpinInput& input,
    const SpinGateConfig& gates = {});

// Finding 03: True when 6 * max_plausible_spin_rpm * dt >= (360 - max_step_angle_deg), meaning
// high-spin 360-deg wrap aliases below max_step_angle_deg cannot be ruled out on a single interval.
bool IsSingleIntervalSpinAliased(double dt_sec, const SpinGateConfig& gates = {});

// Resolve 2*pi*k wrap branches across two unequal same-camera intervals when dt is aliased.
SpinEstimateResult ResolveMultiIntervalSpinWrap(
    const SameCameraSpinInput& primary_in,
    const SpinEstimateResult& primary_est,
    const SameCameraSpinInput& secondary_in,
    const SpinEstimateResult& secondary_est,
    const SpinGateConfig& gates = {},
    double max_geodesic_err_deg = 12.0);

// Finding 04: Full 3D angular-velocity disagreement norm |omega_a - omega_b| in RPM (includes rifle component).
double SpinOmegaDifferenceRpm3D(const SpinEstimateResult& a, const SpinEstimateResult& b);

// SO(3) geodesic error (deg) between predicted rotation exp(omega * dt) and observed step on `input`.
double So3SpinPredictionErrorDeg(const SameCameraSpinInput& input, const Vec3d& omega_world_rad_s);

// Finding 18: Pure C++20 wide-search distinct-peak uniqueness evaluator shared with spin_surface.
struct WidePeakCandidate {
    Mat3d R = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    float score = -1.0f;
    bool is_extra_seed = false;
};

struct WideUniquenessResult {
    bool unique_lock = false;
    Mat3d best_R = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    float best_score = -1.0f;
    float second_best_score = -1.0f;
    float peak_margin = 0.0f;
    int distinct_competitors_evaluated = 0;
    bool winner_from_extra_seed = false;
};

WideUniquenessResult EvaluateWidePeakUniqueness(
    const std::vector<WidePeakCandidate>& refined_peaks,
    const std::vector<WidePeakCandidate>& coarse_candidates,
    float min_score,
    float min_margin,
    double distinct_peak_deg = 15.0);

}  // namespace golf_sim::v4
