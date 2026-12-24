/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * test_cone_refiner.cpp -- First-principles synthetic physics suite for Stage 1
 * (RefineBallConeMonocular), Stage 2 (RefineBallConeDepthLocked), and end-to-end
 * ProcessJoinedShotBundle Stage-2 stereo refinement:
 *   - 15/15 ray-traced MidB200 synthetic physics truth cases (<0.15 px 2D, <0.25 mm depth)
 *     with Test 3b unified onto ONE single shared world Z plane for cam0 and cam1
 *   - Shared world-Z turf & nullopt (auto) through ProcessJoinedShotBundle
 *   - Exact Brown-Conrady distortion Jacobian in ComputeConeLocalPixelScale (<1e-4 rel err)
 *   - True zero-allocation hot path on warmed Stage-1 and Stage-2 calls (0 heap allocs)
 *   - Strict legacy cam == nullptr (<1e-3) self-exclusion compatibility
 */

#include "stereo_reconstructor.hpp"
#include "v2_shot_pipeline.hpp"
#include "v4_ball_refiner.hpp"
#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <new>
#include <numeric>
#include <random>
#include <string>
#include <vector>

// Scoped global operator new counter to prove 0 heap allocations on warmed Stage-1/Stage-2 calls.
namespace {
thread_local bool g_track_allocs = false;
thread_local size_t g_alloc_count = 0;
}  // namespace

#if defined(__GNUC__) && !defined(__clang__)
#define PITRAC_TEST_NOINLINE __attribute__((noipa))
#elif defined(__clang__)
#define PITRAC_TEST_NOINLINE __attribute__((noinline))
#else
#define PITRAC_TEST_NOINLINE
#endif

PITRAC_TEST_NOINLINE void* operator new(std::size_t n) {
    if (g_track_allocs) {
        ++g_alloc_count;
    }
    if (n == 0u) n = 1u;
    void* p = std::malloc(n);
    if (!p) throw std::bad_alloc();
    return p;
}

PITRAC_TEST_NOINLINE void operator delete(void* p) noexcept {
    std::free(p);
}

PITRAC_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

using namespace golf_sim::v4;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kBallR = 0.021335;

StereoRigCalibration MakeRealMidB200Rig() {
    StereoRigCalibration rig{};
    rig.cam0.width = 1600;
    rig.cam0.height = 1400;
    rig.cam0.fx = 1228.00114385927;
    rig.cam0.fy = 1230.59117887709;
    rig.cam0.cx = 795.424178692748;
    rig.cam0.cy = 676.718341149902;
    rig.cam0.dist = {0.0233987075313802, -0.0199075066145561, -0.00120592289922375,
                     0.00127328014916399, -0.0461119948868902};
    rig.cam0.validated = true;

    rig.cam1.width = 1600;
    rig.cam1.height = 1400;
    rig.cam1.fx = 1227.84935092545;
    rig.cam1.fy = 1230.13853848286;
    rig.cam1.cx = 757.550963645246;
    rig.cam1.cy = 669.758204159558;
    rig.cam1.dist = {0.0235321368296921, -0.0324284726336954, -0.000197176096424516,
                     -0.0003431394398999, -0.0237284387792348};
    rig.cam1.validated = true;

    rig.R_10 = {{
        {0.99997877739148, 0.00350362075570083, 0.00549266859005088},
        {-0.000812946997264964, 0.903599196589042, -0.428378140246229},
        {-0.00646404546855504, 0.428364583696223, 0.903582868115007},
    }};
    rig.t_10 = {-0.000978755626952667, 0.18788279515844, 0.0582181086104462};
    rig.R_world_from_cam0 = {{
        {0.999666844447282, 0.0219752063658398, 0.0135384791609693},
        {-0.01647612541386, 0.139542357764486, 0.99007902092756},
        {0.0198679995007047, -0.989972232284677, 0.139857934709237},
    }};
    rig.t_world_cam0 = {-0.00960660239680732, -0.422090027346585, -0.0719459988686341};
    rig.world_registered = true;
    return rig;
}

RawFrame PackRaw12Frame(const std::vector<uint16_t>& img12, int w, int h, int ped12, uint32_t dgain, CameraRole role) {
    RawFrame f{};
    f.role = role;
    f.width = static_cast<uint32_t>(w);
    f.height = static_cast<uint32_t>(h);
    f.bytes_per_line = static_cast<uint32_t>(w);
    f.bytes_used = static_cast<uint32_t>(w * h);
    f.format = CapturePixelFormat::kGrey8;
    f.bit_depth = 12;
    f.is_linear = true;
    f.pedestal12 = ped12;
    f.digital_gain = dgain;
    f.valid = true;
    const size_t row_bytes = (static_cast<size_t>(w) * 3u) / 2u;
    f.raw12_tight.resize(row_bytes * static_cast<size_t>(h));
    f.data.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        uint8_t* pd = f.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
        uint8_t* pg = f.data.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; x += 2) {
            const uint16_t r0 = std::min<uint16_t>(4095u, img12[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)]);
            const uint16_t r1 = std::min<uint16_t>(4095u, img12[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x + 1)]);
            pd[0] = static_cast<uint8_t>(r0 >> 4);
            pd[1] = static_cast<uint8_t>(r1 >> 4);
            pd[2] = static_cast<uint8_t>((r0 & 0x0Fu) | ((r1 & 0x0Fu) << 4));
            pd += 3;
            pg[x] = static_cast<uint8_t>(std::clamp(((int(r0) - ped12) * int(dgain) + 8) >> 4, 0, 255));
            pg[x + 1] = static_cast<uint8_t>(std::clamp(((int(r1) - ped12) * int(dgain) + 8) >> 4, 0, 255));
        }
    }
    return f;
}

struct RenderOpts {
    double peak_adu = 1400.0;
    double ambient_frac = 0.0;
    double psf_sigma_px = 0.65;
    bool add_noise = true;
    uint32_t seed = 42;
    bool add_dimples = true;
    double turf_occlude_frac = 0.0;
    double turf_adu = 550.0;
    Vec3d v_cam_mps = {0.0, 0.0, 0.0};
    double pulse_width_us = 0.0;
    int motion_substeps = 1;
    bool add_neighbor = false;
    Vec3d neighbor_X_cam = {0.0, 0.0, 0.0};
    bool saturate_quadrant = false;
    bool add_bg_clutter = false;
};

void RenderSphereFrame(
    const CameraIntrinsics& cam,
    const Vec3d& X_cam,
    const Vec3d& light_pos_cam,
    const RenderOpts& opt,
    CameraRole role,
    RawFrame& strobe_out,
    RawFrame* bg_out = nullptr) {

    const int W = cam.width;
    const int H = cam.height;
    constexpr int kPed = 64;
    constexpr uint32_t kGain = 4;

    std::vector<double> lin(static_cast<size_t>(W) * static_cast<size_t>(H), 0.0);
    std::vector<double> bg_lin(static_cast<size_t>(W) * static_cast<size_t>(H), 0.0);
    if (opt.add_bg_clutter) {
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const double bg_val = 40.0 + 180.0 * (static_cast<double>(y) / static_cast<double>(H)) +
                                      35.0 * std::sin(0.03 * x + 0.02 * y);
                bg_lin[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = bg_val;
                lin[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = bg_val;
            }
        }
    }

    const Vec2d c_px = ProjectDistortedPixel(cam, X_cam);
    const double r_est = cam.fx * kBallR / X_cam[2];
    const double blur_margin = (opt.motion_substeps > 1)
        ? (cam.fx * VecNorm(opt.v_cam_mps) * opt.pulse_width_us * 1e-6 / X_cam[2] + 10.0)
        : 0.0;
    int x0 = std::max(0, static_cast<int>(std::floor(c_px[0] - 1.5 * r_est - blur_margin - 8.0)));
    int x1 = std::min(W - 1, static_cast<int>(std::ceil(c_px[0] + 1.5 * r_est + blur_margin + 8.0)));
    int y0 = std::max(0, static_cast<int>(std::floor(c_px[1] - 1.5 * r_est - blur_margin - 8.0)));
    int y1 = std::min(H - 1, static_cast<int>(std::ceil(c_px[1] + 1.5 * r_est + blur_margin + 8.0)));

    if (opt.add_neighbor) {
        const Vec2d nb_px = ProjectDistortedPixel(cam, opt.neighbor_X_cam);
        x0 = std::max(0, std::min(x0, static_cast<int>(std::floor(nb_px[0] - 1.5 * r_est - 8.0))));
        x1 = std::min(W - 1, std::max(x1, static_cast<int>(std::ceil(nb_px[0] + 1.5 * r_est + 8.0))));
        y0 = std::max(0, std::min(y0, static_cast<int>(std::floor(nb_px[1] - 1.5 * r_est - 8.0))));
        y1 = std::min(H - 1, std::max(y1, static_cast<int>(std::ceil(nb_px[1] + 1.5 * r_est + 8.0))));
    }

    const int bw = x1 - x0 + 1;
    const int bh = y1 - y0 + 1;
    std::vector<double> patch(static_cast<size_t>(bw) * static_cast<size_t>(bh), 0.0);

    const double turf_y_cut = (opt.turf_occlude_frac > 0.0)
        ? (c_px[1] + r_est * (1.0 - 2.0 * opt.turf_occlude_frac))
        : 1e9;

    const int substeps = std::max(1, opt.motion_substeps);
    const double dt_tot = (substeps > 1) ? (opt.pulse_width_us * 1e-6) : 0.0;
    constexpr int kSS = 4;

    auto shade_sphere = [&](const Vec3d& ray, const Vec3d& Xc) -> double {
        const double b = VecDot(ray, Xc);
        const double c_term = VecDot(Xc, Xc) - kBallR * kBallR;
        const double disc = b * b - c_term;
        if (disc <= 0.0) return -1.0;
        const double t = b - std::sqrt(disc);
        if (t <= 0.0) return -1.0;
        const Vec3d P = {t * ray[0], t * ray[1], t * ray[2]};
        const Vec3d n = {(P[0] - Xc[0]) / kBallR, (P[1] - Xc[1]) / kBallR, (P[2] - Xc[2]) / kBallR};
        const Vec3d l_vec = VecNormalize({light_pos_cam[0] - P[0], light_pos_cam[1] - P[1], light_pos_cam[2] - P[2]});
        double ndl = std::max(0.0, VecDot(n, l_vec));
        if (opt.add_dimples && ndl > 0.0) {
            const double dimp = 1.0 + 0.05 * std::sin(26.0 * n[0]) * std::cos(26.0 * n[1]);
            ndl *= dimp;
        }
        return opt.peak_adu * (opt.ambient_frac + (1.0 - opt.ambient_frac) * ndl);
    };

    for (int py = 0; py < bh; ++py) {
        const int y = y0 + py;
        for (int px = 0; px < bw; ++px) {
            const int x = x0 + px;
            double acc = 0.0;
            for (int sy = 0; sy < kSS; ++sy) {
                const double uy = static_cast<double>(y) + (static_cast<double>(sy) + 0.5) / static_cast<double>(kSS) - 0.5;
                for (int sx = 0; sx < kSS; ++sx) {
                    const double ux = static_cast<double>(x) + (static_cast<double>(sx) + 0.5) / static_cast<double>(kSS) - 0.5;
                    if (uy >= turf_y_cut) {
                        acc += opt.turf_adu * (0.9 + 0.2 * std::sin(0.25 * ux + 0.4 * uy));
                        continue;
                    }
                    const Vec2d nd = UndistortToNormalized(cam, {ux, uy});
                    const double inv = 1.0 / std::sqrt(nd[0] * nd[0] + nd[1] * nd[1] + 1.0);
                    const Vec3d ray = {nd[0] * inv, nd[1] * inv, inv};

                    double sub_acc = 0.0;
                    for (int ms = 0; ms < substeps; ++ms) {
                        const double tau = (substeps == 1)
                            ? 0.0
                            : (-0.5 + (static_cast<double>(ms) + 0.5) / static_cast<double>(substeps)) * dt_tot;
                        const Vec3d Xt = {
                            X_cam[0] + opt.v_cam_mps[0] * tau,
                            X_cam[1] + opt.v_cam_mps[1] * tau,
                            X_cam[2] + opt.v_cam_mps[2] * tau,
                        };
                        double val = shade_sphere(ray, Xt);
                        if (opt.add_neighbor) {
                            const double v_nb = shade_sphere(ray, opt.neighbor_X_cam);
                            if (v_nb > 0.0) val = std::max(0.0, val) + v_nb;
                        }
                        if (val > 0.0) sub_acc += val;
                    }
                    double pix_val = sub_acc / static_cast<double>(substeps);
                    if (opt.saturate_quadrant && ux > c_px[0] && uy < c_px[1] && pix_val > 200.0) {
                        pix_val = 4095.0;
                    }
                    acc += pix_val;
                }
            }
            patch[static_cast<size_t>(py) * static_cast<size_t>(bw) + static_cast<size_t>(px)] =
                acc / static_cast<double>(kSS * kSS);
        }
    }

    if (opt.psf_sigma_px > 0.05) {
        const int kr = std::max(1, static_cast<int>(std::ceil(3.0 * opt.psf_sigma_px)));
        std::vector<double> gk(static_cast<size_t>(2 * kr + 1));
        double gsum = 0.0;
        for (int j = -kr; j <= kr; ++j) {
            gk[static_cast<size_t>(j + kr)] = std::exp(-0.5 * (j * j) / (opt.psf_sigma_px * opt.psf_sigma_px));
            gsum += gk[static_cast<size_t>(j + kr)];
        }
        for (double& v : gk) v /= gsum;
        std::vector<double> tmp;
        tmp.resize(patch.size());
        for (int py = 0; py < bh; ++py) {
            for (int px = 0; px < bw; ++px) {
                double s = 0.0;
                for (int j = -kr; j <= kr; ++j) {
                    const int qx = std::clamp(px + j, 0, bw - 1);
                    s += gk[static_cast<size_t>(j + kr)] * patch[static_cast<size_t>(py) * static_cast<size_t>(bw) + static_cast<size_t>(qx)];
                }
                tmp[static_cast<size_t>(py) * static_cast<size_t>(bw) + static_cast<size_t>(px)] = s;
            }
        }
        for (int py = 0; py < bh; ++py) {
            for (int px = 0; px < bw; ++px) {
                double s = 0.0;
                for (int j = -kr; j <= kr; ++j) {
                    const int qy = std::clamp(py + j, 0, bh - 1);
                    s += gk[static_cast<size_t>(j + kr)] * tmp[static_cast<size_t>(qy) * static_cast<size_t>(bw) + static_cast<size_t>(px)];
                }
                patch[static_cast<size_t>(py) * static_cast<size_t>(bw) + static_cast<size_t>(px)] = s;
            }
        }
    }

    for (int py = 0; py < bh; ++py) {
        const int y = y0 + py;
        for (int px = 0; px < bw; ++px) {
            const int x = x0 + px;
            lin[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] +=
                patch[static_cast<size_t>(py) * static_cast<size_t>(bw) + static_cast<size_t>(px)];
        }
    }

    std::mt19937 rng(opt.seed);
    std::normal_distribution<double> n_read(0.0, 3.85);

    std::vector<uint16_t> img12(static_cast<size_t>(W) * static_cast<size_t>(H), static_cast<uint16_t>(kPed));
    for (size_t i = 0; i < img12.size(); ++i) {
        double v = static_cast<double>(kPed) + lin[i];
        if (opt.add_noise) {
            const double shot_sd = std::sqrt(std::max(0.0, lin[i]) * 0.5);
            std::normal_distribution<double> n_shot(0.0, shot_sd);
            v += n_read(rng) + (shot_sd > 0.0 ? n_shot(rng) : 0.0);
        }
        img12[i] = static_cast<uint16_t>(std::clamp<long long>(std::llround(v), 0, 4095));
    }
    strobe_out = PackRaw12Frame(img12, W, H, kPed, kGain, role);

    if (bg_out != nullptr) {
        std::vector<uint16_t> bg12(static_cast<size_t>(W) * static_cast<size_t>(H), static_cast<uint16_t>(kPed));
        for (size_t i = 0; i < bg12.size(); ++i) {
            double v = static_cast<double>(kPed) + bg_lin[i];
            if (opt.add_noise) v += n_read(rng);
            bg12[i] = static_cast<uint16_t>(std::clamp<long long>(std::llround(v), 0, 4095));
        }
        *bg_out = PackRaw12Frame(bg12, W, H, kPed, kGain, role);
    }
}

Vec3d MakeLightForPhaseAngle(const Vec3d& X_cam, double phase_deg, double az_deg = 90.0) {
    const double d = VecNorm(X_cam);
    const Vec3d to_cam = {-X_cam[0] / d, -X_cam[1] / d, -X_cam[2] / d};
    const Vec3d ref = (std::abs(to_cam[0]) < 0.9) ? Vec3d{1.0, 0.0, 0.0} : Vec3d{0.0, 1.0, 0.0};
    const double pr = VecDot(ref, to_cam);
    const Vec3d e0 = VecNormalize({ref[0] - pr * to_cam[0], ref[1] - pr * to_cam[1], ref[2] - pr * to_cam[2]});
    const Vec3d e1 = VecCross(to_cam, e0);
    const double ph = phase_deg * kPi / 180.0;
    const double az = az_deg * kPi / 180.0;
    const Vec3d l_dir = {
        std::cos(ph) * to_cam[0] + std::sin(ph) * (std::cos(az) * e0[0] + std::sin(az) * e1[0]),
        std::cos(ph) * to_cam[1] + std::sin(ph) * (std::cos(az) * e0[1] + std::sin(az) * e1[1]),
        std::cos(ph) * to_cam[2] + std::sin(ph) * (std::cos(az) * e0[2] + std::sin(az) * e1[2]),
    };
    return {X_cam[0] + d * l_dir[0], X_cam[1] + d * l_dir[1], X_cam[2] + d * l_dir[2]};
}

struct StereoEvalResult {
    bool ok = false;
    double err_cam0_px = 999.0;
    double err_cam1_px = 999.0;
    double depth_err_mm = 999.0;
    double pos_err_mm = 999.0;
    double sampson_px = 999.0;
    double rms0_px = 999.0;
    double rms1_px = 999.0;
    bool s1_ok0 = false;
    bool s1_ok1 = false;
    bool s2_ok0 = false;
    bool s2_ok1 = false;
    std::string why0;
    std::string why1;
};

StereoEvalResult RunStereoStage1And2(
    const StereoRigCalibration& rig,
    const RawFrame& f0,
    const RawFrame& f1,
    const RawFrame* bg0,
    const RawFrame* bg1,
    const Vec3d& X0_true,
    const BallDetection2D& coarse0,
    const BallDetection2D& coarse1,
    const ConeRefinerConfig& cfg,
    const std::vector<BallDetection2D>* nbs0 = nullptr,
    const std::vector<BallDetection2D>* nbs1 = nullptr,
    const StereoConeContext* ctx0 = nullptr,
    const StereoConeContext* ctx1 = nullptr) {

    StereoEvalResult out{};
    const Vec3d R_X0 = MatMulVec(rig.R_10, X0_true);
    const Vec3d X1_true = {R_X0[0] + rig.t_10[0], R_X0[1] + rig.t_10[1], R_X0[2] + rig.t_10[2]};
    const Vec2d uv0_true = ProjectDistortedPixel(rig.cam0, X0_true);
    const Vec2d uv1_true = ProjectDistortedPixel(rig.cam1, X1_true);

    const double bg_sc = (bg0 != nullptr) ? 1.0 : 0.0;
    const RefinedBallCircle s1_0 = RefineBallConeMonocular(f0, coarse0, rig.cam0, cfg, nbs0, bg0, bg_sc);
    const RefinedBallCircle s1_1 = RefineBallConeMonocular(f1, coarse1, rig.cam1, cfg, nbs1, bg1, bg_sc);
    out.s1_ok0 = s1_0.refined;
    out.s1_ok1 = s1_1.refined;

    BallDetection2D cur0 = s1_0.detection;
    BallDetection2D cur1 = s1_1.detection;
    TriangulatedPoint tp = TriangulateStereoPoint(
        rig, {cur0.cx_px, cur0.cy_px}, {cur1.cx_px, cur1.cy_px}, TriangulationMode::kIdealPixel, 12.0, 12.0);
    if (!tp.valid) {
        out.why0 = "coarse_tri_failed";
        return out;
    }

    for (int pass = 0; pass < 3; ++pass) {
        const double d_prev = VecNorm(tp.point_cam0_m);
        const double c0x_prev = cur0.cx_px, c0y_prev = cur0.cy_px;
        const double c1x_prev = cur1.cx_px, c1y_prev = cur1.cy_px;
        const RefinedBallCircle r0 = RefineBallConeDepthLocked(
            f0, cur0, rig.cam0, tp.point_cam0_m, cfg, nbs0, bg0, bg_sc, ctx0);
        const RefinedBallCircle r1 = RefineBallConeDepthLocked(
            f1, cur1, rig.cam1, tp.point_cam1_m, cfg, nbs1, bg1, bg_sc, ctx1);
        out.s2_ok0 = r0.refined;
        out.s2_ok1 = r1.refined;
        out.why0 = r0.reject_reason;
        out.why1 = r1.reject_reason;
        out.rms0_px = r0.rms_radial_residual_px;
        out.rms1_px = r1.rms_radial_residual_px;
        if (r0.refined) cur0 = r0.detection;
        if (r1.refined) cur1 = r1.detection;
        TriangulatedPoint tp_next = TriangulateStereoPoint(
            rig, {cur0.cx_px, cur0.cy_px}, {cur1.cx_px, cur1.cy_px}, TriangulationMode::kIdealPixel, 6.0, 6.0);
        if (tp_next.valid) tp = tp_next;
        const double dd = std::abs(VecNorm(tp.point_cam0_m) - d_prev);
        const double sh0 = std::hypot(cur0.cx_px - c0x_prev, cur0.cy_px - c0y_prev);
        const double sh1 = std::hypot(cur1.cx_px - c1x_prev, cur1.cy_px - c1y_prev);
        if (dd < 0.0001 && sh0 < 0.05 && sh1 < 0.05) break;
    }

    out.ok = out.s2_ok0 && out.s2_ok1 && tp.valid;
    out.err_cam0_px = std::hypot(cur0.cx_px - uv0_true[0], cur0.cy_px - uv0_true[1]);
    out.err_cam1_px = std::hypot(cur1.cx_px - uv1_true[0], cur1.cy_px - uv1_true[1]);
    out.depth_err_mm = (VecNorm(tp.point_cam0_m) - VecNorm(X0_true)) * 1000.0;
    out.pos_err_mm = VecNorm({
        tp.point_cam0_m[0] - X0_true[0],
        tp.point_cam0_m[1] - X0_true[1],
        tp.point_cam0_m[2] - X0_true[2],
    }) * 1000.0;
    out.sampson_px = tp.sampson_px;
    return out;
}

}  // namespace

int main() {
    const StereoRigCalibration rig = MakeRealMidB200Rig();
    const Vec3d cam1_in_cam0 = MatMulVec(MatTranspose(rig.R_10), {-rig.t_10[0], -rig.t_10[1], -rig.t_10[2]});
    const Vec3d strobe_in_cam0 = {0.5 * cam1_in_cam0[0], 0.5 * cam1_in_cam0[1], 0.5 * cam1_in_cam0[2]};
    const Vec3d R_st = MatMulVec(rig.R_10, strobe_in_cam0);
    const Vec3d strobe_in_cam1 = {R_st[0] + rig.t_10[0], R_st[1] + rig.t_10[1], R_st[2] + rig.t_10[2]};

    std::cout << std::fixed << std::setprecision(4);
    ConeRefinerConfig cfg{};
    cfg.bias_px = 0.50;
    int fails = 0;

    auto check_case = [&](const std::string& name, const StereoEvalResult& ev,
                          double max_2d_px = 0.15, double max_depth_mm = 0.25) {
        const bool pass = ev.ok &&
                          ev.err_cam0_px <= max_2d_px &&
                          ev.err_cam1_px <= max_2d_px &&
                          std::abs(ev.depth_err_mm) <= max_depth_mm;
        std::cout << "  [" << (pass ? "PASS" : "FAIL") << "] " << std::left << std::setw(34) << name << std::right
                  << " err0=" << ev.err_cam0_px << "px err1=" << ev.err_cam1_px << "px"
                  << " dz=" << ev.depth_err_mm << "mm rms=(" << ev.rms0_px << "," << ev.rms1_px << ")"
                  << " s1=(" << ev.s1_ok0 << "," << ev.s1_ok1 << ") s2=(" << ev.s2_ok0 << "," << ev.s2_ok1 << ")";
        if (!pass) {
            std::cout << " why=(" << ev.why0 << "," << ev.why1 << ")";
            ++fails;
        }
        std::cout << "\n";
    };

    std::cout << "=== TEST 1: OFF-AXIS PERSPECTIVE ELLIPSE (dx = 0, +-300, +-600 px) ===\n";
    {
        const double x_offs[] = {-0.20, -0.10, 0.0, 0.10, 0.20};
        for (int i = 0; i < 5; ++i) {
            const Vec3d X0 = {x_offs[i], (i % 2 == 0) ? 0.04 : -0.04, 0.42};
            const Vec3d RX = MatMulVec(rig.R_10, X0);
            const Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
            RenderOpts ro{}; ro.add_noise = true; ro.seed = 100u + static_cast<uint32_t>(i); ro.add_bg_clutter = true;
            RawFrame f0{}, f1{}, bg0{}, bg1{};
            RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0, &bg0);
            ro.seed = 200u + static_cast<uint32_t>(i);
            RenderSphereFrame(rig.cam1, X1, strobe_in_cam1, ro, CameraRole::kCam1, f1, &bg1);
            const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
            const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, X1);
            BallDetection2D init0{uv0[0] + 2.2, uv0[1] - 1.8, rig.cam0.fx * kBallR / X0[2] + 2.0, 0.95f};
            BallDetection2D init1{uv1[0] - 2.0, uv1[1] + 2.1, rig.cam1.fx * kBallR / X1[2] - 2.0, 0.95f};
            const auto ev = RunStereoStage1And2(rig, f0, f1, &bg0, &bg1, X0, init0, init1, cfg);
            check_case("offaxis_dx=" + std::to_string(int(std::llround(uv0[0] - rig.cam0.cx))) + "px", ev);
        }
    }

    std::cout << "\n=== TEST 2: LAMBERTIAN STROBE PHASE ANGLES (10, 20, 30, 35 deg) ===\n";
    for (double ph : {10.0, 20.0, 30.0, 35.0}) {
        const Vec3d X0 = {0.10, 0.02, 0.42};
        const Vec3d RX = MatMulVec(rig.R_10, X0);
        const Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
        const Vec3d L0 = MakeLightForPhaseAngle(X0, ph, 90.0);
        const Vec3d L1 = MakeLightForPhaseAngle(X1, ph, 270.0);
        RenderOpts ro{}; ro.add_noise = true; ro.seed = 300u + static_cast<uint32_t>(ph);
        RawFrame f0{}, f1{};
        RenderSphereFrame(rig.cam0, X0, L0, ro, CameraRole::kCam0, f0);
        ro.seed = 400u + static_cast<uint32_t>(ph);
        RenderSphereFrame(rig.cam1, X1, L1, ro, CameraRole::kCam1, f1);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, X1);
        BallDetection2D init0{uv0[0] + 1.5, uv0[1] - 2.0, rig.cam0.fx * kBallR / X0[2], 0.95f};
        BallDetection2D init1{uv1[0] - 1.5, uv1[1] + 2.0, rig.cam1.fx * kBallR / X1[2], 0.95f};
        const auto ev = RunStereoStage1And2(rig, f0, f1, nullptr, nullptr, X0, init0, init1, cfg);
        check_case("phase_" + std::to_string(int(ph)) + "deg", ev);
    }

    std::cout << "\n=== TEST 3: 40% TURF OCCLUSION (AUTO & SINGLE SHARED WORLD Z) + 40% BORDER CLIP ===\n";
    {
        const Vec3d X0 = {0.14, 0.05, 0.42};
        const Vec3d RX = MatMulVec(rig.R_10, X0);
        const Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
        RenderOpts ro{}; ro.add_noise = true; ro.seed = 501; ro.turf_occlude_frac = 0.40; ro.turf_adu = 700.0;
        RawFrame f0{}, f1{};
        RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0);
        ro.seed = 502; ro.turf_occlude_frac = 0.10;
        RenderSphereFrame(rig.cam1, X1, strobe_in_cam1, ro, CameraRole::kCam1, f1);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, X1);
        BallDetection2D init0{uv0[0] + 0.5, uv0[1] - 5.2, rig.cam0.fx * kBallR / X0[2] - 4.0, 0.90f};
        BallDetection2D init1{uv1[0] - 0.5, uv1[1] - 1.5, rig.cam1.fx * kBallR / X1[2], 0.90f};
        const auto ev = RunStereoStage1And2(rig, f0, f1, nullptr, nullptr, X0, init0, init1, cfg);
        check_case("turf_40pct_shift5px_auto", ev);

        // Test 3b: UNIFIED onto ONE single shared world Z plane for BOTH cam0 and cam1!
        const Vec3d rw0 = MatMulVec(rig.R_world_from_cam0, X0);
        const Vec3d Xw = {rw0[0] + rig.t_world_cam0[0], rw0[1] + rig.t_world_cam0[1], rw0[2] + rig.t_world_cam0[2]};
        const double z_turf_shared = Xw[2] - 0.20 * kBallR;
        const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
        const Vec3d R1t = MatMulVec(R_wc1, rig.t_10);
        const Vec3d t_wc1 = {rig.t_world_cam0[0] - R1t[0], rig.t_world_cam0[1] - R1t[1], rig.t_world_cam0[2] - R1t[2]};
        StereoConeContext tctx0{}, tctx1{};
        tctx0.has_world_pose = true; tctx0.R_world_from_cam = rig.R_world_from_cam0; tctx0.t_world_cam = rig.t_world_cam0;
        tctx0.turf_world_z_m = z_turf_shared;
        tctx1.has_world_pose = true; tctx1.R_world_from_cam = R_wc1; tctx1.t_world_cam = t_wc1;
        tctx1.turf_world_z_m = z_turf_shared;
        const auto ev_z = RunStereoStage1And2(rig, f0, f1, nullptr, nullptr, X0, init0, init1, cfg, nullptr, nullptr, &tctx0, &tctx1);
        check_case("turf_40pct_shift5px_shared_z", ev_z);
    }
    {
        const Vec3d X0 = {0.268, 0.01, 0.42};
        const Vec3d RX = MatMulVec(rig.R_10, X0);
        const Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
        RenderOpts ro{}; ro.add_noise = true; ro.seed = 503;
        RawFrame f0{}, f1{};
        RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0);
        ro.seed = 504;
        RenderSphereFrame(rig.cam1, X1, strobe_in_cam1, ro, CameraRole::kCam1, f1);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, X1);
        BallDetection2D init0{uv0[0] - 7.0, uv0[1] + 1.0, rig.cam0.fx * kBallR / X0[2] - 6.0, 0.88f};
        BallDetection2D init1{uv1[0] - 7.0, uv1[1] - 1.0, rig.cam1.fx * kBallR / X1[2] - 6.0, 0.88f};
        const auto ev = RunStereoStage1And2(rig, f0, f1, nullptr, nullptr, X0, init0, init1, cfg);
        check_case("border_40pct_shift7px", ev);
    }

    std::cout << "\n=== TEST 4: OVERLAPPING NEIGHBOR BALL & SATURATED RIM QUADRANT ===\n";
    {
        const Vec3d X0 = {-0.06, 0.01, 0.42};
        const Vec3d X0_nb = {-0.06 + 0.036, 0.01 - 0.008, 0.42};
        const Vec3d RX = MatMulVec(rig.R_10, X0);
        const Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
        const Vec3d RXn = MatMulVec(rig.R_10, X0_nb);
        const Vec3d X1_nb = {RXn[0] + rig.t_10[0], RXn[1] + rig.t_10[1], RXn[2] + rig.t_10[2]};
        RenderOpts ro{}; ro.add_noise = true; ro.seed = 601; ro.add_neighbor = true; ro.neighbor_X_cam = X0_nb;
        RawFrame f0{}, f1{};
        RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0);
        ro.seed = 602; ro.neighbor_X_cam = X1_nb;
        RenderSphereFrame(rig.cam1, X1, strobe_in_cam1, ro, CameraRole::kCam1, f1);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, X1);
        const Vec2d uv0_nb = ProjectDistortedPixel(rig.cam0, X0_nb);
        const Vec2d uv1_nb = ProjectDistortedPixel(rig.cam1, X1_nb);
        const double r0 = rig.cam0.fx * kBallR / X0[2];
        const double r1 = rig.cam1.fx * kBallR / X1[2];
        std::vector<BallDetection2D> nbs0 = {
            BallDetection2D{uv0[0] - 1.5, uv0[1] + 1.2, r0, 0.95f},
            BallDetection2D{uv0_nb[0], uv0_nb[1], r0, 0.95f},
        };
        std::vector<BallDetection2D> nbs1 = {
            BallDetection2D{uv1[0] - 1.2, uv1[1] - 1.5, r1, 0.95f},
            BallDetection2D{uv1_nb[0], uv1_nb[1], r1, 0.95f},
        };
        const auto ev = RunStereoStage1And2(rig, f0, f1, nullptr, nullptr, X0, nbs0[0], nbs1[0], cfg, &nbs0, &nbs1);
        check_case("neighbor_overlap_1.7R", ev);
    }
    {
        const Vec3d X0 = {0.05, 0.0, 0.42};
        const Vec3d RX = MatMulVec(rig.R_10, X0);
        const Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
        RenderOpts ro{}; ro.add_noise = true; ro.seed = 603; ro.saturate_quadrant = true;
        RawFrame f0{}, f1{};
        RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0);
        ro.seed = 604;
        RenderSphereFrame(rig.cam1, X1, strobe_in_cam1, ro, CameraRole::kCam1, f1);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, X1);
        BallDetection2D init0{uv0[0] + 2.0, uv0[1] - 1.5, rig.cam0.fx * kBallR / X0[2], 0.95f};
        BallDetection2D init1{uv1[0] - 1.8, uv1[1] + 1.5, rig.cam1.fx * kBallR / X1[2], 0.95f};
        const auto ev = RunStereoStage1And2(rig, f0, f1, nullptr, nullptr, X0, init0, init1, cfg);
        check_case("saturated_quadrant_4095", ev);
    }

    std::cout << "\n=== TEST 5: HIGH-SPEED 8 PX MOTION BLUR ===\n";
    {
        const Vec3d X0 = {0.08, -0.02, 0.42};
        const Vec3d v0 = {52.0, -16.0, 2.0};
        const Vec3d v1 = MatMulVec(rig.R_10, v0);
        const Vec3d RX = MatMulVec(rig.R_10, X0);
        const Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
        const double pw_us = 50.0;
        RenderOpts ro{};
        ro.add_noise = true; ro.seed = 701;
        ro.v_cam_mps = v0; ro.pulse_width_us = pw_us; ro.motion_substeps = 17;
        RawFrame f0{}, f1{};
        RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0);
        ro.seed = 702; ro.v_cam_mps = v1;
        RenderSphereFrame(rig.cam1, X1, strobe_in_cam1, ro, CameraRole::kCam1, f1);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, X1);
        BallDetection2D init0{uv0[0] + 2.5, uv0[1] - 1.5, rig.cam0.fx * kBallR / X0[2] + 3.0, 0.92f};
        BallDetection2D init1{uv1[0] - 2.5, uv1[1] + 1.5, rig.cam1.fx * kBallR / X1[2] + 3.0, 0.92f};
        StereoConeContext ctx0{}, ctx1{};
        ctx0.has_velocity = true; ctx0.v_cam_mps = v0; ctx0.pulse_width_us = pw_us;
        ctx1.has_velocity = true; ctx1.v_cam_mps = v1; ctx1.pulse_width_us = pw_us;
        const auto ev = RunStereoStage1And2(rig, f0, f1, nullptr, nullptr, X0, init0, init1, cfg, nullptr, nullptr, &ctx0, &ctx1);
        check_case("motion_blur_8px_full", ev);
    }

    std::cout << "\n=== TEST 6: PROCESS_JOINED_SHOT_BUNDLE SHARED WORLD-Z TURF & ADAPTIVE PASS 3 ===\n";
    {
        const Vec3d X0_base = {0.14, 0.05, 0.42};
        const Vec3d rw0 = MatMulVec(rig.R_world_from_cam0, X0_base);
        const Vec3d Xw0 = {rw0[0] + rig.t_world_cam0[0], rw0[1] + rig.t_world_cam0[1], rw0[2] + rig.t_world_cam0[2]};
        const double z_turf = Xw0[2] - 0.20 * kBallR;
        const Vec3d v_w = {20.0, 0.0, 4.0};
        const double t_s[3] = {0.0, 0.002, 0.004};
        Vec3d X0_t[3]{};
        Vec2d uv0_t[3]{}, uv1_t[3]{};

        JoinedShotBundle jb{};
        jb.outcome = JoinOutcome::kJoinedClean;
        jb.event_key = "cone_shared_z_turf";
        jb.generation = 1;
        jb.strobe_mode = StrobeMode::kLive;
        jb.publish_eligible = true;
        BoardShotReport rep{};
        rep.mcu_session = 1;
        rep.shot_seq = 1;
        rep.strobe_mode = StrobeMode::kLive;
        rep.completion_state = BurstCompletionState::kComplete;
        rep.cam_outcome = CamHandshakeOutcome::kDone;
        rep.frame_count = 3;

        std::vector<BallDetection2D> raw_det0, raw_det1, s1_det0, s1_det1;
        for (int k = 0; k < 3; ++k) {
            const Vec3d Xw = {Xw0[0] + v_w[0] * t_s[k], Xw0[1] + v_w[1] * t_s[k],
                              Xw0[2] + v_w[2] * t_s[k] - 0.5 * 9.80665 * t_s[k] * t_s[k]};
            X0_t[k] = MatMulVec(MatTranspose(rig.R_world_from_cam0),
                                {Xw[0] - rig.t_world_cam0[0], Xw[1] - rig.t_world_cam0[1], Xw[2] - rig.t_world_cam0[2]});
            const Vec3d RX = MatMulVec(rig.R_10, X0_t[k]);
            const Vec3d X1_k = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
            uv0_t[k] = ProjectDistortedPixel(rig.cam0, X0_t[k]);
            uv1_t[k] = ProjectDistortedPixel(rig.cam1, X1_k);

            RenderOpts ro0{}; ro0.add_noise = true; ro0.seed = 501u + static_cast<uint32_t>(k * 10);
            ro0.turf_occlude_frac = (k == 0) ? 0.40 : 0.0; ro0.turf_adu = 700.0;
            RenderOpts ro1{}; ro1.add_noise = true; ro1.seed = 502u + static_cast<uint32_t>(k * 10);
            ro1.turf_occlude_frac = (k == 0) ? 0.10 : 0.0; ro1.turf_adu = 700.0;
            RawFrame f0{}, f1{};
            RenderSphereFrame(rig.cam0, X0_t[k], strobe_in_cam0, ro0, CameraRole::kCam0, f0);
            RenderSphereFrame(rig.cam1, X1_k, strobe_in_cam1, ro1, CameraRole::kCam1, f1);
            jb.cam0_frames.push_back(f0);
            jb.cam1_frames.push_back(f1);

            ScheduledPulse sp{};
            sp.slot_index = static_cast<uint8_t>(k);
            sp.frame_index = static_cast<uint8_t>(k);
            sp.t_start_us = 1000.0 + static_cast<double>(k) * 2000.0;
            sp.width_us = 5.0;
            sp.current_verified = true;
            rep.scheduled_pulses.push_back(sp);

            BallDetection2D d0{uv0_t[k][0] + (k == 0 ? 0.5 : 1.5), uv0_t[k][1] + (k == 0 ? -5.2 : -1.2),
                               rig.cam0.fx * kBallR / X0_t[k][2] + (k == 0 ? -4.0 : 0.0), 0.90f};
            BallDetection2D d1{uv1_t[k][0] + (k == 0 ? -0.5 : -1.5), uv1_t[k][1] + (k == 0 ? -1.5 : 1.2),
                               rig.cam1.fx * kBallR / X1_k[2], 0.90f};
            d0.frame_index = static_cast<uint8_t>(k);
            d1.frame_index = static_cast<uint8_t>(k);
            raw_det0.push_back(d0);
            raw_det1.push_back(d1);
            auto r0 = RefineBallConeMonocular(f0, d0, rig.cam0, cfg);
            auto r1 = RefineBallConeMonocular(f1, d1, rig.cam1, cfg);
            r0.detection.frame_index = static_cast<uint8_t>(k);
            r1.detection.frame_index = static_cast<uint8_t>(k);
            s1_det0.push_back(r0.detection);
            s1_det1.push_back(r1.detection);
        }
        jb.cam0_frame = jb.cam0_frames[0];
        jb.cam1_frame = jb.cam1_frames[0];
        jb.report = rep;

        for (int use_s1 = 0; use_s1 < 2; ++use_s1) {
            for (int use_z = 0; use_z < 2; ++use_z) {
                V2ShotPipelineConfig pcfg{};
                pcfg.enable_bg_subtraction = false;
                pcfg.enable_stereo_cone_refinement = true;
                pcfg.enable_spin = false;
                if (use_z) pcfg.turf_world_z_m = z_turf;
                const auto shot = ProcessJoinedShotBundle(
                    jb, rig, use_s1 ? s1_det0 : raw_det0, use_s1 ? s1_det1 : raw_det1, pcfg);
                bool ok = shot.publish_eligible && shot.refined_points.size() == 3u;
                double e0 = 999.0, e1 = 999.0, dz_mm = 999.0;
                if (ok) {
                    const auto& pt0 = shot.refined_points[0];
                    e0 = std::hypot(pt0.cam0_cx - uv0_t[0][0], pt0.cam0_cy - uv0_t[0][1]);
                    e1 = std::hypot(pt0.cam1_cx - uv1_t[0][0], pt0.cam1_cy - uv1_t[0][1]);
                    const Vec3d p0_c0 = MatMulVec(MatTranspose(rig.R_world_from_cam0), {
                        pt0.point_world_m[0] - rig.t_world_cam0[0],
                        pt0.point_world_m[1] - rig.t_world_cam0[1],
                        pt0.point_world_m[2] - rig.t_world_cam0[2],
                    });
                    dz_mm = (VecNorm(p0_c0) - VecNorm(X0_t[0])) * 1000.0;
                }
                const bool pass = ok && e0 <= 0.15 && e1 <= 0.15 && std::abs(dz_mm) <= 0.25;
                std::cout << "  [" << (pass ? "PASS" : "FAIL") << "] pipeline_turf_s1=" << use_s1
                          << "_shared_z=" << use_z
                          << " err0=" << e0 << "px err1=" << e1 << "px dz=" << dz_mm << "mm\n";
                if (!pass) ++fails;
            }
        }
    }

    std::cout << "\n=== TEST 7: EXACT BROWN-CONRADY DISTORTION JACOBIAN (< 1e-4 REL ERR) ===\n";
    {
        CameraIntrinsics strong = rig.cam0;
        strong.dist = {-0.28, 0.14, 0.0045, -0.0038, -0.06};
        const CameraIntrinsics cams[3] = {rig.cam0, rig.cam1, strong};
        const Vec2d corners[4] = {{60.0, 60.0}, {1540.0, 70.0}, {70.0, 1330.0}, {1530.0, 1320.0}};
        double max_rel_err = 0.0;
        for (int ci = 0; ci < 3; ++ci) {
            for (const Vec2d& uv : corners) {
                const Vec2d n_c = UndistortToNormalized(cams[ci], uv);
                const Vec3d c = VecNormalize({n_c[0], n_c[1], 1.0});
                const double alpha = 0.055;
                const Vec3d ref = (std::abs(c[0]) < 0.9) ? Vec3d{1.0, 0.0, 0.0} : Vec3d{0.0, 1.0, 0.0};
                const double pr = VecDot(ref, c);
                const Vec3d u0 = VecNormalize({ref[0] - pr * c[0], ref[1] - pr * c[1], ref[2] - pr * c[2]});
                const Vec3d u1 = VecCross(c, u0);
                for (int k = 0; k < 8; ++k) {
                    const double phi = (2.0 * kPi * k) / 8.0;
                    const Vec3d w = {std::cos(phi) * u0[0] + std::sin(phi) * u1[0],
                                     std::cos(phi) * u0[1] + std::sin(phi) * u1[1],
                                     std::cos(phi) * u0[2] + std::sin(phi) * u1[2]};
                    const Vec3d s = {std::cos(alpha) * c[0] + std::sin(alpha) * w[0],
                                     std::cos(alpha) * c[1] + std::sin(alpha) * w[1],
                                     std::cos(alpha) * c[2] + std::sin(alpha) * w[2]};
                    const double analytic = ComputeConeLocalPixelScale(cams[ci], s, c);
                    constexpr double eps = 1e-6;
                    const Vec3d s_p = {std::cos(alpha + eps) * c[0] + std::sin(alpha + eps) * w[0],
                                       std::cos(alpha + eps) * c[1] + std::sin(alpha + eps) * w[1],
                                       std::cos(alpha + eps) * c[2] + std::sin(alpha + eps) * w[2]};
                    const Vec3d s_m = {std::cos(alpha - eps) * c[0] + std::sin(alpha - eps) * w[0],
                                       std::cos(alpha - eps) * c[1] + std::sin(alpha - eps) * w[1],
                                       std::cos(alpha - eps) * c[2] + std::sin(alpha - eps) * w[2]};
                    const Vec2d p_p = ProjectDistortedPixel(cams[ci], s_p);
                    const Vec2d p_m = ProjectDistortedPixel(cams[ci], s_m);
                    const double numeric = std::hypot(p_p[0] - p_m[0], p_p[1] - p_m[1]) / (2.0 * eps);
                    const double rel = std::abs(analytic - numeric) / std::max(1.0, numeric);
                    max_rel_err = std::max(max_rel_err, rel);
                }
            }
        }
        const bool pass = max_rel_err < 1e-4;
        std::cout << "  [" << (pass ? "PASS" : "FAIL") << "] brown_conrady_jacobian max_rel_err="
                  << std::scientific << max_rel_err << std::fixed << " (< 1e-4)\n";
        if (!pass) ++fails;
    }

    std::cout << "\n=== TEST 8: ZERO-ALLOCATION WARMED HOT PATH (STAGE 1 & STAGE 2) ===\n";
    {
        const Vec3d X0 = {0.08, -0.02, 0.42};
        const Vec3d v0 = {52.0, -16.0, 2.0};
        RenderOpts ro{};
        ro.add_noise = true; ro.seed = 901;
        ro.v_cam_mps = v0; ro.pulse_width_us = 50.0; ro.motion_substeps = 9;
        RawFrame f0{};
        RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const double r0 = rig.cam0.fx * kBallR / X0[2];
        BallDetection2D init0{uv0[0] + 1.5, uv0[1] - 1.2, r0, 0.95f};
        std::vector<BallDetection2D> nbs = {init0, BallDetection2D{uv0[0] + 2.2 * r0, uv0[1], r0, 0.95f}};
        StereoConeContext ctx{};
        ctx.has_velocity = true; ctx.v_cam_mps = v0; ctx.pulse_width_us = 50.0;
        ctx.has_world_pose = true; ctx.R_world_from_cam = rig.R_world_from_cam0; ctx.t_world_cam = rig.t_world_cam0;
        const Vec3d rw = MatMulVec(rig.R_world_from_cam0, X0);
        ctx.turf_world_z_m = rw[2] + rig.t_world_cam0[2] - 0.80 * kBallR;

        // Warm up thread_local ConeRefinerScratch capacities on both Stage 1 and Stage 2
        auto w1 = RefineBallConeMonocular(f0, init0, rig.cam0, cfg, &nbs);
        auto w2 = RefineBallConeDepthLocked(f0, w1.detection, rig.cam0, X0, cfg, &nbs, nullptr, 0.0, &ctx);

        g_alloc_count = 0;
        g_track_allocs = true;
        const auto m1 = RefineBallConeMonocular(f0, init0, rig.cam0, cfg, &nbs);
        const size_t s1_allocs = g_alloc_count;
        g_alloc_count = 0;
        const auto m2 = RefineBallConeDepthLocked(f0, m1.detection, rig.cam0, X0, cfg, &nbs, nullptr, 0.0, &ctx);
        const size_t s2_allocs = g_alloc_count;
        g_track_allocs = false;

        const bool pass = w1.refined && w2.refined && m1.refined && m2.refined &&
                          s1_allocs == 0u && s2_allocs == 0u;
        std::cout << "  [" << (pass ? "PASS" : "FAIL") << "] warmed_heap_allocs s1=" << s1_allocs
                  << " s2=" << s2_allocs << " (expected 0, 0)\n";
        if (!pass) ++fails;
    }

    std::cout << "\n=== TEST 9: STRICT LEGACY cam == nullptr SELF-EXCLUSION (< 1e-3) ===\n";
    {
        // Build a centered crisp synthetic ball where a neighbor offset by 0.25*r (between 1e-3 and 0.45*r)
        // must be EXCLUDED as a sibling (not ignored as self!) when cam == nullptr, blocking the 2D fit,
        // whereas with cam != nullptr (< 0.45*min_r self-exclusion) it is treated as a duplicate of self.
        const Vec3d X0 = {0.0, 0.0, 0.42};
        RenderOpts ro{}; ro.add_noise = false; ro.psf_sigma_px = 0.65;
        RawFrame f0{};
        RenderSphereFrame(rig.cam0, X0, strobe_in_cam0, ro, CameraRole::kCam0, f0);
        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, X0);
        const double r0 = rig.cam0.fx * kBallR / X0[2];
        BallDetection2D init0{uv0[0], uv0[1], r0, 0.95f};
        // A sibling shifted by 0.25*r with radius 1.2*r covers the ball's entire rim when treated as a sibling!
        std::vector<BallDetection2D> nbs = {
            init0,
            BallDetection2D{uv0[0] + 0.25 * r0, uv0[1], 1.35 * r0, 0.90f},
        };
        const auto leg_res = RefineBallCircleSubpixel(f0, init0, {}, &nbs, nullptr);
        const auto cone_res = RefineBallCircleSubpixel(f0, init0, {}, &nbs, &rig.cam0);
        const bool pass = !leg_res.refined && cone_res.refined;
        std::cout << "  [" << (pass ? "PASS" : "FAIL") << "] legacy_cam_null_self_tol legacy_refined="
                  << leg_res.refined << " (expect 0) cone_refined=" << cone_res.refined << " (expect 1)\n";
        if (!pass) ++fails;
    }

    std::cout << "\nTOTAL FAILURES: " << fails << "\n";
    return fails == 0 ? 0 : 1;
}
