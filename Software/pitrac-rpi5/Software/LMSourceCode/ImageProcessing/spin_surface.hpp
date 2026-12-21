/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2026, Verdant Consultants, LLC.
 */

// Input preparation for the spin model and the local search that sharpens its answer.
//
// This mirrors spin_model/surface_input.py and spin_model/local_search.py in the
// Machine-Learning repo. The model is trained on what the Python produces, so the
// two have to stay in step.

#pragma once

#include <opencv2/core.hpp>
#include <vector>

namespace golf_sim {
namespace spin_surface {

// What the model sees of one ball. Both planes are CV_32FC1 and square.
struct SurfaceInput {
    cv::Mat value;  // surface detail in [-1, 1], 0 where invalid
    cv::Mat valid;  // 1 on usable ball pixels, 0 off the ball and on glare
};

// raw_gray_crop is the un-equalized square crop around the ball (CV_8UC1 or linear
// CV_32FC1) with the ball centered, and radius is the ball radius in that crop's pixels.
SurfaceInput MakeSurfaceInput(const cv::Mat& raw_gray_crop, float radius, int size);

// Normalized-convolution DoG surface input (kGlareLevel = 1.35, 5x5 ellipse glare dilation,
// post-mask Anscombe sqrt tone-map) for classical spherical ZNCC stages (RefineRotation,
// SearchRotationWide, EvaluateCandidateWideUniqueness, EvaluateRotationScores). Keeps
// MakeSurfaceInput bit-exact for pretrained Stage-1 NCNN in0/in1 tensors.
SurfaceInput MakeSurfaceInputNormalized(const cv::Mat& raw_gray_crop, float radius, int size);

// Rotations follow the model's convention: p_b = R * p_a, with the image row as X
// and the column as Y. The Euler angles are the ones the rotation search uses.
cv::Matx33d EulerToMatrix(double x_deg, double y_deg, double z_deg);
cv::Vec3d MatrixToEuler(const cv::Matx33d& R);

// Looks at rotations within a few degrees of start and returns the one under which
// ball a's surface lines up best with ball b's. match_score gets that correlation.
cv::Matx33d RefineRotation(const SurfaceInput& a, const SurfaceInput& b,
                           const cv::Matx33d& start, float* match_score = nullptr);

struct PeakCandidate {
    cv::Matx33d R = cv::Matx33d::eye();
    float score = -1.0f;
    bool is_extra_seed = false;
};

struct WideSearchResult {
    cv::Matx33d R = cv::Matx33d::eye();
    float best_score = -1.0f;
    float second_best_score = -1.0f;  // Strongest distinct competing peak (>= 15 deg away)
    float peak_margin = 0.0f;         // best_score - second_best_score
    bool unique_lock = false;         // true iff distinct_competitors > 0 && best_score >= min_score && peak_margin >= min_margin
    int distinct_competitors_evaluated = 0;
    bool used_extra_seed = false;
    bool winner_from_extra_seed = false;
    std::vector<PeakCandidate> top_peaks;
};

// Sensor-agnostic coarse-to-fine SO(3) spherical correlation fallback used when Stage-1
// CNN fails to lock. Default Z in [-24, +108] deg (6 deg step) x XY in [-24, +24] deg
// (8 deg step) => 23 x 7 x 7 = 1,127 coarse poses. Enforces a strict score + distinct-peak
// uniqueness margin so noisy/blurred crops stay fail-closed.
WideSearchResult SearchRotationWide(const SurfaceInput& a, const SurfaceInput& b,
                                    double z_min_deg = -24.0,
                                    double z_max_deg = 108.0,
                                    double xy_max_deg = 24.0,
                                    float min_score = 0.48f,
                                    float min_margin = 0.08f,
                                    const cv::Matx33d* extra_seed = nullptr);

// Guard-C lightweight wide uniqueness check around a Stage-1 candidate rotation.
// Scans the asymmetric coarse grid, refines top distinct competitors (>= 15 deg away),
// evaluates top full-res coarse cells, and computes peak_margin relative to candidate_R
// (<= 0 when a distinct competitor beats candidate_R).
WideSearchResult EvaluateCandidateWideUniqueness(const SurfaceInput& a, const SurfaceInput& b,
                                                 const cv::Matx33d& candidate_R,
                                                 float candidate_score,
                                                 double z_min_deg = -24.0,
                                                 double z_max_deg = 108.0,
                                                 double xy_max_deg = 24.0,
                                                 float min_score = 0.52f,
                                                 float min_margin = 0.10f);

// Batch zero-mean spherical correlation scorer for Tier-2 joint world-omega evaluation.
// Builds ValidSurfacePointsSoA(b) once and evaluates all candidate rotations deterministically.
std::vector<float> EvaluateRotationScores(const SurfaceInput& a, const SurfaceInput& b,
                                          const std::vector<cv::Matx33d>& rotations);

} // namespace spin_surface
} // namespace golf_sim
