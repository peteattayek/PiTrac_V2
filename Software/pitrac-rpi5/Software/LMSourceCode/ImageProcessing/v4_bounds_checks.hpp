/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_bounds_checks.hpp -- Pure C++20 config & inference tensor bounds validators
 * shared by gs_config.cpp, ncnn_detector.cpp, spin_predictor.cpp, and host unit tests.
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace golf_sim::bounds {

struct YoloTensorLayout {
    bool valid = false;
    int num_preds = 0;
    int num_feats = 0;
    bool transposed = false;
};

// Validate an NCNN YOLO output tensor shape & total element count before indexing.
// Fails closed on null data, wrong element size, non-2D/multi-channel mismatch,
// missing feature channels (num_feats < 4 + num_classes), or truncated total elements.
inline YoloTensorLayout ValidateYoloOutputTensor(
    const void* data,
    int dims,
    int w,
    int h,
    int c,
    size_t elemsize,
    size_t total_elems,
    int num_classes,
    bool single_class_model,
    int elempack = 1) {

    YoloTensorLayout out{};
    if (data == nullptr) return out;
    if (elemsize != sizeof(float)) return out;
    if (elempack != 1 || (dims != 2 && dims != 3) || w <= 0 || h <= 0 || c != 1) return out;
    if (num_classes <= 0 || num_classes > 1024) return out;

    const int required_feats = single_class_model ? 5 : (4 + num_classes);
    int n_preds = 0;
    int n_feats = 0;
    bool transposed = false;
    if (w > h) {
        n_preds = w;
        n_feats = h;
        transposed = false;
    } else {
        n_preds = h;
        n_feats = w;
        transposed = true;
    }

    if (n_preds <= 0 || n_feats < required_feats) return out;

    const uint64_t need = static_cast<uint64_t>(n_preds) * static_cast<uint64_t>(n_feats);
    if (need == 0 || need > static_cast<uint64_t>(total_elems)) return out;

    out.valid = true;
    out.num_preds = n_preds;
    out.num_feats = n_feats;
    out.transposed = transposed;
    return out;
}

// Validate an NCNN SpinPredictor 6D rotation output tensor before reading r6d[0..5].
inline bool ValidateSpin6DOutputTensor(
    const void* data,
    size_t elemsize,
    size_t total_elems,
    int dims, int w, int h, int c, int elempack) {

    // Mat::total() includes channel alignment padding; it is not the logical shape.
    if (dims < 1 || dims > 3 || c != 1 || elempack != 1 || w <= 0 || h <= 0 ||
        static_cast<int64_t>(w) * h != 6) return false;
    if (data == nullptr || elemsize != sizeof(float) || total_elems < 6u) {
        return false;
    }
    const float* r6d = static_cast<const float*>(data);
    for (int i = 0; i < 6; ++i) {
        if (!std::isfinite(r6d[i])) return false;
    }
    return true;
}

// Validate fixed-size config array length (e.g., cv::Vec2d -> 2, cv::Vec3d/Vec3f -> 3).
inline bool ValidateFixedConfigArrayCount(size_t count, size_t expected_len) {
    return count == expected_len;
}

// Validate bounded dynamic config vector length (e.g., strobe pulse intervals).
inline bool ValidateDynamicConfigVectorCount(size_t count, size_t max_len = 256u) {
    return count <= max_len;
}

// Validate 2D matrix config indices against pre-allocated matrix dimensions.
inline bool ValidateMatrixIndex(int row, int col, int rows, int cols) {
    return rows > 0 && cols > 0 && row >= 0 && row < rows && col >= 0 && col < cols;
}

}  // namespace golf_sim::bounds
