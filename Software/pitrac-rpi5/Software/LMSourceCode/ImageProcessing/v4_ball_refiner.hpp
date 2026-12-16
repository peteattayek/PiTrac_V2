/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_ball_refiner.hpp -- Sub-pixel bright-limb radial circle refiner and
 * centered square ball-crop extractor for native CV_8UC1 Mira220 frames
 * (Rev 3.1 §7 D2 & D5).
 *
 * Pure C++20 (zero OpenCV/Boost dependencies) so it compiles and unit-tests
 * identically on Windows MSVC (/W4 /WX) and Raspberry Pi 5 ARM64.
 */

#pragma once

#include "camera_backend.hpp"
#include "v2_shot_pipeline.hpp"

#include <cstdint>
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

struct RefinedBallCircle {
    bool refined = false;
    BallDetection2D detection{};
    double rms_radial_residual_px = 0.0;
    double inlier_fraction = 0.0;
    double contrast_dn = 0.0;
    double saturated_fraction = 0.0;
};

// Returns true when `frame` carries a valid tight-packed MIPI Y12P buffer alongside
// valid pedestal12 (0..4095) and digital_gain (>= 1) metadata.
bool HasValidRaw12(const RawFrame& frame);

// Decode a single 12-bit pixel (0..4095) directly from tight-packed Y12P `frame.raw12_tight`.
// Clamps (x, y) to image bounds; returns 0 if HasValidRaw12(frame) is false.
uint16_t SampleRaw12Pixel(const RawFrame& frame, int x, int y);

// Refine a coarse YOLO26 ball bounding-box circle to sub-pixel precision via radial
// bright-limb gradient localization + Huber-trimmed algebraic circle fit. When valid
// tight-packed RAW12 is present on `frame`, evaluates saturation against true 12-bit
// `raw12_saturation_dn` and samples unclipped gain-matched linear DN; otherwise falls
// back to native 8-bit `frame.data`. Populates clipped, texture_score, and blur_px.
// When `neighbors` is provided, rays/annulus samples encroaching on adjacent balls
// in the same multi-flash frame are excluded so overlapping strobes cannot pull the
// center. On low-contrast, short-arc, or out-of-trust-region ROIs, preserves initial
// (cx, cy, r) safely.
RefinedBallCircle RefineBallCircleSubpixel(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const BallRefinerConfig& cfg = {},
    const std::vector<BallDetection2D>* neighbors = nullptr);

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
// The difference from bilinear grey8 is <= 0.5 DN when all contributing taps are
// at or above pedestal and below clipping. Sub-pedestal taps floor at 12 here
// (grey8 can go lower); a clipped tap can affect even a result below 255.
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

}  // namespace golf_sim::v4
