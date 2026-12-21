/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2026, Verdant Consultants, LLC.
 */

#include "spin_surface.hpp"
#include "v2_spin_estimator.hpp"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace golf_sim {
namespace spin_surface {

namespace {

// Input preparation. See surface_input.py for why each step is there.
const float kBallMaskFraction = 0.97f;     // fraction of the radius kept as "on the ball"
const float kMedianMaskFraction = 0.85f;   // interior radius used for robust diffuse median
const float kLocalSigmaFraction = 0.22f;   // width of the local brightness average, relative to the radius
const float kPreSpecRatio = 2.0f;          // pre-Gaussian specular cap relative to ball_median (diffuse p95/med <= 1.43)
const float kGlareLevel = 1.15f;           // brightness over the local average that counts as glare
const float kGlareLevelNormalized = 1.35f; // glare threshold for normalized-convolution classical ZNCC
const float kReferenceRadius = 58.0f;      // radius the two band-pass sigmas are quoted for
const float kFineSigma = 1.2f;
const float kCoarseSigma = 4.0f;
const float kValueScale = 0.1f;

// Local search. See local_search.py.
const float kCropPadding = 1.05f;          // crop half-width over ball radius, as in IsolateBall
const float kUsableRadius = 0.86f;         // fraction of the radius compared; the limb is too foreshortened
const float kMinOverlap = 0.3f;            // share of the usable disk both balls must show
const float kSearchHalfWidthDeg = 12.0f;
const float kCoarseStepDeg = 3.0f;
const float kFineHalfWidthDeg = 2.0f;
const float kFineStepDeg = 1.0f;

cv::Matx33d RotationVectorToMatrix(double x_deg, double y_deg, double z_deg) {
    const double to_rad = CV_PI / 180.0;
    cv::Vec3d w(x_deg * to_rad, y_deg * to_rad, z_deg * to_rad);
    const double angle = cv::norm(w);
    if (angle < 1e-9) {
        return cv::Matx33d::eye();
    }
    const cv::Vec3d k = w / angle;
    const cv::Matx33d K(0, -k[2], k[1],
                        k[2], 0, -k[0],
                        -k[1], k[0], 0);
    return cv::Matx33d::eye() + std::sin(angle) * K + (1.0 - std::cos(angle)) * (K * K);
}

// Structure-of-Arrays for valid usable points of ball b (cache-friendly inner loop).
struct ValidSurfacePointsSoA {
    std::vector<float> x;
    std::vector<float> y;
    std::vector<float> z;
    std::vector<float> val;
    size_t total_usable = 0;
};

float SampleBilinearEdge(const float* plane, int rows, int cols, float row, float col) {
    const int r0 = (int)std::floor(row);
    const int c0 = (int)std::floor(col);
    const float fr = row - (float)r0;
    const float fc = col - (float)c0;
    float sum = 0.0f;
    for (int dr = 0; dr <= 1; dr++) {
        const int r = r0 + dr;
        if (r < 0 || r >= rows) continue;
        const float* line = plane + r * cols;
        const float wr = dr ? fr : 1.0f - fr;
        for (int dc = 0; dc <= 1; dc++) {
            const int c = c0 + dc;
            if (c < 0 || c >= cols) continue;
            sum += wr * (dc ? fc : 1.0f - fc) * line[c];
        }
    }
    return sum;
}

// Zero-mean correlation between ball a turned by R and ball b, over the surface both show.
// Mathematically identical to the reference double-SampleBilinear loop, with single-pass
// contiguous interior bilinear interpolation and pre-filtered valid points.
float MatchScoreFast(const float* a_val, const float* a_valid, int rows, int cols,
                     const ValidSurfacePointsSoA& pb,
                     const cv::Matx33d& R, float radius, float center) {
    const size_t count = pb.val.size();
    if (pb.total_usable == 0 || count == 0) {
        return -1.0f;
    }
    const float usable_sq = kUsableRadius * kUsableRadius;
    const float r00 = (float)R(0, 0), r01 = (float)R(0, 1), r02 = (float)R(0, 2);
    const float r10 = (float)R(1, 0), r11 = (float)R(1, 1), r12 = (float)R(1, 2);
    const float r20 = (float)R(2, 0), r21 = (float)R(2, 1), r22 = (float)R(2, 2);
    const unsigned max_r = (rows > 1) ? static_cast<unsigned>(rows - 1) : 0u;
    const unsigned max_c = (cols > 1) ? static_cast<unsigned>(cols - 1) : 0u;

    const float* px = pb.x.data();
    const float* py = pb.y.data();
    const float* pz = pb.z.data();
    const float* pval = pb.val.data();

    int n_int = 0;
    double sum_a = 0.0, sum_b = 0.0, sum_aa = 0.0, sum_bb = 0.0, sum_ab = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const float x = px[i], y = py[i], z = pz[i];
        // Where this point of b was on a: R transposed times p
        const float sz = r02 * x + r12 * y + r22 * z;
        if (sz <= 0.5f) continue;
        const float sx = r00 * x + r10 * y + r20 * z;
        const float sy = r01 * x + r11 * y + r21 * z;
        if (sx * sx + sy * sy > usable_sq) continue;

        const float row = sx * radius + center;
        const float col = sy * radius + center;
        const int r0 = (int)std::floor(row);
        const int c0 = (int)std::floor(col);
        double va = 0.0;
        if (static_cast<unsigned>(r0) < max_r && static_cast<unsigned>(c0) < max_c) {
            const float fr = row - (float)r0;
            const float fc = col - (float)c0;
            const float wr0 = 1.0f - fr;
            const float wc0 = 1.0f - fc;
            const float w00 = wr0 * wc0;
            const float w01 = wr0 * fc;
            const float w10 = fr * wc0;
            const float w11 = fr * fc;
            const int idx0 = r0 * cols + c0;
            const int idx1 = idx0 + cols;
            const float v_ok = w00 * a_valid[idx0] + w01 * a_valid[idx0 + 1] +
                               w10 * a_valid[idx1] + w11 * a_valid[idx1 + 1];
            if (v_ok <= 0.9f) continue;
            va = (double)(w00 * a_val[idx0] + w01 * a_val[idx0 + 1] +
                          w10 * a_val[idx1] + w11 * a_val[idx1 + 1]);
        } else {
            if (SampleBilinearEdge(a_valid, rows, cols, row, col) <= 0.9f) continue;
            va = (double)SampleBilinearEdge(a_val, rows, cols, row, col);
        }

        const double vb = (double)pval[i];
        ++n_int;
        sum_a += va;
        sum_b += vb;
        sum_aa += va * va;
        sum_bb += vb * vb;
        sum_ab += va * vb;
    }

    const double n = static_cast<double>(n_int);
    if (n / (double)pb.total_usable < kMinOverlap) {
        return -1.0f;
    }
    const double mean_a = sum_a / n;
    const double mean_b = sum_b / n;
    const double var_a = std::max(sum_aa - n * mean_a * mean_a, 0.0);
    const double var_b = std::max(sum_bb - n * mean_b * mean_b, 0.0);
    return (float)((sum_ab - n * mean_a * mean_b) / (std::sqrt(var_a) * std::sqrt(var_b) + 1e-6));
}

SurfaceInput MakeSurfaceInputImpl(const cv::Mat& raw_gray_crop, float radius, int size,
                                  bool normalized_dog, float glare_level) {
    CV_Assert(raw_gray_crop.type() == CV_8UC1 || raw_gray_crop.type() == CV_32FC1);
    CV_Assert(size > 0 && raw_gray_crop.rows > 0 && raw_gray_crop.cols > 0);
    CV_Assert(std::isfinite(radius) && radius > 0.0f);
    const int rows = raw_gray_crop.rows;
    const int cols = raw_gray_crop.cols;

    cv::Mat crop(rows, cols, CV_32F);
    cv::Mat finite_u8(rows, cols, CV_8UC1, cv::Scalar(255));
    if (raw_gray_crop.type() == CV_8UC1) {
        raw_gray_crop.convertTo(crop, CV_32F);
    } else {
        for (int r = 0; r < rows; ++r) {
            const float* src = raw_gray_crop.ptr<float>(r);
            float* dst = crop.ptr<float>(r);
            uchar* fin = finite_u8.ptr<uchar>(r);
            for (int c = 0; c < cols; ++c) {
                const float v = src[c];
                if (std::isfinite(v)) {
                    dst[c] = (v > 0.0f) ? v : 0.0f;
                } else {
                    dst[c] = 0.0f;
                    fin[c] = 0;
                }
            }
        }
    }

    cv::Mat disk(rows, cols, CV_32F);
    cv::Mat disk_u8(rows, cols, CV_8UC1);
    const float mask_radius_sq = (kBallMaskFraction * radius) * (kBallMaskFraction * radius);
    const float med_radius_sq = (kMedianMaskFraction * radius) * (kMedianMaskFraction * radius);
    std::vector<float> inner_pos;
    inner_pos.reserve(static_cast<size_t>(rows) * static_cast<size_t>(cols));
    for (int r = 0; r < rows; ++r) {
        float* d_line = disk.ptr<float>(r);
        uchar* d8_line = disk_u8.ptr<uchar>(r);
        const float* c_line = crop.ptr<float>(r);
        const uchar* fin_line = finite_u8.ptr<uchar>(r);
        const float dy = static_cast<float>(r) - static_cast<float>(rows) / 2.0f;
        for (int c = 0; c < cols; ++c) {
            const float dx = static_cast<float>(c) - static_cast<float>(cols) / 2.0f;
            const float r2 = dx * dx + dy * dy;
            const bool on_disk = (fin_line[c] != 0) && (r2 < mask_radius_sq);
            d_line[c] = on_disk ? 1.0f : 0.0f;
            d8_line[c] = on_disk ? 255 : 0;
            if (on_disk && r2 < med_radius_sq && c_line[c] > 0.0f) {
                inner_pos.push_back(c_line[c]);
            }
        }
    }

    float ball_median = 0.0f;
    if (!inner_pos.empty()) {
        const size_t mid = inner_pos.size() / 2u;
        std::nth_element(inner_pos.begin(), inner_pos.begin() + static_cast<std::ptrdiff_t>(mid), inner_pos.end());
        ball_median = inner_pos[mid];
    }
    const float local_floor = std::max(1.0f, 0.02f * ball_median);

    // Pre-Gaussian specular cap: clamp extreme LED specular glints (> kPreSpecRatio * ball_median)
    // inside the ball disk before the local-mean normalized convolution so 10-26x RAW12 spikes
    // cannot inflate `local` on surrounding dimples while normal diffuse shading stays untouched.
    cv::Mat crop_for_local(rows, cols, CV_32F);
    const float pre_spec_cap = kPreSpecRatio * ball_median;
    for (int r = 0; r < rows; ++r) {
        const float* c_line = crop.ptr<float>(r);
        const uchar* d8_line = disk_u8.ptr<uchar>(r);
        float* cl_line = crop_for_local.ptr<float>(r);
        for (int c = 0; c < cols; ++c) {
            if (d8_line[c] == 0) {
                cl_line[c] = 0.0f;
                continue;
            }
            // With no positive interior samples, a bright rim must not define local.
            cl_line[c] = std::min(c_line[c], pre_spec_cap);
        }
    }

    // Brightness of the ball around each pixel, counting only pixels on the ball.
    const double local_sigma = std::max(0.5, static_cast<double>(kLocalSigmaFraction) * radius);
    const int k = std::max(1, static_cast<int>(static_cast<double>(kLocalSigmaFraction) * radius * 6.0)) | 1;
    cv::Mat weighted, coverage;
    cv::GaussianBlur(crop_for_local, weighted, cv::Size(k, k), local_sigma);
    cv::GaussianBlur(disk, coverage, cv::Size(k, k), local_sigma);

    // Compute uncapped `fr` for glare detection and continuously capped `flat_for_dog`
    // in [0, glare_level] across the full crop (preserving smooth natural off-disk falloff
    // and avoiding discontinuous glare_level -> 1.00 cliffs around glare_dilated before DoG).
    cv::Mat glare(rows, cols, CV_8UC1, cv::Scalar(0));
    cv::Mat flat_for_dog(rows, cols, CV_32F);
    for (int r = 0; r < rows; ++r) {
        const float* c_line = crop.ptr<float>(r);
        const uchar* d8_line = disk_u8.ptr<uchar>(r);
        const float* w_line = weighted.ptr<float>(r);
        const float* cov_line = coverage.ptr<float>(r);
        uchar* g_line = glare.ptr<uchar>(r);
        float* fd_line = flat_for_dog.ptr<float>(r);
        for (int c = 0; c < cols; ++c) {
            const float loc = w_line[c] / std::max(cov_line[c], 1e-3f);
            const float denom = std::max(loc, local_floor);
            const float raw_ratio = c_line[c] / denom;
            const float fr = std::isfinite(raw_ratio) ? raw_ratio : 0.0f;
            if (d8_line[c] != 0 && fr > glare_level) {
                g_line[c] = 255;
            }
            fd_line[c] = std::clamp(fr, 0.0f, glare_level);
        }
    }

    cv::Mat glare_dilated;
    cv::dilate(glare, glare_dilated, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
    cv::Mat valid_native(rows, cols, CV_8UC1);
    for (int r = 0; r < rows; ++r) {
        const uchar* d8_line = disk_u8.ptr<uchar>(r);
        const uchar* gd_line = glare_dilated.ptr<uchar>(r);
        uchar* vn_line = valid_native.ptr<uchar>(r);
        for (int c = 0; c < cols; ++c) {
            vn_line[c] = (d8_line[c] != 0 && gd_line[c] == 0) ? 255 : 0;
        }
    }

    const double scale = static_cast<double>(radius) / static_cast<double>(kReferenceRadius);
    const double sigma_f = std::max(0.1, static_cast<double>(kFineSigma) * scale);
    const double sigma_c = std::max(0.1, static_cast<double>(kCoarseSigma) * scale);
    cv::Mat detail;
    if (!normalized_dog) {
        cv::Mat fine, coarse;
        cv::GaussianBlur(flat_for_dog, fine, cv::Size(0, 0), sigma_f);
        cv::GaussianBlur(flat_for_dog, coarse, cv::Size(0, 0), sigma_c);
        detail = (fine - coarse) / kValueScale;
        cv::min(detail, 1.0, detail);
        cv::max(detail, -1.0, detail);
    } else {
        cv::Mat valid_f(rows, cols, CV_32F);
        cv::Mat flat_masked(rows, cols, CV_32F);
        for (int r = 0; r < rows; ++r) {
            const uchar* vn_line = valid_native.ptr<uchar>(r);
            const float* fd_line = flat_for_dog.ptr<float>(r);
            float* vf_line = valid_f.ptr<float>(r);
            float* fm_line = flat_masked.ptr<float>(r);
            for (int c = 0; c < cols; ++c) {
                if (vn_line[c] != 0) {
                    // Variance-stabilizing Anscombe square-root tone-map after exact linear glare masking.
                    const float compressed = std::sqrt(std::clamp(fd_line[c], 0.0f, glare_level));
                    vf_line[c] = 1.0f;
                    fm_line[c] = compressed;
                } else {
                    vf_line[c] = 0.0f;
                    fm_line[c] = 0.0f;
                }
            }
        }
        cv::Mat fine_num, fine_den, coarse_num, coarse_den;
        cv::GaussianBlur(flat_masked, fine_num, cv::Size(0, 0), sigma_f);
        cv::GaussianBlur(valid_f, fine_den, cv::Size(0, 0), sigma_f);
        cv::GaussianBlur(flat_masked, coarse_num, cv::Size(0, 0), sigma_c);
        cv::GaussianBlur(valid_f, coarse_den, cv::Size(0, 0), sigma_c);

        detail = cv::Mat(rows, cols, CV_32F);
        for (int r = 0; r < rows; ++r) {
            const uchar* vn_line = valid_native.ptr<uchar>(r);
            const float* fn_line = fine_num.ptr<float>(r);
            const float* fd_line = fine_den.ptr<float>(r);
            const float* cn_line = coarse_num.ptr<float>(r);
            const float* cd_line = coarse_den.ptr<float>(r);
            float* det_line = detail.ptr<float>(r);
            for (int c = 0; c < cols; ++c) {
                if (vn_line[c] == 0) {
                    det_line[c] = 0.0f;
                    continue;
                }
                const float f_val = fn_line[c] / std::max(fd_line[c], 1e-3f);
                const float c_val = cn_line[c] / std::max(cd_line[c], 1e-3f);
                const float d = (f_val - c_val) / kValueScale;
                det_line[c] = std::isfinite(d) ? std::clamp(d, -1.0f, 1.0f) : 0.0f;
            }
        }
    }

    SurfaceInput input;
    cv::Mat valid_resized;
    cv::resize(detail, input.value, cv::Size(size, size), 0, 0, cv::INTER_LINEAR);
    cv::resize(valid_native, valid_resized, cv::Size(size, size), 0, 0, cv::INTER_NEAREST);
    input.valid = cv::Mat(size, size, CV_32F);

    for (int r = 0; r < size; ++r) {
        float* value = input.value.ptr<float>(r);
        float* valid = input.valid.ptr<float>(r);
        const uchar* keep = valid_resized.ptr<uchar>(r);
        for (int c = 0; c < size; ++c) {
            const bool ok = (keep[c] != 0) && std::isfinite(value[c]);
            valid[c] = ok ? 1.0f : 0.0f;
            // The training images store the value in 8 bits, so round it the same way here
            value[c] = ok ? static_cast<float>(std::nearbyint(value[c] * 127.0f) / 127.0) : 0.0f;
        }
    }
    return input;
}

} // namespace

SurfaceInput MakeSurfaceInput(const cv::Mat& raw_gray_crop, float radius, int size) {
    return MakeSurfaceInputImpl(raw_gray_crop, radius, size, /*normalized_dog=*/false, kGlareLevel);
}

SurfaceInput MakeSurfaceInputNormalized(const cv::Mat& raw_gray_crop, float radius, int size) {
    return MakeSurfaceInputImpl(raw_gray_crop, radius, size, /*normalized_dog=*/true, kGlareLevelNormalized);
}

cv::Matx33d EulerToMatrix(double x_deg, double y_deg, double z_deg) {
    const double to_rad = CV_PI / 180.0;
    const double x = -x_deg * to_rad;
    const double y = y_deg * to_rad;
    const double z = z_deg * to_rad;
    const cv::Matx33d rx(1, 0, 0,
                         0, std::cos(x), -std::sin(x),
                         0, std::sin(x), std::cos(x));
    const cv::Matx33d ry(std::cos(y), 0, std::sin(y),
                         0, 1, 0,
                         -std::sin(y), 0, std::cos(y));
    const cv::Matx33d rz(std::cos(z), -std::sin(z), 0,
                         std::sin(z), std::cos(z), 0,
                         0, 0, 1);
    return rz * ry * rx;
}

cv::Vec3d MatrixToEuler(const cv::Matx33d& R) {
    const double sy = std::min(1.0, std::max(-1.0, -R(2, 0)));
    const double y_rad = std::asin(sy);

    double x_neg_rad, z_rad;
    if (std::abs(std::cos(y_rad)) > 1e-6) {
        x_neg_rad = std::atan2(R(2, 1), R(2, 2));
        z_rad = std::atan2(R(1, 0), R(0, 0));
    } else {
        x_neg_rad = 0.0;
        z_rad = std::atan2(-R(0, 1), R(1, 1));
    }

    const double to_deg = 180.0 / CV_PI;
    return cv::Vec3d(-x_neg_rad * to_deg, y_rad * to_deg, z_rad * to_deg);
}

namespace {

double GeodesicAngleDeg(const cv::Matx33d& a, const cv::Matx33d& b) {
    // trace(a^T * b) = sum_ij a(i,j) * b(i,j)
    double tr = 0.0;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            tr += a(r, c) * b(r, c);
        }
    }
    const double cos_theta = std::clamp(0.5 * (tr - 1.0), -1.0, 1.0);
    return std::acos(cos_theta) * (180.0 / CV_PI);
}

ValidSurfacePointsSoA BuildValidPointsSoA(const SurfaceInput& b, float& radius_out, float& center_out, int stride = 1) {
    const int size = b.value.rows;
    center_out = size / 2.0f;
    radius_out = center_out / kCropPadding;
    const float usable_sq = kUsableRadius * kUsableRadius;
    const int step = std::max(1, stride);

    ValidSurfacePointsSoA pb{};
    const size_t cap = static_cast<size_t>(size / step + 1) * static_cast<size_t>(size / step + 1);
    pb.x.reserve(cap);
    pb.y.reserve(cap);
    pb.z.reserve(cap);
    pb.val.reserve(cap);
    for (int r = 0; r < size; r += step) {
        const float* value = b.value.ptr<float>(r);
        const float* valid = b.valid.ptr<float>(r);
        const float x = (r - center_out) / radius_out;
        for (int c = 0; c < size; c += step) {
            const float y = (c - center_out) / radius_out;
            const float rr = x * x + y * y;
            if (rr > usable_sq) continue;
            ++pb.total_usable;
            if (valid[c] > 0.9f) {
                pb.x.push_back(x);
                pb.y.push_back(y);
                pb.z.push_back(std::sqrt(1.0f - rr));
                pb.val.push_back(value[c]);
            }
        }
    }
    return pb;
}

cv::Matx33d RefineRotationPrepared(const float* a_val_ptr,
                                   const float* a_valid_ptr,
                                   int a_rows,
                                   int a_cols,
                                   const ValidSurfacePointsSoA& pb,
                                   float radius,
                                   float center,
                                   const cv::Matx33d& start,
                                   float* match_score) {
    cv::Matx33d best = start;
    float best_score = -1.0f;
    const float passes[2][2] = { { kSearchHalfWidthDeg, kCoarseStepDeg }, { kFineHalfWidthDeg, kFineStepDeg } };
    for (const auto& pass : passes) {
        const cv::Matx33d base = best;
        const int steps = (int)std::lround(pass[0] / pass[1]);
        const int span = 2 * steps + 1;
        const int total_cands = span * span * span;
        const double step_deg = (double)pass[1];

        std::vector<float> scores(static_cast<size_t>(total_cands), -2.0f);
        std::vector<cv::Matx33d> cands(static_cast<size_t>(total_cands));

        // Evaluate all independent grid candidates in parallel; select deterministically in
        // identical (ix, iy, iz) lexicographic order afterward so results are thread-count invariant.
        #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
        #endif
        for (int idx = 0; idx < total_cands; ++idx) {
            const int ix = (idx / (span * span)) - steps;
            const int rem = idx % (span * span);
            const int iy = (rem / span) - steps;
            const int iz = (rem % span) - steps;
            const cv::Matx33d candidate =
                RotationVectorToMatrix(ix * step_deg, iy * step_deg, iz * step_deg) * base;
            cands[static_cast<size_t>(idx)] = candidate;
            scores[static_cast<size_t>(idx)] = MatchScoreFast(
                a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, candidate, radius, center);
        }

        float pass_score = -2.0f;
        for (int idx = 0; idx < total_cands; ++idx) {
            if (scores[static_cast<size_t>(idx)] > pass_score) {
                pass_score = scores[static_cast<size_t>(idx)];
                best = cands[static_cast<size_t>(idx)];
            }
        }
        best_score = pass_score;
    }

    if (match_score != nullptr) {
        *match_score = best_score;
    }
    return best;
}

} // namespace

cv::Matx33d RefineRotation(const SurfaceInput& a, const SurfaceInput& b,
                           const cv::Matx33d& start, float* match_score) {
    float radius = 0.0f;
    float center = 0.0f;
    const ValidSurfacePointsSoA pb = BuildValidPointsSoA(b, radius, center);

    cv::Mat a_val_c = a.value.isContinuous() ? a.value : a.value.clone();
    cv::Mat a_valid_c = a.valid.isContinuous() ? a.valid : a.valid.clone();
    return RefineRotationPrepared(
        a_val_c.ptr<float>(0), a_valid_c.ptr<float>(0),
        a_val_c.rows, a_val_c.cols, pb, radius, center, start, match_score);
}

WideSearchResult SearchRotationWide(const SurfaceInput& a, const SurfaceInput& b,
                                    double z_min_deg,
                                    double z_max_deg,
                                    double xy_max_deg,
                                    float min_score,
                                    float min_margin,
                                    const cv::Matx33d* extra_seed) {
    WideSearchResult out{};
    if (a.value.empty() || b.value.empty() || a.value.rows != b.value.rows) {
        return out;
    }

    float radius = 0.0f;
    float center = 0.0f;
    const ValidSurfacePointsSoA pb = BuildValidPointsSoA(b, radius, center, 1);
    const ValidSurfacePointsSoA pb_coarse = BuildValidPointsSoA(b, radius, center, 2);
    if (pb.val.empty() || pb.total_usable == 0 || pb_coarse.val.empty()) {
        return out;
    }

    cv::Mat a_val_c = a.value.isContinuous() ? a.value : a.value.clone();
    cv::Mat a_valid_c = a.valid.isContinuous() ? a.valid : a.valid.clone();
    const float* a_val_ptr = a_val_c.ptr<float>(0);
    const float* a_valid_ptr = a_valid_c.ptr<float>(0);
    const int a_rows = a_val_c.rows;
    const int a_cols = a_val_c.cols;

    // Fine 6-deg Z / 8-deg XY asymmetric coarse scan on unblurred stride-2 surface points
    // (default [-24, +108] deg Z x [-24, +24] deg XY => 23 x 7 x 7 = 1,127 coarse poses).
    constexpr double kZStepDeg = 6.0;
    constexpr double kXYStepDeg = 8.0;
    const std::vector<v4::Vec3d> euler_grid = v4::BuildWideSearchCoarseEulerGridDeg(
        z_min_deg, z_max_deg, xy_max_deg, kZStepDeg, kXYStepDeg);
    if (euler_grid.empty()) {
        return out;
    }
    const int total_coarse = static_cast<int>(euler_grid.size());

    std::vector<cv::Matx33d> coarse_R(static_cast<size_t>(total_coarse));
    std::vector<float> coarse_scores(static_cast<size_t>(total_coarse), -2.0f);

    #ifdef _OPENMP
    #pragma omp parallel for schedule(static)
    #endif
    for (int idx = 0; idx < total_coarse; ++idx) {
        const v4::Vec3d& e = euler_grid[static_cast<size_t>(idx)];
        const cv::Matx33d R = EulerToMatrix(e[0], e[1], e[2]);
        coarse_R[static_cast<size_t>(idx)] = R;
        coarse_scores[static_cast<size_t>(idx)] = MatchScoreFast(
            a_val_ptr, a_valid_ptr, a_rows, a_cols, pb_coarse, R, radius, center);
    }

    // Deterministic descending sort by (score desc, idx asc).
    std::vector<int> order(static_cast<size_t>(total_coarse));
    for (int i = 0; i < total_coarse; ++i) order[static_cast<size_t>(i)] = i;
    std::sort(order.begin(), order.end(), [&](int lhs, int rhs) {
        const float sl = coarse_scores[static_cast<size_t>(lhs)];
        const float sr = coarse_scores[static_cast<size_t>(rhs)];
        if (sl != sr) return sl > sr;
        return lhs < rhs;
    });

    // Select up to 8 separated coarse seeds (>= 12 deg <= kDistinctPeakDeg=15 deg) so
    // close competing basins in [15..22) deg are never hidden from uniqueness checks.
    constexpr size_t kMaxCoarseSeeds = 8u;
    constexpr size_t kDefaultRefinedSeeds = 2u;
    constexpr size_t kExtraRefinedDistinct = 2u;
    constexpr double kCoarseSeedSepDeg = 12.0;
    constexpr double kDistinctPeakDeg = 15.0;
    std::vector<int> seed_indices;
    seed_indices.reserve(kMaxCoarseSeeds);
    for (int idx : order) {
        if (coarse_scores[static_cast<size_t>(idx)] <= -1.0f) break;
        bool distinct = true;
        for (int chosen : seed_indices) {
            if (GeodesicAngleDeg(coarse_R[static_cast<size_t>(idx)],
                                 coarse_R[static_cast<size_t>(chosen)]) < kCoarseSeedSepDeg) {
                distinct = false;
                break;
            }
        }
        if (distinct) {
            seed_indices.push_back(idx);
            if (seed_indices.size() >= kMaxCoarseSeeds) break;
        }
    }
    if (seed_indices.empty()) {
        return out;
    }

    auto to_mat3 = [](const cv::Matx33d& m) -> v4::Mat3d {
        v4::Mat3d r{};
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                r[static_cast<size_t>(row)][static_cast<size_t>(col)] = m(row, col);
        return r;
    };
    auto to_cv_mat = [](const v4::Mat3d& m) -> cv::Matx33d {
        cv::Matx33d r = cv::Matx33d::eye();
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                r(row, col) = m[static_cast<size_t>(row)][static_cast<size_t>(col)];
        return r;
    };

    std::vector<v4::WidePeakCandidate> refined_peaks;
    refined_peaks.reserve(kDefaultRefinedSeeds + kExtraRefinedDistinct + (extra_seed ? 1u : 0u));
    const size_t n_base_refine = std::min(kDefaultRefinedSeeds, seed_indices.size());
    for (size_t i = 0; i < n_base_refine; ++i) {
        const int sidx = seed_indices[i];
        float sc = -1.0f;
        const cv::Matx33d Rref = RefineRotationPrepared(
            a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, radius, center,
            coarse_R[static_cast<size_t>(sidx)], &sc);
        refined_peaks.push_back(v4::WidePeakCandidate{to_mat3(Rref), sc, false});
    }
    if (extra_seed != nullptr) {
        out.used_extra_seed = true;
        float sc = -1.0f;
        const cv::Matx33d Rref = RefineRotationPrepared(
            a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, radius, center,
            *extra_seed, &sc);
        refined_peaks.push_back(v4::WidePeakCandidate{to_mat3(Rref), sc, true});
    }

    // Refine up to 2 extra coarse competitors >= kDistinctPeakDeg from the strongest initial peak.
    cv::Matx33d top_cv = cv::Matx33d::eye();
    float top_sc = -2.0f;
    for (const auto& rp : refined_peaks) {
        if (rp.score > top_sc) {
            top_sc = rp.score;
            top_cv = to_cv_mat(rp.R);
        }
    }
    size_t extra_refined = 0;
    for (size_t i = n_base_refine; i < seed_indices.size() && extra_refined < kExtraRefinedDistinct; ++i) {
        const int sidx = seed_indices[i];
        if (GeodesicAngleDeg(top_cv, coarse_R[static_cast<size_t>(sidx)]) >= kDistinctPeakDeg) {
            float sc = -1.0f;
            const cv::Matx33d Rref = RefineRotationPrepared(
                a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, radius, center,
                coarse_R[static_cast<size_t>(sidx)], &sc);
            refined_peaks.push_back(v4::WidePeakCandidate{to_mat3(Rref), sc, false});
            ++extra_refined;
        }
    }

    // Evaluate top full-res coarse cells >= kDistinctPeakDeg from top peak as unrefined competitors.
    std::vector<v4::WidePeakCandidate> coarse_competitors;
    for (int idx : order) {
        if (GeodesicAngleDeg(top_cv, coarse_R[static_cast<size_t>(idx)]) >= kDistinctPeakDeg) {
            const float full_sc = MatchScoreFast(
                a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, coarse_R[static_cast<size_t>(idx)], radius, center);
            coarse_competitors.push_back(v4::WidePeakCandidate{to_mat3(coarse_R[static_cast<size_t>(idx)]), full_sc, false});
            if (coarse_competitors.size() >= 8u) break;
        }
    }

    const v4::WideUniquenessResult uniq = v4::EvaluateWidePeakUniqueness(
        refined_peaks, coarse_competitors, min_score, min_margin, kDistinctPeakDeg);

    out.R = to_cv_mat(uniq.best_R);
    out.best_score = uniq.best_score;
    out.second_best_score = uniq.second_best_score;
    out.peak_margin = uniq.peak_margin;
    out.unique_lock = uniq.unique_lock;
    out.distinct_competitors_evaluated = uniq.distinct_competitors_evaluated;
    out.winner_from_extra_seed = uniq.winner_from_extra_seed;

    // Expose sorted refined peaks for downstream Tier-2 multi-interval hypothesis seeding.
    out.top_peaks.reserve(refined_peaks.size());
    for (const auto& rp : refined_peaks) {
        if (std::isfinite(rp.score) && rp.score > -1.0f) {
            out.top_peaks.push_back(PeakCandidate{to_cv_mat(rp.R), rp.score, rp.is_extra_seed});
        }
    }
    std::sort(out.top_peaks.begin(), out.top_peaks.end(),
              [](const PeakCandidate& lhs, const PeakCandidate& rhs) { return lhs.score > rhs.score; });
    return out;
}

WideSearchResult EvaluateCandidateWideUniqueness(const SurfaceInput& a, const SurfaceInput& b,
                                                 const cv::Matx33d& candidate_R,
                                                 float candidate_score,
                                                 double z_min_deg,
                                                 double z_max_deg,
                                                 double xy_max_deg,
                                                 float min_score,
                                                 float min_margin) {
    WideSearchResult out{};
    out.R = candidate_R;
    out.best_score = candidate_score;
    if (a.value.empty() || b.value.empty() || a.value.rows != b.value.rows ||
        !std::isfinite(candidate_score)) {
        return out;
    }

    float radius = 0.0f;
    float center = 0.0f;
    const ValidSurfacePointsSoA pb = BuildValidPointsSoA(b, radius, center, 1);
    const ValidSurfacePointsSoA pb_coarse = BuildValidPointsSoA(b, radius, center, 2);
    if (pb.val.empty() || pb.total_usable == 0 || pb_coarse.val.empty()) {
        return out;
    }

    cv::Mat a_val_c = a.value.isContinuous() ? a.value : a.value.clone();
    cv::Mat a_valid_c = a.valid.isContinuous() ? a.valid : a.valid.clone();
    const float* a_val_ptr = a_val_c.ptr<float>(0);
    const float* a_valid_ptr = a_valid_c.ptr<float>(0);
    const int a_rows = a_val_c.rows;
    const int a_cols = a_val_c.cols;

    constexpr double kZStepDeg = 6.0;
    constexpr double kXYStepDeg = 8.0;
    constexpr double kCoarseSeedSepDeg = 12.0;
    constexpr double kDistinctPeakDeg = 15.0;
    const std::vector<v4::Vec3d> euler_grid = v4::BuildWideSearchCoarseEulerGridDeg(
        z_min_deg, z_max_deg, xy_max_deg, kZStepDeg, kXYStepDeg);
    if (euler_grid.empty()) {
        return out;
    }
    const int total_coarse = static_cast<int>(euler_grid.size());

    std::vector<cv::Matx33d> coarse_R(static_cast<size_t>(total_coarse));
    std::vector<float> coarse_scores(static_cast<size_t>(total_coarse), -2.0f);

    #ifdef _OPENMP
    #pragma omp parallel for schedule(static)
    #endif
    for (int idx = 0; idx < total_coarse; ++idx) {
        const v4::Vec3d& e = euler_grid[static_cast<size_t>(idx)];
        const cv::Matx33d R = EulerToMatrix(e[0], e[1], e[2]);
        coarse_R[static_cast<size_t>(idx)] = R;
        coarse_scores[static_cast<size_t>(idx)] = MatchScoreFast(
            a_val_ptr, a_valid_ptr, a_rows, a_cols, pb_coarse, R, radius, center);
    }

    std::vector<int> order(static_cast<size_t>(total_coarse));
    for (int i = 0; i < total_coarse; ++i) order[static_cast<size_t>(i)] = i;
    std::sort(order.begin(), order.end(), [&](int lhs, int rhs) {
        const float sl = coarse_scores[static_cast<size_t>(lhs)];
        const float sr = coarse_scores[static_cast<size_t>(rhs)];
        if (sl != sr) return sl > sr;
        return lhs < rhs;
    });

    auto to_mat3 = [](const cv::Matx33d& m) -> v4::Mat3d {
        v4::Mat3d r{};
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                r[static_cast<size_t>(row)][static_cast<size_t>(col)] = m(row, col);
        return r;
    };
    auto to_cv_mat = [](const v4::Mat3d& m) -> cv::Matx33d {
        cv::Matx33d r = cv::Matx33d::eye();
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                r(row, col) = m[static_cast<size_t>(row)][static_cast<size_t>(col)];
        return r;
    };

    // Refine up to 2 top distinct coarse competitors >= 15 deg away from candidate_R.
    std::vector<v4::WidePeakCandidate> refined_peaks;
    refined_peaks.reserve(3u);
    refined_peaks.push_back(v4::WidePeakCandidate{to_mat3(candidate_R), candidate_score, true});

    std::vector<int> comp_seeds;
    for (int idx : order) {
        if (coarse_scores[static_cast<size_t>(idx)] <= -1.0f) break;
        if (GeodesicAngleDeg(candidate_R, coarse_R[static_cast<size_t>(idx)]) < kDistinctPeakDeg) {
            continue;
        }
        bool distinct = true;
        for (int chosen : comp_seeds) {
            if (GeodesicAngleDeg(coarse_R[static_cast<size_t>(idx)],
                                 coarse_R[static_cast<size_t>(chosen)]) < kCoarseSeedSepDeg) {
                distinct = false;
                break;
            }
        }
        if (distinct) {
            comp_seeds.push_back(idx);
            float sc = -1.0f;
            const cv::Matx33d Rref = RefineRotationPrepared(
                a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, radius, center,
                coarse_R[static_cast<size_t>(idx)], &sc);
            if (GeodesicAngleDeg(candidate_R, Rref) >= kDistinctPeakDeg) {
                refined_peaks.push_back(v4::WidePeakCandidate{to_mat3(Rref), sc, false});
            }
            if (comp_seeds.size() >= 2u) break;
        }
    }

    // Evaluate up to 8 top full-res coarse competitors >= 15 deg away from candidate_R.
    std::vector<v4::WidePeakCandidate> coarse_competitors;
    for (int idx : order) {
        if (GeodesicAngleDeg(candidate_R, coarse_R[static_cast<size_t>(idx)]) >= kDistinctPeakDeg) {
            const float full_sc = MatchScoreFast(
                a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, coarse_R[static_cast<size_t>(idx)], radius, center);
            coarse_competitors.push_back(
                v4::WidePeakCandidate{to_mat3(coarse_R[static_cast<size_t>(idx)]), full_sc, false});
            if (coarse_competitors.size() >= 8u) break;
        }
    }

    const v4::WideUniquenessResult uniq = v4::EvaluateWidePeakUniqueness(
        refined_peaks, coarse_competitors, min_score, min_margin, kDistinctPeakDeg);

    const cv::Matx33d best_cv = to_cv_mat(uniq.best_R);
    out.used_extra_seed = true;
    if (GeodesicAngleDeg(best_cv, candidate_R) < kDistinctPeakDeg) {
        out.R = candidate_R;
        out.best_score = candidate_score;
        out.second_best_score = uniq.second_best_score;
        out.peak_margin = (uniq.distinct_competitors_evaluated > 0)
            ? (candidate_score - uniq.second_best_score)
            : 0.0f;
        out.distinct_competitors_evaluated = uniq.distinct_competitors_evaluated;
        out.winner_from_extra_seed = true;
        out.unique_lock = (out.distinct_competitors_evaluated > 0) &&
                          std::isfinite(out.best_score) && out.best_score >= min_score &&
                          std::isfinite(out.peak_margin) && out.peak_margin >= min_margin;
    } else {
        // A distinct competitor scored higher than candidate_R -> non-unique (margin <= 0).
        out.R = candidate_R;
        out.best_score = candidate_score;
        out.second_best_score = uniq.best_score;
        out.peak_margin = candidate_score - uniq.best_score;
        out.distinct_competitors_evaluated = std::max(1, uniq.distinct_competitors_evaluated);
        out.winner_from_extra_seed = false;
        out.unique_lock = false;
    }
    return out;
}

std::vector<float> EvaluateRotationScores(const SurfaceInput& a, const SurfaceInput& b,
                                          const std::vector<cv::Matx33d>& rotations) {
    std::vector<float> scores(rotations.size(), -1.0f);
    if (rotations.empty() || a.value.empty() || b.value.empty() || a.value.rows != b.value.rows) {
        return scores;
    }
    float radius = 0.0f;
    float center = 0.0f;
    const ValidSurfacePointsSoA pb = BuildValidPointsSoA(b, radius, center, 1);
    if (pb.val.empty() || pb.total_usable == 0) {
        return scores;
    }
    cv::Mat a_val_c = a.value.isContinuous() ? a.value : a.value.clone();
    cv::Mat a_valid_c = a.valid.isContinuous() ? a.valid : a.valid.clone();
    const float* a_val_ptr = a_val_c.ptr<float>(0);
    const float* a_valid_ptr = a_valid_c.ptr<float>(0);
    const int a_rows = a_val_c.rows;
    const int a_cols = a_val_c.cols;

    const int n = static_cast<int>(rotations.size());
    #ifdef _OPENMP
    #pragma omp parallel for schedule(static)
    #endif
    for (int i = 0; i < n; ++i) {
        scores[static_cast<size_t>(i)] = MatchScoreFast(
            a_val_ptr, a_valid_ptr, a_rows, a_cols, pb, rotations[static_cast<size_t>(i)], radius, center);
    }
    return scores;
}

} // namespace spin_surface
} // namespace golf_sim
