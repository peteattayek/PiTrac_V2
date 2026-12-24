/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_ball_refiner.hpp"

#include <algorithm>
#include <array>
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

// Build orthonormal tangent basis (u0, u1) perpendicular to unit axis c.
void BuildTangentBasis(const Vec3d& c, Vec3d& u0, Vec3d& u1) {
    const Vec3d ref = (std::abs(c[0]) < 0.9) ? Vec3d{1.0, 0.0, 0.0} : Vec3d{0.0, 1.0, 0.0};
    const double proj = VecDot(ref, c);
    u0 = VecNormalize({ref[0] - proj * c[0], ref[1] - proj * c[1], ref[2] - proj * c[2]});
    u1 = VecCross(c, u0);
}

// Convert undistorted normalized (x_n, y_n, 1) to unit bearing ray s.
Vec3d PixelToUnitRay(const CameraIntrinsics& cam, double u, double v) {
    const Vec2d n = UndistortToNormalized(cam, {u, v});
    const double inv = 1.0 / std::sqrt(n[0] * n[0] + n[1] * n[1] + 1.0);
    return {n[0] * inv, n[1] * inv, inv};
}

// Mean projected pixel radius of sphere cone (c, alpha) around its projected center.
double ComputeApparentPixelRadius(const CameraIntrinsics& cam, const Vec3d& c, double alpha_rad) {
    const Vec2d center_px = ProjectDistortedPixel(cam, c);
    Vec3d u0{}, u1{};
    BuildTangentBasis(c, u0, u1);
    const double ca = std::cos(alpha_rad);
    const double sa = std::sin(alpha_rad);
    double r_sum = 0.0;
    constexpr int kSamples = 8;
    for (int k = 0; k < kSamples; ++k) {
        const double phi = (2.0 * kPi * static_cast<double>(k)) / static_cast<double>(kSamples);
        const double cp = std::cos(phi);
        const double sp = std::sin(phi);
        const Vec3d b = {
            ca * c[0] + sa * (cp * u0[0] + sp * u1[0]),
            ca * c[1] + sa * (cp * u0[1] + sp * u1[1]),
            ca * c[2] + sa * (cp * u0[2] + sp * u1[2]),
        };
        const Vec2d p = ProjectDistortedPixel(cam, b);
        r_sum += std::hypot(p[0] - center_px[0], p[1] - center_px[1]);
    }
    return r_sum / static_cast<double>(kSamples);
}

struct NeighborCircle {
    double cx = 0.0;
    double cy = 0.0;
    double r_excl_sq = 0.0;
};

struct ForegroundSampler {
    const RawFrame* frame = nullptr;
    const RawFrame* bg = nullptr;
    double bg_scale = 0.0;
    int w = 0;
    int h = 0;
    size_t stride = 0;
    size_t bg_stride = 0;
    bool use_raw12 = false;
    bool use_bg_raw12 = false;
    bool use_bg_grey = false;
    size_t row_bytes = 0;
    double ped_f = 0.0;
    double ped_bg = 0.0;
    double gain_scale = 1.0;
    uint16_t raw12_edge_sat = 3900;
    uint16_t raw12_inner_sat = 4080;
    uint8_t grey_sat = 252;

    bool Init(const RawFrame& f,
              const RawFrame* bg_f,
              double scale,
              uint16_t edge_sat12,
              uint16_t inner_sat12,
              uint8_t sat8) {
        if (!f.valid || f.width < 16u || f.height < 16u) return false;
        frame = &f;
        w = static_cast<int>(f.width);
        h = static_cast<int>(f.height);
        stride = f.bytes_per_line >= f.width ? f.bytes_per_line : f.width;
        use_raw12 = HasValidRaw12(f);
        if (!use_raw12 && (f.data.empty() || f.data.size() < stride * static_cast<size_t>(h))) {
            return false;
        }
        row_bytes = use_raw12 ? ((static_cast<size_t>(f.width) * 3u) / 2u) : 0u;
        ped_f = use_raw12 ? static_cast<double>(f.pedestal12) : 0.0;
        gain_scale = use_raw12
            ? (static_cast<double>(std::clamp<uint32_t>(f.digital_gain, 1u, 16u)) / 16.0)
            : 1.0;
        raw12_edge_sat = edge_sat12;
        raw12_inner_sat = inner_sat12;
        grey_sat = sat8;

        bg_scale = (std::isfinite(scale) && scale > 0.0) ? std::clamp(scale, 0.0, 1.0) : 0.0;
        if (bg_f != nullptr && bg_scale > 0.0 && bg_f->valid &&
            bg_f->width == f.width && bg_f->height == f.height) {
            if (use_raw12 && HasValidRaw12(*bg_f)) {
                bg = bg_f;
                use_bg_raw12 = true;
                ped_bg = static_cast<double>(bg_f->pedestal12);
            } else if (!use_raw12) {
                const size_t bs = bg_f->bytes_per_line >= bg_f->width ? bg_f->bytes_per_line : bg_f->width;
                if (bg_f->data.size() >= bs * static_cast<size_t>(h)) {
                    bg = bg_f;
                    bg_stride = bs;
                    use_bg_grey = true;
                }
            }
        }
        return true;
    }

    inline double TapFg(int x, int y, bool& edge_sat_out, bool& inner_sat_out) const {
        if (use_raw12) {
            const uint8_t* r_f = frame->raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
            const uint16_t raw = DecodeRaw12RowPixel(r_f, x);
            if (raw >= raw12_edge_sat) edge_sat_out = true;
            if (raw >= raw12_inner_sat) inner_sat_out = true;
            double sig = static_cast<double>(raw) - ped_f;
            if (use_bg_raw12) {
                const uint8_t* r_b = bg->raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
                const uint16_t b_raw = DecodeRaw12RowPixel(r_b, x);
                sig -= bg_scale * std::max(0.0, static_cast<double>(b_raw) - ped_bg);
            }
            return std::max(0.0, sig) * gain_scale;
        }
        const uint8_t g = frame->data[static_cast<size_t>(y) * stride + static_cast<size_t>(x)];
        if (g >= grey_sat) {
            edge_sat_out = true;
            inner_sat_out = true;
        }
        double sig = static_cast<double>(g);
        if (use_bg_grey) {
            const uint8_t gb = bg->data[static_cast<size_t>(y) * bg_stride + static_cast<size_t>(x)];
            sig -= bg_scale * static_cast<double>(gb);
        }
        return std::max(0.0, sig);
    }

    inline void SampleBilinear(double x, double y, double& fg_out, bool& edge_sat_out) const {
        const double xc = std::clamp(x, 0.0, static_cast<double>(w - 1));
        const double yc = std::clamp(y, 0.0, static_cast<double>(h - 1));
        const int x0 = static_cast<int>(std::floor(xc));
        const int y0 = static_cast<int>(std::floor(yc));
        const int x1 = std::min(x0 + 1, w - 1);
        const int y1 = std::min(y0 + 1, h - 1);
        const double fx = xc - static_cast<double>(x0);
        const double fy = yc - static_cast<double>(y0);

        bool es = false;
        bool is_dummy = false;
        const double p00 = TapFg(x0, y0, es, is_dummy);
        const double p10 = TapFg(x1, y0, es, is_dummy);
        const double p01 = TapFg(x0, y1, es, is_dummy);
        const double p11 = TapFg(x1, y1, es, is_dummy);

        const double top = p00 + fx * (p10 - p00);
        const double bot = p01 + fx * (p11 - p01);
        fg_out = top + fy * (bot - top);
        edge_sat_out = es;
    }
};

// Local L1-resident unpacked linear foreground + saturation patch around one ball ROI.
// Unpacks each Y12P pixel pair sequentially ONCE instead of ~10x redundant bit-decodes per bilinear sample.
struct LocalFgPatch {
    int x0 = 0;
    int y0 = 0;
    int pw = 0;
    int ph = 0;
    std::vector<float> fg;
    std::vector<uint8_t> edge_sat;
    std::vector<uint8_t> inner_sat;

    bool Build(const ForegroundSampler& s, double cx, double cy, double half_extent_px) {
        const int rx0 = std::max(0, static_cast<int>(std::floor(cx - half_extent_px)) & ~1);
        const int rx1 = std::min(s.w - 1, static_cast<int>(std::ceil(cx + half_extent_px)) | 1);
        const int ry0 = std::max(0, static_cast<int>(std::floor(cy - half_extent_px)));
        const int ry1 = std::min(s.h - 1, static_cast<int>(std::ceil(cy + half_extent_px)));
        if (rx1 <= rx0 || ry1 <= ry0) return false;
        x0 = rx0;
        y0 = ry0;
        pw = rx1 - rx0 + 1;
        ph = ry1 - ry0 + 1;
        const size_t n = static_cast<size_t>(pw) * static_cast<size_t>(ph);
        fg.resize(n);
        edge_sat.resize(n);
        inner_sat.resize(n);

        if (s.use_raw12) {
            const float ped_f = static_cast<float>(s.ped_f);
            const float ped_b = static_cast<float>(s.ped_bg);
            const float bsc = static_cast<float>(s.bg_scale);
            const float gsc = static_cast<float>(s.gain_scale);
            const uint16_t esat = s.raw12_edge_sat;
            const uint16_t isat = s.raw12_inner_sat;
            const int x_end = rx0 + pw;
            for (int y = ry0; y <= ry1; ++y) {
                const size_t dst_off = static_cast<size_t>(y - ry0) * static_cast<size_t>(pw);
                float* dfg = fg.data() + dst_off;
                uint8_t* des = edge_sat.data() + dst_off;
                uint8_t* dis = inner_sat.data() + dst_off;
                const uint8_t* rf = s.frame->raw12_tight.data() + static_cast<size_t>(y) * s.row_bytes + (static_cast<size_t>(rx0) / 2u) * 3u;
                const uint8_t* rb = s.use_bg_raw12
                    ? (s.bg->raw12_tight.data() + static_cast<size_t>(y) * s.row_bytes + (static_cast<size_t>(rx0) / 2u) * 3u)
                    : nullptr;
                int dx = 0;
                for (int x = rx0; x + 1 < x_end; x += 2, dx += 2) {
                    const uint16_t f0 = static_cast<uint16_t>((static_cast<uint16_t>(rf[0]) << 4) | (rf[2] & 0x0Fu));
                    const uint16_t f1 = static_cast<uint16_t>((static_cast<uint16_t>(rf[1]) << 4) | ((rf[2] >> 4) & 0x0Fu));
                    rf += 3;
                    des[dx] = (f0 >= esat) ? 1u : 0u;
                    des[dx + 1] = (f1 >= esat) ? 1u : 0u;
                    dis[dx] = (f0 >= isat) ? 1u : 0u;
                    dis[dx + 1] = (f1 >= isat) ? 1u : 0u;
                    float s0 = static_cast<float>(f0) - ped_f;
                    float s1 = static_cast<float>(f1) - ped_f;
                    if (rb != nullptr) {
                        const uint16_t b0 = static_cast<uint16_t>((static_cast<uint16_t>(rb[0]) << 4) | (rb[2] & 0x0Fu));
                        const uint16_t b1 = static_cast<uint16_t>((static_cast<uint16_t>(rb[1]) << 4) | ((rb[2] >> 4) & 0x0Fu));
                        rb += 3;
                        s0 -= bsc * std::max(0.0f, static_cast<float>(b0) - ped_b);
                        s1 -= bsc * std::max(0.0f, static_cast<float>(b1) - ped_b);
                    }
                    dfg[dx] = std::max(0.0f, s0) * gsc;
                    dfg[dx + 1] = std::max(0.0f, s1) * gsc;
                }
                if (dx < pw) {
                    bool e_s = false, i_s = false;
                    dfg[dx] = static_cast<float>(s.TapFg(rx0 + dx, y, e_s, i_s));
                    des[dx] = e_s ? 1u : 0u;
                    dis[dx] = i_s ? 1u : 0u;
                }
            }
        } else {
            const float bsc = static_cast<float>(s.bg_scale);
            const uint8_t gsat = s.grey_sat;
            for (int y = ry0; y <= ry1; ++y) {
                const size_t dst_off = static_cast<size_t>(y - ry0) * static_cast<size_t>(pw);
                float* dfg = fg.data() + dst_off;
                uint8_t* des = edge_sat.data() + dst_off;
                uint8_t* dis = inner_sat.data() + dst_off;
                const uint8_t* rf = s.frame->data.data() + static_cast<size_t>(y) * s.stride + rx0;
                const uint8_t* rb = s.use_bg_grey
                    ? (s.bg->data.data() + static_cast<size_t>(y) * s.bg_stride + rx0)
                    : nullptr;
                for (int dx = 0; dx < pw; ++dx) {
                    const uint8_t v = rf[dx];
                    const uint8_t is_s = (v >= gsat) ? 1u : 0u;
                    des[dx] = is_s;
                    dis[dx] = is_s;
                    float sig = static_cast<float>(v);
                    if (rb != nullptr) sig -= bsc * static_cast<float>(rb[dx]);
                    dfg[dx] = std::max(0.0f, sig);
                }
            }
        }
        return true;
    }

    inline void SampleBilinear(double x, double y, double& fg_out, bool& edge_sat_out) const {
        const double lx = std::clamp(x - static_cast<double>(x0), 0.0, static_cast<double>(pw - 1));
        const double ly = std::clamp(y - static_cast<double>(y0), 0.0, static_cast<double>(ph - 1));
        const int ix0 = static_cast<int>(lx);
        const int iy0 = static_cast<int>(ly);
        const int ix1 = std::min(ix0 + 1, pw - 1);
        const int iy1 = std::min(iy0 + 1, ph - 1);
        const double fx = lx - static_cast<double>(ix0);
        const double fy = ly - static_cast<double>(iy0);
        const size_t r0 = static_cast<size_t>(iy0) * static_cast<size_t>(pw);
        const size_t r1 = static_cast<size_t>(iy1) * static_cast<size_t>(pw);
        const double p00 = fg[r0 + static_cast<size_t>(ix0)];
        const double p10 = fg[r0 + static_cast<size_t>(ix1)];
        const double p01 = fg[r1 + static_cast<size_t>(ix0)];
        const double p11 = fg[r1 + static_cast<size_t>(ix1)];
        const double top = p00 + fx * (p10 - p00);
        const double bot = p01 + fx * (p11 - p01);
        fg_out = top + fy * (bot - top);
        edge_sat_out = (edge_sat[r0 + static_cast<size_t>(ix0)] |
                        edge_sat[r0 + static_cast<size_t>(ix1)] |
                        edge_sat[r1 + static_cast<size_t>(ix0)] |
                        edge_sat[r1 + static_cast<size_t>(ix1)]) != 0u;
    }
};

struct ConeEdgeSample {
    int ray_idx = 0;
    int sector_idx = 0;
    double phi_rad = 0.0;
    double s_offset_px = 0.0;
    double x_px = 0.0;
    double y_px = 0.0;
    Vec3d ray = {0.0, 0.0, 1.0};
    double grad_peak = 0.0;
    double rho_limb = 0.50;
    double bias_px = 0.0;
    double blur_px = std::numeric_limits<double>::quiet_NaN();
    double weight = 1.0;
};

struct DiskStats {
    double fg_dn = 0.0;
    double bg_dn = 0.0;
    double contrast_dn = 0.0;
    double texture_score = 1.0;
    double saturated_fraction = 0.0;
};

void BuildSiblingCircles(
    const BallDetection2D& initial,
    const std::vector<BallDetection2D>* neighbors,
    double exclude_scale,
    bool legacy_2d_self_tol,
    std::vector<NeighborCircle>& out) {
    out.clear();
    if (neighbors == nullptr || exclude_scale <= 0.0) return;
    if (out.capacity() < neighbors->size()) out.reserve(neighbors->size());
    for (const auto& nb : *neighbors) {
        if (!std::isfinite(nb.cx_px) || !std::isfinite(nb.cy_px) ||
            !std::isfinite(nb.radius_px) || nb.radius_px < 4.0) {
            continue;
        }
        const double d_self = std::hypot(nb.cx_px - initial.cx_px, nb.cy_px - initial.cy_px);
        if (legacy_2d_self_tol) {
            if (d_self < 1e-3) {
                continue;
            }
        } else {
            const double r_min = std::min(initial.radius_px, nb.radius_px);
            if (d_self < 0.45 * r_min) {
                continue;
            }
        }
        const double r_excl = exclude_scale * nb.radius_px;
        out.push_back(NeighborCircle{nb.cx_px, nb.cy_px, r_excl * r_excl});
    }
}

inline bool InsideAnyNeighbor(const std::vector<NeighborCircle>& nbs, double px, double py) {
    for (const auto& nb : nbs) {
        const double dx = px - nb.cx;
        const double dy = py - nb.cy;
        if (dx * dx + dy * dy <= nb.r_excl_sq) return true;
    }
    return false;
}

struct ConeRefinerScratch {
    LocalFgPatch patch;
    std::vector<NeighborCircle> siblings;
    std::vector<ConeEdgeSample> edges;
    std::vector<double> inner_vals;
    std::vector<double> inner_unsat_vals;
    std::vector<double> outer_vals;
    std::vector<Vec2d> rim_p0;
    std::vector<Vec2d> rim_norm;
    std::vector<uint8_t> ray_enabled;
    std::vector<uint8_t> ray_below_turf;
    std::vector<float> raw_fg;
    std::vector<float> sm_fg;
    std::vector<uint8_t> ok_mask;
    std::vector<uint8_t> sat_mask;
    std::vector<double> bp;
    std::vector<uint8_t> bok;
    // Stage-1 & Stage-2 solver scratch (preserved capacities -> 0 heap allocs once warmed)
    std::vector<double> limb_blurs;
    std::vector<double> res_vec;
    std::vector<double> w_rob;
    std::vector<double> inlier_angles;
    std::vector<double> base_weight;
    std::vector<int> antipode_edge_idx;
    std::vector<int> ray_to_edge;
    std::vector<double> paired_w;
    std::vector<double> r0_vec;
    std::vector<double> q0_vec;
    std::vector<double> q1_vec;
    std::vector<double> g_vec;
    std::vector<double> w_final;
    std::vector<double> w_sym;
};

ConeRefinerScratch& GetScratch() {
    thread_local ConeRefinerScratch s;
    return s;
}

inline double SmallMedian(double* arr, int n) {
    if (n <= 0) return 0.0;
    if (n == 1) return arr[0];
    if (n == 2) return 0.5 * (arr[0] + arr[1]);
    // Tiny insertion sort (n <= 16): zero allocations, branch-predictable!
    for (int i = 1; i < n; ++i) {
        const double v = arr[i];
        int j = i - 1;
        while (j >= 0 && arr[j] > v) {
            arr[j + 1] = arr[j];
            --j;
        }
        arr[j + 1] = v;
    }
    const int mid = n / 2;
    return ((n & 1) != 0) ? arr[mid] : 0.5 * (arr[mid - 1] + arr[mid]);
}

DiskStats ComputeDiskStatsFromPatch(
    const LocalFgPatch& patch,
    double cx,
    double cy,
    double r0,
    const std::vector<NeighborCircle>& siblings,
    ConeRefinerScratch& sc) {
    DiskStats st{};
    const int xmin = std::max(patch.x0, static_cast<int>(std::floor(cx - 1.45 * r0)));
    const int xmax = std::min(patch.x0 + patch.pw - 1, static_cast<int>(std::ceil(cx + 1.45 * r0)));
    const int ymin = std::max(patch.y0, static_cast<int>(std::floor(cy - 1.45 * r0)));
    const int ymax = std::min(patch.y0 + patch.ph - 1, static_cast<int>(std::ceil(cy + 1.45 * r0)));
    const int step = (r0 >= 32.0) ? 4 : ((r0 >= 16.0) ? 2 : 1);

    auto& inner_vals = sc.inner_vals;
    auto& inner_unsat_vals = sc.inner_unsat_vals;
    auto& outer_vals = sc.outer_vals;
    inner_vals.clear();
    inner_unsat_vals.clear();
    outer_vals.clear();

    size_t inner_total = 0;
    size_t inner_sat = 0;
    const double r_in_sq = (0.65 * r0) * (0.65 * r0);
    const double r_bg_lo_sq = (1.18 * r0) * (1.18 * r0);
    const double r_bg_hi_sq = (1.45 * r0) * (1.45 * r0);

    for (int y = ymin; y <= ymax; y += step) {
        const double dy = static_cast<double>(y) - cy;
        const size_t row_off = static_cast<size_t>(y - patch.y0) * static_cast<size_t>(patch.pw);
        for (int x = xmin; x <= xmax; x += step) {
            const double dx = static_cast<double>(x) - cx;
            const double d2 = dx * dx + dy * dy;
            const size_t idx = row_off + static_cast<size_t>(x - patch.x0);
            if (d2 <= r_in_sq) {
                const double val = patch.fg[idx];
                ++inner_total;
                if (patch.inner_sat[idx]) ++inner_sat;
                inner_vals.push_back(val);
                if (!patch.edge_sat[idx]) inner_unsat_vals.push_back(val);
            } else if (d2 >= r_bg_lo_sq && d2 <= r_bg_hi_sq) {
                if (!InsideAnyNeighbor(siblings, static_cast<double>(x), static_cast<double>(y))) {
                    outer_vals.push_back(patch.fg[idx]);
                }
            }
        }
    }

    st.saturated_fraction = inner_total > 0
        ? static_cast<double>(inner_sat) / static_cast<double>(inner_total)
        : 0.0;
    if (inner_unsat_vals.size() >= 16u) {
        st.fg_dn = Percentile(inner_unsat_vals, 0.80);
    } else {
        st.fg_dn = inner_vals.empty() ? 0.0 : Percentile(inner_vals, 0.80);
    }
    st.bg_dn = outer_vals.empty() ? 0.0 : Percentile(outer_vals, 0.25);
    st.contrast_dn = st.fg_dn - st.bg_dn;

    if (inner_vals.size() >= 16 && st.contrast_dn > 1.0) {
        const double mean = std::accumulate(inner_vals.begin(), inner_vals.end(), 0.0) /
                            static_cast<double>(inner_vals.size());
        double var = 0.0;
        for (double v : inner_vals) {
            const double d = v - mean;
            var += d * d;
        }
        const double sd = std::sqrt(var / static_cast<double>(inner_vals.size()));
        st.texture_score = std::clamp(sd / std::max(12.0, 0.25 * st.contrast_dn), 0.0, 1.0);
    }
    return st;
}

// Build normalized radial DoG (-dI/dr) kernel at step dr and sigma sigma_px into stack buffer.
// Convention: sum_j k[j] * I(s + j*dr) = -dI/dr (positive for bright inside -> dark outside).
void BuildRadialDogKernel(double sigma_px, double dr, float (&dog_f_out)[32], int& half_width_out) {
    const double sig = std::max(0.5, sigma_px);
    const int K = std::clamp(static_cast<int>(std::ceil(3.0 * sig / dr)), 2, 15);
    half_width_out = K;
    double raw[32] = {};
    double norm_denom = 0.0;
    for (int j = -K; j <= K; ++j) {
        const double x = static_cast<double>(j) * dr;
        const double w = (x / (sig * sig)) * std::exp(-0.5 * (x * x) / (sig * sig));
        raw[j + K] = w;
        norm_denom += w * x;
    }
    for (int i = 0; i < 32; ++i) dog_f_out[i] = 0.0f;
    if (norm_denom > 1e-12) {
        for (int j = -K; j <= K; ++j) {
            dog_f_out[j + K] = static_cast<float>(-raw[j + K] / norm_denom);
        }
    }
}

// Extract conformal ellipse-aligned rim edge points around predicted 3D sphere center X_seed_cam.
// Writes output into `sc.edges` (reusing its capacity for zero per-call heap allocations).
void ExtractConformalRimEdges(
    const LocalFgPatch& patch,
    int img_w,
    int img_h,
    const CameraIntrinsics& cam,
    const Vec3d& X_seed_cam,
    double r_nom_px,
    const DiskStats& stats,
    const ConeRefinerConfig& cfg,
    const std::vector<NeighborCircle>& siblings,
    const StereoConeContext* ctx,
    bool compute_blur_width,
    double search_half_px,
    ConeRefinerScratch& sc,
    Vec3d& u0_out,
    Vec3d& u1_out) {

    auto& edges = sc.edges;
    edges.clear();
    const double d_seed = VecNorm(X_seed_cam);
    if (!std::isfinite(d_seed) || d_seed <= cfg.ball_radius_m * 1.15) return;
    const Vec3d c_seed = {X_seed_cam[0] / d_seed, X_seed_cam[1] / d_seed, X_seed_cam[2] / d_seed};
    const double alpha_seed = std::asin(std::clamp(cfg.ball_radius_m / d_seed, 1e-4, 0.95));

    BuildTangentBasis(c_seed, u0_out, u1_out);

    const int n_az = std::max(24, cfg.num_rays);
    const int n_sec = std::max(8, cfg.num_sectors);
    const double dr = std::max(0.25, cfg.radial_step_px);
    int k_dog = 6;
    float dog_f[32];
    BuildRadialDogKernel(cfg.dog_sigma_px, dr, dog_f, k_dog);

    const double blur_half_px = compute_blur_width ? std::max(18.0, 0.40 * r_nom_px) : 0.0;
    // Account for predicted motion-blur ramp half-width when sizing outer tail/far-bg windows.
    double motion_blur_pad_px = 0.0;
    double motion_blur_px = 0.0;
    double motion_psi_v = 0.0;
    bool has_motion_axis = false;
    if (ctx != nullptr && ctx->has_velocity && ctx->pulse_width_us > 0.0) {
        const double dt = ctx->pulse_width_us * 1e-6;
        const Vec3d X_end = {
            X_seed_cam[0] + ctx->v_cam_mps[0] * dt,
            X_seed_cam[1] + ctx->v_cam_mps[1] * dt,
            X_seed_cam[2] + ctx->v_cam_mps[2] * dt,
        };
        if (X_end[2] > 0.05) {
            const Vec2d p_s = ProjectDistortedPixel(cam, X_seed_cam);
            const Vec2d p_e = ProjectDistortedPixel(cam, X_end);
            const double bpx = std::hypot(p_e[0] - p_s[0], p_e[1] - p_s[1]);
            if (std::isfinite(bpx) && bpx > 1.0) {
                motion_blur_px = bpx;
                motion_blur_pad_px = std::min(10.0, 0.5 * bpx);
                const double de = VecNorm(X_end);
                if (de > 1e-6) {
                    const Vec3d ce = {X_end[0] / de, X_end[1] / de, X_end[2] / de};
                    const Vec3d dc = {ce[0] - c_seed[0], ce[1] - c_seed[1], ce[2] - c_seed[2]};
                    const double dv0 = VecDot(dc, u0_out);
                    const double dv1 = VecDot(dc, u1_out);
                    if (std::hypot(dv0, dv1) > 1e-9) {
                        motion_psi_v = std::atan2(dv1, dv0);
                        has_motion_axis = true;
                    }
                }
            }
        }
    }
    const double far_hi_px = 8.5 + motion_blur_pad_px;
    // Keep conformal strip tight around search_half + tail margin; measure wide blur_px on strided rays!
    const double strip_half_px = search_half_px + std::max(far_hi_px + 0.5, k_dog * dr + 1.0);
    const int n_steps = static_cast<int>(std::floor((2.0 * strip_half_px) / dr)) + 1;
    if (n_steps < 2 * k_dog + 5) return;

    const int k_sat = std::max(1, static_cast<int>(std::llround(2.5 / dr)));
    const int k_in_lo = std::max(1, static_cast<int>(std::llround(1.5 / dr)));
    const int k_in_hi = std::max(k_in_lo + 1, static_cast<int>(std::llround((5.0 + motion_blur_pad_px) / dr)));
    const int k_out_lo = std::max(2, static_cast<int>(std::llround((2.5 + 0.5 * motion_blur_pad_px) / dr)));
    const int k_out_hi = std::max(k_out_lo + 1, static_cast<int>(std::llround((4.5 + 0.75 * motion_blur_pad_px) / dr)));
    const int k_far_lo = std::max(k_out_hi + 1, static_cast<int>(std::llround((6.0 + motion_blur_pad_px) / dr)));
    const int k_far_hi = std::max(k_far_lo + 1, static_cast<int>(std::llround(far_hi_px / dr)));

    const int m_search_lo = std::max(
        std::max(k_dog + 1, k_in_lo + 1),
        static_cast<int>(std::floor((strip_half_px - search_half_px) / dr)));
    const int m_search_hi = std::min(
        n_steps - std::max(k_dog + 2, k_out_hi + 1),
        static_cast<int>(std::ceil((strip_half_px + search_half_px) / dr)));
    if (m_search_lo >= m_search_hi) return;

    const double ca = std::cos(alpha_seed);
    const double sa = std::sin(alpha_seed);
    const double ca_p = std::cos(alpha_seed + 1e-3);
    const double sa_p = std::sin(alpha_seed + 1e-3);

    const bool use_turf_mask = (ctx != nullptr && ctx->has_world_pose && ctx->turf_world_z_m.has_value());
    const double turf_z_limit = use_turf_mask ? (*ctx->turf_world_z_m + cfg.turf_clearance_m) : -1e9;
    const double d_cos_alpha = d_seed * ca;
    int turf_masked_rays = 0;

    auto& rim_p0 = sc.rim_p0;
    auto& rim_norm = sc.rim_norm;
    auto& ray_enabled = sc.ray_enabled;
    auto& ray_below_turf = sc.ray_below_turf;
    rim_p0.resize(static_cast<size_t>(n_az));
    rim_norm.resize(static_cast<size_t>(n_az));
    ray_enabled.assign(static_cast<size_t>(n_az), 1u);
    ray_below_turf.assign(static_cast<size_t>(n_az), 0u);

    const double min_x = std::max(cfg.border_margin_px, static_cast<double>(patch.x0));
    const double max_x = std::min(static_cast<double>(img_w - 1) - cfg.border_margin_px,
                                  static_cast<double>(patch.x0 + patch.pw - 1));
    const double min_y = std::max(cfg.border_margin_px, static_cast<double>(patch.y0));
    const double max_y = std::min(static_cast<double>(img_h - 1) - cfg.border_margin_px,
                                  static_cast<double>(patch.y0 + patch.ph - 1));

    for (int k = 0; k < n_az; ++k) {
        const double phi = (2.0 * kPi * static_cast<double>(k)) / static_cast<double>(n_az);
        const double cp = std::cos(phi);
        const double sp = std::sin(phi);
        const Vec3d w_dir = {
            cp * u0_out[0] + sp * u1_out[0],
            cp * u0_out[1] + sp * u1_out[1],
            cp * u0_out[2] + sp * u1_out[2],
        };
        const Vec3d b_ray = {
            ca * c_seed[0] + sa * w_dir[0],
            ca * c_seed[1] + sa * w_dir[1],
            ca * c_seed[2] + sa * w_dir[2],
        };
        if (b_ray[2] <= 1e-3) {
            ray_enabled[static_cast<size_t>(k)] = 0u;
            continue;
        }
        if (use_turf_mask) {
            const Vec3d p_cam = {d_cos_alpha * b_ray[0], d_cos_alpha * b_ray[1], d_cos_alpha * b_ray[2]};
            const double p_world_z =
                ctx->R_world_from_cam[2][0] * p_cam[0] +
                ctx->R_world_from_cam[2][1] * p_cam[1] +
                ctx->R_world_from_cam[2][2] * p_cam[2] +
                ctx->t_world_cam[2];
            if (p_world_z < turf_z_limit) {
                ray_below_turf[static_cast<size_t>(k)] = 1u;
                ++turf_masked_rays;
            }
        }
        const Vec3d b_out = {
            ca_p * c_seed[0] + sa_p * w_dir[0],
            ca_p * c_seed[1] + sa_p * w_dir[1],
            ca_p * c_seed[2] + sa_p * w_dir[2],
        };
        const Vec2d p0 = ProjectDistortedPixel(cam, b_ray);
        const Vec2d p1 = ProjectDistortedPixel(cam, b_out);
        const double nx = p1[0] - p0[0];
        const double ny = p1[1] - p0[1];
        const double nn = std::hypot(nx, ny);
        if (!std::isfinite(nn) || nn < 1e-9) {
            ray_enabled[static_cast<size_t>(k)] = 0u;
            continue;
        }
        rim_p0[static_cast<size_t>(k)] = p0;
        rim_norm[static_cast<size_t>(k)] = {nx / nn, ny / nn};
    }

    const size_t grid_size = static_cast<size_t>(n_az) * static_cast<size_t>(n_steps);
    auto& raw_fg = sc.raw_fg;
    auto& ok_mask = sc.ok_mask;
    auto& sat_mask = sc.sat_mask;
    auto& sm_fg = sc.sm_fg;
    raw_fg.resize(grid_size);
    ok_mask.assign(grid_size, 0u);
    sat_mask.assign(grid_size, 0u);
    sm_fg.resize(grid_size);

    const bool has_siblings = !siblings.empty();
    for (int k = 0; k < n_az; ++k) {
        if (!ray_enabled[static_cast<size_t>(k)]) continue;
        const Vec2d p0 = rim_p0[static_cast<size_t>(k)];
        const Vec2d nrm = rim_norm[static_cast<size_t>(k)];
        const size_t base = static_cast<size_t>(k) * static_cast<size_t>(n_steps);
        double sx = p0[0] - strip_half_px * nrm[0];
        double sy = p0[1] - strip_half_px * nrm[1];
        const double dsx = dr * nrm[0];
        const double dsy = dr * nrm[1];
        for (int m = 0; m < n_steps; ++m, sx += dsx, sy += dsy) {
            if (sx < min_x || sx > max_x || sy < min_y || sy > max_y) continue;
            double fg_val = 0.0;
            bool is_sat = false;
            patch.SampleBilinear(sx, sy, fg_val, is_sat);
            raw_fg[base + static_cast<size_t>(m)] = static_cast<float>(fg_val);
            ok_mask[base + static_cast<size_t>(m)] = 1u;
            sat_mask[base + static_cast<size_t>(m)] = is_sat ? 1u : 0u;
        }
    }

    // Azimuthal 3-tap smoothing [0.25, 0.50, 0.25] strictly along conformal ellipse tangent,
    // renormalizing across valid unmasked neighbor rays.
    for (int k = 0; k < n_az; ++k) {
        if (!ray_enabled[static_cast<size_t>(k)]) continue;
        const int kp = (k + n_az - 1) % n_az;
        const int kn = (k + 1) % n_az;
        const size_t base = static_cast<size_t>(k) * static_cast<size_t>(n_steps);
        const size_t base_p = static_cast<size_t>(kp) * static_cast<size_t>(n_steps);
        const size_t base_n = static_cast<size_t>(kn) * static_cast<size_t>(n_steps);
        for (int m = 0; m < n_steps; ++m) {
            const size_t idx = base + static_cast<size_t>(m);
            if (!ok_mask[idx]) continue;
            const size_t idx_p = base_p + static_cast<size_t>(m);
            const size_t idx_n = base_n + static_cast<size_t>(m);
            const bool vp = (ok_mask[idx_p] && !sat_mask[idx_p]);
            const bool vn = (ok_mask[idx_n] && !sat_mask[idx_n]);
            if (vp && vn) {
                sm_fg[idx] = 0.25f * raw_fg[idx_p] + 0.50f * raw_fg[idx] + 0.25f * raw_fg[idx_n];
            } else {
                float wsum = 0.50f;
                float vsum = 0.50f * raw_fg[idx];
                if (vp) { wsum += 0.25f; vsum += 0.25f * raw_fg[idx_p]; }
                if (vn) { wsum += 0.25f; vsum += 0.25f * raw_fg[idx_n]; }
                sm_fg[idx] = vsum / wsum;
            }
        }
    }

    const double min_grad = std::max(cfg.min_grad_floor_dn_per_px, cfg.min_grad_frac * stats.contrast_dn);
    const double min_drop = std::max(cfg.min_drop_floor_dn, cfg.min_drop_frac * stats.contrast_dn);
    const double bg_floor = std::max(0.0, stats.bg_dn);

    if (edges.capacity() < static_cast<size_t>(n_az)) edges.reserve(static_cast<size_t>(n_az));
    auto eval_dog = [&](const float* sm_row, const uint8_t* ok_row, int m, double& g_out) -> bool {
        float acc = 0.0f;
        for (int j = -k_dog; j <= k_dog; ++j) {
            const size_t idx = static_cast<size_t>(m + j);
            if (!ok_row[idx]) return false;
            acc += dog_f[j + k_dog] * sm_row[idx];
        }
        g_out = static_cast<double>(acc);
        return true;
    };

    for (int k = 0; k < n_az; ++k) {
        if (!ray_enabled[static_cast<size_t>(k)]) continue;
        const size_t base = static_cast<size_t>(k) * static_cast<size_t>(n_steps);
        const float* sm_row = sm_fg.data() + base;
        const uint8_t* ok_row = ok_mask.data() + base;
        const uint8_t* sat_row = sat_mask.data() + base;

        // Lazy outside-in DoG scan: evaluate 3-tap sliding gradient window only down to best_m!
        int best_m = -1;
        double g_best = 0.0, g_best_prev = 0.0, g_best_next = 0.0;
        double g_hi = 0.0, g_mid = 0.0, g_lo = 0.0;
        bool ok_hi = eval_dog(sm_row, ok_row, m_search_hi + 1, g_hi);
        bool ok_mid = eval_dog(sm_row, ok_row, m_search_hi, g_mid);

        const int kp = (k + n_az - 1) % n_az;
        const int kn = (k + 1) % n_az;
        const uint8_t* sat_p = sat_mask.data() + static_cast<size_t>(kp) * static_cast<size_t>(n_steps);
        const uint8_t* sat_n = sat_mask.data() + static_cast<size_t>(kn) * static_cast<size_t>(n_steps);

        for (int m = m_search_hi; m >= m_search_lo; --m) {
            const bool ok_lo = eval_dog(sm_row, ok_row, m - 1, g_lo);
            const bool is_peak = ok_hi && ok_mid && ok_lo &&
                                 g_mid >= min_grad && g_mid >= g_lo && g_mid >= g_hi;
            if (is_peak) {
                bool has_sat = false;
                if (has_siblings) {
                    const double s_cand = -strip_half_px + static_cast<double>(m) * dr;
                    const Vec2d p0_k = rim_p0[static_cast<size_t>(k)];
                    const Vec2d nrm_k = rim_norm[static_cast<size_t>(k)];
                    const double cx_m = p0_k[0] + s_cand * nrm_k[0];
                    const double cy_m = p0_k[1] + s_cand * nrm_k[1];
                    const double cx_o = cx_m + 2.0 * nrm_k[0];
                    const double cy_o = cy_m + 2.0 * nrm_k[1];
                    if (InsideAnyNeighbor(siblings, cx_m, cy_m) || InsideAnyNeighbor(siblings, cx_o, cy_o)) {
                        has_sat = true;
                    }
                }
                const int ms_lo = std::max(0, m - k_sat);
                const int ms_hi = std::min(n_steps - 1, m + k_sat);
                for (int ms = ms_lo; ms <= ms_hi && !has_sat; ++ms) {
                    const size_t msu = static_cast<size_t>(ms);
                    if (!ok_row[msu] || sat_row[msu] || sat_p[msu] || sat_n[msu]) {
                        has_sat = true;
                        break;
                    }
                }
                if (!has_sat) {
                    const int mo_lo = m + k_out_lo;
                    const int mo_hi = std::min(n_steps - 1, m + k_out_hi);
                    bool out_ok = (mo_lo <= mo_hi);
                    double out_sum = 0.0;
                    int out_cnt = 0;
                    for (int mo = mo_lo; mo <= mo_hi && out_ok; ++mo) {
                        if (!ok_row[static_cast<size_t>(mo)]) { out_ok = false; break; }
                        out_sum += sm_row[static_cast<size_t>(mo)];
                        ++out_cnt;
                    }
                    if (out_ok && out_cnt > 0) {
                        const double outer_tail = out_sum / static_cast<double>(out_cnt);
                        const int mi_lo = std::max(0, m - k_in_hi);
                        const int mi_hi = m - k_in_lo;
                        double inner_max = -1.0;
                        for (int mi = mi_lo; mi <= mi_hi; ++mi) {
                            if (ok_row[static_cast<size_t>(mi)]) {
                                inner_max = std::max(inner_max, static_cast<double>(sm_row[static_cast<size_t>(mi)]));
                            }
                        }
                        const double drop = inner_max - outer_tail;
                        if (inner_max >= 0.0 && drop >= min_drop) {
                            double local_far_bg = bg_floor;
                            const int mf_lo = m + k_far_lo;
                            const int mf_hi = std::min(n_steps - 1, m + k_far_hi);
                            double fsum = 0.0;
                            int fcnt = 0;
                            for (int mf = mf_lo; mf <= mf_hi; ++mf) {
                                if (ok_row[static_cast<size_t>(mf)]) {
                                    fsum += sm_row[static_cast<size_t>(mf)];
                                    ++fcnt;
                                }
                            }
                            if (fcnt >= 2) {
                                local_far_bg = std::max(bg_floor, fsum / static_cast<double>(fcnt));
                            }
                            const double outer_tail_local = std::max(0.0, outer_tail - local_far_bg);
                            if (outer_tail_local < cfg.flat_tail_slope * drop + cfg.flat_tail_offset_dn &&
                                outer_tail <= stats.bg_dn + 0.42 * stats.contrast_dn + 4.0) {
                                best_m = m;
                                g_best = g_mid;
                                g_best_prev = g_lo;
                                g_best_next = g_hi;
                                break;
                            }
                        }
                    }
                }
            }
            // Slide 3-tap window inward by 1 step
            ok_hi = ok_mid; g_hi = g_mid;
            ok_mid = ok_lo; g_mid = g_lo;
        }
        if (best_m < 0) continue;

        // Parabolic subpixel peak interpolation
        double delta = 0.0;
        {
            const double denom = g_best_prev - 2.0 * g_best + g_best_next;
            if (std::abs(denom) > 1e-6) {
                delta = std::clamp(0.5 * (g_best_prev - g_best_next) / denom, -0.5, 0.5);
            }
        }

        const double s_edge = -strip_half_px + (static_cast<double>(best_m) + delta) * dr;
        const Vec2d p0 = rim_p0[static_cast<size_t>(k)];
        const Vec2d nrm = rim_norm[static_cast<size_t>(k)];
        const double ex = p0[0] + s_edge * nrm[0];
        const double ey = p0[1] + s_edge * nrm[1];
        if (ex < min_x || ex > max_x || ey < min_y || ey > max_y) continue;
        if (InsideAnyNeighbor(siblings, ex, ey)) continue;

        // Measure honest 10%->90% blur width on 24 strided rays directly via patch (fast & wide-window safe)
        double edge_blur = std::numeric_limits<double>::quiet_NaN();
        if (compute_blur_width && (k % 5 == 0)) {
            const double bh_px = blur_half_px;
            const int b_steps = static_cast<int>(std::floor((2.0 * bh_px) / dr)) + 1;
            const int b_mid = b_steps / 2;
            if (b_steps >= 9) {
                auto& bp = sc.bp;
                auto& bok = sc.bok;
                bp.assign(static_cast<size_t>(b_steps), 0.0);
                bok.assign(static_cast<size_t>(b_steps), 0u);
                for (int bs = 0; bs < b_steps; ++bs) {
                    const double off = static_cast<double>(bs - b_mid) * dr;
                    const double bx = ex + off * nrm[0];
                    const double by = ey + off * nrm[1];
                    if (bx >= min_x && bx <= max_x && by >= min_y && by <= max_y && !InsideAnyNeighbor(siblings, bx, by)) {
                        bool bsat = false;
                        patch.SampleBilinear(bx, by, bp[static_cast<size_t>(bs)], bsat);
                        bok[static_cast<size_t>(bs)] = 1u;
                    }
                }
                auto bgrad = [&](int idx) -> double {
                    if (idx < 2 || idx + 2 >= b_steps || !bok[static_cast<size_t>(idx - 2)] || !bok[static_cast<size_t>(idx + 2)]) return 0.0;
                    return (bp[static_cast<size_t>(idx - 2)] - bp[static_cast<size_t>(idx + 2)]) / (4.0 * dr);
                };
                const double gp_loc = std::max(g_best, bgrad(b_mid));
                int s_in = b_mid;
                while (s_in > 2 && bok[static_cast<size_t>(s_in - 1)] && bgrad(s_in) > 0.05 * gp_loc) {
                    if (s_in < b_mid && bp[static_cast<size_t>(s_in - 1)] < bp[static_cast<size_t>(s_in)] - 0.5) break;
                    --s_in;
                }
                const bool in_ok = bok[static_cast<size_t>(s_in)] && !(s_in == 2 && bgrad(s_in) > 0.15 * gp_loc);
                int s_out = b_mid;
                while (s_out + 3 < b_steps && bok[static_cast<size_t>(s_out + 1)] && bgrad(s_out) > 0.05 * gp_loc) {
                    if (s_out > b_mid && bp[static_cast<size_t>(s_out + 1)] > bp[static_cast<size_t>(s_out)] + 0.5) break;
                    ++s_out;
                }
                const bool out_ok_b = bok[static_cast<size_t>(s_out)] && !(s_out + 3 == b_steps && bgrad(s_out) > 0.15 * gp_loc);
                if (in_ok && out_ok_b) {
                    const double hi = bp[static_cast<size_t>(s_in)];
                    const double lo = bp[static_cast<size_t>(s_out)];
                    if (hi - lo >= min_drop) {
                        const double lvl90 = lo + 0.90 * (hi - lo);
                        const double lvl10 = lo + 0.10 * (hi - lo);
                        bool fhi = false, flo = false;
                        double phi_p = static_cast<double>(b_mid), plo_p = static_cast<double>(b_mid);
                        for (int s = b_mid; s >= s_in; --s) {
                            if (bp[static_cast<size_t>(s)] >= lvl90) {
                                fhi = true;
                                if (s < b_mid) {
                                    const double v0 = bp[static_cast<size_t>(s)], v1 = bp[static_cast<size_t>(s + 1)];
                                    phi_p = static_cast<double>(s) + ((v0 > v1 + 1e-9) ? std::clamp((v0 - lvl90) / (v0 - v1), 0.0, 1.0) : 0.0);
                                } else phi_p = static_cast<double>(s);
                                break;
                            }
                        }
                        for (int s = b_mid; s <= s_out; ++s) {
                            if (bp[static_cast<size_t>(s)] <= lvl10) {
                                flo = true;
                                if (s > b_mid) {
                                    const double v0 = bp[static_cast<size_t>(s - 1)], v1 = bp[static_cast<size_t>(s)];
                                    plo_p = static_cast<double>(s - 1) + ((v0 > v1 + 1e-9) ? std::clamp((v0 - lvl10) / (v0 - v1), 0.0, 1.0) : 1.0);
                                } else plo_p = static_cast<double>(s);
                                break;
                            }
                        }
                        if (fhi && flo && plo_p >= phi_p) {
                            edge_blur = std::max(0.5, (plo_p - phi_p) * dr);
                        }
                    }
                }
            }
        }

        // Measure raw inner limb signal above local outer background at -3.0 px
        double limb_sig_val = 0.0;
        {
            const int m_ref = std::max(0, best_m - static_cast<int>(std::llround(3.0 / dr)));
            const int m_far = std::min(n_steps - 1, best_m + k_far_lo);
            const double i_ref = ok_row[static_cast<size_t>(m_ref)] ? sm_row[static_cast<size_t>(m_ref)] : 0.0;
            const double i_far = ok_row[static_cast<size_t>(m_far)] ? sm_row[static_cast<size_t>(m_far)] : bg_floor;
            const double base_bg = std::max(bg_floor, i_far);
            limb_sig_val = std::max(0.0, i_ref - base_bg);
        }

        ConeEdgeSample sample{};
        sample.ray_idx = k;
        sample.sector_idx = (k * n_sec) / n_az;
        sample.phi_rad = (2.0 * kPi * static_cast<double>(k)) / static_cast<double>(n_az);
        sample.s_offset_px = s_edge;
        sample.x_px = ex;
        sample.y_px = ey;
        sample.ray = PixelToUnitRay(cam, ex, ey);
        sample.grad_peak = g_best;
        sample.rho_limb = limb_sig_val;
        sample.bias_px = cfg.bias_px;
        sample.blur_px = edge_blur;
        sample.weight = 1.0;
        edges.push_back(sample);
    }

    // Intra-sector spike filter using zero-allocation fixed stack buffers (n_sec <= 32, <= 16 rays/sector).
    constexpr int kMaxSec = 32;
    constexpr int kMaxPerSec = 16;
    const int n_sec_clamped = std::min(n_sec, kMaxSec);
    if (edges.size() >= 12u) {
        double sec_buf[kMaxSec][kMaxPerSec];
        int sec_cnt[kMaxSec] = {};
        for (const auto& e : edges) {
            const int si = std::min(e.sector_idx, n_sec_clamped - 1);
            if (sec_cnt[si] < kMaxPerSec) sec_buf[si][sec_cnt[si]++] = e.s_offset_px;
        }
        double sec_med[kMaxSec] = {};
        bool sec_has_med[kMaxSec] = {};
        for (int s = 0; s < n_sec_clamped; ++s) {
            if (sec_cnt[s] >= 3) {
                sec_med[s] = SmallMedian(sec_buf[s], sec_cnt[s]);
                sec_has_med[s] = true;
            }
        }
        size_t dst_i = 0;
        for (size_t i = 0; i < edges.size(); ++i) {
            const int si = std::min(edges[i].sector_idx, n_sec_clamped - 1);
            if (sec_has_med[si] && std::abs(edges[i].s_offset_px - sec_med[si]) > 1.8) continue;
            if (dst_i != i) edges[dst_i] = edges[i];
            ++dst_i;
        }
        edges.resize(dst_i);
    }

    // Apply shared world-Z turf masking radiometrically safely: drop edges below turf_z_limit
    // EXCEPT when a high camera looking down over a foreground turf lip clearly sees an
    // unoccluded, clean-dark-background, strobe-facing bright limb below turf_z_limit
    // (strictly sharper & brighter than the shadowed upper arc above turf_z_limit).
    if (turf_masked_rays > 0 && !edges.empty()) {
        auto arr_pct_local = [](double* a, int n, double q) -> double {
            const int idx = std::clamp(static_cast<int>(q * static_cast<double>(n - 1)), 0, n - 1);
            std::nth_element(a, a + idx, a + n);
            return a[idx];
        };
        double g_abv[256], sig_abv[256];
        double g_blw[256], sig_blw[256], s_blw[256];
        int n_abv = 0, n_blw = 0;
        for (const auto& e : edges) {
            const bool is_blw = (e.ray_idx >= 0 &&
                                 static_cast<size_t>(e.ray_idx) < ray_below_turf.size() &&
                                 ray_below_turf[static_cast<size_t>(e.ray_idx)] != 0u);
            if (is_blw) {
                if (n_blw < 256) {
                    g_blw[n_blw] = e.grad_peak;
                    sig_blw[n_blw] = e.rho_limb;
                    s_blw[n_blw] = e.s_offset_px;
                    ++n_blw;
                }
            } else {
                if (n_abv < 256) {
                    g_abv[n_abv] = e.grad_peak;
                    sig_abv[n_abv] = e.rho_limb;
                    ++n_abv;
                }
            }
        }
        bool below_is_unoccluded_lit_limb = false;
        double s_blw_med = 0.0;
        if (n_abv > 0 && n_blw >= 12) {
            const double g_abv_95 = std::max(1e-6, arr_pct_local(g_abv, n_abv, 0.95));
            const double sig_abv_95 = std::max(1e-6, arr_pct_local(sig_abv, n_abv, 0.95));
            const double g_blw_95 = arr_pct_local(g_blw, n_blw, 0.95);
            const double sig_blw_95 = arr_pct_local(sig_blw, n_blw, 0.95);
            s_blw_med = arr_pct_local(s_blw, n_blw, 0.50);
            double s_blw_dev[256];
            for (int i = 0; i < n_blw; ++i) s_blw_dev[i] = std::abs(s_blw[i] - s_blw_med);
            const double s_blw_mad = arr_pct_local(s_blw_dev, n_blw, 0.50);
            // Only preserve below-turf edges when masking would leave the camera without its
            // strobe-facing bright limb (sig_abv_95 < 0.42 * contrast) AND the below-turf
            // rays form a tight, clean, circular silhouette (not an inward chord).
            const bool above_lost_lit_limb = (sig_abv_95 < 0.42 * std::max(1.0, stats.contrast_dn));
            if (above_lost_lit_limb &&
                g_blw_95 > 1.20 * g_abv_95 &&
                sig_blw_95 > 1.15 * sig_abv_95 &&
                s_blw_med >= -2.5 &&
                s_blw_mad <= 1.2) {
                below_is_unoccluded_lit_limb = true;
            }
        }
        if (!below_is_unoccluded_lit_limb) {
            size_t dst_i = 0;
            for (size_t i = 0; i < edges.size(); ++i) {
                const int rk = edges[i].ray_idx;
                if (rk >= 0 && static_cast<size_t>(rk) < ray_below_turf.size() &&
                    ray_below_turf[static_cast<size_t>(rk)] != 0u) {
                    continue;
                }
                if (dst_i != i) edges[dst_i] = edges[i];
                ++dst_i;
            }
            edges.resize(dst_i);
        } else {
            // Retain clean unoccluded bright limb rays while still trimming any localized
            // inward bottom-contact chord outliers below s_blw_med - 2.5 px.
            size_t dst_i = 0;
            for (size_t i = 0; i < edges.size(); ++i) {
                const int rk = edges[i].ray_idx;
                const bool is_blw = (rk >= 0 && static_cast<size_t>(rk) < ray_below_turf.size() &&
                                     ray_below_turf[static_cast<size_t>(rk)] != 0u);
                if (is_blw && edges[i].s_offset_px < s_blw_med - 2.5) continue;
                if (dst_i != i) edges[dst_i] = edges[i];
                ++dst_i;
            }
            edges.resize(dst_i);
            turf_masked_rays = 0;
        }
    }

    // Limb-relative (PSF-, specular-, and occlusion-invariant!) shadow-terminator rejection,
    // gradient weights, and adaptive Lambertian limb bias_px per ray — zero heap allocations.
    if (!edges.empty()) {
        double g_all[256], sig_all[256];
        int n_e = std::min(static_cast<int>(edges.size()), 256);
        double sec_sig[kMaxSec][kMaxPerSec];
        double sec_g[kMaxSec][kMaxPerSec];
        int sec_cnt[kMaxSec] = {};
        for (int i = 0; i < n_e; ++i) {
            const auto& e = edges[static_cast<size_t>(i)];
            g_all[i] = e.grad_peak;
            sig_all[i] = e.rho_limb;
            const int si = std::min(e.sector_idx, n_sec_clamped - 1);
            if (sec_cnt[si] < kMaxPerSec) {
                sec_sig[si][sec_cnt[si]] = e.rho_limb;
                sec_g[si][sec_cnt[si]] = e.grad_peak;
                ++sec_cnt[si];
            }
        }
        auto arr_pct = [](double* a, int n, double q) -> double {
            const int idx = std::clamp(static_cast<int>(q * static_cast<double>(n - 1)), 0, n - 1);
            std::nth_element(a, a + idx, a + n);
            return a[idx];
        };
        double g_ref_raw = std::max(1e-6, arr_pct(g_all, n_e, 0.95));
        double sig_ref_raw = std::max(1e-6, arr_pct(sig_all, n_e, 0.95));

        double sec_sig_med[kMaxSec];
        double sec_g_med[kMaxSec] = {};
        for (int s = 0; s < n_sec_clamped; ++s) {
            sec_sig_med[s] = sig_ref_raw;
            if (sec_cnt[s] > 0) {
                sec_sig_med[s] = SmallMedian(sec_sig[s], sec_cnt[s]);
                sec_g_med[s] = SmallMedian(sec_g[s], sec_cnt[s]);
                // When explicit world turf masking removes part of the brightest strobe-facing arc,
                // recover the lit-limb reference from the brightest surviving multi-ray sector.
                if (turf_masked_rays > 0 && sec_cnt[s] >= 2) {
                    g_ref_raw = std::max(g_ref_raw, sec_g_med[s]);
                    sig_ref_raw = std::max(sig_ref_raw, sec_sig_med[s]);
                }
            }
        }
        uint8_t sec_shadow[kMaxSec] = {};
        for (int s = 0; s < n_sec_clamped; ++s) {
            const double phi_sec = (2.0 * kPi * (static_cast<double>(s) + 0.5)) / static_cast<double>(n_sec_clamped);
            const double sec_blur_px = has_motion_axis
                ? (motion_blur_px * std::abs(std::cos(phi_sec - motion_psi_v)))
                : (2.0 * motion_blur_pad_px);
            if (sec_cnt[s] > 0 && sec_blur_px < 2.0 &&
                ((sec_g_med[s] < 0.46 * g_ref_raw && sec_sig_med[s] < 0.64 * sig_ref_raw) ||
                 sec_sig_med[s] < 0.35 * sig_ref_raw)) {
                sec_shadow[s] = 1u;
            }
        }
        size_t lit_cnt = 0;
        for (const auto& e : edges) {
            if (!sec_shadow[std::min(e.sector_idx, n_sec_clamped - 1)]) ++lit_cnt;
        }
        if (lit_cnt >= 16u && lit_cnt < edges.size()) {
            size_t dst_i = 0;
            for (size_t i = 0; i < edges.size(); ++i) {
                if (sec_shadow[std::min(edges[i].sector_idx, n_sec_clamped - 1)]) continue;
                if (dst_i != i) edges[dst_i] = edges[i];
                ++dst_i;
            }
            edges.resize(dst_i);
        }

        n_e = std::min(static_cast<int>(edges.size()), 256);
        for (int i = 0; i < n_e; ++i) {
            g_all[i] = edges[static_cast<size_t>(i)].grad_peak;
            sig_all[i] = edges[static_cast<size_t>(i)].rho_limb;
        }
        const double g95 = std::max(1e-6, arr_pct(g_all, n_e, 0.95));
        const double sig85 = std::max(1e-6, arr_pct(sig_all, n_e, 0.85));
        const bool specular_free = (sig85 / std::max(1.0, stats.contrast_dn)) >= 0.42;
        for (auto& e : edges) {
            const double gn = std::clamp(e.grad_peak / g95, 0.0, 1.0);
            e.weight = std::max(0.05, gn * gn);
            if (cfg.use_adaptive_limb_bias && cfg.bias_px > 0.0) {
                const double sm = sec_sig_med[std::min(e.sector_idx, n_sec_clamped - 1)];
                const double s_rel = std::clamp(sm / sig85, 0.30, 1.0);
                const double rho_global = std::clamp(sm / std::max(1.0, stats.contrast_dn), 0.15, 1.0);
                const double rho_eff = specular_free
                    ? rho_global
                    : std::clamp(0.35 + 0.50 * s_rel, 0.35, 0.85);
                const double u = std::clamp((1.0 - rho_eff) / 0.55, 0.0, 1.30);
                e.bias_px = cfg.bias_px * std::pow(u, 2.4);
            } else {
                e.bias_px = cfg.bias_px;
            }
        }
    }
}

inline double TukeyWeight(double abs_res, double c_tukey) {
    if (abs_res >= c_tukey) return 0.0;
    const double u = abs_res / c_tukey;
    const double t = 1.0 - u * u;
    return t * t;
}

inline double TukeyScore(double abs_res, double c_tukey) {
    if (abs_res >= c_tukey) return 0.0;
    const double u = abs_res / c_tukey;
    const double t = 1.0 - u * u;
    return t * t;
}

double ComputeMaxAngularGapDeg(std::vector<double>& angles) {
    if (angles.size() < 2u) return 360.0;
    std::sort(angles.begin(), angles.end());
    double max_gap = (2.0 * kPi) - (angles.back() - angles.front());
    for (size_t i = 1; i < angles.size(); ++i) {
        max_gap = std::max(max_gap, angles[i] - angles[i - 1]);
    }
    return std::clamp(max_gap * (180.0 / kPi), 0.0, 360.0);
}

// Compute 24-sector coherent-outlier mask with zero heap allocations.
std::array<uint8_t, 32> ComputeSectorInlierMask(
    const std::vector<ConeEdgeSample>& edges,
    const std::vector<double>& residuals,
    int n_sectors,
    double sector_pos_tol_px,
    double sector_neg_tol_px) {
    constexpr int kMaxSec = 32;
    constexpr int kMaxPerSec = 16;
    const int ns = std::min(n_sectors, kMaxSec);
    double sec_buf[kMaxSec][kMaxPerSec];
    int sec_cnt[kMaxSec] = {};
    for (size_t i = 0; i < edges.size(); ++i) {
        const int si = std::min(edges[i].sector_idx, ns - 1);
        if (sec_cnt[si] < kMaxPerSec) sec_buf[si][sec_cnt[si]++] = residuals[i];
    }
    std::array<uint8_t, 32> sec_ok{};
    sec_ok.fill(1u);
    for (int s = 0; s < ns; ++s) {
        if (sec_cnt[s] == 0) continue;
        const double med = SmallMedian(sec_buf[s], sec_cnt[s]);
        if (med > sector_pos_tol_px || med < -sector_neg_tol_px) {
            sec_ok[static_cast<size_t>(s)] = 0u;
        }
    }
    return sec_ok;
}

// Symmetric Tukey consensus score (weighted externally by edge gradient strength e.weight,
// which physically distinguishes bright lit silhouettes from dim shadowed terminators).
inline double AsymmetricConsensusScore(double r_px, double c_inlier) {
    return TukeyScore(std::abs(r_px), c_inlier);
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

double ComputeConeLocalPixelScale(const CameraIntrinsics& cam, const Vec3d& s, const Vec3d& c) {
    const double sz = std::max(1e-4, s[2]);
    const double x = s[0] / sz;
    const double y = s[1] / sz;
    const double r2 = x * x + y * y;
    const double r4 = r2 * r2;
    const double k1 = cam.dist[0], k2 = cam.dist[1], p1 = cam.dist[2], p2 = cam.dist[3], k3 = cam.dist[4];
    const double D = 1.0 + k1 * r2 + k2 * r4 + k3 * r4 * r2;
    const double dD_dr2 = k1 + 2.0 * k2 * r2 + 3.0 * k3 * r4;
    // Exact Brown-Conrady Jacobian J = d(x_d, y_d)/d(x, y)
    const double jxx = D + 2.0 * x * x * dD_dr2 + 2.0 * p1 * y + 6.0 * p2 * x;
    const double jxy = 2.0 * x * y * dD_dr2 + 2.0 * p1 * x + 2.0 * p2 * y;
    const double jyy = D + 2.0 * y * y * dD_dr2 + 6.0 * p1 * y + 2.0 * p2 * x;

    const double sc = VecDot(s, c);
    const Vec3d e_raw = {s[0] * sc - c[0], s[1] * sc - c[1], s[2] * sc - c[2]};
    const double en = VecNorm(e_raw);
    if (en <= 1e-12) {
        const double det_j = std::abs(jxx * jyy - jxy * jxy);
        const double scale_d = (std::isfinite(det_j) && det_j > 1e-12) ? std::sqrt(det_j) : 1.0;
        return std::sqrt(cam.fx * cam.fy) * scale_d / (sz * sz);
    }
    const Vec3d e = {e_raw[0] / en, e_raw[1] / en, e_raw[2] / en};
    const double inv_sz2 = 1.0 / (sz * sz);
    const double dxdt = (e[0] * sz - s[0] * e[2]) * inv_sz2;
    const double dydt = (e[1] * sz - s[1] * e[2]) * inv_sz2;
    const double dxd_dt = jxx * dxdt + jxy * dydt;
    const double dyd_dt = jxy * dxdt + jyy * dydt;
    return std::hypot(cam.fx * dxd_dt, cam.fy * dyd_dt);
}

double ComputeConeTangencyResidualPx(
    const CameraIntrinsics& cam, const Vec3d& s, const Vec3d& c, double alpha_rad) {
    const double dot = std::clamp(VecDot(s, c), -1.0, 1.0);
    const double theta = std::acos(dot);
    const double f_loc = ComputeConeLocalPixelScale(cam, s, c);
    return (theta - alpha_rad) * f_loc;
}

RefinedBallCircle RefineBallConeMonocular(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const CameraIntrinsics& cam,
    const ConeRefinerConfig& cfg,
    const std::vector<BallDetection2D>* neighbors,
    const RawFrame* bg_frame,
    double bg_scale) {

    RefinedBallCircle result{};
    result.detection = initial;
    result.detection.blur_px = std::numeric_limits<double>::quiet_NaN();
    result.detection.refined = false;
    result.detection.refined_stereo = false;
    result.detection.center_uncertainty_px =
        std::isfinite(initial.radius_px) ? std::max(1.0, 0.04 * initial.radius_px) : 1.0;
    result.detection.radial_rms_px = 0.0;
    result.detection.inlier_fraction = 0.0;
    result.detection.saturated_fraction = 0.0;
    result.detection.border_clipped = false;
    result.detection.saturated = false;

    ForegroundSampler sampler{};
    if (!sampler.Init(frame, bg_frame, bg_scale,
                      cfg.raw12_edge_saturation_dn, cfg.raw12_interior_saturation_dn, cfg.saturation_dn)) {
        result.reject_reason = "invalid_frame";
        return result;
    }
    if (!std::isfinite(initial.cx_px) || !std::isfinite(initial.cy_px) ||
        !std::isfinite(initial.radius_px) || initial.radius_px < 4.0 ||
        !std::isfinite(cam.fx) || !std::isfinite(cam.fy) || cam.fx <= 1.0 || cam.fy <= 1.0) {
        result.reject_reason = "invalid_init";
        return result;
    }

    const double r0 = initial.radius_px;
    ConeRefinerScratch& sc = GetScratch();
    BuildSiblingCircles(initial, neighbors, cfg.neighbor_exclude_scale, false, sc.siblings);
    const auto& siblings = sc.siblings;
    const double search_half = std::max(cfg.search_half_px, 0.28 * r0);
    const double blur_half = std::max(18.0, 0.40 * r0);
    const double patch_extent = std::max(1.50 * r0, r0 + std::max(search_half + 10.0, blur_half + 4.0)) + 4.0;
    if (!sc.patch.Build(sampler, initial.cx_px, initial.cy_px, patch_extent)) {
        result.reject_reason = "invalid_patch";
        return result;
    }

    const DiskStats stats = ComputeDiskStatsFromPatch(sc.patch, initial.cx_px, initial.cy_px, r0, siblings, sc);
    result.saturated_fraction = stats.saturated_fraction;
    result.detection.saturated_fraction = stats.saturated_fraction;
    result.contrast_dn = stats.contrast_dn;
    result.detection.texture_score = stats.texture_score;

    const bool is_saturated = (stats.saturated_fraction > cfg.max_saturated_fraction);
    auto update_clip_flags = [&](BallDetection2D& det, double cx, double cy, double r) {
        const bool touch_border =
            (cx - r < cfg.border_margin_px) ||
            (cx + r > static_cast<double>(sampler.w) - cfg.border_margin_px) ||
            (cy - r < cfg.border_margin_px) ||
            (cy + r > static_cast<double>(sampler.h) - cfg.border_margin_px);
        det.border_clipped = touch_border;
        det.saturated = is_saturated;
        det.clipped = touch_border || is_saturated;
    };
    update_clip_flags(result.detection, initial.cx_px, initial.cy_px, r0);

    if (stats.contrast_dn < cfg.min_contrast_dn) {
        result.reject_reason = "low_contrast";
        return result;
    }

    // Seed 3D sphere center from initial (cx, cy, r)
    const Vec3d c_init = PixelToUnitRay(cam, initial.cx_px, initial.cy_px);
    const double f_center_init = std::sqrt(cam.fx * cam.fy) / std::pow(std::max(0.2, c_init[2]), 1.5);
    const double alpha_init = std::clamp(r0 / f_center_init, 0.005, 0.50);
    const double d_init = cfg.ball_radius_m / std::sin(alpha_init);
    const Vec3d X_init = {d_init * c_init[0], d_init * c_init[1], d_init * c_init[2]};

    Vec3d u0{}, u1{};
    ExtractConformalRimEdges(
        sc.patch, sampler.w, sampler.h, cam, X_init, r0, stats, cfg, siblings, nullptr, true, search_half, sc, u0, u1);
    const auto& edges = sc.edges;

    // Measure honest limb blur_px across strided rays (k % 5 == 0 -> up to 24 rays) before strict fit gates
    {
        const double limb_tol = std::max(3.5, 0.10 * r0);
        auto& limb_blurs = sc.limb_blurs;
        limb_blurs.clear();
        if (limb_blurs.capacity() < 24u) limb_blurs.reserve(24u);
        int matched_limb = 0;
        for (const auto& e : edges) {
            if ((e.ray_idx % 5) != 0) continue;
            if (std::abs(e.s_offset_px) <= limb_tol) {
                ++matched_limb;
                if (std::isfinite(e.blur_px)) limb_blurs.push_back(e.blur_px);
            }
        }
        if (matched_limb >= 5 &&
            static_cast<int>(limb_blurs.size()) >= std::max(1, (matched_limb + 1) / 2)) {
            result.detection.blur_px = Percentile(limb_blurs, 0.50);
        }
    }

    if (static_cast<int>(edges.size()) < cfg.mono_min_inliers) {
        result.reject_reason = "too_few_edges";
        return result;
    }

    // Build sector-representative rays using fixed stack arrays (zero heap allocations)
    const int n_sec = std::min(32, std::max(8, cfg.num_sectors));
    size_t by_sec[32][16];
    int by_sec_cnt[32] = {};
    for (size_t i = 0; i < edges.size(); ++i) {
        const int si = std::min(edges[i].sector_idx, n_sec - 1);
        if (by_sec_cnt[si] < 16) by_sec[si][by_sec_cnt[si]++] = i;
    }
    size_t rep_idx[32];
    size_t nr = 0;
    for (int s = 0; s < n_sec; ++s) {
        const int cnt = by_sec_cnt[s];
        if (cnt == 0) continue;
        std::sort(by_sec[s], by_sec[s] + cnt, [&](size_t a, size_t b) {
            return edges[a].s_offset_px < edges[b].s_offset_px;
        });
        rep_idx[nr++] = by_sec[s][cnt / 2];
    }

    const double max_shift_px = cfg.mono_max_center_shift_ratio * r0;
    const double seed_tukey_c = std::clamp(0.035 * r0, 1.8, 3.0);

    Vec3d c_cur = c_init;
    double alpha_cur = alpha_init;
    bool have_seed = false;

    if (nr >= 3u) {
        double rep_floc[32], rep_sec_w[32];
        for (size_t i = 0; i < nr; ++i) {
            const auto& er = edges[rep_idx[i]];
            rep_floc[i] = ComputeConeLocalPixelScale(cam, er.ray, c_init);
            double w_acc = 0.0;
            const int si = std::min(er.sector_idx, n_sec - 1);
            for (int j = 0; j < by_sec_cnt[si]; ++j) w_acc += edges[by_sec[si][j]].weight;
            rep_sec_w[i] = w_acc;
        }
        const size_t stride_rep = (nr > 14u) ? 2u : 1u;
        double best_score = -1.0;
        Vec3d best_c = c_init;
        double best_alpha = alpha_init;
        const double inv_seed_c2 = 1.0 / (seed_tukey_c * seed_tukey_c);

        for (size_t ia = 0; ia < nr; ia += stride_rep) {
            const auto& ea = edges[rep_idx[ia]];
            for (size_t ib = ia + 1u; ib < nr; ib += stride_rep) {
                const auto& eb = edges[rep_idx[ib]];
                const int d_ab = std::min((eb.sector_idx - ea.sector_idx + n_sec) % n_sec,
                                          (ea.sector_idx - eb.sector_idx + n_sec) % n_sec);
                if (d_ab < std::max(2, n_sec / 8)) continue;
                for (size_t ic = ib + 1u; ic < nr; ic += stride_rep) {
                    const auto& ec = edges[rep_idx[ic]];
                    const int d_bc = std::min((ec.sector_idx - eb.sector_idx + n_sec) % n_sec,
                                              (eb.sector_idx - ec.sector_idx + n_sec) % n_sec);
                    const int d_ca = std::min((ec.sector_idx - ea.sector_idx + n_sec) % n_sec,
                                              (ea.sector_idx - ec.sector_idx + n_sec) % n_sec);
                    if (d_bc < std::max(2, n_sec / 8) || d_ca < std::max(2, n_sec / 8)) continue;

                    double A[3][3] = {
                        {ea.ray[0], ea.ray[1], ea.ray[2]},
                        {eb.ray[0], eb.ray[1], eb.ray[2]},
                        {ec.ray[0], ec.ray[1], ec.ray[2]},
                    };
                    double rhs[3] = {1.0, 1.0, 1.0};
                    double m_sol[3] = {};
                    if (!SolveLinear3x3(A, rhs, m_sol)) continue;
                    const double mnorm = std::sqrt(m_sol[0] * m_sol[0] + m_sol[1] * m_sol[1] + m_sol[2] * m_sol[2]);
                    if (!std::isfinite(mnorm) || mnorm <= 1.0 + 1e-7) continue;
                    const Vec3d tc = {m_sol[0] / mnorm, m_sol[1] / mnorm, m_sol[2] / mnorm};
                    if (tc[2] <= 0.1) continue;
                    const double cos_ae = std::clamp(1.0 / mnorm, -1.0, 1.0);
                    const double alpha_edge = std::acos(cos_ae);
                    const double f_c = std::sqrt(cam.fx * cam.fy) / std::pow(tc[2], 1.5);
                    const double talpha = alpha_edge + cfg.bias_px / f_c;
                    if (!std::isfinite(talpha) || talpha < 0.004 || talpha > 0.50) continue;

                    // Quick center-shift bound in angular space before ProjectDistortedPixel
                    const double c_ang_px = std::sqrt(std::max(0.0, 2.0 * (1.0 - VecDot(tc, c_init)))) * f_c;
                    if (c_ang_px > max_shift_px * 1.25) continue;
                    const double tr_approx = talpha * f_c;
                    if (std::abs(tr_approx - r0) > cfg.mono_max_radius_change_ratio * r0 * 1.25) continue;

                    const double cos_ta = std::cos(talpha);
                    const double inv_sin_ta = 1.0 / std::max(1e-5, std::sin(talpha));
                    double score = 0.0;
                    for (size_t m = 0; m < nr; ++m) {
                        const auto& em = edges[rep_idx[m]];
                        const double res = (cos_ta - VecDot(em.ray, tc)) * (rep_floc[m] * inv_sin_ta) + em.bias_px;
                        const double r2 = res * res * inv_seed_c2;
                        if (r2 < 1.0) {
                            const double t = 1.0 - r2;
                            score += rep_sec_w[m] * t * t;
                        }
                    }
                    if (score > best_score) {
                        best_score = score;
                        best_c = tc;
                        best_alpha = talpha;
                        have_seed = true;
                    }
                }
            }
        }
        if (have_seed) {
            c_cur = best_c;
            alpha_cur = best_alpha;
        }
    }

    // 24-sector coherent-outlier rejection around consensus seed (tighter on interior shadow/turf side)
    auto& res_vec = sc.res_vec;
    res_vec.assign(edges.size(), 0.0);
    for (size_t i = 0; i < edges.size(); ++i) {
        res_vec[i] = ComputeConeTangencyResidualPx(cam, edges[i].ray, c_cur, alpha_cur) + edges[i].bias_px;
    }
    const auto sec_ok = ComputeSectorInlierMask(
        edges, res_vec, n_sec, cfg.sector_outlier_tol_px, std::min(1.15, cfg.sector_outlier_tol_px));

    // 6 iterations of pixel-weighted asymmetric IRLS solving (S^T W S) m = S^T W b
    auto& w_rob = sc.w_rob;
    w_rob.assign(edges.size(), 1.0);
    for (int iter = 0; iter < 6; ++iter) {
        int active = 0;
        const bool use_tukey = (iter >= 2);
        const double tukey_pos = (iter <= 3) ? 2.4 : 1.9;
        const double tukey_neg = (iter <= 3) ? 1.8 : 1.35;
        const double huber_k = 0.70;
        const double hard_pos = (iter == 0) ? std::max(2.5, seed_tukey_c) : 2.0;
        const double hard_neg = (iter == 0) ? 2.0 : 1.45;

        for (size_t i = 0; i < edges.size(); ++i) {
            const double r_px = ComputeConeTangencyResidualPx(cam, edges[i].ray, c_cur, alpha_cur) + edges[i].bias_px;
            res_vec[i] = r_px;
            const double ar = std::abs(r_px);
            const double lim = (r_px < 0.0) ? hard_neg : hard_pos;
            const double tc = (r_px < 0.0) ? tukey_neg : tukey_pos;
            if (!sec_ok[static_cast<size_t>(edges[i].sector_idx)] || ar > lim) {
                w_rob[i] = 0.0;
            } else {
                const double wr = use_tukey ? TukeyWeight(ar, tc)
                                            : ((ar <= huber_k) ? 1.0 : (huber_k / ar));
                w_rob[i] = edges[i].weight * wr;
                if (w_rob[i] > 1e-6) ++active;
            }
        }
        if (active < cfg.mono_min_inliers) {
            result.reject_reason = "irls_too_few_inliers";
            return result;
        }

        double A[3][3] = {};
        double rhs[3] = {};
        const double tan_a = std::tan(alpha_cur);
        for (size_t i = 0; i < edges.size(); ++i) {
            if (w_rob[i] <= 1e-9) continue;
            const Vec3d& s = edges[i].ray;
            const double f_loc = ComputeConeLocalPixelScale(cam, s, c_cur);
            const double da = edges[i].bias_px / std::max(1.0, f_loc);
            // Exact bias-compensated RHS: s_i . (c / cos(alpha)) = cos(alpha - da) / cos(alpha)
            const double b_i = std::cos(da) + std::sin(da) * tan_a;
            const double w_geom = w_rob[i] * f_loc * f_loc;
            for (int r = 0; r < 3; ++r) {
                rhs[r] += w_geom * s[r] * b_i;
                for (int c = 0; c < 3; ++c) {
                    A[r][c] += w_geom * s[r] * s[c];
                }
            }
        }
        double m_sol[3] = {};
        if (!SolveLinear3x3(A, rhs, m_sol)) {
            result.reject_reason = "irls_singular";
            return result;
        }
        const double mnorm = std::sqrt(m_sol[0] * m_sol[0] + m_sol[1] * m_sol[1] + m_sol[2] * m_sol[2]);
        if (!std::isfinite(mnorm) || mnorm <= 1.0 + 1e-8) {
            result.reject_reason = "irls_bad_cone";
            return result;
        }
        const Vec3d next_c = {m_sol[0] / mnorm, m_sol[1] / mnorm, m_sol[2] / mnorm};
        const double next_a = std::acos(std::clamp(1.0 / mnorm, -1.0, 1.0));
        if (!std::isfinite(next_a) || next_a < 0.004 || next_a > 0.50 || next_c[2] <= 0.1) {
            result.reject_reason = "irls_bad_cone";
            return result;
        }
        const double step_rad = std::acos(std::clamp(VecDot(next_c, c_cur), -1.0, 1.0)) + std::abs(next_a - alpha_cur);
        c_cur = next_c;
        alpha_cur = next_a;
        if (iter >= 3 && step_rad < 1e-6) break;
    }

    const double d_final = cfg.ball_radius_m / std::sin(alpha_cur);
    const Vec3d X_final = {d_final * c_cur[0], d_final * c_cur[1], d_final * c_cur[2]};
    const Vec2d center_px = ProjectDistortedPixel(cam, X_final);
    const double r_final = ComputeApparentPixelRadius(cam, c_cur, alpha_cur);
    if (!std::isfinite(center_px[0]) || !std::isfinite(center_px[1]) || !std::isfinite(r_final) || r_final < 3.0) {
        result.reject_reason = "nonfinite_result";
        return result;
    }

    const double shift = std::hypot(center_px[0] - initial.cx_px, center_px[1] - initial.cy_px);
    const double dr_ratio = std::abs(r_final - r0) / r0;
    if (shift > max_shift_px) {
        result.reject_reason = "shift_bound";
        return result;
    }
    if (dr_ratio > cfg.mono_max_radius_change_ratio) {
        result.reject_reason = "radius_bound";
        return result;
    }

    double sq_err = 0.0;
    double blur_sum = 0.0;
    int blur_valid = 0;
    int inliers = 0;
    auto& inlier_angles = sc.inlier_angles;
    inlier_angles.clear();
    if (inlier_angles.capacity() < edges.size()) inlier_angles.reserve(edges.size());
    for (size_t i = 0; i < edges.size(); ++i) {
        if (w_rob[i] <= 1e-6) continue;
        const double r_px = ComputeConeTangencyResidualPx(cam, edges[i].ray, c_cur, alpha_cur) + edges[i].bias_px;
        sq_err += r_px * r_px;
        if (std::isfinite(edges[i].blur_px)) {
            blur_sum += edges[i].blur_px;
            ++blur_valid;
        }
        inlier_angles.push_back(std::atan2(edges[i].y_px - center_px[1], edges[i].x_px - center_px[0]));
        ++inliers;
    }
    if (inliers < cfg.mono_min_inliers) {
        result.reject_reason = "too_few_inliers";
        return result;
    }

    const double rms_res = std::sqrt(sq_err / static_cast<double>(inliers));
    const double inl_frac = static_cast<double>(inliers) / static_cast<double>(std::max(24, cfg.num_rays));
    const double max_gap_deg = ComputeMaxAngularGapDeg(inlier_angles);
    result.rms_radial_residual_px = rms_res;
    result.inlier_fraction = inl_frac;
    result.angular_span_deg = 360.0 - max_gap_deg;
    result.inlier_count = inliers;

    if (inl_frac < cfg.mono_min_inlier_fraction) {
        result.reject_reason = "low_inlier_frac";
        return result;
    }
    if (cfg.mono_max_rms_px > 0.0 && rms_res > cfg.mono_max_rms_px) {
        result.reject_reason = "high_rms";
        return result;
    }
    if (cfg.mono_max_angular_gap_deg > 0.0 && max_gap_deg > cfg.mono_max_angular_gap_deg) {
        result.reject_reason = "angular_gap";
        return result;
    }

    result.refined = true;
    result.X_cam_m = X_final;
    result.detection.refined = true;
    result.detection.radial_rms_px = rms_res;
    result.detection.inlier_fraction = inl_frac;
    result.detection.center_uncertainty_px =
        rms_res / std::sqrt(static_cast<double>(std::max(1, inliers)));
    result.detection.cx_px = center_px[0];
    result.detection.cy_px = center_px[1];
    result.detection.radius_px = r_final;
    update_clip_flags(result.detection, center_px[0], center_px[1], r_final);
    if (blur_valid >= 4) {
        result.detection.blur_px = blur_sum / static_cast<double>(blur_valid);
    }
    return result;
}

RefinedBallCircle RefineBallConeDepthLocked(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const CameraIntrinsics& cam,
    const Vec3d& X_pred_cam_m,
    const ConeRefinerConfig& cfg,
    const std::vector<BallDetection2D>* neighbors,
    const RawFrame* bg_frame,
    double bg_scale,
    const StereoConeContext* ctx) {

    RefinedBallCircle result{};
    result.detection = initial;
    result.detection.refined_stereo = false;

    ForegroundSampler sampler{};
    if (!sampler.Init(frame, bg_frame, bg_scale,
                      cfg.raw12_edge_saturation_dn, cfg.raw12_interior_saturation_dn, cfg.saturation_dn)) {
        result.reject_reason = "invalid_frame";
        return result;
    }
    const double d_lock = VecNorm(X_pred_cam_m);
    if (!std::isfinite(d_lock) || d_lock <= cfg.ball_radius_m * 1.2 || X_pred_cam_m[2] <= 0.05 ||
        !std::isfinite(cam.fx) || !std::isfinite(cam.fy) || cam.fx <= 1.0 || cam.fy <= 1.0) {
        result.reject_reason = "bad_depth";
        return result;
    }

    const Vec3d c0 = {X_pred_cam_m[0] / d_lock, X_pred_cam_m[1] / d_lock, X_pred_cam_m[2] / d_lock};
    const double alpha_lock = std::asin(std::clamp(cfg.ball_radius_m / d_lock, 1e-4, 0.90));
    const Vec2d pred_px = ProjectDistortedPixel(cam, X_pred_cam_m);
    const double r_lock_px = ComputeApparentPixelRadius(cam, c0, alpha_lock);
    if (!std::isfinite(pred_px[0]) || !std::isfinite(pred_px[1]) || !std::isfinite(r_lock_px) || r_lock_px < 4.0) {
        result.reject_reason = "bad_projection";
        return result;
    }

    ConeRefinerScratch& scratch = GetScratch();
    BuildSiblingCircles(initial, neighbors, cfg.neighbor_exclude_scale, false, scratch.siblings);
    const auto& siblings = scratch.siblings;
    const double max_shift_px = initial.refined
        ? std::clamp(0.14 * r_lock_px, 6.0, 10.0)
        : std::clamp(cfg.stereo_max_center_shift_ratio * r_lock_px,
                     cfg.stereo_min_shift_bound_px,
                     cfg.stereo_max_shift_bound_px);
    const double search_half = initial.refined
        ? std::max(8.0, max_shift_px + 2.0)
        : std::max(cfg.search_half_px, max_shift_px + 3.0);

    const bool need_blur = !std::isfinite(initial.blur_px);
    const double blur_half = need_blur ? std::max(18.0, 0.40 * r_lock_px) : 0.0;
    const double patch_extent = std::max(1.50 * r_lock_px,
                                         r_lock_px + std::max(search_half + 12.0, blur_half + 4.0)) + 4.0;
    if (!scratch.patch.Build(sampler, pred_px[0], pred_px[1], patch_extent)) {
        result.reject_reason = "invalid_patch";
        return result;
    }

    const DiskStats stats = ComputeDiskStatsFromPatch(scratch.patch, pred_px[0], pred_px[1], r_lock_px, siblings, scratch);
    result.saturated_fraction = stats.saturated_fraction;
    result.contrast_dn = stats.contrast_dn;

    const bool is_saturated = (stats.saturated_fraction > cfg.max_saturated_fraction);
    auto update_clip_flags = [&](BallDetection2D& det, double cx, double cy, double r) {
        const bool touch_border =
            (cx - r < cfg.border_margin_px) ||
            (cx + r > static_cast<double>(sampler.w) - cfg.border_margin_px) ||
            (cy - r < cfg.border_margin_px) ||
            (cy + r > static_cast<double>(sampler.h) - cfg.border_margin_px);
        det.border_clipped = touch_border;
        det.saturated = is_saturated;
        det.clipped = touch_border || is_saturated;
    };

    if (stats.contrast_dn < cfg.min_contrast_dn) {
        result.reject_reason = "low_contrast";
        return result;
    }

    Vec3d u0{}, u1{};
    ExtractConformalRimEdges(
        scratch.patch, sampler.w, sampler.h, cam, X_pred_cam_m, r_lock_px, stats, cfg, siblings, ctx, need_blur, search_half, scratch, u0, u1);
    auto& edges = scratch.edges;
    if (static_cast<int>(edges.size()) < cfg.stereo_min_inliers) {
        result.reject_reason = "too_few_edges";
        return result;
    }

    // Motion-smear antipodal weighting when predicted smear > 0.5 px along projected velocity
    const int n_az = std::max(24, cfg.num_rays);
    auto& base_weight = scratch.base_weight;
    base_weight.resize(edges.size());
    for (size_t i = 0; i < edges.size(); ++i) base_weight[i] = edges[i].weight;
    double blur_pred_px_val = 0.0;
    double psi_v_val = 0.0;
    auto& antipode_edge_idx = scratch.antipode_edge_idx;
    antipode_edge_idx.assign(edges.size(), -1);
    if (ctx != nullptr && ctx->has_velocity && ctx->pulse_width_us > 0.0) {
        const double dt = ctx->pulse_width_us * 1e-6;
        const Vec3d X_end = {
            X_pred_cam_m[0] + ctx->v_cam_mps[0] * dt,
            X_pred_cam_m[1] + ctx->v_cam_mps[1] * dt,
            X_pred_cam_m[2] + ctx->v_cam_mps[2] * dt,
        };
        if (X_end[2] > 0.05) {
            const Vec2d p_end = ProjectDistortedPixel(cam, X_end);
            const double blur_pred_px = std::hypot(p_end[0] - pred_px[0], p_end[1] - pred_px[1]);
            if (std::isfinite(blur_pred_px) && blur_pred_px > 0.5) {
                blur_pred_px_val = blur_pred_px;
                const Vec3d dv = {ctx->v_cam_mps[0] * dt, ctx->v_cam_mps[1] * dt, ctx->v_cam_mps[2] * dt};
                const double dv0 = VecDot(dv, u0);
                const double dv1 = VecDot(dv, u1);
                const double dvn = std::hypot(dv0, dv1);
                if (dvn > 1e-9) {
                    psi_v_val = std::atan2(dv1, dv0);
                    auto local_smear_weight = [&](double c_al) -> double {
                        const double b_loc = blur_pred_px * c_al;
                        return std::max(0.01, 1.0 / (1.0 + b_loc * b_loc));
                    };
                    auto& ray_to_edge = scratch.ray_to_edge;
                    ray_to_edge.assign(static_cast<size_t>(n_az), -1);
                    for (size_t i = 0; i < edges.size(); ++i) {
                        ray_to_edge[static_cast<size_t>(edges[i].ray_idx)] = static_cast<int>(i);
                    }
                    // Pair opposing blurred tips by reflection across the velocity-normal axis
                    // (phi_mirror = 2*psi_v + pi - phi) so opposing along-track inward blur shifts
                    // cancel even when one hemisphere is shadowed or turf-occluded.
                    // Restrict mirrored blurred pairing to along-track tips (|cos(dphi)| >= 0.70)
                    // so diagonal rays (0.25 < |cos(dphi)| < 0.70) do not leak uncompensated
                    // inward blur shift into the cross-track axis, and compensate the exact
                    // closed-form curvature sagitta B^2*sin^2(dphi)/(24*R) on the unblurred
                    // perpendicular rays (|cos(dphi)| <= 0.25).
                    int paired_keep = 0;
                    auto& paired_w = scratch.paired_w;
                    paired_w.assign(edges.size(), 0.0);
                    for (size_t i = 0; i < edges.size(); ++i) {
                        const double dphi = edges[i].phi_rad - psi_v_val;
                        const double c_al = std::cos(dphi);
                        const double s_al = std::sin(dphi);
                        const double sm_w = local_smear_weight(c_al);
                        const double phi_mir = 2.0 * psi_v_val + kPi - edges[i].phi_rad;
                        int mir_ray = static_cast<int>(std::llround(phi_mir * static_cast<double>(n_az) / (2.0 * kPi))) % n_az;
                        if (mir_ray < 0) mir_ray += n_az;
                        int opp_idx = ray_to_edge[static_cast<size_t>(mir_ray)];
                        if (opp_idx < 0 || opp_idx == static_cast<int>(i)) {
                            const int ant_ray = (edges[i].ray_idx + n_az / 2) % n_az;
                            opp_idx = ray_to_edge[static_cast<size_t>(ant_ray)];
                        }
                        antipode_edge_idx[i] = opp_idx;
                        if (std::abs(c_al) >= 0.70) {
                            if (opp_idx >= 0 && opp_idx != static_cast<int>(i)) {
                                // Equal weight on opposing leading/trailing tips cancels symmetric blur shift
                                // while preserving each ray's own Lambertian limb bias_px!
                                const size_t ou = static_cast<size_t>(opp_idx);
                                const double w_eq = sm_w * std::min(edges[i].weight, edges[ou].weight);
                                paired_w[i] = w_eq;
                                if (w_eq > 1e-4) ++paired_keep;
                            } else {
                                paired_w[i] = 0.0;
                            }
                        } else if (std::abs(c_al) <= 0.25) {
                            if (blur_pred_px > 1.5 && r_lock_px > 4.0) {
                                edges[i].bias_px += (blur_pred_px * blur_pred_px * s_al * s_al) / (24.0 * r_lock_px);
                            }
                            paired_w[i] = sm_w * edges[i].weight;
                            if (paired_w[i] > 1e-4) ++paired_keep;
                        } else {
                            paired_w[i] = 0.0;
                        }
                    }
                    if (blur_pred_px > 1.5 && paired_keep >= cfg.stereo_min_inliers) {
                        std::swap(base_weight, paired_w);
                    } else {
                        for (size_t i = 0; i < edges.size(); ++i) {
                            const double c_al = std::cos(edges[i].phi_rad - psi_v_val);
                            base_weight[i] = local_smear_weight(c_al) * edges[i].weight;
                        }
                    }
                }
            }
        }
    }

    // Fast 2D grid consensus seed in tangent-plane pixel coordinates (du, dv) around c0
    const double f0 = std::sqrt(cam.fx * cam.fy) / (c0[2] * c0[2]);
    auto& r0_vec = scratch.r0_vec;
    auto& q0_vec = scratch.q0_vec;
    auto& q1_vec = scratch.q1_vec;
    auto& g_vec = scratch.g_vec;
    r0_vec.resize(edges.size());
    q0_vec.resize(edges.size());
    q1_vec.resize(edges.size());
    g_vec.resize(edges.size());
    for (size_t i = 0; i < edges.size(); ++i) {
        const Vec3d& s = edges[i].ray;
        const double sc = std::clamp(VecDot(s, c0), -1.0, 1.0);
        const double f_loc = ComputeConeLocalPixelScale(cam, s, c0);
        r0_vec[i] = (std::acos(sc) - alpha_lock) * f_loc + edges[i].bias_px;
        const Vec3d s_perp = {s[0] - sc * c0[0], s[1] - sc * c0[1], s[2] - sc * c0[2]};
        const double spn = std::max(1e-12, VecNorm(s_perp));
        q0_vec[i] = VecDot(s_perp, u0) / spn;
        q1_vec[i] = VecDot(s_perp, u1) / spn;
        g_vec[i] = f_loc / f0;
    }

    const double grid_tukey_c = (blur_pred_px_val > 1.5) ? (1.6 + 0.20 * std::min(10.0, blur_pred_px_val)) : 1.6;
    auto eval_grid = [&](double dx_px, double dy_px) -> double {
        double score = 0.0;
        for (size_t i = 0; i < edges.size(); ++i) {
            if (base_weight[i] <= 0.0) continue;
            const double r_est = r0_vec[i] - g_vec[i] * (q0_vec[i] * dx_px + q1_vec[i] * dy_px);
            score += base_weight[i] * AsymmetricConsensusScore(r_est, grid_tukey_c);
        }
        return score;
    };

    double best_dx = 0.0, best_dy = 0.0;
    double best_gscore = eval_grid(0.0, 0.0);
    const double coarse_step = 2.0;
    const int n_coarse = static_cast<int>(std::ceil(max_shift_px / coarse_step));
    for (int iy = -n_coarse; iy <= n_coarse; ++iy) {
        const double dy = static_cast<double>(iy) * coarse_step;
        for (int ix = -n_coarse; ix <= n_coarse; ++ix) {
            const double dx = static_cast<double>(ix) * coarse_step;
            if (dx * dx + dy * dy > max_shift_px * max_shift_px) continue;
            const double sc = eval_grid(dx, dy);
            if (sc > best_gscore) {
                best_gscore = sc;
                best_dx = dx;
                best_dy = dy;
            }
        }
    }
    const double fine_cx = best_dx, fine_cy = best_dy;
    for (int iy = -3; iy <= 3; ++iy) {
        for (int ix = -3; ix <= 3; ++ix) {
            const double dx = fine_cx + 0.5 * static_cast<double>(ix);
            const double dy = fine_cy + 0.5 * static_cast<double>(iy);
            if (dx * dx + dy * dy > max_shift_px * max_shift_px) continue;
            const double sc = eval_grid(dx, dy);
            if (sc > best_gscore) {
                best_gscore = sc;
                best_dx = dx;
                best_dy = dy;
            }
        }
    }

    // Apply 2D grid seed to unit center axis c_cur
    const double dp0_seed = best_dx / f0;
    const double dp1_seed = best_dy / f0;
    Vec3d c_cur = VecNormalize({
        c0[0] + dp0_seed * u0[0] + dp1_seed * u1[0],
        c0[1] + dp0_seed * u0[1] + dp1_seed * u1[1],
        c0[2] + dp0_seed * u0[2] + dp1_seed * u1[2],
    });

    // 24-sector coherent-outlier rejection around grid seed (widen smoothly along-track under heavy blur)
    const double blur_extra_tol = (blur_pred_px_val > 1.5) ? std::min(2.4, 0.25 * blur_pred_px_val) : 0.0;
    const int n_sec = std::max(8, cfg.num_sectors);
    auto& res_vec = scratch.res_vec;
    res_vec.assign(edges.size(), 0.0);
    for (size_t i = 0; i < edges.size(); ++i) {
        res_vec[i] = ComputeConeTangencyResidualPx(cam, edges[i].ray, c_cur, alpha_lock) + edges[i].bias_px;
    }
    const auto sec_ok = ComputeSectorInlierMask(
        edges, res_vec, n_sec,
        cfg.sector_outlier_tol_px + blur_extra_tol,
        std::min(0.85, cfg.sector_outlier_tol_px) + blur_extra_tol);

    // 6 iterations of exact nonlinear Gauss-Newton asymmetric Tukey IRLS on 2x2 tangent-plane system
    auto& w_final = scratch.w_final;
    w_final.assign(edges.size(), 0.0);
    double H00 = 0.0, H01 = 0.0, H11 = 0.0;
    double G00 = 0.0, G01 = 0.0, G11 = 0.0;  // Unweighted geometric Fisher matrix for coverage check
    Vec3d tu0{}, tu1{};
    for (int iter = 0; iter < 6; ++iter) {
        BuildTangentBasis(c_cur, tu0, tu1);
        const bool use_tukey = (iter >= 2);
        const double tukey_pos = ((iter <= 3) ? 2.2 : 1.7) + blur_extra_tol;
        const double tukey_neg = ((iter <= 3) ? 1.6 : 1.25) + blur_extra_tol;
        const double huber_k = 0.65;
        const double hard_pos = ((iter == 0) ? 2.4 : 1.8) + blur_extra_tol;
        const double hard_neg = ((iter == 0) ? 1.8 : 1.35) + blur_extra_tol;

        H00 = H01 = H11 = 0.0;
        G00 = G01 = G11 = 0.0;
        double g0 = 0.0, g1 = 0.0;
        int active = 0;

        for (size_t i = 0; i < edges.size(); ++i) {
            const Vec3d& s = edges[i].ray;
            const double sc = std::clamp(VecDot(s, c_cur), -1.0, 1.0);
            const double f_loc = ComputeConeLocalPixelScale(cam, s, c_cur);
            const double r_px = (std::acos(sc) - alpha_lock) * f_loc + edges[i].bias_px;
            res_vec[i] = r_px;
            const double ar = std::abs(r_px);
            const double lim = (r_px < 0.0) ? hard_neg : hard_pos;
            const double tc = (r_px < 0.0) ? tukey_neg : tukey_pos;

            if (base_weight[i] <= 0.0 || !sec_ok[static_cast<size_t>(edges[i].sector_idx)] || ar > lim) {
                w_final[i] = 0.0;
                continue;
            }
            const double wr = use_tukey ? TukeyWeight(ar, tc)
                                        : ((ar <= huber_k) ? 1.0 : (huber_k / ar));
            w_final[i] = base_weight[i] * wr;
        }
        // Under heavy motion blur, symmetrize final weights on antipodal along-track pairs
        // so opposing leading/trailing inward blur shifts cancel identically.
        if (blur_pred_px_val > 1.5) {
            auto& w_sym = scratch.w_sym;
            w_sym.resize(w_final.size());
            std::copy(w_final.begin(), w_final.end(), w_sym.begin());
            for (size_t i = 0; i < edges.size(); ++i) {
                const double c_al = std::cos(edges[i].phi_rad - psi_v_val);
                if (std::abs(c_al) > 0.25) {
                    const int oi = antipode_edge_idx[i];
                    if (oi >= 0 && oi != static_cast<int>(i)) {
                        w_sym[i] = std::min(w_final[i], w_final[static_cast<size_t>(oi)]);
                    } else {
                        w_sym[i] = 0.0;
                    }
                }
            }
            std::swap(w_final, w_sym);
        }
        for (size_t i = 0; i < edges.size(); ++i) {
            const double w = w_final[i];
            if (w <= 1e-6) continue;
            ++active;
            const Vec3d& s = edges[i].ray;
            const double sc = std::clamp(VecDot(s, c_cur), -1.0, 1.0);
            const double f_loc = ComputeConeLocalPixelScale(cam, s, c_cur);
            const double r_px = res_vec[i];
            const Vec3d s_perp = {s[0] - sc * c_cur[0], s[1] - sc * c_cur[1], s[2] - sc * c_cur[2]};
            const double spn = std::max(1e-12, VecNorm(s_perp));
            const double q0 = VecDot(s_perp, tu0) / spn;
            const double q1 = VecDot(s_perp, tu1) / spn;
            const double wf = w * f_loc;
            const double wf2 = wf * f_loc;
            H00 += wf2 * q0 * q0;
            H01 += wf2 * q0 * q1;
            H11 += wf2 * q1 * q1;
            G00 += q0 * q0;
            G01 += q0 * q1;
            G11 += q1 * q1;
            g0 += wf * r_px * q0;
            g1 += wf * r_px * q1;
        }
        if (active < cfg.stereo_min_inliers) {
            result.reject_reason = "irls_too_few_inliers";
            return result;
        }
        const double det = H00 * H11 - H01 * H01;
        if (!std::isfinite(det) || det <= 1e-12) {
            result.reject_reason = "irls_singular";
            return result;
        }
        const double dp0 = (H11 * g0 - H01 * g1) / det;
        const double dp1 = (H00 * g1 - H01 * g0) / det;
        if (!std::isfinite(dp0) || !std::isfinite(dp1)) {
            result.reject_reason = "irls_nonfinite";
            return result;
        }
        c_cur = VecNormalize({
            c_cur[0] + dp0 * tu0[0] + dp1 * tu1[0],
            c_cur[1] + dp0 * tu0[1] + dp1 * tu1[1],
            c_cur[2] + dp0 * tu0[2] + dp1 * tu1[2],
        });
        if (c_cur[2] <= 0.1) {
            result.reject_reason = "bad_cone";
            return result;
        }
        if (iter >= 3 && std::hypot(dp0, dp1) < 1e-6) break;
    }

    // Check 2x2 geometric Fisher information conditioning (protects short partial arcs)
    {
        const double tr = G00 + G11;
        const double disc = std::sqrt(std::max(0.0, (G00 - G11) * (G00 - G11) + 4.0 * G01 * G01));
        const double lam_max = 0.5 * (tr + disc);
        const double lam_min = 0.5 * (tr - disc);
        if (lam_max <= 1e-6 || (lam_min / lam_max) < cfg.stereo_min_fisher_ratio) {
            result.reject_reason = "ill_conditioned";
            return result;
        }
    }

    const Vec3d X_final = {d_lock * c_cur[0], d_lock * c_cur[1], d_lock * c_cur[2]};
    const Vec2d center_px = ProjectDistortedPixel(cam, X_final);
    const double r_final = ComputeApparentPixelRadius(cam, c_cur, alpha_lock);
    if (!std::isfinite(center_px[0]) || !std::isfinite(center_px[1]) || !std::isfinite(r_final) || r_final < 3.0) {
        result.reject_reason = "nonfinite_result";
        return result;
    }

    const double shift = std::hypot(center_px[0] - pred_px[0], center_px[1] - pred_px[1]);
    if (shift > max_shift_px) {
        result.reject_reason = "shift_bound";
        return result;
    }

    double sq_err = 0.0;
    double w_sum = 0.0;
    double blur_sum = 0.0;
    int blur_valid = 0;
    int inliers = 0;
    auto& inlier_angles = scratch.inlier_angles;
    inlier_angles.clear();
    if (inlier_angles.capacity() < edges.size()) inlier_angles.reserve(edges.size());
    for (size_t i = 0; i < edges.size(); ++i) {
        if (w_final[i] <= 1e-6) continue;
        const double r_px = ComputeConeTangencyResidualPx(cam, edges[i].ray, c_cur, alpha_lock) + edges[i].bias_px;
        sq_err += w_final[i] * r_px * r_px;
        w_sum += w_final[i];
        if (std::isfinite(edges[i].blur_px)) {
            blur_sum += edges[i].blur_px;
            ++blur_valid;
        }
        inlier_angles.push_back(std::atan2(edges[i].y_px - center_px[1], edges[i].x_px - center_px[0]));
        ++inliers;
    }
    if (inliers < cfg.stereo_min_inliers || w_sum <= 1e-9) {
        result.reject_reason = "too_few_inliers";
        return result;
    }

    const double rms_res = std::sqrt(sq_err / w_sum);
    const double inl_frac = static_cast<double>(inliers) / static_cast<double>(n_az);
    const double max_gap_deg = ComputeMaxAngularGapDeg(inlier_angles);
    const double span_deg = 360.0 - max_gap_deg;

    result.rms_radial_residual_px = rms_res;
    result.inlier_fraction = inl_frac;
    result.angular_span_deg = span_deg;
    result.inlier_count = inliers;

    if (inl_frac < cfg.stereo_min_inlier_fraction || span_deg < cfg.stereo_min_angular_span_deg) {
        result.reject_reason = "low_coverage";
        return result;
    }
    if (cfg.stereo_max_rms_px > 0.0 && rms_res > cfg.stereo_max_rms_px) {
        result.reject_reason = "high_rms";
        return result;
    }

    result.refined = true;
    result.X_cam_m = X_final;
    result.detection.refined = true;
    result.detection.refined_stereo = true;
    result.detection.radial_rms_px = rms_res;
    result.detection.inlier_fraction = inl_frac;
    result.detection.saturated_fraction = stats.saturated_fraction;
    result.detection.texture_score = stats.texture_score;
    result.detection.center_uncertainty_px =
        rms_res / std::sqrt(static_cast<double>(std::max(1, inliers)));
    result.detection.cx_px = center_px[0];
    result.detection.cy_px = center_px[1];
    result.detection.radius_px = r_final;
    update_clip_flags(result.detection, center_px[0], center_px[1], r_final);
    if (need_blur && blur_valid >= 4) {
        result.detection.blur_px = blur_sum / static_cast<double>(blur_valid);
    }
    return result;
}

RefinedBallCircle RefineBallCircleSubpixel(
    const RawFrame& frame,
    const BallDetection2D& initial,
    const BallRefinerConfig& cfg,
    const std::vector<BallDetection2D>* neighbors,
    const CameraIntrinsics* cam,
    const RawFrame* bg_frame,
    double bg_scale) {

    if (cam != nullptr && cam->validated && cam->fx > 1.0 && cam->fy > 1.0) {
        ConeRefinerConfig ccfg{};
        ccfg.min_contrast_dn = std::min(ccfg.min_contrast_dn, cfg.min_contrast_dn);
        ccfg.neighbor_exclude_scale = std::min(ccfg.neighbor_exclude_scale, cfg.neighbor_exclude_scale);
        ccfg.border_margin_px = cfg.border_margin_px;
        ccfg.saturation_dn = cfg.saturation_dn;
        ccfg.raw12_interior_saturation_dn = cfg.raw12_saturation_dn;
        ccfg.max_saturated_fraction = cfg.max_saturated_fraction;
        return RefineBallConeMonocular(frame, initial, *cam, ccfg, neighbors, bg_frame, bg_scale);
    }

    RefinedBallCircle result{};
    result.detection = initial;
    result.detection.blur_px = std::numeric_limits<double>::quiet_NaN();
    result.detection.refined = false;
    result.detection.refined_stereo = false;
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

    std::vector<NeighborCircle> sibling_circles;
    BuildSiblingCircles(initial, neighbors, cfg.neighbor_exclude_scale, true, sibling_circles);
    auto inside_neighbor = [&](double px, double py) -> bool {
        return InsideAnyNeighbor(sibling_circles, px, py);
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

    if (inner_vals.size() >= 16 && contrast > 1.0) {
        double mean = std::accumulate(inner_vals.begin(), inner_vals.end(), 0.0) /
                      static_cast<double>(inner_vals.size());
        double var = 0.0;
        for (double v : inner_vals) {
            const double d = v - mean;
            var += d * d;
        }
        const double sd = std::sqrt(var / static_cast<double>(inner_vals.size()));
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

    const int d_steps = std::max(1, static_cast<int>(std::llround(1.0 / dr)));
    const int span_steps = std::max(2, static_cast<int>(std::llround(3.0 / dr)));
    const int blur_half_steps = std::max(span_steps, static_cast<int>(std::llround(blur_half_px / dr)));
    const double min_grad_dn_per_px = std::max(1.5, 0.042 * contrast);
    const double min_step_dn = std::max(4.0, 0.14 * contrast);
    const double max_outer_dn = bg + 0.26 * contrast;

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

        if (inside_neighbor(initial.cx_px + r0 * ct, initial.cy_px + r0 * st)) continue;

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
        if (best_s < d_steps + 1 || best_s + d_steps + 1 >= n_steps) continue;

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
        if (inside_neighbor(edge_x, edge_y)) continue;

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
            bool found_hi = false, found_lo = false;
            double pos_hi = static_cast<double>(best_s);
            double pos_lo = static_cast<double>(best_s);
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
        edges.push_back(EdgePoint{edge_x, edge_y, edge_blur, theta});
    }

    {
        const double limb_tol = std::max(3.0, 0.08 * r0);
        std::vector<double> limb_blurs;
        limb_blurs.reserve(edges.size());
        int matched_limb = 0;
        for (const auto& e : edges) {
            const double d_yolo = std::abs(std::hypot(e.x - initial.cx_px, e.y - initial.cy_px) - r0);
            if (d_yolo <= limb_tol) {
                ++matched_limb;
                if (std::isfinite(e.blur_px)) limb_blurs.push_back(e.blur_px);
            }
        }
        const int min_blur_rays = std::max(10, cfg.min_inliers / 2);
        if (matched_limb >= min_blur_rays &&
            static_cast<int>(limb_blurs.size()) >= std::max(1, (matched_limb + 1) / 2)) {
            result.detection.blur_px = Percentile(limb_blurs, 0.50);
        }
    }

    if (static_cast<int>(edges.size()) < cfg.min_inliers) return result;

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
        double best_cx = cx, best_cy = cy, best_r = r;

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
                    if (std::hypot(tcx - initial.cx_px, tcy - initial.cy_px) > cfg.max_center_shift_ratio * r0) continue;
                    if (std::abs(tr - r0) > cfg.max_radius_change_ratio * r0) continue;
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
        if (seed_active < cfg.min_inliers) std::fill(weights.begin(), weights.end(), 1.0);
    }

    for (int iter = 0; iter < 4; ++iter) {
        if (!FitWeightedCircle(edges, weights, cx, cy, r)) return result;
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
        if (active < cfg.min_inliers) return result;
    }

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
    if (inliers < cfg.min_inliers) return result;

    const double rms_res = std::sqrt(sq_err / static_cast<double>(inliers));
    const double inl_frac = static_cast<double>(inliers) / static_cast<double>(n_rays);
    if (inl_frac < cfg.min_inlier_fraction ||
        (cfg.max_rms_radial_residual_px > 0.0 && rms_res > cfg.max_rms_radial_residual_px)) {
        return result;
    }

    if (cfg.max_angular_gap_deg > 0.0 && cfg.max_angular_gap_deg < 360.0 && inlier_angles.size() >= 2) {
        const double max_gap_deg = ComputeMaxAngularGapDeg(inlier_angles);
        if (max_gap_deg > cfg.max_angular_gap_deg) return result;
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

bool ExtractSquareBallCropLinearWithSat(
    const RawFrame& raw_frame,
    const RawFrame* bg_frame,
    double bg_scale,
    double cx_px,
    double cy_px,
    double radius_px,
    int& side_out,
    float& crop_radius_out,
    float& sat_thresh_dn_out,
    std::vector<float>& linear_out,
    uint16_t raw12_sat_dn,
    double crop_padding) {

    const bool use_raw12 = HasValidRaw12(raw_frame);
    if (!raw_frame.valid || raw_frame.width == 0 || raw_frame.height == 0) {
        return false;
    }
    const int w = static_cast<int>(raw_frame.width);
    const int h = static_cast<int>(raw_frame.height);
    const size_t stride = raw_frame.bytes_per_line >= raw_frame.width ? raw_frame.bytes_per_line : raw_frame.width;
    if (!use_raw12 &&
        (raw_frame.data.empty() || raw_frame.data.size() < stride * static_cast<size_t>(h))) {
        return false;
    }
    if (!std::isfinite(cx_px) || !std::isfinite(cy_px) ||
        !std::isfinite(radius_px) || radius_px < 4.0 ||
        !std::isfinite(crop_padding) || crop_padding < 1.0) {
        return false;
    }

    const int half = std::max(8, static_cast<int>(std::floor(radius_px * crop_padding + 0.5)));
    const int side = 2 * half;
    linear_out.assign(static_cast<size_t>(side) * static_cast<size_t>(side), 0.0f);

    const double scale = (std::isfinite(bg_scale) && bg_scale > 0.0) ? std::clamp(bg_scale, 0.0, 1.0) : 0.0;
    const bool bg_same_dims = (bg_frame != nullptr && scale > 0.0 && bg_frame->valid &&
                               bg_frame->width == raw_frame.width && bg_frame->height == raw_frame.height);
    const bool use_bg_raw12 = use_raw12 && bg_same_dims && HasValidRaw12(*bg_frame);
    const size_t bg_stride = bg_same_dims
        ? (bg_frame->bytes_per_line >= bg_frame->width ? bg_frame->bytes_per_line : bg_frame->width)
        : 0u;
    const bool use_bg_grey = !use_raw12 && bg_same_dims &&
                             bg_frame->data.size() >= bg_stride * static_cast<size_t>(h);

    const double ped_f = use_raw12 ? static_cast<double>(raw_frame.pedestal12) : 0.0;
    const double ped_bg = use_bg_raw12 ? static_cast<double>(bg_frame->pedestal12) : 0.0;
    const double gain_scale = use_raw12
        ? (static_cast<double>(std::clamp<uint32_t>(raw_frame.digital_gain, 1u, 16u)) / 16.0)
        : 1.0;
    const float sat_thresh = use_raw12
        ? static_cast<float>(std::max(0.0, (static_cast<double>(raw12_sat_dn) - ped_f) * gain_scale) + kRaw12DarkFloorDn)
        : 252.0f;
    sat_thresh_dn_out = sat_thresh;

    const double center = static_cast<double>(side) * 0.5;
    const double sx_min = std::clamp(cx_px + (0.5 - center), 0.0, static_cast<double>(w - 1));
    const double sx_max = std::clamp(cx_px + (static_cast<double>(side - 1) + 0.5 - center), 0.0, static_cast<double>(w - 1));
    const double sy_min = std::clamp(cy_px + (0.5 - center), 0.0, static_cast<double>(h - 1));
    const double sy_max = std::clamp(cy_px + (static_cast<double>(side - 1) + 0.5 - center), 0.0, static_cast<double>(h - 1));

    const int xmin = std::max(0, static_cast<int>(std::floor(sx_min)));
    const int xmax = std::min(w - 1, static_cast<int>(std::floor(sx_max)) + 1);
    const int ymin = std::max(0, static_cast<int>(std::floor(sy_min)));
    const int ymax = std::min(h - 1, static_cast<int>(std::floor(sy_max)) + 1);
    const int bw = xmax - xmin + 1;
    const int bh = ymax - ymin + 1;

    std::vector<double> sub(static_cast<size_t>(bw) * static_cast<size_t>(bh), 0.0);
    std::vector<uint8_t> sub_sat(static_cast<size_t>(bw) * static_cast<size_t>(bh), 0u);

    if (use_raw12) {
        const size_t row_bytes = (static_cast<size_t>(w) * 3u) / 2u;
        for (int y = ymin; y <= ymax; ++y) {
            const uint8_t* rf = raw_frame.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
            const uint8_t* rb = use_bg_raw12
                ? (bg_frame->raw12_tight.data() + static_cast<size_t>(y) * row_bytes)
                : nullptr;
            const size_t row_off = static_cast<size_t>(y - ymin) * static_cast<size_t>(bw);
            for (int x = xmin; x <= xmax; ++x) {
                const uint16_t raw = DecodeRaw12RowPixel(rf, x);
                const bool is_sat = (raw >= raw12_sat_dn);
                sub_sat[row_off + static_cast<size_t>(x - xmin)] = is_sat ? 1u : 0u;
                double sig = static_cast<double>(raw) - ped_f;
                if (rb != nullptr && !is_sat) {
                    const uint16_t b_raw = DecodeRaw12RowPixel(rb, x);
                    const double b_sub = std::max(0.0, static_cast<double>(b_raw) - ped_bg);
                    const double clean = std::max(0.0, sig - scale * b_sub);
                    sig = static_cast<double>(std::clamp<long long>(std::llround(clean), 0, 4095));
                }
                sub[row_off + static_cast<size_t>(x - xmin)] =
                    std::max(0.0, sig * gain_scale) + kRaw12DarkFloorDn;
            }
        }
    } else {
        for (int y = ymin; y <= ymax; ++y) {
            const uint8_t* gf = raw_frame.data.data() + static_cast<size_t>(y) * stride;
            const uint8_t* gb = use_bg_grey
                ? (bg_frame->data.data() + static_cast<size_t>(y) * bg_stride)
                : nullptr;
            const size_t row_off = static_cast<size_t>(y - ymin) * static_cast<size_t>(bw);
            for (int x = xmin; x <= xmax; ++x) {
                const uint8_t g = gf[x];
                const bool is_sat = (g >= 252u);
                sub_sat[row_off + static_cast<size_t>(x - xmin)] = is_sat ? 1u : 0u;
                double sig = static_cast<double>(g);
                if (gb != nullptr && !is_sat) {
                    sig = std::max(0.0, sig - scale * static_cast<double>(gb[x]));
                }
                sub[row_off + static_cast<size_t>(x - xmin)] = sig;
            }
        }
    }

    const float sat_fill = sat_thresh + 1.0f;
    for (int r = 0; r < side; ++r) {
        const double sy = std::clamp(cy_px + (static_cast<double>(r) + 0.5 - center),
                                     0.0, static_cast<double>(h - 1));
        const int y0 = static_cast<int>(std::floor(sy));
        const int y1 = std::min(y0 + 1, h - 1);
        const double fy = sy - static_cast<double>(y0);
        const size_t ly0 = static_cast<size_t>(y0 - ymin) * static_cast<size_t>(bw);
        const size_t ly1 = static_cast<size_t>(y1 - ymin) * static_cast<size_t>(bw);
        float* dst = linear_out.data() + static_cast<size_t>(r) * static_cast<size_t>(side);
        for (int c = 0; c < side; ++c) {
            const double sx = std::clamp(cx_px + (static_cast<double>(c) + 0.5 - center),
                                         0.0, static_cast<double>(w - 1));
            const int x0 = static_cast<int>(std::floor(sx));
            const int x1 = std::min(x0 + 1, w - 1);
            const double fx = sx - static_cast<double>(x0);
            const size_t lx0 = static_cast<size_t>(x0 - xmin);
            const size_t lx1 = static_cast<size_t>(x1 - xmin);

            const double p00 = sub[ly0 + lx0];
            const double p10 = sub[ly0 + lx1];
            const double p01 = sub[ly1 + lx0];
            const double p11 = sub[ly1 + lx1];
            const double top = p00 + fx * (p10 - p00);
            const double bot = p01 + fx * (p11 - p01);
            float val = static_cast<float>(std::max(0.0, top + fy * (bot - top)));
            if (sub_sat[ly0 + lx0] || sub_sat[ly0 + lx1] || sub_sat[ly1 + lx0] || sub_sat[ly1 + lx1]) {
                val = std::max(val, sat_fill);
            }
            dst[c] = val;
        }
    }

    side_out = side;
    crop_radius_out = static_cast<float>(radius_px);
    return true;
}

}  // namespace golf_sim::v4
