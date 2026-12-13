/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2026, Verdant Consultants, LLC.
 */

#include "ncnn_detector.hpp"
#include "logging_tools.h"
#include "v4_bounds_checks.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <numeric>

namespace golf_sim {

NCNNDetector::NCNNDetector(const Config& config)
    : config_(config) {
}

NCNNDetector::~NCNNDetector() {
    net_.clear();
}

bool NCNNDetector::Initialize() {
    if (!std::filesystem::exists(config_.param_path)) {
        GS_LOG_MSG(error, "NCNN param file not found: " + config_.param_path);
        return false;
    }
    if (!std::filesystem::exists(config_.bin_path)) {
        GS_LOG_MSG(error, "NCNN bin file not found: " + config_.bin_path);
        return false;
    }

    net_.opt.num_threads = config_.num_threads;
    net_.opt.use_fp16_packed = config_.use_fp16_packing;
    net_.opt.use_fp16_storage = config_.use_fp16_packing;
    net_.opt.use_fp16_arithmetic = true;  // Pi 5 Cortex-A76 has native FEAT_FP16
    net_.opt.use_packing_layout = true;

    if (net_.load_param(config_.param_path.c_str()) != 0) {
        GS_LOG_MSG(error, "Failed to load NCNN param: " + config_.param_path);
        return false;
    }
    if (net_.load_model(config_.bin_path.c_str()) != 0) {
        GS_LOG_MSG(error, "Failed to load NCNN model: " + config_.bin_path);
        return false;
    }

    // Pre-allocate letterbox buffer
    letterbox_buf_ = cv::Mat(config_.input_height, config_.input_width, CV_8UC3, cv::Scalar(114, 114, 114));

    initialized_ = true;
    GS_LOG_MSG(info, "NCNN detector initialized (" + std::to_string(config_.num_threads) + " threads)");

    WarmUp(5);
    return true;
}

std::vector<NCNNDetector::Detection> NCNNDetector::Detect(
    const cv::Mat& image, PerformanceMetrics* metrics) {

    if (image.empty() || !initialized_) return {};
    if (image.type() == CV_8UC1) {
        return DetectGray(image, metrics);
    }

    auto t0 = std::chrono::high_resolution_clock::now();

    // Letterbox + convert to ncnn::Mat
    ncnn::Mat in;
    Letterbox(image, in);

    auto t1 = std::chrono::high_resolution_clock::now();

    // Run inference
    ncnn::Extractor ex = net_.create_extractor();
    if (ex.input("in0", in) != 0) {
        GS_LOG_MSG(error, "NCNNDetector: failed to bind input blob in0");
        return {};
    }

    ncnn::Mat out;
    if (ex.extract("out0", out) != 0) {
        GS_LOG_MSG(error, "NCNNDetector: failed to extract output blob out0");
        return {};
    }

    auto t2 = std::chrono::high_resolution_clock::now();

    // Parse detections
    auto detections = PostprocessYOLO(out);

    auto t3 = std::chrono::high_resolution_clock::now();

    if (metrics) {
        auto ms = [](auto a, auto b) {
            return std::chrono::duration<float, std::milli>(b - a).count();
        };
        metrics->preprocessing_ms = ms(t0, t1);
        metrics->inference_ms = ms(t1, t2);
        metrics->postprocessing_ms = ms(t2, t3);
        metrics->total_ms = ms(t0, t3);
    }

    return detections;
}

std::vector<NCNNDetector::Detection> NCNNDetector::DetectGray(
    const cv::Mat& gray, PerformanceMetrics* metrics) {

    if (gray.empty() || !initialized_) return {};
    if (gray.type() != CV_8UC1) {
        return Detect(gray, metrics);
    }

    auto t0 = std::chrono::high_resolution_clock::now();

    ncnn::Mat in;
    LetterboxGray(gray, in);

    auto t1 = std::chrono::high_resolution_clock::now();

    ncnn::Extractor ex = net_.create_extractor();
    if (ex.input("in0", in) != 0) {
        GS_LOG_MSG(error, "NCNNDetector: failed to bind input blob in0");
        return {};
    }

    ncnn::Mat out;
    if (ex.extract("out0", out) != 0) {
        GS_LOG_MSG(error, "NCNNDetector: failed to extract output blob out0");
        return {};
    }

    auto t2 = std::chrono::high_resolution_clock::now();

    auto detections = PostprocessYOLO(out);

    auto t3 = std::chrono::high_resolution_clock::now();

    if (metrics) {
        auto ms = [](auto a, auto b) {
            return std::chrono::duration<float, std::milli>(b - a).count();
        };
        metrics->preprocessing_ms = ms(t0, t1);
        metrics->inference_ms = ms(t1, t2);
        metrics->postprocessing_ms = ms(t2, t3);
        metrics->total_ms = ms(t0, t3);
    }

    return detections;
}

void NCNNDetector::LetterboxGray(const cv::Mat& gray, ncnn::Mat& out) {
    if (gray.cols <= 0 || gray.rows <= 0 || config_.input_width <= 0 || config_.input_height <= 0) {
        out = ncnn::Mat();
        return;
    }
    const int src_w = gray.cols;
    const int src_h = gray.rows;
    const int W = config_.input_width;
    const int H = config_.input_height;

    const float scale = std::min(
        static_cast<float>(W) / static_cast<float>(src_w),
        static_cast<float>(H) / static_cast<float>(src_h));
    if (!std::isfinite(scale) || scale <= 0.0f) {
        out = ncnn::Mat();
        return;
    }

    const int new_w = std::clamp(static_cast<int>(src_w * scale), 1, W);
    const int new_h = std::clamp(static_cast<int>(src_h * scale), 1, H);
    const int x_off = (W - new_w) / 2;
    const int y_off = (H - new_h) / 2;
    letterbox_params_.scale = scale;
    letterbox_params_.scale_x = static_cast<float>(new_w) / static_cast<float>(src_w);
    letterbox_params_.scale_y = static_cast<float>(new_h) / static_cast<float>(src_h);
    letterbox_params_.x_offset = x_off;
    letterbox_params_.y_offset = y_off;

    // Exact 11-bit fixed-point horizontal/vertical bilinear resize matching OpenCV's
    // CV_8UC3 INTER_LINEAR bit-for-bit (0 pixel diffs) while reading only 1 channel
    // and emitting normalized float planes directly without GRAY2BGR or BGR2RGB copies.
    constexpr int kCoefBits = 11;
    constexpr int kCoefScale = 1 << kCoefBits;
    if (gray_cache_src_w_ != src_w || gray_cache_src_h_ != src_h ||
        gray_cache_dst_w_ != new_w || gray_cache_dst_h_ != new_h) {
        gray_cache_src_w_ = src_w;
        gray_cache_src_h_ = src_h;
        gray_cache_dst_w_ = new_w;
        gray_cache_dst_h_ = new_h;
        gray_xofs_.resize(static_cast<size_t>(new_w));
        gray_ax0_.resize(static_cast<size_t>(new_w));
        gray_ax1_.resize(static_cast<size_t>(new_w));
        gray_row0_.resize(static_cast<size_t>(new_w));
        gray_row1_.resize(static_cast<size_t>(new_w));
        const double inv_scale_x = static_cast<double>(src_w) / static_cast<double>(new_w);
        for (int dx = 0; dx < new_w; ++dx) {
            float fx = static_cast<float>((static_cast<double>(dx) + 0.5) * inv_scale_x - 0.5);
            int sx = static_cast<int>(std::floor(fx));
            fx -= static_cast<float>(sx);
            if (sx < 0) {
                fx = 0.0f;
                sx = 0;
            }
            if (sx >= src_w - 1) {
                fx = 0.0f;
                sx = src_w - 1;
            }
            gray_xofs_[static_cast<size_t>(dx)] = sx;
            const int16_t c1 = cv::saturate_cast<int16_t>(fx * static_cast<float>(kCoefScale));
            gray_ax0_[static_cast<size_t>(dx)] = static_cast<int16_t>(kCoefScale - c1);
            gray_ax1_[static_cast<size_t>(dx)] = c1;
        }
    }

    static const auto kInv255 = []() {
        std::array<float, 256> lut{};
        constexpr float kScale = 1.0f / 255.0f;
        for (int i = 0; i < 256; ++i) {
            lut[static_cast<size_t>(i)] = static_cast<float>(i) * kScale;
        }
        return lut;
    }();
    const float kPadVal = kInv255[114];

    out.create(W, H, 3, sizeof(float));
    if (out.empty()) {
        return;
    }

    float* dst0 = out.channel(0);
    // Fill top & bottom letterbox pad rows in plane 0.
    if (y_off > 0) {
        std::fill_n(dst0, static_cast<size_t>(y_off) * static_cast<size_t>(W), kPadVal);
    }
    if (y_off + new_h < H) {
        std::fill_n(dst0 + static_cast<size_t>(y_off + new_h) * static_cast<size_t>(W),
                    static_cast<size_t>(H - (y_off + new_h)) * static_cast<size_t>(W), kPadVal);
    }

    const int* xofs = gray_xofs_.data();
    const int16_t* ax0 = gray_ax0_.data();
    const int16_t* ax1 = gray_ax1_.data();
    int32_t* row0 = gray_row0_.data();
    int32_t* row1 = gray_row1_.data();
    int prev_sy0 = -1;
    int prev_sy1 = -1;

    auto hpass = [&](int sy, int32_t* row_out) {
        const uint8_t* sp = gray.ptr<uint8_t>(sy);
        const int max_x = src_w - 1;
        for (int dx = 0; dx < new_w; ++dx) {
            const int sx = xofs[dx];
            const int sx1 = (sx < max_x) ? (sx + 1) : sx;
            row_out[dx] = (static_cast<int32_t>(sp[sx]) * ax0[dx] +
                           static_cast<int32_t>(sp[sx1]) * ax1[dx]) >> 4;
        }
    };

    const double inv_scale_y = static_cast<double>(src_h) / static_cast<double>(new_h);
    const int right_pad = W - (x_off + new_w);
    for (int dy = 0; dy < new_h; ++dy) {
        float fy = static_cast<float>((static_cast<double>(dy) + 0.5) * inv_scale_y - 0.5);
        int sy = static_cast<int>(std::floor(fy));
        fy -= static_cast<float>(sy);
        if (sy < 0) {
            fy = 0.0f;
            sy = 0;
        }
        int sy1 = sy + 1;
        if (sy >= src_h - 1) {
            fy = 0.0f;
            sy = src_h - 1;
            sy1 = sy;
        }
        const int16_t cy1 = cv::saturate_cast<int16_t>(fy * static_cast<float>(kCoefScale));
        const int16_t cy0 = static_cast<int16_t>(kCoefScale - cy1);

        if (sy != prev_sy0) {
            if (sy == prev_sy1) {
                std::swap(row0, row1);
                prev_sy0 = prev_sy1;
                prev_sy1 = -1;
            } else {
                hpass(sy, row0);
                prev_sy0 = sy;
            }
        }
        if (sy1 != prev_sy1) {
            if (sy1 == prev_sy0) {
                std::memcpy(row1, row0, static_cast<size_t>(new_w) * sizeof(int32_t));
                prev_sy1 = sy1;
            } else {
                hpass(sy1, row1);
                prev_sy1 = sy1;
            }
        }

        float* drow = dst0 + static_cast<size_t>(y_off + dy) * static_cast<size_t>(W);
        if (x_off > 0) {
            std::fill_n(drow, static_cast<size_t>(x_off), kPadVal);
        }
        float* dact = drow + x_off;
        for (int dx = 0; dx < new_w; ++dx) {
            const int32_t v = (((row0[dx] * cy0) >> 16) + ((row1[dx] * cy1) >> 16) + 2) >> 2;
            dact[dx] = kInv255[static_cast<size_t>(std::clamp(v, 0, 255))];
        }
        if (right_pad > 0) {
            std::fill_n(dact + new_w, static_cast<size_t>(right_pad), kPadVal);
        }
    }

    const size_t plane_bytes = static_cast<size_t>(W) * static_cast<size_t>(H) * sizeof(float);
    std::memcpy(out.channel(1), dst0, plane_bytes);
    std::memcpy(out.channel(2), dst0, plane_bytes);
}

void NCNNDetector::Letterbox(const cv::Mat& image, ncnn::Mat& out) {
    if (image.cols <= 0 || image.rows <= 0 || config_.input_width <= 0 || config_.input_height <= 0) {
        out = ncnn::Mat();
        return;
    }
    float scale = std::min(
        (float)config_.input_width / image.cols,
        (float)config_.input_height / image.rows
    );
    if (!std::isfinite(scale) || scale <= 0.0f) {
        out = ncnn::Mat();
        return;
    }

    int new_w = std::clamp((int)(image.cols * scale), 1, config_.input_width);
    int new_h = std::clamp((int)(image.rows * scale), 1, config_.input_height);

    cv::resize(image, resized_buf_, cv::Size(new_w, new_h), 0, 0, cv::INTER_LINEAR);

    letterbox_buf_.setTo(cv::Scalar(114, 114, 114));
    int x_off = (config_.input_width - new_w) / 2;
    int y_off = (config_.input_height - new_h) / 2;

    letterbox_params_.scale = scale;
    letterbox_params_.scale_x = static_cast<float>(new_w) / static_cast<float>(image.cols);
    letterbox_params_.scale_y = static_cast<float>(new_h) / static_cast<float>(image.rows);
    letterbox_params_.x_offset = x_off;
    letterbox_params_.y_offset = y_off;

    resized_buf_.copyTo(letterbox_buf_(cv::Rect(x_off, y_off, new_w, new_h)));

    // ncnn expects RGB, pixel-interleaved. from_pixels handles BGR->RGB + normalization.
    out = ncnn::Mat::from_pixels(letterbox_buf_.data, ncnn::Mat::PIXEL_BGR2RGB,
                                  config_.input_width, config_.input_height);

    const float norm_vals[3] = { 1 / 255.0f, 1 / 255.0f, 1 / 255.0f };
    out.substract_mean_normalize(nullptr, norm_vals);
}

std::vector<NCNNDetector::Detection> NCNNDetector::PostprocessYOLO(
    const ncnn::Mat& output) {

    // NCNN exports YOLO26 in traditional format: [data_width, num_predictions]
    // where data_width = 4 + num_classes, transposed (channel-first).
    const auto layout = golf_sim::bounds::ValidateYoloOutputTensor(
        output.data,
        output.dims,
        output.w,
        output.h,
        output.c,
        output.elemsize,
        output.total(),
        config_.num_classes,
        config_.is_single_class_model, output.elempack);

    if (!layout.valid) {
        GS_LOG_MSG(error, "NCNNDetector: invalid or truncated output tensor (dims=" +
                   std::to_string(output.dims) + " w=" + std::to_string(output.w) +
                   " h=" + std::to_string(output.h) + " c=" + std::to_string(output.c) +
                   " total=" + std::to_string(output.total()) + ")");
        return {};
    }

    const int n_preds = layout.num_preds;
    const int n_feats = layout.num_feats;
    const bool transposed = layout.transposed;
    const int data_w = 4 + config_.num_classes;
    if (n_feats != data_w) {
        GS_LOG_MSG(warning, "NCNN output shape mismatch: expected feature dim " +
                   std::to_string(data_w) + ", got " + std::to_string(n_feats));
    }
    if (!std::isfinite(letterbox_params_.scale) || letterbox_params_.scale <= 0.0f) {
        return {};
    }

    std::vector<Detection> detections;
    detections.reserve(64);

    const float* data = (const float*)output.data;

    for (int i = 0; i < n_preds; i++) {
        float cx, cy, w, h, conf;
        int class_id = 0;

        if (!transposed) {
            // Channel-first: output[channel * n_preds + i]
            cx = data[static_cast<size_t>(0) * n_preds + i];
            cy = data[static_cast<size_t>(1) * n_preds + i];
            w  = data[static_cast<size_t>(2) * n_preds + i];
            h  = data[static_cast<size_t>(3) * n_preds + i];

            if (config_.is_single_class_model) {
                conf = data[static_cast<size_t>(4) * n_preds + i];
            } else {
                float best = 0;
                for (int c = 0; c < config_.num_classes; c++) {
                    float s = data[static_cast<size_t>(4 + c) * n_preds + i];
                    if (s > best) { best = s; class_id = c; }
                }
                conf = best;
            }
        } else {
            // Row-major: output[i * n_feats + channel]
            const float* row = data + static_cast<size_t>(i) * static_cast<size_t>(n_feats);
            cx = row[0]; cy = row[1]; w = row[2]; h = row[3];

            if (config_.is_single_class_model) {
                conf = row[4];
            } else {
                float best = 0;
                for (int c = 0; c < config_.num_classes; c++) {
                    float s = row[4 + c];
                    if (s > best) { best = s; class_id = c; }
                }
                conf = best;
            }
        }

        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(w) ||
            !std::isfinite(h) || !std::isfinite(conf) || w <= 0.0f || h <= 0.0f) {
            continue;
        }
        if (conf < config_.confidence_threshold) continue;

        // Convert from letterbox coords to original image coords
        const float sx = (config_.use_realized_axis_scales && letterbox_params_.scale_x > 0.0f)
            ? letterbox_params_.scale_x
            : letterbox_params_.scale;
        const float sy = (config_.use_realized_axis_scales && letterbox_params_.scale_y > 0.0f)
            ? letterbox_params_.scale_y
            : letterbox_params_.scale;
        float cx_orig = (cx - letterbox_params_.x_offset) / sx;
        float cy_orig = (cy - letterbox_params_.y_offset) / sy;
        float w_orig = w / sx;
        float h_orig = h / sy;

        Detection det;
        det.bbox.x = cx_orig - w_orig / 2.0f;
        det.bbox.y = cy_orig - h_orig / 2.0f;
        det.bbox.width = w_orig;
        det.bbox.height = h_orig;
        det.confidence = conf;
        det.class_id = class_id;
        detections.push_back(det);
    }

    return NMS(detections);
}

std::vector<NCNNDetector::Detection> NCNNDetector::NMS(
    std::vector<Detection>& detections) {

    if (detections.empty()) return {};

    std::sort(detections.begin(), detections.end(),
              [](const Detection& a, const Detection& b) {
                  return a.confidence > b.confidence;
              });

    std::vector<bool> suppressed(detections.size(), false);
    std::vector<Detection> result;
    result.reserve(detections.size());

    for (size_t i = 0; i < detections.size(); i++) {
        if (suppressed[i]) continue;
        result.push_back(detections[i]);

        for (size_t j = i + 1; j < detections.size(); j++) {
            if (suppressed[j]) continue;
            if (IOU(detections[i].bbox, detections[j].bbox) > config_.nms_threshold) {
                suppressed[j] = true;
            }
        }
    }
    return result;
}

int NCNNDetector::PredictionCount(int w, int h) const {
    // YOLO prediction count from multi-scale heads (stride 8, 16, 32)
    int s8 = (w / 8) * (h / 8);
    int s16 = (w / 16) * (h / 16);
    int s32 = (w / 32) * (h / 32);
    return s8 + s16 + s32;
}

void NCNNDetector::WarmUp(int iterations) {
    cv::Mat dummy(config_.input_height, config_.input_width, CV_8UC3, cv::Scalar(114, 114, 114));
    for (int i = 0; i < iterations; i++) {
        Detect(dummy);
    }
    GS_LOG_MSG(info, "NCNN warmup complete (" + std::to_string(iterations) + " iterations)");
}

} // namespace golf_sim
