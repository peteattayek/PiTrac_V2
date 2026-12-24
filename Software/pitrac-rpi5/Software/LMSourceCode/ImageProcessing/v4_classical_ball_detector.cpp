/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_classical_ball_detector.cpp -- Hardened st >= 2 classical strobe_bg
 * ball detector (Hybrid mode) with exposure-ratio unsaturated BG subtraction,
 * T3.1/T3.3 ball-size morphological band-pass fallback on saturated BG, and
 * overlap-safe st == 2 directional-open strobe_bg.
 */

#include "v4_classical_ball_detector.hpp"
#include "v4_ball_refiner.hpp"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <limits>
#include <map>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace golf_sim::v4 {

namespace {

constexpr double kGolfBallRadiusM = 0.021335;
constexpr double kPi = 3.14159265358979323846;

// Fast 2x2 box-averaged Y12P unpack straight into (W/2) x (H/2) raw 12-bit float
// (without pedestal subtraction) plus optional 2x2 max for saturation detection.
bool UnpackRaw12To2xRaw(
    const RawFrame& frame,
    cv::Mat& avg_2x,
    cv::Mat* max_2x_out,
    float sat_thresh_raw12,
    size_t* sat_count_out) {
    if (!HasValidRaw12(frame) || frame.width < 4u || frame.height < 4u ||
        (frame.width % 2u) != 0u || (frame.height % 2u) != 0u) {
        avg_2x.release();
        if (max_2x_out) max_2x_out->release();
        if (sat_count_out) *sat_count_out = 0u;
        return false;
    }
    const int W = static_cast<int>(frame.width);
    const int H = static_cast<int>(frame.height);
    const int W2 = W / 2;
    const int H2 = H / 2;
    const size_t row_bytes = (static_cast<size_t>(W) * 3u) / 2u;
    if (frame.raw12_tight.size() < static_cast<size_t>(H) * row_bytes) {
        avg_2x.release();
        if (max_2x_out) max_2x_out->release();
        if (sat_count_out) *sat_count_out = 0u;
        return false;
    }
    avg_2x.create(H2, W2, CV_32FC1);
    if (max_2x_out) max_2x_out->create(H2, W2, CV_32FC1);

    size_t sat_total = 0u;
    const int sat_int = static_cast<int>(std::ceil(sat_thresh_raw12));

    #ifdef _OPENMP
    #pragma omp parallel for schedule(static) reduction(+:sat_total)
    #endif
    for (int y2 = 0; y2 < H2; ++y2) {
        const uint8_t* p_even = frame.raw12_tight.data() + static_cast<size_t>(2 * y2) * row_bytes;
        const uint8_t* p_odd  = frame.raw12_tight.data() + static_cast<size_t>(2 * y2 + 1) * row_bytes;
        float* dst = avg_2x.ptr<float>(y2);
        float* mdst = max_2x_out ? max_2x_out->ptr<float>(y2) : nullptr;
        size_t row_sat = 0u;
        for (int x2 = 0; x2 < W2; ++x2) {
            const int a0 = (static_cast<int>(p_even[0]) << 4) | (p_even[2] & 0x0F);
            const int a1 = (static_cast<int>(p_even[1]) << 4) | ((p_even[2] >> 4) & 0x0F);
            const int b0 = (static_cast<int>(p_odd[0]) << 4)  | (p_odd[2] & 0x0F);
            const int b1 = (static_cast<int>(p_odd[1]) << 4)  | ((p_odd[2] >> 4) & 0x0F);
            dst[x2] = 0.25f * static_cast<float>(a0 + a1 + b0 + b1);
            if (mdst) {
                const int mx = std::max(std::max(a0, a1), std::max(b0, b1));
                mdst[x2] = static_cast<float>(mx);
                if (mx >= sat_int) ++row_sat;
            }
            p_even += 3;
            p_odd += 3;
        }
        sat_total += row_sat;
    }
    if (sat_count_out) *sat_count_out = sat_total;
    return true;
}

// Sensor-agnostic hardware black-level estimator for shorter-exposure frames (0 < r < 1):
// On ambient pixels, f_raw - r * bg_raw = (1 - r) * bl + strobe_turf (>= (1 - r) * bl),
// so the 5th percentile on unsaturated pixels recovers true hardware black level without
// pedestal12 inflation in direct sunlight.
float EstimateTrueBlackLevel(
    const cv::Mat& f_raw,
    const cv::Mat& f_max,
    const cv::Mat& bg_raw,
    const cv::Mat& bg_max,
    float r,
    float sat_thresh,
    float fallback_ped) {
    if (r <= 1e-4f || r >= 0.999f) return fallback_ped;
    const int H2 = f_raw.rows;
    const int W2 = f_raw.cols;
    std::vector<float> samples;
    samples.reserve(static_cast<size_t>((H2 / 4 + 1) * (W2 / 4 + 1)));
    for (int y = 0; y < H2; y += 4) {
        const float* fr = f_raw.ptr<float>(y);
        const float* fm = f_max.ptr<float>(y);
        const float* br = bg_raw.ptr<float>(y);
        const float* bm = bg_max.ptr<float>(y);
        for (int x = 0; x < W2; x += 4) {
            if (bm[x] < sat_thresh && fm[x] < sat_thresh) {
                samples.push_back(fr[x] - r * br[x]);
            }
        }
    }
    if (samples.size() < 64u) return fallback_ped;
    const size_t idx = std::min(samples.size() - 1u, samples.size() / 20u);  // 5th percentile
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(idx), samples.end());
    const float bl = samples[idx] / (1.0f - r);
    return std::clamp(bl, 0.0f, std::min(4095.0f, fallback_ped));
}

// Sensor-agnostic hardware black-level estimator for longer-exposure frames (sk > 1,
// e.g., FW 1.86 outdoor f0 where hold0_us > hold_rest_us):
// On mutually unsaturated pixels, sk * bg_raw - f_raw = (sk - 1) * bl - S_strobe.
// Since S_strobe >= 0 on illuminated areas and ~0 across most of the frame, median p50
// recovers true hardware black level without amplifying (pedestal12 - bl_true) by (sk - 1).
float EstimateTrueBlackLevelScaleGt1(
    const cv::Mat& f_raw,
    const cv::Mat& f_max,
    const cv::Mat& bg_raw,
    const cv::Mat& bg_max,
    float sk,
    float sat_thresh,
    float fallback_bl) {
    const float upper_bl = std::clamp(fallback_bl, 0.0f, 4095.0f);
    if (sk <= 1.001f) return upper_bl;
    const int H2 = f_raw.rows;
    const int W2 = f_raw.cols;
    std::vector<float> samples;
    samples.reserve(static_cast<size_t>((H2 / 4 + 1) * (W2 / 4 + 1)));
    for (int y = 0; y < H2; y += 4) {
        const float* fr = f_raw.ptr<float>(y);
        const float* fm = f_max.ptr<float>(y);
        const float* br = bg_raw.ptr<float>(y);
        const float* bm = bg_max.ptr<float>(y);
        for (int x = 0; x < W2; x += 4) {
            if (bm[x] < sat_thresh && fm[x] < sat_thresh) {
                samples.push_back(sk * br[x] - fr[x]);
            }
        }
    }
    if (samples.size() < 64u) return upper_bl;
    const size_t idx = samples.size() / 2u;  // median p50
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(idx), samples.end());
    const float bl = samples[idx] / (sk - 1.0f);
    return std::clamp(bl, 0.0f, upper_bl);
}

// T3.1 / T3.3 ball-size morphological band-pass on a 2x-binned image:
//   O_small(I) - O_large(I)
// where O_large is computed at 4x downsampled from full-res (2x down from 2x)
// and bilinearly upsampled back to 2x before subtraction.
void ComputeT3BandPass2x(
    const cv::Mat& img_2x,
    int small_diam_2x,
    int large_diam_4x,
    cv::Mat& bp_out) {
    const int W2 = img_2x.cols;
    const int H2 = img_2x.rows;
    const int sw = std::max(1, W2 / 2);
    const int sh = std::max(1, H2 / 2);
    const int k_lg = std::max(5, large_diam_4x | 1);

    cv::Mat sm, bg_lg, bg_up;
    cv::resize(img_2x, sm, cv::Size(sw, sh), 0, 0, cv::INTER_AREA);
    const cv::Mat se_lg = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(k_lg, k_lg));
    cv::morphologyEx(sm, bg_lg, cv::MORPH_OPEN, se_lg);
    cv::resize(bg_lg, bg_up, cv::Size(W2, H2), 0, 0, cv::INTER_LINEAR);

    cv::Mat o_sm;
    if (small_diam_2x >= 3) {
        const int k_sm = small_diam_2x | 1;
        const cv::Mat se_sm = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(k_sm, k_sm));
        cv::morphologyEx(img_2x, o_sm, cv::MORPH_OPEN, se_sm);
    } else {
        o_sm = img_2x;
    }

    bp_out.create(H2, W2, CV_32FC1);
    #ifdef _OPENMP
    #pragma omp parallel for schedule(static)
    #endif
    for (int y = 0; y < H2; ++y) {
        const float* s_row = o_sm.ptr<float>(y);
        const float* b_row = bg_up.ptr<float>(y);
        float* d_row = bp_out.ptr<float>(y);
        for (int x = 0; x < W2; ++x) {
            const float v = s_row[x] - b_row[x];
            d_row[x] = v > 0.0f ? v : 0.0f;
        }
    }
}

void ComputeClean2xFramesForCam(
    const JoinedShotBundle& raw_bundle,
    CameraRole role,
    const std::vector<uint8_t>& strobe_frames,
    const std::map<uint8_t, float>& frame_energy,
    const ClassicalDetectorConfig& cfg,
    std::vector<cv::Mat>& clean_out,
    bool* has_bg_sat_out = nullptr) {

    const size_t n_st = strobe_frames.size();
    clean_out.assign(n_st, cv::Mat{});
    if (has_bg_sat_out) *has_bg_sat_out = false;
    if (n_st < 2u || !raw_bundle.HasBgFrame()) return;

    const uint8_t bg_idx = *raw_bundle.BgFrameIndex();
    const RawFrame* bg_f = raw_bundle.GetCamFrame(role, bg_idx);
    if (!bg_f || !HasValidRaw12(*bg_f)) return;

    const uint32_t hold0_us = raw_bundle.report ? raw_bundle.report->hold0_us : 0u;
    const uint32_t hold_rest_us = raw_bundle.report ? raw_bundle.report->hold_rest_us : 0u;

    cv::Mat bg_raw, bg_max;
    size_t bg_sat_count = 0u;
    if (!UnpackRaw12To2xRaw(*bg_f, bg_raw, &bg_max, cfg.bg_sat_thresh_raw12, &bg_sat_count)) return;
    if (has_bg_sat_out) *has_bg_sat_out = (bg_sat_count > 0u);
    const int W2 = bg_raw.cols;
    const int H2 = bg_raw.rows;
    const float bg_ped = static_cast<float>(bg_f->pedestal12);

    std::vector<cv::Mat> D(n_st);
    std::vector<float> E(n_st, 1.0f);
    std::vector<size_t> single_non_f0;

    for (size_t si = 0; si < n_st; ++si) {
        const uint8_t fi = strobe_frames[si];
        const RawFrame* f = raw_bundle.GetCamFrame(role, fi);
        if (!f || !HasValidRaw12(*f) || f->width != bg_f->width || f->height != bg_f->height) return;

        const float sk = static_cast<float>(ComputeBgSubtractionScaleRaw(fi, hold0_us, hold_rest_us, 25.0));

        cv::Mat f_raw, f_max;
        size_t f_sat_count = 0u;
        const bool need_f_max = (bg_sat_count > 0u) || (sk > 1.001f);
        if (!UnpackRaw12To2xRaw(*f, f_raw, need_f_max ? &f_max : nullptr,
                                cfg.bg_sat_thresh_raw12, need_f_max ? &f_sat_count : nullptr)) {
            return;
        }

        auto it = frame_energy.find(fi);
        E[si] = (it != frame_energy.end() && it->second > 0.0f) ? it->second : 1.0f;
        if (fi != 0u && std::abs(E[si] - 1.0f) < 1e-3f) {
            single_non_f0.push_back(si);
        }

        D[si].create(H2, W2, CV_32FC1);
        const float f_ped = static_cast<float>(f->pedestal12);

        if (sk > 1.001f) {
            // Branch 5 (SW v1.87.1 / FW 1.86 outdoor longer f0 exposure, hold0_us > hold_rest_us):
            // - Estimate true hardware black level on mutually unsaturated pixels so
            //   (pedestal12 - bl_true) is never amplified by (sk - 1) into a fake floor.
            // - Distinguish predicted ambient saturation (amb_sat) from bright strobe-lit
            //   ball highlights clipping f0 over unsaturated ambient.
            // - Zero dilated amb_sat && (f_max >= sat_thr) direct-sun/sky halos, apply
            //   exact sk-scaled subtraction on !amb_sat pixels, and lazily fall back to
            //   T3.1/T3.3 band-pass with adaptive p50/p90 floor on transient amb_sat && !mask pixels.
            const float sat_thr = cfg.bg_sat_thresh_raw12;
            const float fallback_bl = std::clamp(std::min(f_ped, bg_ped), 0.0f, 4095.0f);
            const float bl = EstimateTrueBlackLevelScaleGt1(
                f_raw, f_max, bg_raw, bg_max, sk, sat_thr, fallback_bl);

            auto is_amb_sat = [sat_thr, bl, sk](float bm) -> bool {
                return (bm >= sat_thr) || (bl + sk * std::max(0.0f, bm - bl) >= sat_thr);
            };

            cv::Mat amb_sat_mask(H2, W2, CV_8UC1, cv::Scalar(0));
            bool has_amb_sat_mask = false;
            if (f_sat_count > 0u) {
                for (int y = 0; y < H2; ++y) {
                    const float* fm = f_max.ptr<float>(y);
                    const float* bm = bg_max.ptr<float>(y);
                    uint8_t* sm = amb_sat_mask.ptr<uint8_t>(y);
                    for (int x = 0; x < W2; ++x) {
                        if (fm[x] >= sat_thr && is_amb_sat(bm[x])) {
                            sm[x] = 255u;
                            has_amb_sat_mask = true;
                        }
                    }
                }
                if (has_amb_sat_mask) {
                    const cv::Mat se_sun = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(21, 21));
                    cv::dilate(amb_sat_mask, amb_sat_mask, se_sun);
                }
            }

            bool has_unsat_in_amb_sat = false;
            bool has_any_amb_sat = has_amb_sat_mask;
            for (int y = 0; y < H2 && !has_unsat_in_amb_sat; ++y) {
                const float* bm = bg_max.ptr<float>(y);
                const uint8_t* sm = amb_sat_mask.ptr<uint8_t>(y);
                for (int x = 0; x < W2; ++x) {
                    if (is_amb_sat(bm[x])) {
                        has_any_amb_sat = true;
                        if (sm[x] == 0u) {
                            has_unsat_in_amb_sat = true;
                            break;
                        }
                    }
                }
            }
            if (has_bg_sat_out && has_any_amb_sat) *has_bg_sat_out = true;

            cv::Mat bp_fallback;
            float bp_sat_floor = 0.0f;
            if (has_unsat_in_amb_sat) {
                cv::Mat i0(H2, W2, CV_32FC1);
                #ifdef _OPENMP
                #pragma omp parallel for schedule(static)
                #endif
                for (int y = 0; y < H2; ++y) {
                    const float* fr = f_raw.ptr<float>(y);
                    float* dst = i0.ptr<float>(y);
                    for (int x = 0; x < W2; ++x) {
                        const float v = fr[x] - bl;
                        dst[x] = v > 0.0f ? v : 0.0f;
                    }
                }
                ComputeT3BandPass2x(i0, cfg.t3_small_diam_2x, cfg.t3_large_diam_4x, bp_fallback);
                std::vector<float> bp_sat_vals;
                const size_t total_stride4 =
                    static_cast<size_t>((H2 + 3) / 4) * static_cast<size_t>((W2 + 3) / 4);
                bp_sat_vals.reserve(total_stride4);
                for (int y = 0; y < H2; y += 4) {
                    const float* bm = bg_max.ptr<float>(y);
                    const uint8_t* sm = amb_sat_mask.ptr<uint8_t>(y);
                    const float* bp = bp_fallback.ptr<float>(y);
                    for (int x = 0; x < W2; x += 4) {
                        if (is_amb_sat(bm[x]) && sm[x] == 0u) {
                            bp_sat_vals.push_back(bp[x]);
                        }
                    }
                }
                if (bp_sat_vals.size() >= 64u) {
                    const size_t pct_num = (bp_sat_vals.size() * 4u >= total_stride4) ? 90u : 50u;
                    const size_t idx = std::min(bp_sat_vals.size() - 1u, (bp_sat_vals.size() * pct_num) / 100u);
                    std::nth_element(bp_sat_vals.begin(),
                                     bp_sat_vals.begin() + static_cast<std::ptrdiff_t>(idx),
                                     bp_sat_vals.end());
                    bp_sat_floor = bp_sat_vals[idx];
                }
            }

            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                const float* fr = f_raw.ptr<float>(y);
                const float* br = bg_raw.ptr<float>(y);
                const float* bm = bg_max.ptr<float>(y);
                const uint8_t* sm = amb_sat_mask.ptr<uint8_t>(y);
                const float* bp = has_unsat_in_amb_sat ? bp_fallback.ptr<float>(y) : nullptr;
                float* dr = D[si].ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    if (sm[x] != 0u) {
                        dr[x] = 0.0f;
                    } else if (!is_amb_sat(bm[x])) {
                        const float bv = br[x] - bl;
                        const float v = (fr[x] - bl) - sk * (bv > 0.0f ? bv : 0.0f);
                        dr[x] = v > 0.0f ? v : 0.0f;
                    } else if (bp != nullptr) {
                        const float v = bp[x] - bp_sat_floor;
                        dr[x] = v > 0.0f ? v : 0.0f;
                    } else {
                        dr[x] = 0.0f;
                    }
                }
            }
        } else if (bg_sat_count == 0u) {
            // Unsaturated BG (all indoor shots & unsaturated matched-exposure outdoor shots):
            // exact pedestal-removed exposure-ratio subtraction removes both ambient and
            // per-frame dark/strobe-haze offset without inflating f1's background floor.
            // Keep v1.87's unit cap in the (1, 1.001] tolerance band too.
            const float legacy_sk = std::min(sk, 1.0f);
            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                const float* fr = f_raw.ptr<float>(y);
                const float* br = bg_raw.ptr<float>(y);
                float* dr = D[si].ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    const float bv = br[x] - bg_ped;
                    const float v = (fr[x] - f_ped) - legacy_sk * (bv > 0.0f ? bv : 0.0f);
                    dr[x] = v > 0.0f ? v : 0.0f;
                }
            }
        } else if (sk >= 0.999f) {
            // D010: Outdoor matched exposure with saturated BG patches (f1..fN & FW 1.86 Outdoor mode):
            // - On unsaturated BG pixels (bg_max < sat_thr): exact matched-exposure (f_raw - bg_raw) - dc
            //   where hardware black level cancels identically.
            // - On saturated BG pixels (bg_max >= sat_thr): never trust clipped BG; zero dilated
            //   direct-sun glare halos (f_max >= sat_thr) and engage T3.1/T3.3 ball-size band-pass
            //   where f itself is unsaturated (recovering strobe-lit balls over saturated BG patches).
            const float sat_thr = cfg.bg_sat_thresh_raw12;
            std::vector<float> diffs;
            diffs.reserve(static_cast<size_t>((H2 / 4 + 1) * (W2 / 4 + 1)));
            for (int y = 0; y < H2; y += 4) {
                const float* fr = f_raw.ptr<float>(y);
                const float* fm = f_max.ptr<float>(y);
                const float* br = bg_raw.ptr<float>(y);
                const float* bm = bg_max.ptr<float>(y);
                for (int x = 0; x < W2; x += 4) {
                    if (bm[x] < sat_thr && fm[x] < sat_thr) {
                        diffs.push_back(fr[x] - br[x]);
                    }
                }
            }
            float dc = 0.0f;
            if (diffs.size() >= 64u) {
                const size_t idx = std::min(diffs.size() - 1u, diffs.size() / 20u);
                std::nth_element(diffs.begin(), diffs.begin() + static_cast<std::ptrdiff_t>(idx), diffs.end());
                dc = std::max(0.0f, diffs[idx]);
            }

            cv::Mat f_sat_mask(H2, W2, CV_8UC1, cv::Scalar(0));
            if (f_sat_count > 0u) {
                for (int y = 0; y < H2; ++y) {
                    const float* fm = f_max.ptr<float>(y);
                    uint8_t* sm = f_sat_mask.ptr<uint8_t>(y);
                    for (int x = 0; x < W2; ++x) {
                        if (fm[x] >= sat_thr) sm[x] = 255u;
                    }
                }
                const cv::Mat se_sun = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(21, 21));
                cv::dilate(f_sat_mask, f_sat_mask, se_sun);
            }

            // Check whether any saturated-BG pixels remain unsaturated in f (avoid paying
            // T3.1 band-pass cost when f saturates the exact same sun disk as BG).
            bool has_unsat_in_sat_bg = false;
            for (int y = 0; y < H2 && !has_unsat_in_sat_bg; ++y) {
                const float* bm = bg_max.ptr<float>(y);
                const uint8_t* sm = f_sat_mask.ptr<uint8_t>(y);
                for (int x = 0; x < W2; ++x) {
                    if (bm[x] >= sat_thr && sm[x] == 0u) {
                        has_unsat_in_sat_bg = true;
                        break;
                    }
                }
            }

            cv::Mat bp_fallback;
            float bp_sat_floor = 0.0f;
            if (has_unsat_in_sat_bg) {
                // O_small(f_raw) - O_large(f_raw) is shift-invariant (cancels uniform black level
                // without risking pedestal12 over-subtraction in direct sunlight).
                ComputeT3BandPass2x(f_raw, cfg.t3_small_diam_2x, cfg.t3_large_diam_4x, bp_fallback);
                std::vector<float> bp_sat_vals;
                const size_t total_stride4 =
                    static_cast<size_t>((H2 + 3) / 4) * static_cast<size_t>((W2 + 3) / 4);
                bp_sat_vals.reserve(total_stride4);
                for (int y = 0; y < H2; y += 4) {
                    const float* bm = bg_max.ptr<float>(y);
                    const uint8_t* sm = f_sat_mask.ptr<uint8_t>(y);
                    const float* bp = bp_fallback.ptr<float>(y);
                    for (int x = 0; x < W2; x += 4) {
                        if (bm[x] >= sat_thr && sm[x] == 0u) {
                            bp_sat_vals.push_back(bp[x]);
                        }
                    }
                }
                if (bp_sat_vals.size() >= 64u) {
                    // Use p90 only when a large fraction (>= 25%) of the frame is unsat-in-satBG
                    // (e.g. cloud/sky shift); use median on smaller localized saturated BG patches
                    // so a real ball occupying > 5% of the patch is never self-subtracted.
                    const size_t pct_num = (bp_sat_vals.size() * 4u >= total_stride4) ? 90u : 50u;
                    const size_t idx = std::min(bp_sat_vals.size() - 1u, (bp_sat_vals.size() * pct_num) / 100u);
                    std::nth_element(bp_sat_vals.begin(),
                                     bp_sat_vals.begin() + static_cast<std::ptrdiff_t>(idx),
                                     bp_sat_vals.end());
                    bp_sat_floor = bp_sat_vals[idx];
                }
            }

            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                const float* fr = f_raw.ptr<float>(y);
                const float* br = bg_raw.ptr<float>(y);
                const float* bm = bg_max.ptr<float>(y);
                const uint8_t* sm = f_sat_mask.ptr<uint8_t>(y);
                const float* bp = has_unsat_in_sat_bg ? bp_fallback.ptr<float>(y) : nullptr;
                float* dr = D[si].ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    if (bm[x] >= sat_thr) {
                        if (sm[x] != 0u || !bp) {
                            dr[x] = 0.0f;
                        } else {
                            const float v = bp[x] - bp_sat_floor;
                            dr[x] = v > 0.0f ? v : 0.0f;
                        }
                    } else {
                        const float v = (fr[x] - br[x]) - dc;
                        dr[x] = v > 0.0f ? v : 0.0f;
                    }
                }
            }
        } else if (sk > 1e-4f) {
            // Outdoor shorter exposure (e.g., f0 with hold0 < hold_rest) with saturated BG:
            // use sensor-agnostic true hardware black level on unsaturated BG pixels, and
            // T3.1/T3.3 ball-size band-pass (floor-subtracted by its saturated-region p95
            // and masked around dilated direct-sun-disk glare halos) on saturated BG pixels.
            const float sat_thr = cfg.bg_sat_thresh_raw12;
            const float bl = EstimateTrueBlackLevel(f_raw, f_max, bg_raw, bg_max, sk, sat_thr, f_ped);

            // Build dilated direct-sun saturation mask on f0 (prevents sun-disk glare halos
            // from forming fake ring blobs in T3.1 band-pass).
            cv::Mat f_sat_mask(H2, W2, CV_8UC1, cv::Scalar(0));
            if (f_sat_count > 0u) {
                for (int y = 0; y < H2; ++y) {
                    const float* fm = f_max.ptr<float>(y);
                    uint8_t* sm = f_sat_mask.ptr<uint8_t>(y);
                    for (int x = 0; x < W2; ++x) {
                        if (fm[x] >= sat_thr) sm[x] = 255u;
                    }
                }
                const cv::Mat se_sun = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(21, 21));
                cv::dilate(f_sat_mask, f_sat_mask, se_sun);
            }

            cv::Mat i0(H2, W2, CV_32FC1);
            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                const float* fr = f_raw.ptr<float>(y);
                float* dst = i0.ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    const float v = fr[x] - bl;
                    dst[x] = v > 0.0f ? v : 0.0f;
                }
            }
            cv::Mat bp_fallback;
            ComputeT3BandPass2x(i0, cfg.t3_small_diam_2x, cfg.t3_large_diam_4x, bp_fallback);

            // Estimate outdoor sunlit clutter floor inside the saturated-BG band-pass region
            // so stationary bright sunlit sky/buildings do not flood low-threshold seeds.
            std::vector<float> bp_sat_vals;
            bp_sat_vals.reserve(static_cast<size_t>((H2 / 4 + 1) * (W2 / 4 + 1)));
            for (int y = 0; y < H2; y += 4) {
                const float* bm = bg_max.ptr<float>(y);
                const uint8_t* sm = f_sat_mask.ptr<uint8_t>(y);
                const float* bp = bp_fallback.ptr<float>(y);
                for (int x = 0; x < W2; x += 4) {
                    if (bm[x] >= sat_thr && sm[x] == 0u) {
                        bp_sat_vals.push_back(bp[x]);
                    }
                }
            }
            float bp_sat_floor = 0.0f;
            if (bp_sat_vals.size() >= 64u) {
                const size_t idx = std::min(bp_sat_vals.size() - 1u, (bp_sat_vals.size() * 95u) / 100u);
                std::nth_element(bp_sat_vals.begin(),
                                 bp_sat_vals.begin() + static_cast<std::ptrdiff_t>(idx),
                                 bp_sat_vals.end());
                bp_sat_floor = bp_sat_vals[idx];
            }

            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                const float* fr = f_raw.ptr<float>(y);
                const float* br = bg_raw.ptr<float>(y);
                const float* bm = bg_max.ptr<float>(y);
                const uint8_t* sm = f_sat_mask.ptr<uint8_t>(y);
                const float* bp = bp_fallback.ptr<float>(y);
                float* dr = D[si].ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    if (bm[x] >= sat_thr) {
                        if (sm[x] != 0u) {
                            dr[x] = 0.0f;
                        } else {
                            const float v = bp[x] - bp_sat_floor;
                            dr[x] = v > 0.0f ? v : 0.0f;
                        }
                    } else {
                        const float bv = br[x] - bl;
                        const float v = (fr[x] - bl) - sk * (bv > 0.0f ? bv : 0.0f);
                        dr[x] = v > 0.0f ? v : 0.0f;
                    }
                }
            }
        } else {
            // sk == 0 (no hold ratio for f0): pedestal subtract only.
            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                const float* fr = f_raw.ptr<float>(y);
                float* dr = D[si].ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    const float v = fr[x] - f_ped;
                    dr[x] = v > 0.0f ? v : 0.0f;
                }
            }
        }
    }

    cv::Mat sbg(H2, W2, CV_32FC1, cv::Scalar(0.0f));
    if (single_non_f0.size() >= 3u) {
        const size_t M = single_non_f0.size();
        std::vector<const float*> ptrs(M);
        #ifdef _OPENMP
        #pragma omp parallel firstprivate(ptrs)
        #endif
        {
            std::vector<float> buf(M);
            #ifdef _OPENMP
            #pragma omp for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                for (size_t m = 0; m < M; ++m) ptrs[m] = D[single_non_f0[m]].ptr<float>(y);
                float* sb = sbg.ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    for (size_t m = 0; m < M; ++m) buf[m] = ptrs[m][x];
                    if (M == 3u) {
                        float a = buf[0], b = buf[1], c = buf[2];
                        if (a > b) std::swap(a, b);
                        if (b > c) std::swap(b, c);
                        if (a > b) std::swap(a, b);
                        sb[x] = b;
                    } else {
                        const size_t mid = M / 2u;
                        std::nth_element(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(mid), buf.end());
                        if ((M & 1u) != 0u) {
                            sb[x] = buf[mid];
                        } else {
                            const float lo = *std::max_element(
                                buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(mid));
                            sb[x] = 0.5f * (lo + buf[mid]);
                        }
                    }
                }
            }
        }
    } else if (n_st >= 3u) {
        // Overlap-safe >=3-frame minimum across energy-normalized strobe frames
        // (e.g., st == 3 where f2 is disjoint from f0 and f1).
        std::vector<float> inv_e(n_st, 1.0f);
        for (size_t si = 0; si < n_st; ++si) {
            inv_e[si] = 1.0f / E[si];
        }
        std::vector<const float*> ptrs(n_st);
        #ifdef _OPENMP
        #pragma omp parallel firstprivate(ptrs)
        #endif
        {
            #ifdef _OPENMP
            #pragma omp for schedule(static)
            #endif
            for (int y = 0; y < H2; ++y) {
                for (size_t si = 0; si < n_st; ++si) ptrs[si] = D[si].ptr<float>(y);
                float* sb = sbg.ptr<float>(y);
                for (int x = 0; x < W2; ++x) {
                    float mval = ptrs[0][x] * inv_e[0];
                    for (size_t si = 1; si < n_st; ++si) {
                        const float v = ptrs[si][x] * inv_e[si];
                        if (v < mval) mval = v;
                    }
                    sb[x] = mval;
                }
            }
        }
    } else {
        // Localized-Overlap st == 2 strobe_bg:
        // On pf=[0,0,1,1,1], M = min(D0/E0, D1/E1) is exact stationary strobe background
        // across ~99.4% of the image (including under p0, p3, p4) and is contaminated ONLY
        // inside the single compact p1 ∩ p2 overlap disk. Detect that compact bump via
        // M - O_HV(M) (and asymmetric per-flash energy ratio when E0 != E1), replacing M
        // with O_HV(M) ONLY inside the dilated overlap mask while keeping exact M elsewhere.
        const float inv0 = 1.0f / E[0];
        const float inv1 = 1.0f / E[1];
        cv::Mat M(H2, W2, CV_32FC1);
        #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
        #endif
        for (int y = 0; y < H2; ++y) {
            const float* r0 = D[0].ptr<float>(y);
            const float* r1 = D[1].ptr<float>(y);
            float* mp = M.ptr<float>(y);
            for (int x = 0; x < W2; ++x) {
                mp[x] = std::min(r0[x] * inv0, r1[x] * inv1);
            }
        }

        const int sw = std::max(1, W2 / 2);
        const int sh = std::max(1, H2 / 2);
        const int L = std::max(7, cfg.dir_open_len_4x | 1);
        cv::Mat sm, op_h, op_v, op_dir, op_up;
        cv::resize(M, sm, cv::Size(sw, sh), 0, 0, cv::INTER_AREA);
        cv::morphologyEx(sm, op_h, cv::MORPH_OPEN,
                         cv::getStructuringElement(cv::MORPH_RECT, cv::Size(L, 1)));
        cv::morphologyEx(sm, op_v, cv::MORPH_OPEN,
                         cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, L)));
        cv::max(op_h, op_v, op_dir);
        if (cfg.dir_open_use_diagonals) {
            const int Ld = std::max(5, static_cast<int>(std::lround(L * 0.72)) | 1);
            cv::Mat kd1 = cv::Mat::eye(Ld, Ld, CV_8UC1);
            cv::Mat kd2(Ld, Ld, CV_8UC1, cv::Scalar(0));
            for (int i = 0; i < Ld; ++i) kd2.at<uint8_t>(i, Ld - 1 - i) = 1u;
            cv::Mat op_d1, op_d2;
            cv::morphologyEx(sm, op_d1, cv::MORPH_OPEN, kd1);
            cv::morphologyEx(sm, op_d2, cv::MORPH_OPEN, kd2);
            cv::max(op_dir, op_d1, op_dir);
            cv::max(op_dir, op_d2, op_dir);
        }
        cv::resize(op_dir, op_up, cv::Size(W2, H2), 0, 0, cv::INTER_LINEAR);
        cv::min(M, op_up, op_up);

        const float bump_thr = cfg.st2_overlap_bump_raw12;
        const bool e0_lt_e1 = (E[0] < E[1] - 0.1f);
        const bool e1_lt_e0 = (E[1] < E[0] - 0.1f);
        cv::Mat ov_mask(H2, W2, CV_8UC1);
        #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
        #endif
        for (int y = 0; y < H2; ++y) {
            const float* mp = M.ptr<float>(y);
            const float* op = op_up.ptr<float>(y);
            const float* r0 = D[0].ptr<float>(y);
            const float* r1 = D[1].ptr<float>(y);
            uint8_t* om = ov_mask.ptr<uint8_t>(y);
            for (int x = 0; x < W2; ++x) {
                bool is_ov = ((mp[x] - op[x]) >= bump_thr);
                if (is_ov) {
                    const float n0 = r0[x] * inv0;
                    const float n1 = r1[x] * inv1;
                    if (e0_lt_e1)      is_ov = (n0 > 1.12f * n1);
                    else if (e1_lt_e0) is_ov = (n1 > 1.12f * n0);
                }
                om[x] = is_ov ? 255u : 0u;
            }
        }
        const cv::Mat se_open = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(9, 9));
        cv::morphologyEx(ov_mask, ov_mask, cv::MORPH_OPEN, se_open);
        // Dilate generously at 4x downsampled (23x23 ellipse => +-46 px full-res, <0.05 ms)
        // so the localized O_HV patch smoothly covers the entire p1 U p2 pair without
        // slicing either ball's limb, while leaving ~97-98% of the frame (incl. p0, p3, p4)
        // on exact M = min(D0/E0, D1/E1).
        cv::Mat ov_sm;
        cv::resize(ov_mask, ov_sm, cv::Size(sw, sh), 0, 0, cv::INTER_AREA);
        cv::threshold(ov_sm, ov_sm, 1.0, 255.0, cv::THRESH_BINARY);
        const cv::Mat se_dil_4x = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(23, 23));
        cv::dilate(ov_sm, ov_sm, se_dil_4x);
        cv::resize(ov_sm, ov_mask, cv::Size(W2, H2), 0, 0, cv::INTER_NEAREST);

        #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
        #endif
        for (int y = 0; y < H2; ++y) {
            const float* mp = M.ptr<float>(y);
            const float* op = op_up.ptr<float>(y);
            const uint8_t* om = ov_mask.ptr<uint8_t>(y);
            float* sb = sbg.ptr<float>(y);
            for (int x = 0; x < W2; ++x) {
                sb[x] = (om[x] != 0u) ? op[x] : mp[x];
            }
        }
    }

    for (size_t si = 0; si < n_st; ++si) {
        clean_out[si].create(H2, W2, CV_32FC1);
        const float ek = E[si];
        #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
        #endif
        for (int y = 0; y < H2; ++y) {
            const float* dr = D[si].ptr<float>(y);
            const float* sb = sbg.ptr<float>(y);
            float* cl = clean_out[si].ptr<float>(y);
            for (int x = 0; x < W2; ++x) {
                const float v = dr[x] - ek * sb[x];
                cl[x] = v > 0.0f ? v : 0.0f;
            }
        }
        if (cfg.enable_white_tophat) {
            const int sw = std::max(1, W2 / 4);
            const int sh = std::max(1, H2 / 4);
            cv::Mat sm, op, op_up;
            cv::resize(clean_out[si], sm, cv::Size(sw, sh), 0, 0, cv::INTER_AREA);
            cv::morphologyEx(sm, op, cv::MORPH_OPEN,
                             cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(21, 21)));
            cv::resize(op, op_up, cv::Size(W2, H2), 0, 0, cv::INTER_LINEAR);
            cv::subtract(clean_out[si], op_up, clean_out[si]);
            cv::max(clean_out[si], 0.0f, clean_out[si]);
        }
    }
}

inline float SampleBilinearF(const cv::Mat& img, double x, double y) {
    const int W = img.cols;
    const int H = img.rows;
    const double xc = std::clamp(x, 0.0, static_cast<double>(W - 1));
    const double yc = std::clamp(y, 0.0, static_cast<double>(H - 1));
    const int x0 = static_cast<int>(std::floor(xc));
    const int y0 = static_cast<int>(std::floor(yc));
    const int x1 = std::min(W - 1, x0 + 1);
    const int y1 = std::min(H - 1, y0 + 1);
    const float fx = static_cast<float>(xc - x0);
    const float fy = static_cast<float>(yc - y0);
    const float* r0 = img.ptr<float>(y0);
    const float* r1 = img.ptr<float>(y1);
    return (1.0f - fy) * ((1.0f - fx) * r0[x0] + fx * r0[x1]) +
           fy * ((1.0f - fx) * r1[x0] + fx * r1[x1]);
}

// Weighted Kasa algebraic circle fit with Huber IRLS so shadowed terminator points
// and minor reflection lobes do not pull the fit off the outer ball silhouette.
bool FitCircleRobust(
    const std::vector<cv::Point2d>& pts,
    double init_cx, double init_cy, double init_r,
    double& out_cx, double& out_cy, double& out_r,
    double& out_rms, double& out_inlier_frac) {

    if (pts.size() < 8u) {
        out_cx = init_cx;
        out_cy = init_cy;
        out_r = init_r;
        out_rms = 0.0;
        out_inlier_frac = 1.0;
        return false;
    }

    double cx = init_cx;
    double cy = init_cy;
    double rad = init_r;
    std::vector<double> w(pts.size(), 1.0);

    for (int iter = 0; iter < 5; ++iter) {
        if (iter > 0) {
            const double huber = std::max(0.75, 0.035 * rad);
            for (size_t i = 0; i < pts.size(); ++i) {
                const double ares = std::abs(std::hypot(pts[i].x - cx, pts[i].y - cy) - rad);
                w[i] = (ares <= huber) ? 1.0 : (huber / ares);
            }
        }
        double s_xx = 0.0, s_xy = 0.0, s_x1 = 0.0, s_yy = 0.0, s_y1 = 0.0, s_11 = 0.0;
        double b_x = 0.0, b_y = 0.0, b_1 = 0.0;
        for (size_t i = 0; i < pts.size(); ++i) {
            const double x = pts[i].x - init_cx;
            const double y = pts[i].y - init_cy;
            const double z = x * x + y * y;
            const double wi = w[i];
            s_xx += wi * x * x; s_xy += wi * x * y; s_x1 += wi * x;
            s_yy += wi * y * y; s_y1 += wi * y; s_11 += wi;
            b_x += wi * x * z; b_y += wi * y * z; b_1 += wi * z;
        }
        cv::Matx33d A(2.0 * s_xx, 2.0 * s_xy, s_x1,
                      2.0 * s_xy, 2.0 * s_yy, s_y1,
                      2.0 * s_x1, 2.0 * s_y1, s_11);
        cv::Vec3d rhs(b_x, b_y, b_1);
        cv::Vec3d sol;
        if (!cv::solve(A, rhs, sol, cv::DECOMP_SVD)) return false;
        const double dcx = sol[0];
        const double dcy = sol[1];
        const double cval = sol[2];
        const double r2 = cval + dcx * dcx + dcy * dcy;
        if (!std::isfinite(r2) || r2 <= 4.0) return false;
        cx = init_cx + dcx;
        cy = init_cy + dcy;
        rad = std::sqrt(r2);
    }

    const double inl_thr = std::max(2.0, 0.12 * rad);
    double sum_sq = 0.0;
    int inl = 0;
    for (const auto& p : pts) {
        const double res = std::abs(std::hypot(p.x - cx, p.y - cy) - rad);
        if (res <= inl_thr) {
            sum_sq += res * res;
            ++inl;
        }
    }
    out_cx = cx;
    out_cy = cy;
    out_r = rad;
    out_inlier_frac = static_cast<double>(inl) / static_cast<double>(pts.size());
    out_rms = (inl > 0) ? std::sqrt(sum_sq / static_cast<double>(inl)) : 99.0;
    return true;
}

struct Seed2x {
    double cx = 0.0;
    double cy = 0.0;
    double r = 0.0;
    float med_raw12 = 0.0f;
    bool from_high = false;
    bool touches_border = false;
    double bb_width = 0.0;
    double bb_height = 0.0;
};

void ExtractThresholdSeeds(
    const cv::Mat& clean_2x,
    float thresh,
    bool is_high_pass,
    double r_min_2x,
    double r_max_2x,
    const ClassicalDetectorConfig& cfg,
    std::vector<Seed2x>& seeds_out) {

    const int W2 = clean_2x.cols;
    const int H2 = clean_2x.rows;

    cv::Mat mask(H2, W2, CV_8UC1);
    for (int y = 0; y < H2; ++y) {
        const float* cl = clean_2x.ptr<float>(y);
        uint8_t* mk = mask.ptr<uint8_t>(y);
        for (int x = 0; x < W2; ++x) {
            mk[x] = (cl[x] >= thresh) ? 255u : 0u;
        }
    }

    const cv::Mat se5 = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5));
    cv::morphologyEx(mask, mask, cv::MORPH_OPEN, se5);
    cv::morphologyEx(mask, mask, cv::MORPH_CLOSE, se5);

    std::vector<std::vector<cv::Point>> ext_contours;
    cv::findContours(mask, ext_contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_NONE);
    if (ext_contours.empty()) return;

    const double base_min_area = (is_high_pass ? 0.25 : 0.42) * kPi * r_min_2x * r_min_2x;
    const double border_min_area = 0.22 * kPi * r_min_2x * r_min_2x;
    const cv::Mat se7 = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7));

    for (size_t ci = 0; ci < ext_contours.size(); ++ci) {
        const auto& cnt = ext_contours[ci];
        const cv::Rect bb = cv::boundingRect(cnt);
        const bool touches_border =
            (bb.x <= 2 || bb.x + bb.width >= W2 - 2 || bb.y <= 2 || bb.y + bb.height >= H2 - 2);
        const double area = cv::contourArea(cnt);
        const double min_area = touches_border ? border_min_area : base_min_area;
        if (area < min_area) continue;
        if (touches_border) {
            if (std::max(bb.width, bb.height) < static_cast<int>(1.05 * r_min_2x) ||
                std::min(bb.width, bb.height) < static_cast<int>(0.50 * r_min_2x)) {
                continue;
            }
        } else {
            if (bb.width < static_cast<int>(1.05 * r_min_2x) ||
                bb.height < static_cast<int>(1.05 * r_min_2x)) {
                continue;
            }
        }

        const int pad = 2;
        cv::Mat roi(bb.height + 2 * pad, bb.width + 2 * pad, CV_8UC1, cv::Scalar(0));
        cv::drawContours(roi, ext_contours, static_cast<int>(ci), cv::Scalar(255),
                         cv::FILLED, 8, cv::noArray(), INT_MAX, cv::Point(-bb.x + pad, -bb.y + pad));

        cv::Mat dt, dt_s, dt_dil;
        cv::distanceTransform(roi, dt, cv::DIST_L2, 5);
        cv::GaussianBlur(dt, dt_s, cv::Size(3, 3), 0.6);
        cv::dilate(dt_s, dt_dil, se7);

        struct Pk { double x, y, r; };
        std::vector<Pk> raw_pks;
        const double min_dt = touches_border
            ? ((is_high_pass ? 0.42 : 0.48) * r_min_2x)
            : ((is_high_pass ? 0.55 : 0.72) * r_min_2x);
        const double max_dt = 1.18 * r_max_2x;
        for (int y = pad; y < bb.height + pad; ++y) {
            const float* d_raw = dt.ptr<float>(y);
            const float* d_sm  = dt_s.ptr<float>(y);
            const float* d_dl  = dt_dil.ptr<float>(y);
            for (int x = pad; x < bb.width + pad; ++x) {
                if (d_raw[x] >= min_dt && d_raw[x] <= max_dt && d_sm[x] >= d_dl[x] - 1e-4f) {
                    raw_pks.push_back(Pk{
                        static_cast<double>(bb.x + x - pad),
                        static_cast<double>(bb.y + y - pad),
                        static_cast<double>(d_raw[x])});
                }
            }
        }
        if (raw_pks.empty()) continue;

        std::sort(raw_pks.begin(), raw_pks.end(), [](const Pk& a, const Pk& b) { return a.r > b.r; });
        std::vector<Pk> peaks;
        for (const auto& pk : raw_pks) {
            bool dup = false;
            for (const auto& kept : peaks) {
                if (std::hypot(pk.x - kept.x, pk.y - kept.y) < 0.62 * std::min(pk.r, kept.r)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) peaks.push_back(pk);
        }

        std::vector<cv::Point2d> all_cpts;
        all_cpts.reserve(cnt.size());
        for (const auto& pt : cnt) {
            if (pt.x <= 1 || pt.x >= W2 - 2 || pt.y <= 1 || pt.y >= H2 - 2) continue;
            all_cpts.emplace_back(static_cast<double>(pt.x), static_cast<double>(pt.y));
        }

        const bool isolated = (peaks.size() == 1u);
        if (isolated) {
            const double asp = static_cast<double>(std::max(bb.width, bb.height)) /
                               static_cast<double>(std::max(1, std::min(bb.width, bb.height)));
            const double max_asp = touches_border
                ? static_cast<double>(cfg.max_border_aspect)
                : (is_high_pass ? 1.85 : static_cast<double>(cfg.max_isolated_aspect));
            if (asp > max_asp) continue;
        }

        const float eff_min_disk_fill = touches_border
            ? std::min(cfg.min_disk_fill, cfg.min_border_disk_fill)
            : cfg.min_disk_fill;

        std::vector<float> inner_vals;
        for (size_t pi = 0; pi < peaks.size(); ++pi) {
            const Pk& pk = peaks[pi];
            inner_vals.clear();
            int fill_hits = 0, fill_tot = 0;
            const int ir = static_cast<int>(std::ceil(0.85 * pk.r));
            const double r70_sq = (0.70 * pk.r) * (0.70 * pk.r);
            const double r85_sq = (0.85 * pk.r) * (0.85 * pk.r);
            const int y0 = std::max(0, static_cast<int>(std::floor(pk.y)) - ir);
            const int y1 = std::min(H2 - 1, static_cast<int>(std::ceil(pk.y)) + ir);
            const int x0 = std::max(0, static_cast<int>(std::floor(pk.x)) - ir);
            const int x1 = std::min(W2 - 1, static_cast<int>(std::ceil(pk.x)) + ir);
            for (int y = y0; y <= y1; ++y) {
                const float* cl = clean_2x.ptr<float>(y);
                const uint8_t* mk = mask.ptr<uint8_t>(y);
                const double dy = static_cast<double>(y) - pk.y;
                for (int x = x0; x <= x1; ++x) {
                    const double dx = static_cast<double>(x) - pk.x;
                    const double d2 = dx * dx + dy * dy;
                    if (d2 <= r85_sq) {
                        ++fill_tot;
                        if (mk[x] != 0u) ++fill_hits;
                        if (d2 <= r70_sq) inner_vals.push_back(cl[x]);
                    }
                }
            }
            if (fill_tot == 0 || inner_vals.empty()) continue;
            if (static_cast<float>(fill_hits) / static_cast<float>(fill_tot) < eff_min_disk_fill) continue;
            const size_t mid = inner_vals.size() / 2u;
            std::nth_element(inner_vals.begin(), inner_vals.begin() + static_cast<std::ptrdiff_t>(mid), inner_vals.end());
            const float med_raw12 = inner_vals[mid];
            if (med_raw12 < cfg.ball_min_med_raw12) continue;

            std::vector<cv::Point2d> my_pts;
            my_pts.reserve(all_cpts.size());
            const double max_self_dist = touches_border ? (2.10 * pk.r) : (1.50 * pk.r);
            for (const auto& pt : all_cpts) {
                const double d_self = std::hypot(pt.x - pk.x, pt.y - pk.y);
                if (d_self < 0.62 * pk.r || d_self > max_self_dist) continue;
                bool occluded = false;
                for (size_t pj = 0; pj < peaks.size(); ++pj) {
                    if (pj == pi) continue;
                    const double d_other = std::hypot(pt.x - peaks[pj].x, pt.y - peaks[pj].y);
                    if (d_other < d_self || d_other < 1.03 * peaks[pj].r) {
                        occluded = true;
                        break;
                    }
                }
                if (!occluded) my_pts.push_back(pt);
            }

            double cx2 = pk.x, cy2 = pk.y, r2 = pk.r;
            double fit_rms = 0.0, fit_inl = 1.0;
            const size_t min_fit_pts = touches_border ? 10u : 12u;
            if (my_pts.size() >= min_fit_pts) {
                const bool ok = FitCircleRobust(my_pts, pk.x, pk.y, pk.r, cx2, cy2, r2, fit_rms, fit_inl);
                const double max_shift = touches_border ? (0.75 * r2) : (0.38 * pk.r);
                const bool bad_fit = !ok ||
                    r2 < (is_high_pass ? 0.60 : 0.78) * r_min_2x || r2 > 1.20 * r_max_2x ||
                    std::hypot(cx2 - pk.x, cy2 - pk.y) > max_shift ||
                    fit_rms > cfg.max_fit_rms_2x || fit_inl < cfg.min_inlier_frac;
                if (bad_fit) {
                    if (isolated || my_pts.size() >= 30u) continue;
                    cx2 = pk.x; cy2 = pk.y; r2 = pk.r;
                }
            } else if (isolated) {
                continue;
            }

            if (isolated) {
                const double ar = area / (kPi * r2 * r2);
                const double min_ar = touches_border ? cfg.min_border_area_ratio : 0.50;
                if (ar < min_ar || ar > 1.45) continue;
            }
            seeds_out.push_back(Seed2x{
                cx2, cy2, r2, med_raw12, is_high_pass, touches_border,
                static_cast<double>(bb.width), static_cast<double>(bb.height),
            });
        }
    }
}

bool RefineSeedRadialOnClean2x(
    const cv::Mat& clean_2x,
    const Seed2x& seed,
    const std::vector<Seed2x>& all_seeds,
    size_t self_idx,
    double r_min_2x,
    double r_max_2x,
    bool refine_all_seeds,
    float min_limb_thr,
    double& out_cx, double& out_cy, double& out_r) {

    if (!refine_all_seeds && !seed.from_high) return false;
    if (seed.touches_border && !seed.from_high) return false;

    const int W2 = clean_2x.cols;
    const int H2 = clean_2x.rows;
    const int n_rays = 36;
    const double r_lo = std::max(seed.from_high ? (0.72 * seed.r) : (0.76 * seed.r), 0.70 * r_min_2x);
    const double r_hi = std::min(seed.from_high ? (1.38 * seed.r) : (1.14 * seed.r), 1.18 * r_max_2x);
    std::vector<cv::Point2d> edge_pts;
    edge_pts.reserve(n_rays);

    for (int ri = 0; ri < n_rays; ++ri) {
        const double ang = (2.0 * kPi * ri) / n_rays;
        const double ca = std::cos(ang), sa = std::sin(ang);
        bool blocked = false;
        for (size_t oj = 0; oj < all_seeds.size(); ++oj) {
            if (oj == self_idx) continue;
            const double px = seed.cx + seed.r * ca;
            const double py = seed.cy + seed.r * sa;
            if (std::hypot(px - all_seeds[oj].cx, py - all_seeds[oj].cy) < 1.05 * all_seeds[oj].r) {
                blocked = true;
                break;
            }
        }
        if (blocked) continue;

        const float core_ref = std::max(60.0f, seed.med_raw12);
        const float limb_thr = std::max(min_limb_thr, (seed.from_high ? 0.18f : 0.20f) * core_ref);
        double best_r = -1.0;
        for (double rr = r_hi; rr >= r_lo; rr -= 0.5) {
            const double x_in  = seed.cx + (rr - 1.0) * ca;
            const double y_in  = seed.cy + (rr - 1.0) * sa;
            const double x_in2 = seed.cx + (rr - 3.0) * ca;
            const double y_in2 = seed.cy + (rr - 3.0) * sa;
            const double x_out = seed.cx + (rr + 1.0) * ca;
            const double y_out = seed.cy + (rr + 1.0) * sa;
            if (x_out < 1.0 || x_out >= W2 - 2.0 || y_out < 1.0 || y_out >= H2 - 2.0) continue;
            const float v_in  = SampleBilinearF(clean_2x, x_in, y_in);
            const float v_in2 = SampleBilinearF(clean_2x, x_in2, y_in2);
            const float v_out = SampleBilinearF(clean_2x, x_out, y_out);
            const float v_mid = SampleBilinearF(clean_2x, seed.cx + rr * ca, seed.cy + rr * sa);
            if (v_in >= limb_thr && v_in2 >= limb_thr && (v_in - v_out) >= 10.0f && v_mid >= 0.5f * limb_thr) {
                double pk_r = rr;
                float pk_g = v_in - v_out;
                for (double dr = -1.5; dr <= 1.5; dr += 0.5) {
                    const double rt = rr + dr;
                    if (rt < r_lo || rt > r_hi) continue;
                    const float gt = SampleBilinearF(clean_2x, seed.cx + (rt - 1.0) * ca, seed.cy + (rt - 1.0) * sa) -
                                     SampleBilinearF(clean_2x, seed.cx + (rt + 1.0) * ca, seed.cy + (rt + 1.0) * sa);
                    if (gt > pk_g) { pk_g = gt; pk_r = rt; }
                }
                best_r = pk_r;
                break;
            }
        }
        if (best_r > 0.0) {
            edge_pts.emplace_back(seed.cx + best_r * ca, seed.cy + best_r * sa);
        }
    }
    const size_t min_rays = seed.touches_border ? 8u : 12u;
    if (edge_pts.size() < min_rays) return false;
    double cx = 0.0, cy = 0.0, rad = 0.0, rms = 0.0, inl = 0.0;
    const double init_r = seed.from_high ? (seed.r * 1.08) : (seed.r * 1.03);
    if (!FitCircleRobust(edge_pts, seed.cx, seed.cy, init_r, cx, cy, rad, rms, inl)) return false;
    const double max_shift = seed.from_high ? (0.40 * seed.r) : (0.15 * seed.r);
    if (rad < 0.78 * r_min_2x || rad > 1.18 * r_max_2x ||
        std::hypot(cx - seed.cx, cy - seed.cy) > max_shift ||
        rms > 2.2 || inl < 0.55) {
        return false;
    }
    out_cx = cx;
    out_cy = cy;
    out_r = rad;
    return true;
}

void ProposeBallsInFrame2x(
    const cv::Mat& clean_2x,
    double f_px_full,
    const ClassicalDetectorConfig& cfg,
    bool use_adaptive_fg,
    bool refine_all_seeds,
    std::vector<BallDetection2D>& props_out) {

    props_out.clear();
    if (clean_2x.empty()) return;

    const double r_min_2x = std::clamp(0.5 * f_px_full * kGolfBallRadiusM / cfg.z_max_m, 12.0, 30.0);
    const double r_max_2x = std::clamp(0.5 * f_px_full * kGolfBallRadiusM / cfg.z_min_m, 40.0, 80.0);

    float eff_fg_thresh = cfg.fg_thresh_raw12;
    float eff_high_thresh = cfg.high_thresh_raw12;
    if (use_adaptive_fg && cfg.st2_adaptive_p95_mult > 0.0f) {
        const int H2 = clean_2x.rows;
        const int W2 = clean_2x.cols;
        std::vector<float> bg_samples;
        bg_samples.reserve(static_cast<size_t>((H2 / 4 + 1) * (W2 / 4 + 1)));
        for (int y = 0; y < H2; y += 4) {
            const float* row = clean_2x.ptr<float>(y);
            for (int x = 0; x < W2; x += 4) {
                bg_samples.push_back(row[x]);
            }
        }
        if (bg_samples.size() >= 64u) {
            const size_t idx95 = std::min(bg_samples.size() - 1u, (bg_samples.size() * 95u) / 100u);
            std::nth_element(bg_samples.begin(),
                             bg_samples.begin() + static_cast<std::ptrdiff_t>(idx95),
                             bg_samples.end());
            const float p95 = bg_samples[idx95];
            if (p95 > 24.0f) {
                const float adapted = cfg.st2_adaptive_p95_mult * p95;
                if (adapted > eff_fg_thresh) {
                    eff_fg_thresh = adapted;
                    eff_high_thresh = std::max(cfg.high_thresh_raw12, 1.8f * eff_fg_thresh);
                }
            }
        }
    }

    std::vector<Seed2x> low_seeds, high_seeds;
    ExtractThresholdSeeds(clean_2x, eff_fg_thresh, false, r_min_2x, r_max_2x, cfg, low_seeds);
    ExtractThresholdSeeds(clean_2x, eff_high_thresh, true, r_min_2x, r_max_2x, cfg, high_seeds);

    std::vector<Seed2x> merged;
    for (const auto& ls : low_seeds) {
        if (ls.bb_height > 1.22 * ls.bb_width &&
            SampleBilinearF(clean_2x, ls.cx, ls.cy) < eff_high_thresh &&
            std::any_of(high_seeds.begin(), high_seeds.end(), [&](const Seed2x& hs) {
                const double radius = std::max(hs.r, ls.r);
                return hs.cy < ls.cy - 0.12 * ls.r &&
                       std::abs(hs.cx - ls.cx) < 0.50 * radius &&
                       std::hypot(hs.cx - ls.cx, hs.cy - ls.cy) < 1.25 * radius;
            })) {
            continue;
        }
        merged.push_back(ls);
    }
    for (const auto& hs : high_seeds) {
        bool covered = false;
        for (auto& ls : merged) {
            const double max_r = std::max(hs.r, ls.r);
            const double dist = std::hypot(hs.cx - ls.cx, hs.cy - ls.cy);
            const bool low_stretched_vert =
                !ls.from_high && ls.bb_width > 0.0 && (ls.bb_height > 1.22 * ls.bb_width);
            const bool high_above_low =
                !ls.from_high && (hs.cy < ls.cy - 0.12 * ls.r);
            const bool mat_reflection_lobe = low_stretched_vert && high_above_low;
            const bool same_blob =
                (dist < 0.65 * max_r) ||
                (mat_reflection_lobe && dist < 0.95 * max_r && std::abs(hs.cx - ls.cx) < 0.50 * max_r);
            if (same_blob) {
                if (mat_reflection_lobe) {
                    ls = hs;
                }
                covered = true;
                break;
            }
        }
        if (!covered) merged.push_back(hs);
    }

    for (size_t i = 0; i < merged.size(); ++i) {
        double cx2 = merged[i].cx;
        double cy2 = merged[i].cy;
        double r2 = merged[i].r;
        double rcx = 0.0, rcy = 0.0, rr = 0.0;
        const float min_limb_thr = merged[i].from_high ? 14.0f : eff_fg_thresh;
        if (RefineSeedRadialOnClean2x(
                clean_2x, merged[i], merged, i, r_min_2x, r_max_2x,
                refine_all_seeds, min_limb_thr, rcx, rcy, rr)) {
            cx2 = rcx;
            cy2 = rcy;
            r2 = rr;
        } else if (merged[i].from_high) {
            r2 *= 1.07;
        }
        BallDetection2D det{};
        det.cx_px = 2.0 * cx2 + 0.5;
        det.cy_px = 2.0 * cy2 + 0.5;
        det.radius_px = 2.0 * r2;
        det.confidence = std::clamp(merged[i].med_raw12 / 150.0f, 0.5f, 0.99f);
        props_out.push_back(det);
    }
}

}  // namespace

void DetectBallsClassicalStrobeBg(
    const JoinedShotBundle& raw_bundle,
    const JoinedShotBundle& ref_bundle,
    const StereoRigCalibration& rig,
    const ClassicalDetectorConfig& cfg,
    std::vector<BallDetection2D>& det0_out,
    std::vector<BallDetection2D>& det1_out,
    std::vector<ClassicalDetRecord>& rec0_out,
    std::vector<ClassicalDetRecord>& rec1_out,
    ClassicalDetectTimings& timings_out) {

    det0_out.clear();
    det1_out.clear();
    rec0_out.clear();
    rec1_out.clear();
    timings_out = {};

    if (!CanRunClassicalStrobeBg(raw_bundle)) return;
    const std::vector<uint8_t> strobe_frames = GetStrobeFrameIndices(raw_bundle);
    const size_t n_st = strobe_frames.size();
    if (n_st < 2u) return;

    std::map<uint8_t, float> frame_energy;
    double w_ref = std::numeric_limits<double>::infinity();
    if (raw_bundle.report) {
        for (const auto& p : raw_bundle.report->scheduled_pulses) {
            if (p.width_us > 0.0 && p.width_us < w_ref) w_ref = p.width_us;
        }
        if (!std::isfinite(w_ref) || w_ref <= 0.0) w_ref = 1.0;
        for (const auto& p : raw_bundle.report->scheduled_pulses) {
            frame_energy[p.frame_index] += static_cast<float>(p.width_us / w_ref);
        }
    }
    for (uint8_t fi : strobe_frames) {
        if (frame_energy[fi] <= 0.0f) frame_energy[fi] = 1.0f;
    }

    // 1) Fast 2x-binned RAW12 unpack + overlap-safe strobe_bg subtraction
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<cv::Mat> clean0, clean1;
    bool bg_sat0 = false, bg_sat1 = false;
    ComputeClean2xFramesForCam(
        raw_bundle, CameraRole::kCam0, strobe_frames, frame_energy, cfg, clean0, &bg_sat0);
    ComputeClean2xFramesForCam(
        raw_bundle, CameraRole::kCam1, strobe_frames, frame_energy, cfg, clean1, &bg_sat1);
    const auto t1 = std::chrono::steady_clock::now();
    timings_out.bg_unpack_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    const double f0_px = 0.5 * (rig.cam0.fx + rig.cam0.fy);
    const double f1_px = 0.5 * (rig.cam1.fx + rig.cam1.fy);

    // 2) Per-frame 2D proposals + 3) Stage-1 exact 3D sphere tangent-cone rim refinement
    // Run all 2 * n_st independent (cam, frame) tasks in parallel when enabled, storing
    // into pre-indexed slots so downstream stereo filtering is 100% deterministic.
    std::vector<std::vector<BallDetection2D>> r0_all(n_st), r1_all(n_st);
    std::vector<std::vector<ClassicalDetRecord>> c0_all(n_st), c1_all(n_st);
    std::vector<int> prop0_cnt(n_st, 0), prop1_cnt(n_st, 0);
    std::vector<ClassicalDetectTimings::IntervalMs> prop_task_ms(2u * n_st);
    std::vector<ClassicalDetectTimings::IntervalMs> ref_task_ms(2u * n_st);

    const std::optional<uint8_t> bg_idx_opt =
        (&raw_bundle != &ref_bundle) ? raw_bundle.BgFrameIndex() : std::nullopt;
    const uint32_t h0_us = raw_bundle.report ? raw_bundle.report->hold0_us : 0u;
    const uint32_t hr_us = raw_bundle.report ? raw_bundle.report->hold_rest_us : 0u;

    const auto tpr0 = std::chrono::steady_clock::now();
    const int total_tasks = static_cast<int>(2u * n_st);
    #ifdef _OPENMP
    #pragma omp parallel for schedule(dynamic, 1) if(cfg.enable_parallel_frames && total_tasks >= 2)
    #endif
    for (int task = 0; task < total_tasks; ++task) {
        const bool is_cam1 = (task >= static_cast<int>(n_st));
        const size_t si = is_cam1 ? static_cast<size_t>(task - static_cast<int>(n_st))
                                  : static_cast<size_t>(task);
        const uint8_t fi = strobe_frames[si];
        const cv::Mat& clean = is_cam1 ? clean1[si] : clean0[si];
        const double f_px = is_cam1 ? f1_px : f0_px;
        const CameraRole role = is_cam1 ? CameraRole::kCam1 : CameraRole::kCam0;
        const CameraIntrinsics& cam = is_cam1 ? rig.cam1 : rig.cam0;
        const bool use_adaptive_fg = (n_st == 2u) || (is_cam1 ? bg_sat1 : bg_sat0);
        const bool refine_all_seeds = (n_st == 2u) && cfg.st2_refine_all_seeds;

        const auto tp0 = std::chrono::steady_clock::now();
        std::vector<BallDetection2D> props;
        ProposeBallsInFrame2x(clean, f_px, cfg, use_adaptive_fg, refine_all_seeds, props);
        const auto tp1 = std::chrono::steady_clock::now();
        using Ms = std::chrono::duration<double, std::milli>;
        prop_task_ms[static_cast<size_t>(task)] = {Ms(tp0 - tpr0).count(), Ms(tp1 - tpr0).count()};

        if (is_cam1) prop1_cnt[si] = static_cast<int>(props.size());
        else         prop0_cnt[si] = static_cast<int>(props.size());

        const auto tr0 = std::chrono::steady_clock::now();
        const RawFrame* raw_f = raw_bundle.GetCamFrame(role, fi);
        const RawFrame* bg_cand = bg_idx_opt ? raw_bundle.GetCamFrame(role, *bg_idx_opt) : nullptr;
        const bool can_use_raw_bg =
            (raw_f != nullptr && bg_cand != nullptr && raw_f->valid && bg_cand->valid &&
             (!HasValidRaw12(*raw_f) || HasValidRaw12(*bg_cand)));
        const RawFrame* rf = can_use_raw_bg ? raw_f : ref_bundle.GetCamFrame(role, fi);
        const RawFrame* bg_f = can_use_raw_bg ? bg_cand : nullptr;
        const double bg_sc = can_use_raw_bg ? ComputeBgSubtractionScale(fi, h0_us, hr_us) : 0.0;
        std::vector<BallDetection2D>& r_dst = is_cam1 ? r1_all[si] : r0_all[si];
        std::vector<ClassicalDetRecord>& c_dst = is_cam1 ? c1_all[si] : c0_all[si];
        if (rf) {
            r_dst.reserve(props.size());
            c_dst.reserve(props.size());
            for (const auto& b : props) {
                const RefinedBallCircle ref =
                    RefineBallCircleSubpixel(*rf, b, {}, &props, &cam, bg_f, bg_sc);
                BallDetection2D rd = ref.detection;
                rd.frame_index = fi;
                r_dst.push_back(rd);
                c_dst.push_back(ClassicalDetRecord{fi, b.cx_px, b.cy_px, b.radius_px, b.confidence,
                                                   rd.cx_px, rd.cy_px, rd.radius_px,
                                                   ref.rms_radial_residual_px, ref.inlier_fraction, rd.blur_px, ref.refined});
            }
        }
        const auto tr1 = std::chrono::steady_clock::now();
        ref_task_ms[static_cast<size_t>(task)] = {Ms(tr0 - tpr0).count(), Ms(tr1 - tpr0).count()};
    }
    timings_out.propose_ms = ClassicalDetectTimings::ActiveWallMs(prop_task_ms);
    timings_out.refine_ms = ClassicalDetectTimings::ActiveWallMs(ref_task_ms);
    for (size_t si = 0; si < n_st; ++si) {
        timings_out.raw_prop_cam0 += prop0_cnt[si];
        timings_out.raw_prop_cam1 += prop1_cnt[si];
    }

    // 4) Layer 4: Calibrated stereo epipolar + physical ball-radius-vs-depth (r ~= f*R_ball/Z) filter
    const auto ts0 = std::chrono::steady_clock::now();
    for (size_t si = 0; si < n_st; ++si) {
        const auto& r0 = r0_all[si];
        const auto& r1 = r1_all[si];
        const auto& c0 = c0_all[si];
        const auto& c1 = c1_all[si];
        if (!cfg.enable_stereo_filter) {
            for (size_t i = 0; i < r0.size(); ++i) { det0_out.push_back(r0[i]); rec0_out.push_back(c0[i]); }
            for (size_t j = 0; j < r1.size(); ++j) { det1_out.push_back(r1[j]); rec1_out.push_back(c1[j]); }
        } else {
            std::vector<bool> keep0(r0.size(), false);
            std::vector<bool> keep1(r1.size(), false);
            for (size_t i = 0; i < r0.size(); ++i) {
                for (size_t j = 0; j < r1.size(); ++j) {
                    const TriangulatedPoint tp = TriangulateStereoPoint(
                        rig,
                        Vec2d{r0[i].cx_px, r0[i].cy_px},
                        Vec2d{r1[j].cx_px, r1[j].cy_px},
                        TriangulationMode::kIdealPixel,
                        cfg.max_sampson_px,
                        cfg.max_reproj_px);
                    if (!tp.valid) continue;
                    const double z0 = tp.point_cam0_m[2];
                    const double z1 = tp.point_cam1_m[2];
                    if (z0 < cfg.z_min_m || z0 > cfg.z_max_m || z1 < cfg.z_min_m || z1 > cfg.z_max_m) continue;
                    const double r_exp0 = f0_px * kGolfBallRadiusM / z0;
                    const double r_exp1 = f1_px * kGolfBallRadiusM / z1;
                    if (r_exp0 <= 0.0 || r_exp1 <= 0.0) continue;
                    const double rat0 = r0[i].radius_px / r_exp0;
                    const double rat1 = r1[j].radius_px / r_exp1;
                    if (rat0 >= cfg.min_radius_ratio && rat0 <= cfg.max_radius_ratio &&
                        rat1 >= cfg.min_radius_ratio && rat1 <= cfg.max_radius_ratio) {
                        keep0[i] = true;
                        keep1[j] = true;
                    }
                }
            }
            for (size_t i = 0; i < r0.size(); ++i) {
                if (keep0[i]) { det0_out.push_back(r0[i]); rec0_out.push_back(c0[i]); }
            }
            for (size_t j = 0; j < r1.size(); ++j) {
                if (keep1[j]) { det1_out.push_back(r1[j]); rec1_out.push_back(c1[j]); }
            }
        }
    }
    const auto ts1 = std::chrono::steady_clock::now();
    timings_out.stereo_filt_ms = std::chrono::duration<double, std::milli>(ts1 - ts0).count();
}

}  // namespace golf_sim::v4
