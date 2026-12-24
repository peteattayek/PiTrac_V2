/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_classical_ball_detector.hpp -- Hardened st >= 2 classical strobe_bg
 * detector for Board v4 Hybrid mode (with exposure-ratio unsaturated BG
 * subtraction, T3.1/T3.3 morphological band-pass fallback on saturated BG,
 * overlap-safe st == 2 directional-open strobe_bg, and automatic YOLO26
 * fallback).
 */

#pragma once

#include "camera_backend.hpp"
#include "stereo_reconstructor.hpp"
#include "v2_shot_pipeline.hpp"
#include "v4_ball_refiner.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

namespace golf_sim::v4 {

struct ClassicalDetectorConfig {
    float fg_thresh_raw12 = 22.0f;         // Foreground threshold on 2x-binned clean RAW12
    float high_thresh_raw12 = 72.0f;       // High-pass threshold isolating bright ball core from mat glare
    float ball_min_med_raw12 = 48.0f;      // Min interior median RAW12 inside 0.70*r
    float min_disk_fill = 0.68f;           // Min fraction of mask pixels inside 0.85*r
    float min_border_disk_fill = 0.50f;    // Relaxed disk fill for border-clipped balls (q22 f4)
    float max_fit_rms_2x = 2.6f;           // Max radial contour residual (2x-binned px)
    float min_inlier_frac = 0.55f;         // Min contour inlier fraction
    float max_isolated_aspect = 1.65f;     // Max bbox aspect ratio for isolated single-peak blob
    float max_border_aspect = 2.40f;       // Relaxed bbox aspect ratio when blob touches frame border
    double min_border_area_ratio = 0.30;   // Relaxed area / (pi*r^2) floor when blob touches border
    bool enable_white_tophat = false;      // Optional 4x-downsampled white top-hat on clean_2x
    float bg_sat_thresh_raw12 = 3900.0f;   // Raw 12-bit saturation floor for outdoor BG mask
    int t3_small_diam_2x = 11;             // T3.1 small-opening diameter on 2x-binned frame (~22 px full-res)
    int t3_large_diam_4x = 51;             // T3.1/T3.3 large-opening diameter on 4x-downsampled frame (~204 px full-res)
    int dir_open_len_4x = 51;              // Overlap-safe st==2 separable H/V opening length at 4x (~204 px full-res, > max ball diam)
    bool dir_open_use_diagonals = false;   // Optional 45/135 deg linear openings (off: separable H/V is 3x faster)
    float st2_overlap_bump_raw12 = 12.0f;  // Localized st==2 overlap bump threshold on M - O_HV(M) (DN/flash)
    float st2_adaptive_p95_mult = 1.15f;   // Adaptive fg floor multiplier when residual p95 > 24 DN (outdoor / heavy clutter)
    bool st2_refine_all_seeds = true;      // Run bounded outer-limb gradient refinement on st==2 low_seeds
    bool enable_parallel_frames = true;    // Parallelize (cam, frame) proposal + refinement across cores
    double z_min_m = 0.18;                 // Calibrated physical depth envelope (m)
    double z_max_m = 0.85;
    double max_sampson_px = 4.2;           // Stereo epipolar gate
    double max_reproj_px = 3.2;
    double min_radius_ratio = 0.74;        // Physical ball radius-vs-depth r_obs / (f*R_ball/Z)
    double max_radius_ratio = 1.30;
    bool enable_stereo_filter = true;      // Layer-4 stereo epipolar + r vs Z filter
};

struct ClassicalDetectTimings {
    double bg_unpack_ms = 0.0;   // 2x RAW12 unpack + overlap-safe strobe_bg + subtraction
    double propose_ms = 0.0;     // Active wall time for proposals (may overlap refinement)
    double refine_ms = 0.0;      // Active wall time for Stage 1 across all workers
    double stereo_filt_ms = 0.0; // Calibrated epipolar + physical r ~= f*R/Z filter
    int raw_prop_cam0 = 0;       // Pre-stereo proposals (diagnostic)
    int raw_prop_cam1 = 0;

    // Union of task intervals relative to a common start. Count concurrent
    // workers once, without charging gaps between waves to the refiner.
    using IntervalMs = std::pair<double, double>;
    static double ActiveWallMs(std::vector<IntervalMs>& intervals) {
        std::sort(intervals.begin(), intervals.end());
        double total = 0.0, covered_until = 0.0;
        for (const auto& [start, end] : intervals) {
            if (end <= covered_until) continue;
            total += end - std::max(start, covered_until);
            covered_until = end;
        }
        return total;
    }
};

struct ClassicalDetRecord {
    uint8_t fi = 0;
    double raw_cx = 0.0;
    double raw_cy = 0.0;
    double raw_r = 0.0;
    double conf = 0.0;
    double cx = 0.0;
    double cy = 0.0;
    double r = 0.0;
    double rms = 0.0;
    double inl = 0.0;
    double blur = 0.0;
    bool refined = false;
};

// Eligibility gate for Hybrid classical strobe_bg dispatch:
//   - Requires a +1 BG frame,
//   - Requires >= 2 strobe frames (st == 1 single-frame stays on YOLO26),
//   - Requires valid tight RAW12 with uniform even dimensions on all required frames in both cameras.
inline bool CanRunClassicalStrobeBg(const JoinedShotBundle& raw_bundle) {
    if (!raw_bundle.HasBgFrame() || !raw_bundle.report->HasConsistentFrameLayout() ||
        raw_bundle.report->strobe_frames < 2u) return false;
    const std::vector<uint8_t> strobe_frames = GetStrobeFrameIndices(raw_bundle);
    if (strobe_frames.size() < 2u || strobe_frames.size() != raw_bundle.report->strobe_frames) return false;

    const uint8_t bg_idx = *raw_bundle.BgFrameIndex();
    for (CameraRole role : {CameraRole::kCam0, CameraRole::kCam1}) {
        const RawFrame* bg = raw_bundle.GetCamFrame(role, bg_idx);
        if (!bg || !HasValidRaw12(*bg) || bg->width < 4u || bg->height < 4u ||
            (bg->width % 2u) != 0u || (bg->height % 2u) != 0u) {
            return false;
        }
        for (uint8_t fi : strobe_frames) {
            const RawFrame* f = raw_bundle.GetCamFrame(role, fi);
            if (!f || !HasValidRaw12(*f) || f->width != bg->width || f->height != bg->height) {
                return false;
            }
        }
    }
    return true;
}

// Count distinct frame indices that contain >= 1 detection in BOTH cam0 and cam1.
inline size_t CountStereoConsistentBallFrames(
    const std::vector<BallDetection2D>& det0,
    const std::vector<BallDetection2D>& det1) {
    std::set<uint8_t> frames0;
    for (const auto& d : det0) {
        frames0.insert(d.frame_index);
    }
    std::set<uint8_t> shared;
    for (const auto& d : det1) {
        if (frames0.count(d.frame_index) != 0u) {
            shared.insert(d.frame_index);
        }
    }
    return shared.size();
}

// Post-pipeline Hybrid safety-net predicate (shared by live session & offline replay):
// attempt YOLO26 fallback when classical strobe_bg:
//   - failed admissibility, OR
//   - degraded a >= 2-strobe-frame burst to a non-publishable < 3-point result
//     (e.g. STEREO_2BALL_HLA_ONLY) or a withheld rolling putt (MAT_ROLLING_VLA_WITHHELD), OR
//   - on st == 2 multi-ball bursts: missed one or more scheduled pulses
//     (matched_stereo_points < n_scheduled_pulses, e.g. overlapping/border-clipped balls)
//     or reported a steep downward mat-grazing VLA (< -4.0 deg, D001 bounce safety check),
// while never triggering on DRY_PASS, TEST_TRIGGER, or NO_MOVEMENT.
inline bool ShouldAttemptPostPipelineYoloFallback(
    const V2ProcessedShot& classical_shot,
    size_t n_strobe_frames,
    size_t n_scheduled_pulses = 0u) {
    if (!classical_shot.admissible) {
        // On st == 2 fast-swing bursts, when classical already matched >= 4 stereo
        // balls and cleanly rejected a physical mat bounce, skip redundant YOLO fallback.
        if (n_strobe_frames == 2u &&
            classical_shot.trajectory_model == TrajectoryModel::kBounceOrImpulse &&
            classical_shot.matched_stereo_points >= 4u) {
            return false;
        }
        return true;
    }
    if (!classical_shot.publish_eligible &&
        ((n_strobe_frames >= 2u && classical_shot.matched_stereo_points < 3u) ||
         (n_strobe_frames >= 3u && classical_shot.reason == "MAT_ROLLING_VLA_WITHHELD"))) {
        return true;
    }
    if (n_strobe_frames == 2u) {
        if (n_scheduled_pulses >= 3u &&
            classical_shot.matched_stereo_points < n_scheduled_pulses) {
            return true;
        }
        // D001 steep-downward mat-grazing bounce double-check (VLA < -4.0 deg).
        if (classical_shot.vla_deg.has_value() && *classical_shot.vla_deg < -4.0) {
            return true;
        }
    }
    return false;
}

// Promote a post-pipeline YOLO26 fallback result when it strictly improves
// the classical strobe_bg outcome, OR when a steep-downward (VLA < -4.0 deg)
// st == 2 classical acceptance is NOT corroborated by a publishable YOLO26
// trajectory (D001 fail-closed mat-bounce safety: promotes YOLO bounce veto
// AND withholds/rejects on empty or non-publishable < 3-point YOLO), OR when
// YOLO resolves an incomplete st == 2 fallback with equal/better stereo count.
inline bool ShouldPromoteYoloFallbackShot(
    const V2ProcessedShot& classical_shot,
    const V2ProcessedShot& yolo_shot,
    size_t n_strobe_frames = 0u,
    size_t n_scheduled_pulses = 0u) {
    const bool st2_downward =
        (n_strobe_frames == 2u &&
         classical_shot.vla_deg.has_value() && *classical_shot.vla_deg < -4.0);
    if (st2_downward && (!yolo_shot.admissible || !yolo_shot.publish_eligible)) {
        return true;
    }
    const bool st2_incomplete =
        (n_strobe_frames == 2u && n_scheduled_pulses >= 3u &&
         classical_shot.matched_stereo_points < n_scheduled_pulses);
    return yolo_shot.admissible &&
           (!classical_shot.admissible ||
            (yolo_shot.publish_eligible && !classical_shot.publish_eligible) ||
            yolo_shot.matched_stereo_points > classical_shot.matched_stereo_points ||
            ((st2_incomplete || st2_downward) &&
             yolo_shot.matched_stereo_points >= classical_shot.matched_stereo_points));
}

// Run hardened st >= 2 classical strobe_bg detection + untouched RefineBallCircleSubpixel (0.70/0.52)
// + Layer-4 stereo epipolar & physical radius-vs-depth filtering.
// Caller must NOT re-refine returned detections.
void DetectBallsClassicalStrobeBg(
    const JoinedShotBundle& raw_bundle,
    const JoinedShotBundle& ref_bundle,
    const StereoRigCalibration& rig,
    const ClassicalDetectorConfig& cfg,
    std::vector<BallDetection2D>& det0_out,
    std::vector<BallDetection2D>& det1_out,
    std::vector<ClassicalDetRecord>& rec0_out,
    std::vector<ClassicalDetRecord>& rec1_out,
    ClassicalDetectTimings& timings_out);

}  // namespace golf_sim::v4
