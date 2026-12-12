/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v2_shot_pipeline.hpp -- End-to-end Board v4 multi-pulse metrology & admission
 * pipeline (M3/M4/M5):
 *   JoinedShotBundle -> 2D ball detections -> epipolar stereo triangulation
 *   -> physical 3D pulse matching -> same-camera Rodrigues SO(3) spin
 *   -> /api/internal/shot-result JSON payload with strict MetricValidity.
 */

#pragma once

#include "shot_joiner.hpp"
#include "stereo_reconstructor.hpp"
#include "v2_pulse_matcher.hpp"
#include "v2_spin_estimator.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace golf_sim::v4 {

struct BallDetection2D {
    double cx_px = 0.0;       // Native sensor x (0..1599) unless display_rotated_180 == true
    double cy_px = 0.0;       // Native sensor y (0..1399) unless display_rotated_180 == true
    double radius_px = 0.0;
    float confidence = 0.0f;
    bool display_rotated_180 = false;
    bool clipped = false;
    double texture_score = 1.0;
    double blur_px = 0.0;
};

struct SpinPredictionOutput {
    bool ok = false;
    Mat3d R_mid = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    float match_score = 0.0f;
    // Optional distinct-peak margin (best_score - second_best_score) for Pass-2 wide search.
    float peak_margin = 0.0f;
};

// Callback invoked by V2ShotPipeline to predict same-camera rotation R_mid between
// two observations on the SAME camera using continuous double-precision view offsets.
using SameCameraSpinPredictFn = std::function<SpinPredictionOutput(
    CameraRole role,
    const BallDetection2D& det1,
    const BallDetection2D& det2,
    const Vec3d& view_offset_1_deg,
    const Vec3d& view_offset_2_deg)>;

// Optional C4 Pass-2 wide spherical fallback callback accepting an optional peer-camera
// 3D-projected midpoint rotation seed (nullptr for initial unseeded wide search).
using SameCameraSpinWidePredictFn = std::function<SpinPredictionOutput(
    CameraRole role,
    const BallDetection2D& det1,
    const BallDetection2D& det2,
    const Vec3d& view_offset_1_deg,
    const Vec3d& view_offset_2_deg,
    const Mat3d* seed_R_mid)>;

struct V2ShotPipelineConfig {
    // Calibrated across 42 real dual-Mira220 stereo bundles (dataset_yaw12_v1 + v2):
    // 736x544 YOLO26 quantization (2.17 px/model-px) + close-ball phase-angle limb shift
    // yields true pairs up to ~3.7 px Sampson / 2.7 px reproj while false cross-pulse
    // pairs sit >= 22.7 px (and static distractors sit >= 4.9 px).
    double max_sampson_px = 4.2;
    double max_reproj_px = 3.2;
    // Competing cardinality-K 1-to-1 stereo matchings within this cost margin are rejected as ambiguous.
    double stereo_ambiguity_margin_px = 0.75;
    double nominal_flight_plane_y_m = 0.0;
    TriangulationMode triangulation_mode = TriangulationMode::kIdealPixel;
    PulseMatchConfig pulse_cfg{};
    SpinGateConfig spin_cfg{};
    // Flight direction unit vector in horizontal world plane (+X = target for RH, -X for LH)
    Vec3d flight_dir_horiz_world = {1.0, 0.0, 0.0};
};

struct V2MetricValidity {
    bool speed = false;
    bool vla = false;
    bool hla = false;
    bool spin = false;
};

struct V2ProcessedShot {
    bool admissible = false;
    std::string event_key;
    TriggerKind trigger_kind = TriggerKind::kDetected;
    StrobeMode strobe_mode = StrobeMode::kDry;
    ReconstructionMode reconstruction_mode = ReconstructionMode::kMonoEstimate;
    bool publish_eligible = false;
    V2MetricValidity validity{};

    std::optional<double> speed_mps;
    std::optional<double> vla_deg;
    std::optional<double> hla_deg;
    std::optional<int> back_spin_rpm;
    std::optional<int> side_spin_rpm;
    std::optional<double> total_spin_rpm;

    size_t matched_stereo_points = 0;
    PulseMatchStatus pulse_status = PulseMatchStatus::kInsufficientData;
    bool absolute_slot_resolved = false;
    std::vector<std::string> images;
    std::string reason;
};

// Run the full Board v4 multi-pulse metrology pipeline on a cleanly joined shot bundle.
V2ProcessedShot ProcessJoinedShotBundle(
    const JoinedShotBundle& bundle,
    const StereoRigCalibration& rig,
    const std::vector<BallDetection2D>& cam0_detections,
    const std::vector<BallDetection2D>& cam1_detections,
    const V2ShotPipelineConfig& cfg = {},
    const SameCameraSpinPredictFn& spin_predict_fn = nullptr,
    const std::vector<std::string>& image_filenames = {},
    const SameCameraSpinWidePredictFn& spin_wide_fallback_fn = nullptr);

// Serialize a V2ProcessedShot to the exact JSON body expected by POST /api/internal/shot-result.
// Never synthesizes fake zeros for invalid/unavailable metrics (emits JSON null + validity=false).
std::string SerializeShotResultJson(const V2ProcessedShot& shot);

}  // namespace golf_sim::v4
