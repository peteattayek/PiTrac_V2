/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_ball_refiner.hpp -- Sub-pixel bright-limb radial circle refiner, exact 3D
 * sphere tangent-cone rim refiner (Stage 1 monocular 3-DOF + Stage 2 post-stereo
 * depth-locked 2-DOF), and centered square ball-crop extractor for native Mira220
 * frames (Rev 3.1 §7 D2 & D5).
 *
 * Pure C++20 (zero OpenCV/Boost dependencies) so it compiles and unit-tests
 * identically on Windows MSVC (/W4 /WX) and Raspberry Pi 5 ARM64.
 */

#pragma once

#include "camera_backend.hpp"
#include "v2_shot_pipeline.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace golf_sim::v4 {

struct BallRefinerConfig {
    int num_rays = 64;
    double r_min_scale = 0.55;
    double r_max_scale = 1.35;
    double radial_step_px = 0.5;
    double min_contrast_dn = 12.0;
    int min_inliers = 16;
    double min_inlier_fraction = 0.52;
    double max_rms_radial_residual_px = 0.70;
    double max_center_shift_ratio = 0.08;
    double max_radius_change_ratio = 0.09;
    double max_angular_gap_deg = 165.0;
    double neighbor_exclude_scale = 1.06;
    double border_margin_px = 2.0;
    uint8_t saturation_dn = 252;
    uint16_t raw12_saturation_dn = 4080;
    double max_saturated_fraction = 0.15;
};

struct ConeRefinerConfig {
    double ball_radius_m = 0.021335;
    int num_rays = 120;
    int num_sectors = 24;
    double radial_step_px = 0.5;
    double dog_sigma_px = 0.85;
    double search_half_px = 14.0;
    // Flat-tail rejection: outer_tail_fg < flat_tail_slope * drop + flat_tail_offset_dn
    double flat_tail_slope = 0.33;
    double flat_tail_offset_dn = 2.0;
    double min_contrast_dn = 7.0;
    double min_grad_frac = 0.025;
    double min_grad_floor_dn_per_px = 0.8;
    double min_drop_frac = 0.08;
    double min_drop_floor_dn = 2.5;
    uint8_t saturation_dn = 252;
    uint16_t raw12_interior_saturation_dn = 4080;
    uint16_t raw12_edge_saturation_dn = 3900;
    double max_saturated_fraction = 0.15;
    double border_margin_px = 2.0;
    double neighbor_exclude_scale = 1.01;
    // First-principles inward -dI/dr Lambertian limb bias (pixels):
    // res_px(s_i, X) + bias_i = 0. When use_adaptive_limb_bias is true, bias_i smoothly
    // scales with each sector's local limb brightness ratio rho = (I_in - bg) / contrast
    // so bright step limbs (~0.1 px) and grazing sqrt(R-r) flanks (~0.8 px) are both unbiased.
    double bias_px = 0.50;
    bool use_adaptive_limb_bias = true;
    double sector_outlier_tol_px = 1.60;
    double turf_clearance_m = 0.003;

    // Stage 1 (Monocular 3-DOF exact sphere cone) acceptance bounds
    int mono_min_inliers = 28;
    double mono_min_inlier_fraction = 0.35;
    double mono_max_angular_gap_deg = 170.0;
    double mono_max_rms_px = 0.70;
    double mono_max_center_shift_ratio = 0.16;
    double mono_max_radius_change_ratio = 0.16;

    // Stage 2 (Post-stereo depth-locked 2-DOF center-only exact cone) acceptance bounds
    int stereo_min_inliers = 16;
    double stereo_min_inlier_fraction = 0.13;
    double stereo_min_angular_span_deg = 80.0;
    double stereo_max_rms_px = 0.65;
    double stereo_max_center_shift_ratio = 0.24;
    double stereo_min_shift_bound_px = 12.0;
    double stereo_max_shift_bound_px = 20.0;
    double stereo_min_fisher_ratio = 0.10;
};

struct StereoConeContext {
    // Optional camera-frame ball velocity + strobe pulse width for motion-smear antipodal weighting
    bool has_velocity = false;
    Vec3d v_cam_mps = {0.0, 0.0, 0.0};
    double pulse_width_us = 0.0;
    // Optional camera-to-world pose + turf Z plane (m, +Z up) for turf-ray masking
    bool has_world_pose = false;
    Mat3d R_world_from_cam = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    Vec3d t_world_cam = {0.0, 0.0, 0.0};
    std::optional<double> turf_world_z_m;
};

struct RefinedBallCircle {
    bool refined = false;
    BallDetection2D detection{};
    double rms_radial_residual_px = 0.0;
    double inlier_fraction = 0.0;
    double contrast_dn = 0.0;
    double saturated_fraction = 0.0;
    // Exact 3D sphere tangent-cone telemetry (populated by Cone refiners)
    Vec3d X_cam_m = {0.0, 0.0, 0.0};
    double angular_span_deg = 0.0;
    int inlier_count = 0;
    std::string reject_reason;
};

// Returns true when `frame` carries a valid tight-packed MIPI Y12P buffer alongside
// valid pedestal12 (0..4095) and digital_gain (>= 1) metadata.
bool HasValidRaw12(const RawFrame& frame);

// Decode a single 12-bit pixel (0..4095) directly from tight-packed Y12P `frame.raw12_tight`.
// Clamps (x, y) to image bounds; returns 0 if HasValidRaw12(frame) is false.
uint16_t SampleRaw12Pixel(const RawFrame& frame, int x, int y);

// Exact directional angular-to-pixel scale (px/rad) perpendicular to the sphere tangent
// cone along unit bearing ray `s` relative to unit sphere-center ray `c`.
double ComputeConeLocalPixelScale(const CameraIntrinsics& cam, const Vec3d& s, const Vec3d& c);

// Exact signed pixel tangency residual of unit bearing ray `s` against sphere (c, alpha):
// positive = ray lies outside sphere, negative = ray lies inside sphere.
double ComputeConeTangencyResidualPx(
    const CameraIntrinsics& cam, const Vec3d& s, const Vec3d& c, double alpha_rad);

// Stage 1: Monocular 3-DOF exact 3D sphere tangent-cone rim refiner.
// Fits s_i . m = b_i in undistorted camera bearing space using conformal ellipse-aligned
// radial DoG (-dI/dr), azimuthal smoothing, flat-tail limb-shading rejection, saturation/
// border/neighbor masking, 24-sector coherent-outlier rejection, deterministic 3-ray
// consensus seeding, and Tukey IRLS. Recovers exact projected 3D sphere center (cx, cy)
// and apparent angular radius with zero off-axis perspective ellipse bias.
RefinedBallCircle RefineBallConeMonocular(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const CameraIntrinsics& cam,
    const ConeRefinerConfig& cfg = {},
    const std::vector<BallDetection2D>* neighbors = nullptr,
    const RawFrame* bg_frame = nullptr,
    double bg_scale = 0.0);

// Stage 2: Post-stereo depth-locked 2-DOF center-only exact 3D sphere tangent-cone refiner.
// Locks depth d = ||X_pred_cam_m|| -> known angular half-angle alpha = asin(R/d), and
// optimizes ONLY the 2D tangent-plane center shift (dp0, dp1) via fast 2D grid consensus +
// 24-sector outlier rejection + nonlinear Gauss-Newton Tukey IRLS, with optional motion-smear
// antipodal weighting and world turf-height masking. Rescues partial arcs (>= 100 deg span)
// fail-closed.
RefinedBallCircle RefineBallConeDepthLocked(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const CameraIntrinsics& cam,
    const Vec3d& X_pred_cam_m,
    const ConeRefinerConfig& cfg = {},
    const std::vector<BallDetection2D>* neighbors = nullptr,
    const RawFrame* bg_frame = nullptr,
    double bg_scale = 0.0,
    const StereoConeContext* ctx = nullptr);

// Refine a coarse ball bounding-box circle to sub-pixel precision.
// When `cam` is provided and validated, delegates to Stage-1 exact 3D sphere cone refiner
// (`RefineBallConeMonocular`); otherwise uses the backward-compatible 2D algebraic circle fit.
RefinedBallCircle RefineBallCircleSubpixel(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const BallRefinerConfig& cfg = {},
    const std::vector<BallDetection2D>* neighbors = nullptr,
    const CameraIntrinsics* cam = nullptr,
    const RawFrame* bg_frame = nullptr,
    double bg_scale = 0.0);

// Extract a sub-pixel-centered square 8-bit grayscale crop of size (side x side)
// matching spin_surface::kCropPadding (1.05 * radius_px), safe near frame borders.
bool ExtractSquareBallCrop(
    const RawFrame& frame,
    double cx_px,
    double cy_px,
    double radius_px,
    int& side_out,
    float& crop_radius_out,
    std::vector<uint8_t>& gray_out,
    double crop_padding = 1.05);

// Extract a sub-pixel-centered square linear float crop of size (side x side) for
// SpinPredictor. With valid RAW12, each tap is gain-matched before interpolation:
// max(0, (raw12 - ped12) * clamp(digital_gain, 1, 16) / 16.0) + 12.0, no 255 cap.
// Without RAW12, interpolate grey8 `frame.data` directly as float (0..255).
bool ExtractSquareBallCropLinear(
    const RawFrame& frame,
    double cx_px,
    double cy_px,
    double radius_px,
    int& side_out,
    float& crop_radius_out,
    std::vector<float>& linear_out,
    double crop_padding = 1.05);

// Extract a sub-pixel-centered square linear foreground crop for Zero-ML spin solving:
// subtracts optional exposure-scaled BG frame (floor 0) while preserving pre-subtraction
// raw ADC saturation (RAW12 >= raw12_sat_dn, default 3900 DN; Grey8 >= 252) conservatively
// across the 2x2 bilinear resampling footprint so saturated pixels are never diluted below
// `sat_thresh_dn_out`.
bool ExtractSquareBallCropLinearWithSat(
    const RawFrame& raw_frame,
    const RawFrame* bg_frame,
    double bg_scale,
    double cx_px,
    double cy_px,
    double radius_px,
    int& side_out,
    float& crop_radius_out,
    float& sat_thresh_dn_out,
    std::vector<float>& linear_out,
    uint16_t raw12_sat_dn = 3900u,
    double crop_padding = 1.05);

}  // namespace golf_sim::v4
