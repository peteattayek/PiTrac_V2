/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2026, Verdant Consultants, LLC.
 */

#pragma once

#ifdef HAS_NCNN
#include <ncnn/net.h>
#endif

#include <opencv2/opencv.hpp>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace golf_sim {

class SpinPredictor {
public:
    struct Config {
        std::string param_path;
        std::string bin_path;
        int input_size = 128;
        int num_threads = 3;
        bool use_fp16_packing = true;
        float z_fallback_threshold = 60.0f;  // Legacy symmetric threshold for Predict()
        float z_min_deg = -24.0f;            // Asymmetric lower Z bound (SW-2)
        float z_max_deg = 108.0f;            // Asymmetric upper Z bound (SW-2)
    };

    struct Result {
        double x_deg = 0;
        double y_deg = 0;
        double z_deg = 0;
        bool z_used_fallback = false;
        float inference_ms = 0;
        float match_score = 0;  // how well the two balls line up under the result, -1 to 1
        int distinct_competitors_evaluated = 0;
        bool used_extra_seed = false;
        bool winner_from_extra_seed = false;
        std::vector<std::pair<cv::Matx33d, float>> extra_peaks_mid;
    };

    explicit SpinPredictor(const Config& config);
    ~SpinPredictor();

    bool Initialize();
    bool IsInitialized() const { return initialized_; }

    // The crops are the un-equalized square images of each ball, sized alike, with the
    // ball centered and radius_N its radius in pixels. view_rotation_N is the (x,y,z)
    // rotation the caller applies to ball N's image to correct for camera perspective;
    // the result is the rotation between the two balls after that correction.
    Result Predict(const cv::Mat& raw_ball_1, float radius_1,
                   const cv::Mat& raw_ball_2, float radius_2,
                   const cv::Vec3i& view_rotation_1 = cv::Vec3i(0, 0, 0),
                   const cv::Vec3i& view_rotation_2 = cv::Vec3i(0, 0, 0));

    // Board v4 continuous-angle path (Rev 3.1 §7 D5): preserves fractional view_rotation
    // angles in double precision (no pre-prediction integer rounding) and optionally outputs
    // the exact 3x3 rotation matrix in the spin_surface midpoint frame before Rodrigues log(R)/dt.
    // Optional z_min_deg/z_max_deg default to config_.z_min_deg (-24) and config_.z_max_deg (+108).
    Result PredictContinuous(const cv::Mat& raw_ball_1, float radius_1,
                             const cv::Mat& raw_ball_2, float radius_2,
                             const cv::Vec3d& view_rotation_1_deg = cv::Vec3d(0.0, 0.0, 0.0),
                             const cv::Vec3d& view_rotation_2_deg = cv::Vec3d(0.0, 0.0, 0.0),
                             cv::Matx33d* out_R_mid = nullptr,
                             double z_min_deg = std::numeric_limits<double>::quiet_NaN(),
                             double z_max_deg = std::numeric_limits<double>::quiet_NaN());

    // C4 Pass-2 coarse-to-fine spherical correlation fallback (invoked by V2ShotPipeline
    // ONLY when Stage-1 NCNN finds no valid stereo lock). Optional seed_R_mid transfers
    // the peer stereo camera's 3D world rotation into this camera's midpoint frame as one
    // extra refinement seed. Default Z range is [-24, +108] deg (mirror to [-108, +24] for LH).
    Result PredictContinuousWideFallback(const cv::Mat& raw_ball_1, float radius_1,
                                         const cv::Mat& raw_ball_2, float radius_2,
                                         const cv::Vec3d& view_rotation_1_deg = cv::Vec3d(0.0, 0.0, 0.0),
                                         const cv::Vec3d& view_rotation_2_deg = cv::Vec3d(0.0, 0.0, 0.0),
                                         cv::Matx33d* out_R_mid = nullptr,
                                         float* out_peak_margin = nullptr,
                                         const cv::Matx33d* seed_R_mid = nullptr,
                                         double z_min_deg = std::numeric_limits<double>::quiet_NaN(),
                                         double z_max_deg = std::numeric_limits<double>::quiet_NaN());

    // Guard-C lightweight wide uniqueness verification for an uncorroborated Pass-1 solo
    // candidate R_mid (runs even when C4 fallback is disabled).
    bool EvaluateContinuousWideUniqueness(const cv::Mat& raw_ball_1, float radius_1,
                                          const cv::Mat& raw_ball_2, float radius_2,
                                          const cv::Vec3d& view_rotation_1_deg,
                                          const cv::Vec3d& view_rotation_2_deg,
                                          const cv::Matx33d& candidate_R_mid,
                                          float candidate_score,
                                          float* out_peak_margin,
                                          int* out_distinct_competitors = nullptr,
                                          double z_min_deg = std::numeric_limits<double>::quiet_NaN(),
                                          double z_max_deg = std::numeric_limits<double>::quiet_NaN());

    // Tier-2 batch surface correlation scorer for midpoint-frame rotation candidates.
    std::vector<float> ScoreRotationsAtMidpointBatch(
        const cv::Mat& raw_ball_1, float radius_1,
        const cv::Mat& raw_ball_2, float radius_2,
        const cv::Vec3d& view_rotation_1_deg,
        const cv::Vec3d& view_rotation_2_deg,
        const std::vector<cv::Matx33d>& R_mid_candidates);

private:
    Config config_;
    bool initialized_ = false;

#ifdef HAS_NCNN
    ncnn::Net net_;
#endif

    static cv::Matx33d GramSchmidt(const float* r6d);
};

} // namespace golf_sim
