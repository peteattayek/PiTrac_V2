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

#include <concepts>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace golf_sim::v4 {

struct BallDetection2D {
    double cx_px = 0.0;       // Native sensor x (0..1599) unless display_rotated_180 == true
    double cy_px = 0.0;       // Native sensor y (0..1399) unless display_rotated_180 == true
    double radius_px = 0.0;
    float confidence = 0.0f;
    bool display_rotated_180 = false;
    bool clipped = false;     // border_clipped || saturated (preserved backward-compatible flag)
    double texture_score = 1.0;
    double blur_px = 0.0;
    // Finding 20 (F10) per-detection subpixel refinement & saturation provenance
    bool refined = false;
    bool refined_stereo = false;
    double center_uncertainty_px = 0.0;
    double radial_rms_px = 0.0;
    double inlier_fraction = 0.0;
    double saturated_fraction = 0.0;
    bool border_clipped = false;
    bool saturated = false;
    uint8_t frame_index = 0;  // Multi-frame burst frame index (0..15; 0 for legacy 1-frame shots)
};

struct V2BallObservation3D {
    Vec3d point_world_m = {0.0, 0.0, 0.0};
    uint8_t frame_index = 0;
};

struct SpinPredictionOutput {
    bool ok = false;
    Mat3d R_mid = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    float match_score = 0.0f;
    // Distinct-peak margin (best_score - second_best_score). NaN indicates margin was not yet
    // computed (e.g. fast Pass-1 NCNN call); Guard C evaluates wide uniqueness lazily in Tier 3.
    float peak_margin = std::numeric_limits<float>::quiet_NaN();
    // Finding 18 (F7) C4 wide uniqueness provenance
    int distinct_competitors_evaluated = 0;
    bool used_extra_seed = false;
    bool winner_from_extra_seed = false;
    // Optional distinct refined peaks from wide search for Tier-2 omega-hypothesis seeding.
    std::vector<WidePeakCandidate> extra_peaks{};
};

struct SpinUniquenessOutput {
    bool ok = false;
    float peak_margin = 0.0f;
    int distinct_competitors_evaluated = 0;
};

struct SpinShotHint {
    TrajectoryModel trajectory_model = TrajectoryModel::kAirborneBallistic;
    bool allow_wide_forward_roll = false;
    double reverse_z_deg = kDefaultSpinReverseZDeg;
    double forward_z_deg = kDefaultSpinForwardZDeg;
};

// Stateless wrapper accepting either a legacy callable (Args...) or a hint-aware callable
// (Args..., const SpinShotHint&), plus nullptr / default-empty construction.
template <typename Ret, typename... Args>
class SpinHintCallback {
public:
    using FullFn = std::function<Ret(Args..., const SpinShotHint&)>;
    using LegacyFn = std::function<Ret(Args...)>;

    SpinHintCallback() = default;
    SpinHintCallback(std::nullptr_t) noexcept {}
    SpinHintCallback(const SpinHintCallback&) = default;
    SpinHintCallback(SpinHintCallback&&) noexcept = default;
    SpinHintCallback& operator=(const SpinHintCallback&) = default;
    SpinHintCallback& operator=(SpinHintCallback&&) noexcept = default;
    SpinHintCallback& operator=(std::nullptr_t) noexcept {
        fn_ = nullptr;
        return *this;
    }

    SpinHintCallback(FullFn fn) : fn_(std::move(fn)) {}
    SpinHintCallback(LegacyFn fn) {
        if (fn) {
            fn_ = [f = std::move(fn)](Args... args, const SpinShotHint&) -> Ret {
                return f(std::forward<Args>(args)...);
            };
        }
    }

    template <typename F>
    requires (!std::same_as<std::remove_cvref_t<F>, SpinHintCallback> &&
              !std::same_as<std::remove_cvref_t<F>, std::nullptr_t> &&
              !std::same_as<std::remove_cvref_t<F>, FullFn> &&
              !std::same_as<std::remove_cvref_t<F>, LegacyFn> &&
              std::is_invocable_r_v<Ret, F&, Args..., const SpinShotHint&>)
    SpinHintCallback(F&& f) {
        if constexpr (std::is_pointer_v<std::decay_t<F>>) {
            if (f == nullptr) return;
        }
        fn_ = std::forward<F>(f);
    }

    template <typename F>
    requires (!std::same_as<std::remove_cvref_t<F>, SpinHintCallback> &&
              !std::same_as<std::remove_cvref_t<F>, std::nullptr_t> &&
              !std::same_as<std::remove_cvref_t<F>, FullFn> &&
              !std::same_as<std::remove_cvref_t<F>, LegacyFn> &&
              !std::is_invocable_r_v<Ret, F&, Args..., const SpinShotHint&> &&
              std::is_invocable_r_v<Ret, F&, Args...>)
    SpinHintCallback(F&& f) {
        if constexpr (std::is_pointer_v<std::decay_t<F>>) {
            if (f == nullptr) return;
        }
        fn_ = [fn = std::forward<F>(f)](Args... args, const SpinShotHint&) mutable -> Ret {
            return fn(std::forward<Args>(args)...);
        };
    }

    explicit operator bool() const noexcept { return static_cast<bool>(fn_); }

    Ret operator()(Args... args, const SpinShotHint& hint = {}) const {
        return fn_(std::forward<Args>(args)..., hint);
    }

private:
    FullFn fn_;
};

// Callback invoked by V2ShotPipeline to predict same-camera rotation R_mid between
// two observations on the SAME camera using continuous double-precision view offsets.
using SameCameraSpinPredictFn = SpinHintCallback<
    SpinPredictionOutput,
    CameraRole,
    const BallDetection2D&,
    const BallDetection2D&,
    const Vec3d&,
    const Vec3d&>;

// Optional C4 Pass-2 wide spherical fallback callback accepting an optional peer-camera
// 3D-projected midpoint rotation seed (nullptr for initial unseeded wide search).
using SameCameraSpinWidePredictFn = SpinHintCallback<
    SpinPredictionOutput,
    CameraRole,
    const BallDetection2D&,
    const BallDetection2D&,
    const Vec3d&,
    const Vec3d&,
    const Mat3d*>;

// Optional Guard-C lightweight wide uniqueness check around a Stage-1 solo candidate.
using SameCameraSpinUniquenessFn = SpinHintCallback<
    SpinUniquenessOutput,
    CameraRole,
    const BallDetection2D&,
    const BallDetection2D&,
    const Vec3d&,
    const Vec3d&,
    const Mat3d&,
    float>;

// Optional Tier-2 batch surface-correlation scorer for a same-camera pair (det1, det2).
using SameCameraSpinBatchScoreFn = std::function<std::vector<float>(
    CameraRole role,
    const BallDetection2D& det1,
    const BallDetection2D& det2,
    const Vec3d& view_offset_1_deg,
    const Vec3d& view_offset_2_deg,
    const std::vector<Mat3d>& R_mid_candidates)>;

struct V2SpinExtraCallbacks {
    SameCameraSpinUniquenessFn spin_uniqueness_fn;
    SameCameraSpinBatchScoreFn spin_batch_score_fn;
    // Optional replay observer: matched pair index (NOT frame index), dt in
    // seconds, stereo distance in RPM (absent if not compared), disagreement.
    std::function<void(const char*, size_t, double, std::optional<double>, bool)> trace_pair;
};

enum class DetectorMode {
    kHybrid = 0,
    kClassical = 1,
    kYolo = 2,
};

enum class SpinBackend {
    kZeroMl = 0,
    kSpinCnn = 1,
};

struct V2ProcessedShot;

struct V2ShotPipelineConfig {
    // Calibrated across 42 real dual-Mira220 stereo bundles (dataset_yaw12_v1 + v2):
    // 736x544 YOLO26 quantization (2.17 px/model-px) + close-ball phase-angle limb shift
    // yields true pairs up to ~3.7 px Sampson / 2.7 px reproj while false cross-pulse
    // pairs sit >= 22.7 px (and static distractors sit >= 4.9 px).
    double max_sampson_px = 4.2;
    double max_reproj_px = 3.2;
    // Competing cardinality-K 1-to-1 stereo matchings within this cost margin are rejected as ambiguous.
    double stereo_ambiguity_margin_px = 0.75;
    // Physical golf ball apparent-radius consistency check against ghost/outlier stereo pairings (Finding 17).
    bool enable_physical_radius_gate = true;
    double min_physical_radius_ratio = 0.40;
    double max_physical_radius_ratio = 1.80;
    double nominal_flight_plane_y_m = 0.0;
    TriangulationMode triangulation_mode = TriangulationMode::kIdealPixel;
    PulseMatchConfig pulse_cfg{};
    SpinGateConfig spin_cfg{};
    // Full 3D stereo spin agreement floor/relative tolerance (Finding 04 / F6).
    double spin_stereo_min_diff_rpm = 450.0;
    double spin_stereo_rel_diff_frac = 0.25;
    // Pass-2 C4 wide fallback attempts up to N stereo pairs (sorted shortest dt first); solo stays capped at 1.
    size_t max_c4_stereo_pairs = 4;
    // Tier-2 work caps targeting < 750 ms on Pi 5; verify latency with warmed replay.
    double tier2_max_pair_dt_sec = 0.015;
    size_t tier2_max_observations = 12;
    size_t tier2_max_wide_seed_pairs = 2;
    // Flight direction unit vector in horizontal world plane (+X = target for RH, -X for LH)
    Vec3d flight_dir_horiz_world = {1.0, 0.0, 0.0};
    // Enable exposure-scaled background subtraction when a +1 BG frame is present in the burst
    bool enable_bg_subtraction = true;
    // Enable Hybrid st >= 2 hardened classical strobe_bg detector (automatic YOLO26 fallback on uncertainty)
    bool enable_classical_strobe_bg = true;
    // Explicit detector dispatch mode (default kHybrid; enable_classical_strobe_bg == false forces kYolo).
    DetectorMode detector_mode = DetectorMode::kHybrid;
    // Spin estimation backend (default kZeroMl: Zero-ML 4-ori anisotropic DFT dimple-relief solver;
    // kSpinCnn opts into lazy-loaded legacy SpinCNN callbacks for A/B comparison).
    SpinBackend spin_backend = SpinBackend::kZeroMl;
    // Master spin switch (false disables both Zero-ML and SpinCNN, e.g. --no-spin).
    bool enable_spin = true;
    // Optional A1d parallel CAM0 || CAM1 SpinPredictor evaluation (requires thread-safe / per-camera callbacks)
    bool enable_parallel_cam_spin = false;
    // Optional predicate evaluated right after Stage-2 + kinematics (before spin): when it returns
    // true, spin is skipped cleanly without re-running Stage 2 (used by st==2 hybrid fallback check).
    std::function<bool(const V2ProcessedShot&)> skip_spin_if;
    // Optional explicit 3D IR strobe world position (m) overriding rig.strobe_world_m and camera midpoint.
    std::optional<Vec3d> strobe_world_m;
    // Stereo-conflict veto threshold for Zero-ML independent cam0 vs cam1 check (RPM, default 650.0).
    double zero_ml_stereo_conflict_max_rpm = 650.0;
    // Putt Mode context (SW-1): only a compatible measured roll can use SpinGateConfig's putt prior.
    bool is_putt_mode = false;
    // Optional locked 3D resting-ball world position (m) for MAT_ROLLING v_impact extrapolation
    std::optional<Vec3d> resting_ball_world_m;
    // Stage 2 post-stereo depth-locked 2-DOF exact 3D sphere tangent-cone rim refinement
    bool enable_stereo_cone_refinement = true;
    double cone_refiner_bias_px = 0.50;
    bool cone_refiner_adaptive_bias = true;
    // Optional explicit world turf Z height (m, +Z up). When unset, uses resting_ball_world_m->z - R_ball
    // if available, otherwise fails open so any rig height works cleanly.
    std::optional<double> turf_world_z_m;
};

struct V2RefinedStereoPoint {
    int pulse_idx = -1;
    uint8_t frame_idx = 0;
    int cam0_det_idx = -1;
    int cam1_det_idx = -1;
    double cam0_cx = 0.0;
    double cam0_cy = 0.0;
    double cam0_r = 0.0;
    bool cam0_refined = false;
    bool cam0_refined_stereo = false;
    double cam0_rms_px = 0.0;
    double cam1_cx = 0.0;
    double cam1_cy = 0.0;
    double cam1_r = 0.0;
    bool cam1_refined = false;
    bool cam1_refined_stereo = false;
    double cam1_rms_px = 0.0;
    Vec3d point_world_m = {0.0, 0.0, 0.0};
    double sampson_px = 0.0;
    double reproj_cam0_px = 0.0;
    double reproj_cam1_px = 0.0;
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
    TrajectoryModel trajectory_model = TrajectoryModel::kAirborneBallistic;
    bool publish_eligible = false;
    V2MetricValidity validity{};

    // Finding 14 session & capture timestamps
    std::string session_id;
    int64_t captured_unix_ms = 0;
    std::string captured_utc;
    bool stale_for_sim = false;

    // Capture-time inputs needed to reproduce putt metrology in offline replay.
    bool is_putt_mode = false;
    std::optional<Vec3d> resting_ball_world_m;
    std::optional<double> speed_mps;
    std::optional<double> v_first_image_mps;    // Fitted speed at first observed pulse midpoint (f0, t=0)
    std::optional<double> v_impact_mps;         // Backward-extrapolated impact speed for MAT_ROLLING putts
    std::optional<double> vla_deg;
    std::optional<double> hla_deg;
    std::optional<int> back_spin_rpm;
    std::optional<int> side_spin_rpm;
    std::optional<int> rifle_spin_rpm;          // Finding 10 / F8
    std::optional<double> total_spin_rpm;       // True 3D L2 norm sqrt(back^2 + side^2 + rifle^2)
    std::optional<double> effective_2d_spin_rpm;// sqrt(back^2 + side^2)
    std::optional<double> putt_roll_spin_ratio; // SW-4 diagnostic: (-back_spin_rpm) / pure_roll_rpm on MAT_ROLLING
    std::optional<Vec3d> omega_world_rad_s;     // Finding 10 / F8 full 3D angular velocity vector
    std::string spin_projection_basis;          // "MEASURED_HORIZONTAL_VELOCITY" vs "TARGET_HEADING_FALLBACK"
    std::string spin_source;                    // Provenance (e.g. PASS1_STEREO_AGREED, PASS1_SINGLE_VIEW, WITHHELD_*)
    std::optional<double> spin_stereo_diff_3d_rpm;
    bool spin_used_peer_seed = false;
    std::vector<std::string> spin_rejection_reasons;

    // Finding 21 (F12) explicit launch velocity reference
    std::string velocity_reference = "FIRST_OBSERVED_PULSE_MIDPOINT";
    std::optional<uint8_t> first_observed_pulse_slot;
    std::optional<double> first_observed_midpoint_us;
    double observed_span_us = 0.0;
    std::optional<Vec3d> p0_world_m;

    size_t matched_stereo_points = 0;
    PulseMatchStatus pulse_status = PulseMatchStatus::kInsufficientData;
    bool absolute_slot_resolved = false;
    std::vector<std::string> images;
    double refine_stage2_ms = 0.0;
    double spin_solve_ms = 0.0;
    std::vector<V2RefinedStereoPoint> refined_points;
    std::string reason;
};

// Called before accepting a joint lock when both cameras supplied observations.
// Record the independent comparison (if available) and return false on veto.
bool CheckZeroMlStereoAgreement(V2ProcessedShot& shot, double diff_rpm, double limit_rpm);

// Compute exposure-scaled background subtraction factor for frame_index with configurable upper clamp:
// - Frame 0: clamp(hold0_us / hold_rest_us, 0, max_scale) when both > 0, else 0.0.
// - Frames > 0: 1.0.
double ComputeBgSubtractionScaleRaw(
    uint8_t frame_index,
    uint32_t hold0_us,
    uint32_t hold_rest_us,
    double max_scale = 25.0);

// Compute exposure-scaled background subtraction factor for frame_index:
// - Frame 0: clamp(hold0_us / hold_rest_us, 0, 1) when both > 0, else 0.0 (never over-subtract short F0).
// - Frames > 0: 1.0.
double ComputeBgSubtractionScale(uint8_t frame_index, uint32_t hold0_us, uint32_t hold_rest_us);

// Return ascending strobe frame indices eligible for detection/refinement (NEVER includes bg_frame_index).
// When scheduled_pulses are present, selects strobe frames with >= 1 pulse (excluding bg_frame_index);
// otherwise selects all frames 0..FrameCount()-1 except bg_frame_index.
std::vector<uint8_t> GetStrobeFrameIndices(const JoinedShotBundle& bundle);

// Produce a non-mutating exposure-scaled background-subtracted copy of strobe_frame using bg_frame.
// Subtracts both grey8 `data` and (when both carry valid tight Y12P `raw12_tight`) black-subtracted 12-bit ADU.
RawFrame SubtractBackgroundFrame(
    const RawFrame& strobe_frame,
    const RawFrame& bg_frame,
    double scale_f);

// Return a non-mutating working copy of raw_bundle with exposure-scaled background subtraction
// applied to strobe frames when enable_bg_subtraction && raw_bundle.HasBgFrame().
JoinedShotBundle BuildBgSubtractedBundle(
    const JoinedShotBundle& raw_bundle,
    bool enable_bg_subtraction);

// Sanitize a shot event_key for safe flat JPEG filenames in /var/lib/pitrac/images.
std::string SanitizeShotEventKeyForFilename(const std::string& event_key);

// Build a combined stroboscopic composite frame for `role` using pixel-wise maximum
// across all valid strobe frames (strictly excluding `bundle.BgFrameIndex()`).
// Returns std::nullopt when fewer than 2 valid same-dimension strobe frames exist.
std::optional<RawFrame> BuildStroboscopicCompositeFrame(
    const JoinedShotBundle& bundle,
    CameraRole role);

struct ShotHistoryImageEntry {
    std::string filename;
    CameraRole role = CameraRole::kCam0;
    std::string image_type;
    std::optional<uint8_t> frame_index;
    bool is_composite = false;
    bool is_bg = false;
};

// Return sorted unique detected ball frame indices across det0 and det1,
// excluding out-of-range indices and bundle.BgFrameIndex().
std::vector<uint8_t> CollectDetectedBallFrameIndices(
    const JoinedShotBundle& bundle,
    const std::vector<BallDetection2D>& cam0_detections,
    const std::vector<BallDetection2D>& cam1_detections);

// Return deterministic ordered Shot History image entries:
// - When detected_frame_indices is non-empty (after filtering valid non-bg indices):
//   emits ONLY the ball-bearing strobe frames f{k} first (ascending k, cam0+cam1),
//   followed by optional bg frame, followed by optional composite last (if >=2 ball frames).
// - When detected_frame_indices is empty (0 detections / debug capture):
//   falls back to all valid non-bg strobe frames f0..f{N-1}, then optional bg, then optional composite last.
std::vector<ShotHistoryImageEntry> PlanShotHistoryImages(
    const JoinedShotBundle& bundle,
    const std::vector<uint8_t>& detected_frame_indices);
std::vector<ShotHistoryImageEntry> PlanShotHistoryImages(const JoinedShotBundle& bundle);

// Run the full Board v4 multi-pulse metrology pipeline on a cleanly joined shot bundle.
V2ProcessedShot ProcessJoinedShotBundle(
    const JoinedShotBundle& bundle,
    const StereoRigCalibration& rig,
    const std::vector<BallDetection2D>& cam0_detections,
    const std::vector<BallDetection2D>& cam1_detections,
    const V2ShotPipelineConfig& cfg = {},
    const SameCameraSpinPredictFn& spin_predict_fn = nullptr,
    const std::vector<std::string>& image_filenames = {},
    const SameCameraSpinWidePredictFn& spin_wide_fallback_fn = nullptr,
    const V2SpinExtraCallbacks& spin_extra_cbs = {});

// Serialize a V2ProcessedShot to the exact JSON body expected by POST /api/internal/shot-result.
// Never synthesizes fake zeros for invalid/unavailable metrics (emits JSON null + validity=false).
std::string SerializeShotResultJson(const V2ProcessedShot& shot);

}  // namespace golf_sim::v4
