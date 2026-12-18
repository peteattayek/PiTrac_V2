/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2026, Verdant Consultants, LLC.
 */

#include "spin_predictor.hpp"
#include "spin_surface.hpp"
#include "logging_tools.h"
#include "v4_bounds_checks.hpp"
#include "v2_spin_estimator.hpp"

#include <cmath>
#include <chrono>
#include <cstring>
#include <filesystem>

namespace golf_sim {

namespace {

bool IsValidSpinCrop(const cv::Mat& crop) {
    if (crop.empty() || crop.rows <= 0 || crop.cols <= 0) {
        return false;
    }
    const int t = crop.type();
    if (t == CV_8UC1) {
        return true;
    }
    if (t != CV_32FC1) {
        return false;
    }
    for (int r = 0; r < crop.rows; ++r) {
        const float* row = crop.ptr<float>(r);
        for (int c = 0; c < crop.cols; ++c) {
            if (!std::isfinite(row[c]) || row[c] < 0.0f) {
                return false;
            }
        }
    }
    return true;
}

bool IsValidSpinCropPair(const cv::Mat& crop1, const cv::Mat& crop2) {
    return IsValidSpinCrop(crop1) && IsValidSpinCrop(crop2) && crop1.type() == crop2.type();
}

}  // namespace

SpinPredictor::SpinPredictor(const Config& config)
    : config_(config) {
}

SpinPredictor::~SpinPredictor() {
#ifdef HAS_NCNN
    net_.clear();
#endif
}

bool SpinPredictor::Initialize() {
#ifndef HAS_NCNN
    GS_LOG_MSG(error, "SpinPredictor: NCNN not available (compiled without HAS_NCNN)");
    return false;
#else
    if (!std::filesystem::exists(config_.param_path)) {
        GS_LOG_MSG(error, "SpinPredictor: param file not found: " + config_.param_path);
        return false;
    }
    if (!std::filesystem::exists(config_.bin_path)) {
        GS_LOG_MSG(error, "SpinPredictor: bin file not found: " + config_.bin_path);
        return false;
    }

    net_.opt.num_threads = config_.num_threads;
    net_.opt.use_fp16_packed = config_.use_fp16_packing;
    net_.opt.use_fp16_storage = config_.use_fp16_packing;
    net_.opt.use_fp16_arithmetic = true;
    net_.opt.use_packing_layout = true;

    if (net_.load_param(config_.param_path.c_str()) != 0) {
        GS_LOG_MSG(error, "SpinPredictor: failed to load param: " + config_.param_path);
        return false;
    }
    if (net_.load_model(config_.bin_path.c_str()) != 0) {
        GS_LOG_MSG(error, "SpinPredictor: failed to load model: " + config_.bin_path);
        return false;
    }

    initialized_ = true;
    GS_LOG_MSG(info, "SpinPredictor initialized (" + std::to_string(config_.num_threads) +
               " threads, input=" + std::to_string(config_.input_size) + "px)");

    cv::Mat dummy = cv::Mat::zeros(config_.input_size, config_.input_size, CV_8UC1);
    const float dummy_radius = config_.input_size / 2.1f;
    for (int i = 0; i < 3; i++) {
        Predict(dummy, dummy_radius, dummy, dummy_radius);
    }
    GS_LOG_MSG(info, "SpinPredictor warmup complete (3 iterations)");

    return true;
#endif
}

SpinPredictor::Result SpinPredictor::Predict(
    const cv::Mat& raw_ball_1, float radius_1,
    const cv::Mat& raw_ball_2, float radius_2,
    const cv::Vec3i& view_rotation_1,
    const cv::Vec3i& view_rotation_2) {
    const double sym_z = std::abs(static_cast<double>(config_.z_fallback_threshold));
    return PredictContinuous(
        raw_ball_1, radius_1, raw_ball_2, radius_2,
        cv::Vec3d(view_rotation_1[0], view_rotation_1[1], view_rotation_1[2]),
        cv::Vec3d(view_rotation_2[0], view_rotation_2[1], view_rotation_2[2]),
        nullptr, -sym_z, sym_z);
}

SpinPredictor::Result SpinPredictor::PredictContinuous(
    const cv::Mat& raw_ball_1, float radius_1,
    const cv::Mat& raw_ball_2, float radius_2,
    const cv::Vec3d& view_rotation_1_deg,
    const cv::Vec3d& view_rotation_2_deg,
    cv::Matx33d* out_R_mid,
    double z_min_deg,
    double z_max_deg) {

    Result result;

#ifndef HAS_NCNN
    (void)raw_ball_1; (void)radius_1; (void)raw_ball_2; (void)radius_2;
    (void)view_rotation_1_deg; (void)view_rotation_2_deg;
    (void)z_min_deg; (void)z_max_deg;
    if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
    GS_LOG_MSG(error, "SpinPredictor::PredictContinuous called without NCNN support");
    return result;
#else
    if (!initialized_) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        GS_LOG_MSG(error, "SpinPredictor::PredictContinuous called before Initialize()");
        return result;
    }

    const int s = config_.input_size;
    if (s <= 0 || !IsValidSpinCropPair(raw_ball_1, raw_ball_2) ||
        !std::isfinite(radius_1) || !std::isfinite(radius_2) ||
        radius_1 <= 0.0f || radius_2 <= 0.0f) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        GS_LOG_MSG(error, "SpinPredictor::PredictContinuous: invalid input crops or radii");
        return result;
    }

    auto t_start = std::chrono::high_resolution_clock::now();

    const spin_surface::SurfaceInput input1 = spin_surface::MakeSurfaceInput(raw_ball_1, radius_1, s);
    const spin_surface::SurfaceInput input2 = spin_surface::MakeSurfaceInput(raw_ball_2, radius_2, s);
    if (input1.value.rows != s || input1.value.cols != s || input1.value.type() != CV_32FC1 || !input1.value.isContinuous() ||
        input1.valid.rows != s || input1.valid.cols != s || input1.valid.type() != CV_32FC1 || !input1.valid.isContinuous() ||
        input2.value.rows != s || input2.value.cols != s || input2.value.type() != CV_32FC1 || !input2.value.isContinuous() ||
        input2.valid.rows != s || input2.valid.cols != s || input2.valid.type() != CV_32FC1 || !input2.valid.isContinuous()) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        GS_LOG_MSG(error, "SpinPredictor::PredictContinuous: surface input tensor shape/continuity mismatch");
        return result;
    }

    ncnn::Mat in0(s, s, 2);
    ncnn::Mat in1(s, s, 2);
    if (in0.empty() || in1.empty() || in0.c < 2 || in1.c < 2 || in0.elemsize != sizeof(float) || in1.elemsize != sizeof(float)) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        GS_LOG_MSG(error, "SpinPredictor::PredictContinuous: failed allocating NCNN input tensors");
        return result;
    }

    const size_t plane_bytes = static_cast<size_t>(s) * static_cast<size_t>(s) * sizeof(float);
    std::memcpy((float*)in0.channel(0), input1.value.data, plane_bytes);
    std::memcpy((float*)in0.channel(1), input1.valid.data, plane_bytes);
    std::memcpy((float*)in1.channel(0), input2.value.data, plane_bytes);
    std::memcpy((float*)in1.channel(1), input2.valid.data, plane_bytes);

    ncnn::Extractor ex = net_.create_extractor();
    if (ex.input("in0", in0) != 0 || ex.input("in1", in1) != 0) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        GS_LOG_MSG(error, "SpinPredictor: failed to set input blobs");
        return result;
    }

    ncnn::Mat out;
    if (ex.extract("out0", out) != 0 ||
        !golf_sim::bounds::ValidateSpin6DOutputTensor(out.data, out.elemsize, out.total(),
            out.dims, out.w, out.h, out.c, out.elempack)) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        GS_LOG_MSG(error, "SpinPredictor: failed to extract valid 6-float output tensor (total=" +
                   std::to_string(out.total()) + ")");
        return result;
    }

    // The model gets the rotation roughly right; refine on normalized-convolution DoG so
    // Pass-1 match_score and Guard-C EvaluateContinuousWideUniqueness share the exact same surface.
    const spin_surface::SurfaceInput norm1 = spin_surface::MakeSurfaceInputNormalized(raw_ball_1, radius_1, s);
    const spin_surface::SurfaceInput norm2 = spin_surface::MakeSurfaceInputNormalized(raw_ball_2, radius_2, s);
    if (norm1.value.rows != s || norm1.value.cols != s || norm1.value.type() != CV_32FC1 || !norm1.value.isContinuous() ||
        norm1.valid.rows != s || norm1.valid.cols != s || norm1.valid.type() != CV_32FC1 || !norm1.valid.isContinuous() ||
        norm2.value.rows != s || norm2.value.cols != s || norm2.value.type() != CV_32FC1 || !norm2.value.isContinuous() ||
        norm2.valid.rows != s || norm2.valid.cols != s || norm2.valid.type() != CV_32FC1 || !norm2.valid.isContinuous()) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        GS_LOG_MSG(error, "SpinPredictor::PredictContinuous: normalized surface input tensor shape/continuity mismatch");
        return result;
    }

    const cv::Matx33d predicted = GramSchmidt((const float*)out.data);
    const cv::Matx33d refined = spin_surface::RefineRotation(norm1, norm2, predicted, &result.match_score);

    // Continuous double-precision perspective compensation (no integer truncation!)
    v4::Mat3d local{};
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) local[r][c] = refined(r, c);
    const auto mid = v4::ComposeSpinAtMidpoint(local,
        {view_rotation_1_deg[0], view_rotation_1_deg[1], view_rotation_1_deg[2]},
        {view_rotation_2_deg[0], view_rotation_2_deg[1], view_rotation_2_deg[2]});
    cv::Matx33d R_mid;
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) R_mid(r, c) = mid[r][c];
    if (out_R_mid != nullptr) {
        *out_R_mid = R_mid;
    }
    const cv::Vec3d euler = spin_surface::MatrixToEuler(R_mid);
    result.x_deg = euler[0];
    result.y_deg = euler[1];
    result.z_deg = euler[2];

    auto t_end = std::chrono::high_resolution_clock::now();
    result.inference_ms = std::chrono::duration<float, std::milli>(t_end - t_start).count();

    const v4::SpinZRangeDeg eff_range{
        std::isfinite(z_min_deg) ? z_min_deg : static_cast<double>(config_.z_min_deg),
        std::isfinite(z_max_deg) ? z_max_deg : static_cast<double>(config_.z_max_deg),
    };
    if (!v4::IsSpinZAngleInRange(result.z_deg, eff_range)) {
        result.z_used_fallback = true;
        GS_LOG_MSG(info, "SpinPredictor: Z=" + std::to_string(result.z_deg) +
                   " deg outside [" + std::to_string(eff_range.z_min_deg) + ", " +
                   std::to_string(eff_range.z_max_deg) + "] deg, flagging for fallback");
    }

    return result;
#endif
}

SpinPredictor::Result SpinPredictor::PredictContinuousWideFallback(
    const cv::Mat& raw_ball_1, float radius_1,
    const cv::Mat& raw_ball_2, float radius_2,
    const cv::Vec3d& view_rotation_1_deg,
    const cv::Vec3d& view_rotation_2_deg,
    cv::Matx33d* out_R_mid,
    float* out_peak_margin,
    const cv::Matx33d* seed_R_mid,
    double z_min_deg,
    double z_max_deg) {

    Result result;
    if (out_peak_margin != nullptr) *out_peak_margin = 0.0f;
    const int s = config_.input_size;
    if (!initialized_ || s <= 0 || !IsValidSpinCropPair(raw_ball_1, raw_ball_2) ||
        !std::isfinite(radius_1) || !std::isfinite(radius_2) ||
        radius_1 <= 0.0f || radius_2 <= 0.0f) {
        if (out_R_mid != nullptr) *out_R_mid = cv::Matx33d::eye();
        result.match_score = -1.0f;
        result.z_used_fallback = true;
        return result;
    }

    auto t_start = std::chrono::high_resolution_clock::now();
    const auto input1 = spin_surface::MakeSurfaceInputNormalized(raw_ball_1, radius_1, s);
    const auto input2 = spin_surface::MakeSurfaceInputNormalized(raw_ball_2, radius_2, s);

    const auto R_v1 = spin_surface::EulerToMatrix(
        view_rotation_1_deg[0], view_rotation_1_deg[1], view_rotation_1_deg[2]);
    const auto R_v2 = spin_surface::EulerToMatrix(
        view_rotation_2_deg[0], view_rotation_2_deg[1], view_rotation_2_deg[2]);

    cv::Matx33d local_seed = cv::Matx33d::eye();
    const cv::Matx33d* local_seed_ptr = nullptr;
    if (seed_R_mid != nullptr) {
        // Invert ComposeSpinAtMidpoint: R_mid = R_v2 * R_local * R_v1^T -> R_local = R_v2^T * R_mid * R_v1.
        local_seed = R_v2.t() * (*seed_R_mid) * R_v1;
        local_seed_ptr = &local_seed;
    }

    const v4::SpinZRangeDeg eff_range{
        std::isfinite(z_min_deg) ? z_min_deg : static_cast<double>(config_.z_min_deg),
        std::isfinite(z_max_deg) ? z_max_deg : static_cast<double>(config_.z_max_deg),
    };
    const auto ws = spin_surface::SearchRotationWide(
        input1, input2, eff_range.z_min_deg, eff_range.z_max_deg, 36.0, 0.35f, 0.08f, local_seed_ptr);

    v4::Mat3d local{};
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) local[r][c] = ws.R(r, c);
    const auto mid = v4::ComposeSpinAtMidpoint(local,
        {view_rotation_1_deg[0], view_rotation_1_deg[1], view_rotation_1_deg[2]},
        {view_rotation_2_deg[0], view_rotation_2_deg[1], view_rotation_2_deg[2]});
    cv::Matx33d R_mid;
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) R_mid(r, c) = mid[r][c];
    if (out_R_mid != nullptr) *out_R_mid = R_mid;
    if (out_peak_margin != nullptr) *out_peak_margin = ws.peak_margin;

    result.extra_peaks_mid.reserve(ws.top_peaks.size());
    for (const auto& pk : ws.top_peaks) {
        const cv::Matx33d pk_mid = R_v2 * pk.R * R_v1.t();
        result.extra_peaks_mid.emplace_back(pk_mid, pk.score);
    }

    const cv::Vec3d euler = spin_surface::MatrixToEuler(R_mid);
    result.x_deg = euler[0];
    result.y_deg = euler[1];
    result.z_deg = euler[2];
    result.match_score = ws.best_score;
    result.z_used_fallback = !v4::IsSpinZAngleInRange(result.z_deg, eff_range);
    result.distinct_competitors_evaluated = ws.distinct_competitors_evaluated;
    result.used_extra_seed = ws.used_extra_seed;
    result.winner_from_extra_seed = ws.winner_from_extra_seed;

    auto t_end = std::chrono::high_resolution_clock::now();
    result.inference_ms = std::chrono::duration<float, std::milli>(t_end - t_start).count();
    return result;
}

bool SpinPredictor::EvaluateContinuousWideUniqueness(
    const cv::Mat& raw_ball_1, float radius_1,
    const cv::Mat& raw_ball_2, float radius_2,
    const cv::Vec3d& view_rotation_1_deg,
    const cv::Vec3d& view_rotation_2_deg,
    const cv::Matx33d& candidate_R_mid,
    float candidate_score,
    float* out_peak_margin,
    int* out_distinct_competitors,
    double z_min_deg,
    double z_max_deg) {

    if (out_peak_margin != nullptr) *out_peak_margin = 0.0f;
    if (out_distinct_competitors != nullptr) *out_distinct_competitors = 0;
    const int s = config_.input_size;
    if (s <= 0 || !IsValidSpinCropPair(raw_ball_1, raw_ball_2) ||
        !std::isfinite(radius_1) || !std::isfinite(radius_2) ||
        radius_1 <= 0.0f || radius_2 <= 0.0f || !std::isfinite(candidate_score)) {
        return false;
    }

    const auto input1 = spin_surface::MakeSurfaceInputNormalized(raw_ball_1, radius_1, s);
    const auto input2 = spin_surface::MakeSurfaceInputNormalized(raw_ball_2, radius_2, s);
    const auto R_v1 = spin_surface::EulerToMatrix(
        view_rotation_1_deg[0], view_rotation_1_deg[1], view_rotation_1_deg[2]);
    const auto R_v2 = spin_surface::EulerToMatrix(
        view_rotation_2_deg[0], view_rotation_2_deg[1], view_rotation_2_deg[2]);
    const cv::Matx33d local_cand = R_v2.t() * candidate_R_mid * R_v1;

    const v4::SpinZRangeDeg eff_range{
        std::isfinite(z_min_deg) ? z_min_deg : static_cast<double>(config_.z_min_deg),
        std::isfinite(z_max_deg) ? z_max_deg : static_cast<double>(config_.z_max_deg),
    };
    const auto ws = spin_surface::EvaluateCandidateWideUniqueness(
        input1, input2, local_cand, candidate_score,
        eff_range.z_min_deg, eff_range.z_max_deg, 36.0, 0.52f, 0.10f);
    if (out_peak_margin != nullptr) *out_peak_margin = ws.peak_margin;
    if (out_distinct_competitors != nullptr) *out_distinct_competitors = ws.distinct_competitors_evaluated;
    return ws.distinct_competitors_evaluated > 0;
}

std::vector<float> SpinPredictor::ScoreRotationsAtMidpointBatch(
    const cv::Mat& raw_ball_1, float radius_1,
    const cv::Mat& raw_ball_2, float radius_2,
    const cv::Vec3d& view_rotation_1_deg,
    const cv::Vec3d& view_rotation_2_deg,
    const std::vector<cv::Matx33d>& R_mid_candidates) {

    std::vector<float> out(R_mid_candidates.size(), -1.0f);
    const int s = config_.input_size;
    if (R_mid_candidates.empty() || s <= 0 || !IsValidSpinCropPair(raw_ball_1, raw_ball_2) ||
        !std::isfinite(radius_1) || !std::isfinite(radius_2) ||
        radius_1 <= 0.0f || radius_2 <= 0.0f) {
        return out;
    }

    const auto input1 = spin_surface::MakeSurfaceInputNormalized(raw_ball_1, radius_1, s);
    const auto input2 = spin_surface::MakeSurfaceInputNormalized(raw_ball_2, radius_2, s);
    const auto R_v1 = spin_surface::EulerToMatrix(
        view_rotation_1_deg[0], view_rotation_1_deg[1], view_rotation_1_deg[2]);
    const auto R_v2 = spin_surface::EulerToMatrix(
        view_rotation_2_deg[0], view_rotation_2_deg[1], view_rotation_2_deg[2]);
    const auto R_v2_t = R_v2.t();

    std::vector<cv::Matx33d> local_rotations;
    local_rotations.reserve(R_mid_candidates.size());
    for (const auto& R_mid : R_mid_candidates) {
        local_rotations.push_back(R_v2_t * R_mid * R_v1);
    }
    return spin_surface::EvaluateRotationScores(input1, input2, local_rotations);
}

cv::Matx33d SpinPredictor::GramSchmidt(const float* r6d) {
    double a1[3] = { r6d[0], r6d[1], r6d[2] };
    double a2[3] = { r6d[3], r6d[4], r6d[5] };

    double norm1 = std::sqrt(a1[0]*a1[0] + a1[1]*a1[1] + a1[2]*a1[2]);
    if (norm1 < 1e-8) {
        return cv::Matx33d::eye();
    }
    double b1[3] = { a1[0]/norm1, a1[1]/norm1, a1[2]/norm1 };

    double dot = b1[0]*a2[0] + b1[1]*a2[1] + b1[2]*a2[2];
    double v2[3] = { a2[0] - dot*b1[0], a2[1] - dot*b1[1], a2[2] - dot*b1[2] };
    double norm2 = std::sqrt(v2[0]*v2[0] + v2[1]*v2[1] + v2[2]*v2[2]);
    if (norm2 < 1e-8) {
        return cv::Matx33d::eye();
    }
    double b2[3] = { v2[0]/norm2, v2[1]/norm2, v2[2]/norm2 };

    double b3[3] = {
        b1[1]*b2[2] - b1[2]*b2[1],
        b1[2]*b2[0] - b1[0]*b2[2],
        b1[0]*b2[1] - b1[1]*b2[0],
    };

    return cv::Matx33d(b1[0], b2[0], b3[0],
                       b1[1], b2[1], b3[1],
                       b1[2], b2[2], b3[2]);
}

} // namespace golf_sim
