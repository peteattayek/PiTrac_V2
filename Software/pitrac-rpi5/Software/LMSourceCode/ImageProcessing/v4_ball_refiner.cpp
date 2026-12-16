/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_ball_refiner.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace golf_sim::v4 {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kRaw12DarkFloorDn = 12.0;

inline uint16_t DecodeRaw12RowPixel(const uint8_t* row, int x) {
    const uint8_t* p = row + (static_cast<size_t>(x) / 2u) * 3u;
    if ((x & 1) == 0) {
        return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 4) | (p[2] & 0x0Fu));
    }
    return static_cast<uint16_t>((static_cast<uint16_t>(p[1]) << 4) | ((p[2] >> 4) & 0x0Fu));
}

inline double Raw12ToGainMatchedDn(uint16_t raw12, double ped12, double gain_scale) {
    return std::max(0.0, (static_cast<double>(raw12) - ped12) * gain_scale) + kRaw12DarkFloorDn;
}

double SampleBilinearGray(const RawFrame& frame, double x, double y) {
    const int w = static_cast<int>(frame.width);
    const int h = static_cast<int>(frame.height);
    const size_t stride = frame.bytes_per_line >= frame.width ? frame.bytes_per_line : frame.width;
    if (w <= 0 || h <= 0 || frame.data.size() < stride * static_cast<size_t>(h)) {
        return 0.0;
    }

    const double xc = std::clamp(x, 0.0, static_cast<double>(w - 1));
    const double yc = std::clamp(y, 0.0, static_cast<double>(h - 1));
    const int x0 = static_cast<int>(std::floor(xc));
    const int y0 = static_cast<int>(std::floor(yc));
    const int x1 = std::min(x0 + 1, w - 1);
    const int y1 = std::min(y0 + 1, h - 1);
    const double fx = xc - static_cast<double>(x0);
    const double fy = yc - static_cast<double>(y0);

    const uint8_t* row0 = frame.data.data() + static_cast<size_t>(y0) * stride;
    const uint8_t* row1 = frame.data.data() + static_cast<size_t>(y1) * stride;
    const double p00 = static_cast<double>(row0[x0]);
    const double p10 = static_cast<double>(row0[x1]);
    const double p01 = static_cast<double>(row1[x0]);
    const double p11 = static_cast<double>(row1[x1]);

    const double top = p00 + fx * (p10 - p00);
    const double bot = p01 + fx * (p11 - p01);
    return top + fy * (bot - top);
}

double SampleBilinearRaw12GainMatched(
    const RawFrame& frame, double x, double y, double ped12, double gain_scale) {
    const int w = static_cast<int>(frame.width);
    const int h = static_cast<int>(frame.height);
    const size_t row_bytes = (static_cast<size_t>(frame.width) * 3u) / 2u;

    const double xc = std::clamp(x, 0.0, static_cast<double>(w - 1));
    const double yc = std::clamp(y, 0.0, static_cast<double>(h - 1));
    const int x0 = static_cast<int>(std::floor(xc));
    const int y0 = static_cast<int>(std::floor(yc));
    const int x1 = std::min(x0 + 1, w - 1);
    const int y1 = std::min(y0 + 1, h - 1);
    const double fx = xc - static_cast<double>(x0);
    const double fy = yc - static_cast<double>(y0);

    const uint8_t* row0 = frame.raw12_tight.data() + static_cast<size_t>(y0) * row_bytes;
    const uint8_t* row1 = frame.raw12_tight.data() + static_cast<size_t>(y1) * row_bytes;
    const double p00 = Raw12ToGainMatchedDn(DecodeRaw12RowPixel(row0, x0), ped12, gain_scale);
    const double p10 = Raw12ToGainMatchedDn(DecodeRaw12RowPixel(row0, x1), ped12, gain_scale);
    const double p01 = Raw12ToGainMatchedDn(DecodeRaw12RowPixel(row1, x0), ped12, gain_scale);
    const double p11 = Raw12ToGainMatchedDn(DecodeRaw12RowPixel(row1, x1), ped12, gain_scale);

    const double top = p00 + fx * (p10 - p00);
    const double bot = p01 + fx * (p11 - p01);
    return top + fy * (bot - top);
}

bool SolveLinear3x3(double A[3][3], double b[3], double x[3]) {
    double M[3][4];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) M[i][j] = A[i][j];
        M[i][3] = b[i];
    }
    for (int col = 0; col < 3; ++col) {
        int piv = col;
        double best = std::abs(M[col][col]);
        for (int r = col + 1; r < 3; ++r) {
            if (std::abs(M[r][col]) > best) {
                best = std::abs(M[r][col]);
                piv = r;
            }
        }
        if (best < 1e-12) return false;
        if (piv != col) {
            for (int j = col; j < 4; ++j) std::swap(M[col][j], M[piv][j]);
        }
        const double diag = M[col][col];
        for (int j = col; j < 4; ++j) M[col][j] /= diag;
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            const double f = M[r][col];
            for (int j = col; j < 4; ++j) M[r][j] -= f * M[col][j];
        }
    }
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(M[i][3])) return false;
        x[i] = M[i][3];
    }
    return true;
}

struct EdgePoint {
    double x = 0.0;
    double y = 0.0;
    double blur_px = 0.0;
    double theta = 0.0;
};

bool FitWeightedCircle(
    const std::vector<EdgePoint>& pts,
    const std::vector<double>& weights,
    double& cx_out,
    double& cy_out,
    double& r_out) {
    if (pts.size() < 3 || pts.size() != weights.size()) return false;

    double wsum = 0.0;
    double mx = 0.0;
    double my = 0.0;
    for (size_t i = 0; i < pts.size(); ++i) {
        if (weights[i] <= 0.0) continue;
        wsum += weights[i];
        mx += weights[i] * pts[i].x;
        my += weights[i] * pts[i].y;
    }
    if (wsum <= 1e-9) return false;
    mx /= wsum;
    my /= wsum;

    // Solve weighted algebraic circle in centered coordinates:
    //   2*u*a + 2*v*b + c = u^2 + v^2, where (a, b) = center offset, r = sqrt(a^2 + b^2 + c)
    double A[3][3] = {};
    double rhs[3] = {};
    for (size_t i = 0; i < pts.size(); ++i) {
        const double w = weights[i];
        if (w <= 0.0) continue;
        const double u = pts[i].x - mx;
        const double v = pts[i].y - my;
        const double z = u * u + v * v;
        const double row[3] = {2.0 * u, 2.0 * v, 1.0};
        for (int r = 0; r < 3; ++r) {
            rhs[r] += w * row[r] * z;
            for (int c = 0; c < 3; ++c) {
                A[r][c] += w * row[r] * row[c];
            }
        }
    }

    double sol[3] = {};
    if (!SolveLinear3x3(A, rhs, sol)) return false;
    const double a = sol[0];
    const double b = sol[1];
    const double c = sol[2];
    const double r_sq = a * a + b * b + c;
    if (!std::isfinite(r_sq) || r_sq <= 1.0) return false;

    cx_out = mx + a;
    cy_out = my + b;
    r_out = std::sqrt(r_sq);
    return std::isfinite(cx_out) && std::isfinite(cy_out) && std::isfinite(r_out);
}

double Percentile(std::vector<double>& vals, double q) {
    if (vals.empty()) return 0.0;
    const size_t idx = static_cast<size_t>(std::clamp(q, 0.0, 1.0) * static_cast<double>(vals.size() - 1));
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(idx), vals.end());
    return vals[idx];
}

}  // namespace

bool HasValidRaw12(const RawFrame& frame) {
    if (!frame.valid || frame.width < 2u || (frame.width % 2u) != 0u || frame.height == 0u) {
        return false;
    }
    if (frame.pedestal12 < 0 || frame.pedestal12 > 4095 || frame.digital_gain < 1u) {
        return false;
    }
    const size_t row_bytes = (static_cast<size_t>(frame.width) * 3u) / 2u;
    const size_t expected_bytes = row_bytes * static_cast<size_t>(frame.height);
    return expected_bytes > 0u && frame.raw12_tight.size() == expected_bytes;
}

uint16_t SampleRaw12Pixel(const RawFrame& frame, int x, int y) {
    if (!HasValidRaw12(frame)) return 0u;
    const int w = static_cast<int>(frame.width);
    const int h = static_cast<int>(frame.height);
    const int xc = std::clamp(x, 0, w - 1);
    const int yc = std::clamp(y, 0, h - 1);
    const size_t row_bytes = (static_cast<size_t>(frame.width) * 3u) / 2u;
    const uint8_t* row = frame.raw12_tight.data() + static_cast<size_t>(yc) * row_bytes;
    return DecodeRaw12RowPixel(row, xc);
}

RefinedBallCircle RefineBallCircleSubpixel(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const BallRefinerConfig& cfg,
    const std::vector<BallDetection2D>* neighbors) {

    RefinedBallCircle result{};
    result.detection = initial;
    // Fail-closed defaults: unknown blur and coarse YOLO uncertainty until radial refinement succeeds.
    result.detection.blur_px = std::numeric_limits<double>::quiet_NaN();
    result.detection.refined = false;
    result.detection.center_uncertainty_px =
        std::isfinite(initial.radius_px) ? std::max(1.0, 0.04 * initial.radius_px) : 1.0;
    result.detection.radial_rms_px = 0.0;
    result.detection.inlier_fraction = 0.0;
    result.detection.saturated_fraction = 0.0;
    result.detection.border_clipped = false;
    result.detection.saturated = false;

    const bool use_raw12 = HasValidRaw12(frame);
    if (!frame.valid || frame.width < 16 || frame.height < 16) {
        return result;
    }
    if (!std::isfinite(initial.cx_px) || !std::isfinite(initial.cy_px) ||
        !std::isfinite(initial.radius_px) || initial.radius_px < 4.0) {
        return result;
    }

    const int w = static_cast<int>(frame.width);
    const int h = static_cast<int>(frame.height);
    const size_t stride = frame.bytes_per_line >= frame.width ? frame.bytes_per_line : frame.width;
    if (!use_raw12 && (frame.data.empty() || frame.data.size() < stride * static_cast<size_t>(h))) {
        return result;
    }
    const double ped12 = use_raw12 ? static_cast<double>(frame.pedestal12) : 0.0;
    const double gain_scale = use_raw12
        ? (static_cast<double>(std::clamp<uint32_t>(frame.digital_gain, 1u, 16u)) / 16.0)
        : 1.0;
    const size_t raw12_row_bytes = use_raw12 ? ((static_cast<size_t>(frame.width) * 3u) / 2u) : 0u;

    // 1. Sample interior disk and exterior annulus to estimate fg, bg, texture, and saturation.
    const double r0 = initial.radius_px;
    const int xmin = std::max(0, static_cast<int>(std::floor(initial.cx_px - 1.45 * r0)));
    const int xmax = std::min(w - 1, static_cast<int>(std::ceil(initial.cx_px + 1.45 * r0)));
    const int ymin = std::max(0, static_cast<int>(std::floor(initial.cy_px - 1.45 * r0)));
    const int ymax = std::min(h - 1, static_cast<int>(std::ceil(initial.cy_px + 1.45 * r0)));

    std::vector<double> inner_vals;
    std::vector<double> outer_vals;
    inner_vals.reserve(static_cast<size_t>(r0 * r0 * 2.0));
    outer_vals.reserve(static_cast<size_t>(r0 * r0 * 2.0));

    size_t inner_total = 0;
    size_t inner_sat = 0;
    const double r_in_sq = (0.65 * r0) * (0.65 * r0);
    const double r_bg_lo_sq = (1.18 * r0) * (1.18 * r0);
    const double r_bg_hi_sq = (1.45 * r0) * (1.45 * r0);

    // Collect sibling ball circles (excluding self) so overlapping/adjacent strobe
    // flashes cannot corrupt the background annulus or steal radial limb edges.
    struct NeighborCircle {
        double cx = 0.0;
        double cy = 0.0;
        double r_excl_sq = 0.0;
    };
    std::vector<NeighborCircle> sibling_circles;
    if (neighbors != nullptr && cfg.neighbor_exclude_scale > 0.0) {
        sibling_circles.reserve(neighbors->size());
        for (const auto& nb : *neighbors) {
            if (!std::isfinite(nb.cx_px) || !std::isfinite(nb.cy_px) ||
                !std::isfinite(nb.radius_px) || nb.radius_px < 4.0) {
                continue;
            }
            const double d_self = std::hypot(nb.cx_px - initial.cx_px, nb.cy_px - initial.cy_px);
            if (d_self < 1e-3 && std::abs(nb.radius_px - initial.radius_px) < 1e-3) {
                continue;
            }
            const double r_excl = cfg.neighbor_exclude_scale * nb.radius_px;
            sibling_circles.push_back(NeighborCircle{nb.cx_px, nb.cy_px, r_excl * r_excl});
        }
    }
    auto inside_neighbor = [&](double px, double py) -> bool {
        for (const auto& nb : sibling_circles) {
            const double dx = px - nb.cx;
            const double dy = py - nb.cy;
            if (dx * dx + dy * dy <= nb.r_excl_sq) {
                return true;
            }
        }
        return false;
    };

    for (int y = ymin; y <= ymax; ++y) {
        const double dy = static_cast<double>(y) - initial.cy_px;
        if (use_raw12) {
            const uint8_t* raw_row = frame.raw12_tight.data() + static_cast<size_t>(y) * raw12_row_bytes;
            for (int x = xmin; x <= xmax; ++x) {
                const double dx = static_cast<double>(x) - initial.cx_px;
                const double d2 = dx * dx + dy * dy;
                const uint16_t raw12 = DecodeRaw12RowPixel(raw_row, x);
                const double px_val = Raw12ToGainMatchedDn(raw12, ped12, gain_scale);
                if (d2 <= r_in_sq) {
                    ++inner_total;
                    if (raw12 >= cfg.raw12_saturation_dn) ++inner_sat;
                    inner_vals.push_back(px_val);
                } else if (d2 >= r_bg_lo_sq && d2 <= r_bg_hi_sq) {
                    if (!inside_neighbor(static_cast<double>(x), static_cast<double>(y))) {
                        outer_vals.push_back(px_val);
                    }
                }
            }
        } else {
            const uint8_t* row = frame.data.data() + static_cast<size_t>(y) * stride;
            for (int x = xmin; x <= xmax; ++x) {
                const double dx = static_cast<double>(x) - initial.cx_px;
                const double d2 = dx * dx + dy * dy;
                const uint8_t px = row[x];
                if (d2 <= r_in_sq) {
                    ++inner_total;
                    if (px >= cfg.saturation_dn) ++inner_sat;
                    inner_vals.push_back(static_cast<double>(px));
                } else if (d2 >= r_bg_lo_sq && d2 <= r_bg_hi_sq) {
                    if (!inside_neighbor(static_cast<double>(x), static_cast<double>(y))) {
                        outer_vals.push_back(static_cast<double>(px));
                    }
                }
            }
        }
    }

    const double sat_frac = inner_total > 0
        ? static_cast<double>(inner_sat) / static_cast<double>(inner_total)
        : 0.0;
    result.saturated_fraction = sat_frac;
    result.detection.saturated_fraction = sat_frac;

    const double fg = inner_vals.empty() ? 0.0 : Percentile(inner_vals, 0.80);
    const double bg = outer_vals.empty() ? 0.0 : Percentile(outer_vals, 0.25);
    const double contrast = fg - bg;
    result.contrast_dn = contrast;

    // Interior dimple texture metric: normalized standard deviation over the ball disk.
    if (inner_vals.size() >= 16 && contrast > 1.0) {
        double mean = std::accumulate(inner_vals.begin(), inner_vals.end(), 0.0) /
                      static_cast<double>(inner_vals.size());
        double var = 0.0;
        for (double v : inner_vals) {
            const double d = v - mean;
            var += d * d;
        }
        const double sd = std::sqrt(var / static_cast<double>(inner_vals.size()));
        // Typical lit golf-ball dimple std is ~4..20% of dynamic range; map cleanly to [0, 1].
        result.detection.texture_score = std::clamp(sd / std::max(12.0, 0.25 * contrast), 0.0, 1.0);
    }

    const bool is_saturated = (sat_frac > cfg.max_saturated_fraction);
    auto update_clip_flags = [&](BallDetection2D& det, double cx, double cy, double r) {
        const bool touch_border =
            (cx - r < cfg.border_margin_px) ||
            (cx + r > static_cast<double>(w) - cfg.border_margin_px) ||
            (cy - r < cfg.border_margin_px) ||
            (cy + r > static_cast<double>(h) - cfg.border_margin_px);
        det.border_clipped = touch_border;
        det.saturated = is_saturated;
        det.clipped = touch_border || is_saturated;
    };
    update_clip_flags(result.detection, initial.cx_px, initial.cy_px, initial.radius_px);

    if (contrast < cfg.min_contrast_dn) {
        return result;
    }

    // 2. Cast N radial rays and localize steepest outward negative gradient (bright -> dark).
    // Widen radial search window well past SpinGateConfig::max_blur_px (10.0 px) so wide
    // motion-blurred limbs (> 10 px 10%->90% transitions) are accurately measured
    // rather than clamped below 10.0 px.
    const int n_rays = std::max(16, cfg.num_rays);
    const double dr = std::max(0.25, cfg.radial_step_px);
    const double blur_half_px = std::max(18.0, 0.42 * r0);
    const double r_start = std::max(2.0, std::min(cfg.r_min_scale * r0, r0 - blur_half_px - 2.0));
    const double r_end = std::max(cfg.r_max_scale * r0, r0 + blur_half_px + 2.0);
    const int n_steps = static_cast<int>(std::floor((r_end - r_start) / dr)) + 1;
    if (n_steps < 5) {
        return result;
    }

    std::vector<double> prof(static_cast<size_t>(n_steps));
    std::vector<double> sm(static_cast<size_t>(n_steps));
    std::vector<double> grad(static_cast<size_t>(n_steps), 0.0);
    std::vector<EdgePoint> edges;
    edges.reserve(static_cast<size_t>(n_rays));

    // Real IR golf balls have Lambertian limb shading plus sharp interior dimples just inside
    // the perimeter. Smooth lightly [1,2,1]/4, measure outward drop across +-1.0 px, and scan
    // OUTSIDE-IN for the outermost gradient peak whose exterior enters dark background
    // (<= bg + 0.26 * contrast). That locks onto the true physical silhouette instead of an
    // interior dimple ring while still detecting heavily blurred limbs.
    const int d_steps = std::max(1, static_cast<int>(std::llround(1.0 / dr)));
    const int span_steps = std::max(2, static_cast<int>(std::llround(3.0 / dr)));
    const int blur_half_steps = std::max(span_steps, static_cast<int>(std::llround(blur_half_px / dr)));
    const double min_grad_dn_per_px = std::max(1.5, 0.042 * contrast);
    const double min_step_dn = std::max(4.0, 0.14 * contrast);
    const double max_outer_dn = bg + 0.26 * contrast;

    // Scan OUTSIDE-IN for the outermost gradient peak within a bounded band around the
    // YOLO radius [0.72*r0, 1.15*r0] (keeping the wider [r_start, r_end] buffer for
    // accurate 10%->90% blur plateau tracing). Restricting the peak band prevents
    // bright foreground turf or distant reflections > 15% outside the YOLO box from
    // hijacking the outside-in search.
    const double r_peak_min = std::max(r_start, 0.72 * r0);
    const double r_peak_max = std::min(r_end, 1.15 * r0);
    const int s_peak_min = std::max(d_steps + 1,
        static_cast<int>(std::floor((r_peak_min - r_start) / dr)));
    const int s_peak_max = std::min(n_steps - d_steps - 2,
        static_cast<int>(std::ceil((r_peak_max - r_start) / dr)));

    for (int i = 0; i < n_rays; ++i) {
        const double theta = (2.0 * kPi * static_cast<double>(i)) / static_cast<double>(n_rays);
        const double ct = std::cos(theta);
        const double st = std::sin(theta);

        // Skip rays whose nominal limb lies inside an overlapping sibling ball.
        if (inside_neighbor(initial.cx_px + r0 * ct, initial.cy_px + r0 * st)) {
            continue;
        }

        // Skip rays whose limb crosses outside the image boundary.
        const double end_x = initial.cx_px + r_end * ct;
        const double end_y = initial.cy_px + r_end * st;
        if (end_x < 1.0 || end_x > static_cast<double>(w - 2) ||
            end_y < 1.0 || end_y > static_cast<double>(h - 2)) {
            continue;
        }

        for (int s = 0; s < n_steps; ++s) {
            const double rr = r_start + static_cast<double>(s) * dr;
            const double sx = initial.cx_px + rr * ct;
            const double sy = initial.cy_px + rr * st;
            prof[static_cast<size_t>(s)] = use_raw12
                ? SampleBilinearRaw12GainMatched(frame, sx, sy, ped12, gain_scale)
                : SampleBilinearGray(frame, sx, sy);
        }

        // Zero-phase [1, 2, 1] / 4 radial smoothing suppresses single-pixel read noise.
        sm[0] = prof[0];
        sm[static_cast<size_t>(n_steps - 1)] = prof[static_cast<size_t>(n_steps - 1)];
        for (int s = 1; s + 1 < n_steps; ++s) {
            sm[static_cast<size_t>(s)] =
                0.25 * prof[static_cast<size_t>(s - 1)] +
                0.50 * prof[static_cast<size_t>(s)] +
                0.25 * prof[static_cast<size_t>(s + 1)];
        }

        const double denom_px = 2.0 * static_cast<double>(d_steps) * dr;
        std::fill(grad.begin(), grad.end(), 0.0);
        for (int s = d_steps; s + d_steps < n_steps; ++s) {
            grad[static_cast<size_t>(s)] =
                (sm[static_cast<size_t>(s - d_steps)] - sm[static_cast<size_t>(s + d_steps)]) / denom_px;
        }

        // Scan OUTSIDE-IN within [s_peak_min, s_peak_max] for the outermost valid limb peak
        // whose outside enters background.
        int best_s = -1;
        for (int s = s_peak_max; s >= s_peak_min; --s) {
            const double g = grad[static_cast<size_t>(s)];
            if (g < min_grad_dn_per_px) continue;
            if (g < grad[static_cast<size_t>(s - 1)] || g < grad[static_cast<size_t>(s + 1)]) continue;
            const double hi_scan = std::max(
                sm[static_cast<size_t>(std::max(0, s - span_steps))],
                sm[static_cast<size_t>(std::max(0, s - blur_half_steps))]);
            const double lo_scan = std::min(
                sm[static_cast<size_t>(std::min(n_steps - 1, s + span_steps))],
                sm[static_cast<size_t>(std::min(n_steps - 1, s + blur_half_steps))]);
            if (hi_scan - lo_scan < min_step_dn) continue;
            if (lo_scan > max_outer_dn) continue;
            best_s = s;
            break;
        }
        if (best_s < d_steps + 1 || best_s + d_steps + 1 >= n_steps) {
            continue;
        }

        // Parabolic sub-pixel peak refinement on the smoothed gradient magnitude.
        double delta = 0.0;
        {
            const double g_prev = grad[static_cast<size_t>(best_s - 1)];
            const double g_curr = grad[static_cast<size_t>(best_s)];
            const double g_next = grad[static_cast<size_t>(best_s + 1)];
            const double denom = g_prev - 2.0 * g_curr + g_next;
            if (std::abs(denom) > 1e-6) {
                delta = std::clamp(0.5 * (g_prev - g_next) / denom, -0.5, 0.5);
            }
        }
        const double r_edge = r_start + (static_cast<double>(best_s) + delta) * dr;
        const double edge_x = initial.cx_px + r_edge * ct;
        const double edge_y = initial.cy_px + r_edge * st;
        if (inside_neighbor(edge_x, edge_y)) {
            continue;
        }

        // Estimate 10%->90% limb transition width (blur_px) across the widened window.
        // If either plateau or crossing is missing/clipped, report NaN (unknown blur), NEVER sharp!
        const int s_in_lim = std::max(0, best_s - blur_half_steps);
        const int s_out_lim = std::min(n_steps - 1, best_s + blur_half_steps);
        const double g_peak = grad[static_cast<size_t>(best_s)];

        int s_sh_in = best_s;
        while (s_sh_in > s_in_lim && grad[static_cast<size_t>(s_sh_in)] > 0.05 * g_peak) {
            if (s_sh_in < best_s && sm[static_cast<size_t>(s_sh_in - 1)] < sm[static_cast<size_t>(s_sh_in)] - 0.5) {
                break;
            }
            --s_sh_in;
        }
        const bool inner_plateau_ok =
            !(s_sh_in == s_in_lim && grad[static_cast<size_t>(s_sh_in)] > 0.15 * g_peak);

        int s_sh_out = best_s;
        while (s_sh_out < s_out_lim && grad[static_cast<size_t>(s_sh_out)] > 0.05 * g_peak) {
            if (s_sh_out > best_s && sm[static_cast<size_t>(s_sh_out + 1)] > sm[static_cast<size_t>(s_sh_out)] + 0.5) {
                break;
            }
            ++s_sh_out;
        }
        const bool outer_plateau_ok =
            !(s_sh_out == s_out_lim && grad[static_cast<size_t>(s_sh_out)] > 0.15 * g_peak);

        double edge_blur = std::numeric_limits<double>::quiet_NaN();
        const double hi = sm[static_cast<size_t>(s_sh_in)];
        const double lo = sm[static_cast<size_t>(s_sh_out)];
        if (inner_plateau_ok && outer_plateau_ok && (hi - lo) >= min_step_dn) {
            const double lvl90 = lo + 0.90 * (hi - lo);
            const double lvl10 = lo + 0.10 * (hi - lo);

            bool found_hi = false;
            double pos_hi = static_cast<double>(best_s);
            for (int s = best_s; s >= s_sh_in; --s) {
                if (sm[static_cast<size_t>(s)] >= lvl90) {
                    found_hi = true;
                    if (s < best_s) {
                        const double v0 = sm[static_cast<size_t>(s)];
                        const double v1 = sm[static_cast<size_t>(s + 1)];
                        const double frac = (v0 > v1 + 1e-9) ? std::clamp((v0 - lvl90) / (v0 - v1), 0.0, 1.0) : 0.0;
                        pos_hi = static_cast<double>(s) + frac;
                    } else {
                        pos_hi = static_cast<double>(s);
                    }
                    break;
                }
            }

            bool found_lo = false;
            double pos_lo = static_cast<double>(best_s);
            for (int s = best_s; s <= s_sh_out; ++s) {
                if (sm[static_cast<size_t>(s)] <= lvl10) {
                    found_lo = true;
                    if (s > best_s) {
                        const double v0 = sm[static_cast<size_t>(s - 1)];
                        const double v1 = sm[static_cast<size_t>(s)];
                        const double frac = (v0 > v1 + 1e-9) ? std::clamp((v0 - lvl10) / (v0 - v1), 0.0, 1.0) : 1.0;
                        pos_lo = static_cast<double>(s - 1) + frac;
                    } else {
                        pos_lo = static_cast<double>(s);
                    }
                    break;
                }
            }

            if (found_hi && found_lo && pos_lo >= pos_hi) {
                edge_blur = std::max(0.5, (pos_lo - pos_hi) * dr);
            }
        }

        edges.push_back(EdgePoint{
            edge_x,
            edge_y,
            edge_blur,
            theta,
        });
    }

    // Measure honest limb transition width (blur_px) along valid bright-limb rays near the
    // YOLO circle BEFORE the strict circle-center refinement gates may defer back to YOLO's
    // (cx, cy, r). On real garage/mat frames, bright floor or neighbor occlusion often leaves
    // 25-48% of the perimeter transitioning cleanly to dark background: preserving YOLO's
    // center (refined=false) protects stereo epipolar geometry, while still reporting the
    // measured limb sharpness (sharp balls <= SpinGateConfig::max_blur_px (10.0 px) pass
    // spin, smeared balls > 10.0 px reject spin, and flat/missing-crossing frames stay NaN).
    {
        const double limb_tol = std::max(3.0, 0.08 * r0);
        std::vector<double> limb_blurs;
        limb_blurs.reserve(edges.size());
        int matched_limb = 0;
        for (const auto& e : edges) {
            const double d_yolo = std::abs(std::hypot(e.x - initial.cx_px, e.y - initial.cy_px) - r0);
            if (d_yolo <= limb_tol) {
                ++matched_limb;
                if (std::isfinite(e.blur_px)) {
                    limb_blurs.push_back(e.blur_px);
                }
            }
        }
        const int min_blur_rays = std::max(10, cfg.min_inliers / 2);
        if (matched_limb >= min_blur_rays &&
            static_cast<int>(limb_blurs.size()) >= std::max(1, (matched_limb + 1) / 2)) {
            result.detection.blur_px = Percentile(limb_blurs, 0.50);
        }
    }

    if (static_cast<int>(edges.size()) < cfg.min_inliers) {
        return result;
    }

    // 3. Deterministic 3-point consensus seed + tight Huber-trimmed IRLS algebraic circle fit.
    //    Consensus seeding isolates the clean bright-limb arc even when up to ~45% of the
    //    circumference is disturbed by a tee, hitting mat, shadow terminator, or overlapping flash.
    const double inlier_tol = std::clamp(0.035 * r0, 1.5, 2.5);
    const double seed_tol = std::max(1.25, 0.85 * inlier_tol);

    double cx = initial.cx_px;
    double cy = initial.cy_px;
    double r = initial.radius_px;

    {
        const size_t n = edges.size();
        const size_t step = std::max<size_t>(1, n / 24);
        int best_cnt = -1;
        double best_score = std::numeric_limits<double>::infinity();
        double best_cx = cx;
        double best_cy = cy;
        double best_r = r;

        for (size_t i = 0; i < n; i += step) {
            for (size_t j = i + std::max<size_t>(2, n / 8); j < n; j += std::max<size_t>(2, n / 10)) {
                for (size_t k = j + std::max<size_t>(2, n / 8); k < n; k += std::max<size_t>(2, n / 10)) {
                    const double x1 = edges[i].x, y1 = edges[i].y;
                    const double x2 = edges[j].x, y2 = edges[j].y;
                    const double x3 = edges[k].x, y3 = edges[k].y;
                    const double d = 2.0 * (x1 * (y2 - y3) + x2 * (y3 - y1) + x3 * (y1 - y2));
                    if (std::abs(d) < 1e-3) continue;
                    const double n1 = x1 * x1 + y1 * y1;
                    const double n2 = x2 * x2 + y2 * y2;
                    const double n3 = x3 * x3 + y3 * y3;
                    const double tcx = (n1 * (y2 - y3) + n2 * (y3 - y1) + n3 * (y1 - y2)) / d;
                    const double tcy = (n1 * (x3 - x2) + n2 * (x1 - x3) + n3 * (x2 - x1)) / d;
                    const double tr = std::hypot(x1 - tcx, y1 - tcy);
                    if (!std::isfinite(tr)) continue;
                    if (std::hypot(tcx - initial.cx_px, tcy - initial.cy_px) > cfg.max_center_shift_ratio * r0) {
                        continue;
                    }
                    if (std::abs(tr - r0) > cfg.max_radius_change_ratio * r0) {
                        continue;
                    }
                    int cnt = 0;
                    double err_sum = 0.0;
                    for (size_t m = 0; m < n; ++m) {
                        const double res = std::abs(std::hypot(edges[m].x - tcx, edges[m].y - tcy) - tr);
                        if (res <= seed_tol) {
                            ++cnt;
                            err_sum += res * res;
                        }
                    }
                    if (cnt > best_cnt || (cnt == best_cnt && err_sum < best_score)) {
                        best_cnt = cnt;
                        best_score = err_sum;
                        best_cx = tcx;
                        best_cy = tcy;
                        best_r = tr;
                    }
                }
            }
        }
        if (best_cnt >= cfg.min_inliers) {
            cx = best_cx;
            cy = best_cy;
            r = best_r;
        }
    }

    std::vector<double> weights(edges.size(), 1.0);
    // Initialize weights from the consensus seed before IRLS refinement.
    {
        int seed_active = 0;
        for (size_t i = 0; i < edges.size(); ++i) {
            const double res = std::abs(std::hypot(edges[i].x - cx, edges[i].y - cy) - r);
            if (res > inlier_tol) {
                weights[i] = 0.0;
            } else {
                const double huber_k = 0.60;
                weights[i] = (res <= huber_k) ? 1.0 : (huber_k / res);
                ++seed_active;
            }
        }
        if (seed_active < cfg.min_inliers) {
            std::fill(weights.begin(), weights.end(), 1.0);
        }
    }

    for (int iter = 0; iter < 4; ++iter) {
        if (!FitWeightedCircle(edges, weights, cx, cy, r)) {
            return result;
        }
        int active = 0;
        for (size_t i = 0; i < edges.size(); ++i) {
            const double res = std::abs(std::hypot(edges[i].x - cx, edges[i].y - cy) - r);
            if (res > inlier_tol) {
                weights[i] = 0.0;
            } else {
                const double huber_k = 0.60;
                weights[i] = (res <= huber_k) ? 1.0 : (huber_k / res);
                ++active;
            }
        }
        if (active < cfg.min_inliers) {
            return result;
        }
    }

    // Sanity bounds vs YOLO initial detection so spurious background arcs cannot hijack the centroid.
    const double shift = std::hypot(cx - initial.cx_px, cy - initial.cy_px);
    const double dr_ratio = std::abs(r - initial.radius_px) / initial.radius_px;
    if (shift > cfg.max_center_shift_ratio * initial.radius_px ||
        dr_ratio > cfg.max_radius_change_ratio) {
        return result;
    }

    double sq_err = 0.0;
    double blur_sum = 0.0;
    int blur_valid = 0;
    int inliers = 0;
    std::vector<double> inlier_angles;
    inlier_angles.reserve(edges.size());
    for (size_t i = 0; i < edges.size(); ++i) {
        if (weights[i] <= 0.0) continue;
        const double res = std::hypot(edges[i].x - cx, edges[i].y - cy) - r;
        sq_err += res * res;
        if (std::isfinite(edges[i].blur_px)) {
            blur_sum += edges[i].blur_px;
            ++blur_valid;
        }
        inlier_angles.push_back(std::atan2(edges[i].y - cy, edges[i].x - cx));
        ++inliers;
    }
    if (inliers < cfg.min_inliers) {
        return result;
    }

    const double rms_res = std::sqrt(sq_err / static_cast<double>(inliers));
    const double inl_frac = static_cast<double>(inliers) / static_cast<double>(n_rays);
    // Reject partial shadow-terminator, heavily motion-blurred, or overlapping-arc fits
    // whose inlier coverage is too sparse or whose radial residual is non-subpixel,
    // preserving YOLO26's geometric center fail-closed.
    if (inl_frac < cfg.min_inlier_fraction ||
        (cfg.max_rms_radial_residual_px > 0.0 && rms_res > cfg.max_rms_radial_residual_px)) {
        return result;
    }

    // Reject ill-conditioned short-arc fits where > max_angular_gap_deg of the perimeter
    // is missing (e.g. heavy turf + overlapping neighbor occlusion), preserving YOLO center.
    if (cfg.max_angular_gap_deg > 0.0 && cfg.max_angular_gap_deg < 360.0 && inlier_angles.size() >= 2) {
        std::sort(inlier_angles.begin(), inlier_angles.end());
        double max_gap_rad = 0.0;
        for (size_t i = 1; i < inlier_angles.size(); ++i) {
            max_gap_rad = std::max(max_gap_rad, inlier_angles[i] - inlier_angles[i - 1]);
        }
        max_gap_rad = std::max(max_gap_rad, (2.0 * kPi) - (inlier_angles.back() - inlier_angles.front()));
        const double max_gap_deg = max_gap_rad * (180.0 / kPi);
        if (max_gap_deg > cfg.max_angular_gap_deg) {
            return result;
        }
    }

    result.refined = true;
    result.rms_radial_residual_px = rms_res;
    result.inlier_fraction = inl_frac;
    result.detection.refined = true;
    result.detection.radial_rms_px = rms_res;
    result.detection.inlier_fraction = inl_frac;
    result.detection.center_uncertainty_px =
        rms_res / std::sqrt(static_cast<double>(std::max(1, inliers)));
    result.detection.cx_px = cx;
    result.detection.cy_px = cy;
    result.detection.radius_px = r;
    update_clip_flags(result.detection, cx, cy, r);
    // Report unknown blur (NaN) if crossings were missing on >= half of inlier rays.
    if (blur_valid >= std::max(1, (inliers + 1) / 2)) {
        result.detection.blur_px = blur_sum / static_cast<double>(blur_valid);
    } else {
        result.detection.blur_px = std::numeric_limits<double>::quiet_NaN();
    }
    return result;
}

bool ExtractSquareBallCrop(
    const RawFrame& frame,
    double cx_px,
    double cy_px,
    double radius_px,
    int& side_out,
    float& crop_radius_out,
    std::vector<uint8_t>& gray_out,
    double crop_padding) {

    if (!frame.valid || frame.data.empty() || frame.width == 0 || frame.height == 0) {
        return false;
    }
    if (!std::isfinite(cx_px) || !std::isfinite(cy_px) ||
        !std::isfinite(radius_px) || radius_px < 4.0 || crop_padding < 1.0) {
        return false;
    }

    const int half = std::max(8, static_cast<int>(std::llround(radius_px * crop_padding)));
    const int side = 2 * half;
    gray_out.assign(static_cast<size_t>(side) * static_cast<size_t>(side), 0u);

    // Center pixel coordinate of the crop corresponds exactly to sub-pixel (cx_px, cy_px).
    const double center = static_cast<double>(side) * 0.5;
    for (int r = 0; r < side; ++r) {
        const double sy = cy_px + (static_cast<double>(r) + 0.5 - center);
        uint8_t* dst = gray_out.data() + static_cast<size_t>(r) * static_cast<size_t>(side);
        for (int c = 0; c < side; ++c) {
            const double sx = cx_px + (static_cast<double>(c) + 0.5 - center);
            const double v = SampleBilinearGray(frame, sx, sy);
            dst[c] = static_cast<uint8_t>(std::clamp(std::llround(v), 0LL, 255LL));
        }
    }

    side_out = side;
    crop_radius_out = static_cast<float>(radius_px);
    return true;
}

bool ExtractSquareBallCropLinear(
    const RawFrame& frame,
    double cx_px,
    double cy_px,
    double radius_px,
    int& side_out,
    float& crop_radius_out,
    std::vector<float>& linear_out,
    double crop_padding) {

    const bool use_raw12 = HasValidRaw12(frame);
    if (!frame.valid || frame.width == 0 || frame.height == 0) {
        return false;
    }
    const size_t stride = frame.bytes_per_line >= frame.width ? frame.bytes_per_line : frame.width;
    if (!use_raw12 &&
        (frame.data.empty() || frame.data.size() < stride * static_cast<size_t>(frame.height))) {
        return false;
    }
    if (!std::isfinite(cx_px) || !std::isfinite(cy_px) ||
        !std::isfinite(radius_px) || radius_px < 4.0 ||
        !std::isfinite(crop_padding) || crop_padding < 1.0) {
        return false;
    }

    const int half = std::max(8, static_cast<int>(std::llround(radius_px * crop_padding)));
    const int side = 2 * half;
    linear_out.assign(static_cast<size_t>(side) * static_cast<size_t>(side), 0.0f);

    const double ped12 = use_raw12 ? static_cast<double>(frame.pedestal12) : 0.0;
    const double gain_scale = use_raw12
        ? (static_cast<double>(std::clamp<uint32_t>(frame.digital_gain, 1u, 16u)) / 16.0)
        : 1.0;
    const double center = static_cast<double>(side) * 0.5;
    for (int r = 0; r < side; ++r) {
        const double sy = cy_px + (static_cast<double>(r) + 0.5 - center);
        float* dst = linear_out.data() + static_cast<size_t>(r) * static_cast<size_t>(side);
        for (int c = 0; c < side; ++c) {
            const double sx = cx_px + (static_cast<double>(c) + 0.5 - center);
            const double v = use_raw12
                ? SampleBilinearRaw12GainMatched(frame, sx, sy, ped12, gain_scale)
                : SampleBilinearGray(frame, sx, sy);
            dst[c] = static_cast<float>(std::max(0.0, v));
        }
    }

    side_out = side;
    crop_radius_out = static_cast<float>(radius_px);
    return true;
}

}  // namespace golf_sim::v4
