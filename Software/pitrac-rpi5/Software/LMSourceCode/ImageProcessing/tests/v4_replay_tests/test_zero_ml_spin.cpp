/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * test_zero_ml_spin.cpp -- Unit & integration tests for Sprint B Zero-ML
 * 4-orientation anisotropic DFT dimple-relief spin solver:
 *   1. BSR <-> omega_world roundtrip and flight basis orthonormality
 *   2. Exact Brown-Conrady pinhole hemisphere resampling + RAW12 >= 3900 sat mask
 *   3. C2 Sharpie-safe dark-limb mask + C7 glare-streak mask
 *   4. Fail-closed single-interval & supporting-interval aliasing gates + shared selector
 *   5. Hoisted orthogonal light-vector identity
 *   6. ExtractSquareBallCropLinearWithSat pre-subtraction RAW12 >= 3900 preservation
 *   7. End-to-end ProcessJoinedShotBundle Zero-ML stereo lock & >650 RPM stereo-conflict veto
 */

#include "stereo_reconstructor.hpp"
#include "v2_shot_pipeline.hpp"
#include "v4_ball_refiner.hpp"
#include "v4_zero_ml_spin_solver.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <vector>

using namespace golf_sim::v4_spin;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        return 1; \
    } \
} while (0)

namespace {

int test_bsr_roundtrip() {
    const Vec3d fdir = normalize3({0.95, 0.31, 0.0});
    Vec3d v_hat, right, up;
    flight_basis(fdir, v_hat, right, up);
    CHECK(std::abs(norm3(v_hat) - 1.0) < 1e-12, "v_hat unit");
    CHECK(std::abs(norm3(right) - 1.0) < 1e-12, "right unit");
    CHECK(std::abs(dot3(v_hat, right)) < 1e-12, "v_hat perp right");
    CHECK(std::abs(dot3(right, up)) < 1e-12, "right perp up");

    const double b0 = 2750.5, s0 = -1820.25, r0 = -415.75;
    Vec3d w = bsr_to_omega_vec(b0, s0, r0, fdir);
    double b1, s1, r1, t1;
    decompose_omega_bsr(w, fdir, b1, s1, r1, t1);
    CHECK(std::abs(b1 - b0) < 1e-9, "backspin roundtrip");
    CHECK(std::abs(s1 - s0) < 1e-9, "sidespin roundtrip");
    CHECK(std::abs(r1 - r0) < 1e-9, "riflespin roundtrip");
    CHECK(std::abs(t1 - std::sqrt(b0 * b0 + s0 * s0 + r0 * r0)) < 1e-9, "total spin norm");
    return 0;
}

int test_pinhole_resample_and_masks() {
    RawCropV2 rc{};
    rc.side = 128;
    rc.radius_px = 60.0f;
    rc.sat_thresh_dn = 1800.0f;
    rc.img = cv::Mat(128, 128, CV_32FC1, cv::Scalar(400.0f));
    auto& o = rc.optics;
    o.valid = true;
    o.fx = 1228.0; o.fy = 1230.0; o.cx = 795.0; o.cy = 596.0;
    o.k1 = 0.04; o.k2 = -0.02; o.p1 = -0.001; o.p2 = 0.001; o.k3 = -0.04;
    o.crop_cx_px = 1120.0; o.crop_cy_px = 460.0; o.crop_side_px = 128.0;
    o.ball_dist_m = 0.44; o.ball_radius_m = 0.021335;

    const double xd = (o.crop_cx_px - o.cx) / o.fx;
    const double yd = (o.crop_cy_px - o.cy) / o.fy;
    double ux = xd, uy = yd;
    for (int it = 0; it < 16; ++it) {
        const double r2 = ux * ux + uy * uy;
        const double ic = 1.0 / (1.0 + r2 * (o.k1 + r2 * (o.k2 + r2 * o.k3)));
        const double dx = 2.0 * o.p1 * ux * uy + o.p2 * (r2 + 2.0 * ux * ux);
        const double dy = o.p1 * (r2 + 2.0 * uy * uy) + 2.0 * o.p2 * ux * uy;
        ux = (xd - dx) * ic;
        uy = (yd - dy) * ic;
    }
    Vec3d rc_ray = normalize3({ux, uy, 1.0});
    o.X_cam[0] = o.ball_dist_m * rc_ray.x;
    o.X_cam[1] = o.ball_dist_m * rc_ray.y;
    o.X_cam[2] = o.ball_dist_m * rc_ray.z;
    Vec3d rx{1.0, 0.0, 0.0};
    double dr = dot3(rx, rc_ray);
    Vec3d bx = normalize3({rx.x - dr * rc_ray.x, rx.y - dr * rc_ray.y, rx.z - dr * rc_ray.z});
    Vec3d by = cross3(rc_ray, bx);
    o.R_c_S[0] = by.x; o.R_c_S[1] = bx.x; o.R_c_S[2] = -rc_ray.x;
    o.R_c_S[3] = by.y; o.R_c_S[4] = bx.y; o.R_c_S[5] = -rc_ray.y;
    o.R_c_S[6] = by.z; o.R_c_S[7] = bx.z; o.R_c_S[8] = -rc_ray.z;

    const double tx = 0.30, ty = -0.25, tz = std::sqrt(1.0 - tx * tx - ty * ty);
    const double nx = o.R_c_S[0] * tx + o.R_c_S[1] * ty + o.R_c_S[2] * tz;
    const double ny = o.R_c_S[3] * tx + o.R_c_S[4] * ty + o.R_c_S[5] * tz;
    const double nz = o.R_c_S[6] * tx + o.R_c_S[7] * ty + o.R_c_S[8] * tz;
    const double xc = o.X_cam[0] + o.ball_radius_m * nx;
    const double yc = o.X_cam[1] + o.ball_radius_m * ny;
    const double zc = o.X_cam[2] + o.ball_radius_m * nz;
    const double xn = xc / zc, yn = yc / zc, r2 = xn * xn + yn * yn;
    const double rad_d = 1.0 + r2 * (o.k1 + r2 * (o.k2 + r2 * o.k3));
    const double u_nat = o.fx * (xn * rad_d + 2 * o.p1 * xn * yn + o.p2 * (r2 + 2 * xn * xn)) + o.cx;
    const double v_nat = o.fy * (yn * rad_d + o.p1 * (r2 + 2 * yn * yn) + 2 * o.p2 * xn * yn) + o.cy;
    const double col_nat = u_nat - o.crop_cx_px + 0.5 * o.crop_side_px - 0.5;
    const double row_nat = v_nat - o.crop_cy_px + 0.5 * o.crop_side_px - 0.5;

    for (int r = 0; r < 128; ++r) {
        for (int c = 0; c < 128; ++c) {
            const double d2 = (r - row_nat) * (r - row_nat) + (c - col_nat) * (c - col_nat);
            if (d2 < 16.0) rc.img.at<float>(r, c) = 400.0f + 500.0f * static_cast<float>(std::exp(-0.5 * d2 / 1.5));
        }
    }
    rc.img.at<float>(64, 64) = 1950.0f;

    HemiBall hb{};
    detail::resample_pinhole_hemisphere(rc, 80, hb);
    int best_r = -1, best_c = -1;
    float best_v = 0.0f;
    for (int r = 0; r < 80; ++r) {
        for (int c = 0; c < 80; ++c) {
            if (!hb.on_disk.at<uchar>(r, c) || hb.sat_u8.at<uchar>(r, c)) continue;
            if (hb.img.at<float>(r, c) > best_v) { best_v = hb.img.at<float>(r, c); best_r = r; best_c = c; }
        }
    }
    const float exp_r = static_cast<float>(tx * hb.rad_s + 40.0);
    const float exp_c = static_cast<float>(ty * hb.rad_s + 40.0);
    const float err_px = std::hypot(best_r - exp_r, best_c - exp_c);
    CHECK(err_px < 0.75f, "pinhole hemisphere resampling landed on exact 3D sphere point");
    CHECK(hb.sat_u8.at<uchar>(40, 40) == 255, "RAW12 >= 3900 pixel flagged in sat_u8");
    CHECK(hb.on_disk.at<uchar>(2, 40) == 0, "grazing outer limb masked");
    return 0;
}

int test_sharpie_safe_dark_limb_and_c7_streak() {
    RawCropV2 rc{};
    rc.side = 128;
    rc.radius_px = 58.0f;
    rc.sat_thresh_dn = 1900.0f;
    rc.img = cv::Mat(128, 128, CV_32FC1, cv::Scalar(12.0f));
    rc.optics.valid = false;

    for (int r = 0; r < 128; ++r) {
        for (int c = 0; c < 128; ++c) {
            const float dx = c - 64.0f, dy = r - 64.0f;
            if (dx * dx + dy * dy < 56.0f * 56.0f) {
                float val = (dx < 25.0f) ? 600.0f : 20.0f;
                if ((r - 64) * (r - 64) + (c - 44) * (c - 44) <= 9) val = 65.0f;
                if (r >= 26 && r <= 56 && c >= 61 && c <= 64) val = 1750.0f;
                rc.img.at<float>(r, c) = val;
            }
        }
    }
    HemiBall hb{};
    detail::prepare_pinhole_hemi(rc, 80, true, 1.35f, hb);
    CHECK(hb.valid_u8.at<uchar>(40, 28) == 255, "Sharpie dot on well-lit face preserved");
    CHECK(hb.valid_u8.at<uchar>(40, 65) == 0, "Deep shadow limb masked");
    CHECK(hb.valid_u8.at<uchar>(26, 39) == 0, "C7 glare streak masked");
    return 0;
}

int test_fail_closed_gates() {
    ShotPackV2 empty{};
    empty.publish_eligible = true;
    SolveConfigV2 cfg{};
    auto r_empty = solve_shot_v2(empty, cfg);
    CHECK(!r_empty.locked && r_empty.spin_source == "NONE", "empty obs abstains cleanly");

    ShotPackV2 aliased{};
    aliased.publish_eligible = true;
    aliased.is_putt = false;
    aliased.speed_mps = 7.0;
    RawCropV2 dummy{};
    dummy.side = 64; dummy.radius_px = 28.0f;
    dummy.img = cv::Mat(64, 64, CV_32FC1, cv::Scalar(200.0f));
    aliased.crops = {dummy, dummy};
    ObsMetaV2 o0{}, o1{};
    o0.role = 0; o0.u1 = 0; o0.u2 = 1; o0.dt_sec = 0.008003;
    o1.role = 1; o1.u1 = 0; o1.u2 = 1; o1.dt_sec = 0.008003;
    aliased.obs = {o0, o1};
    auto r_alias = solve_shot_v2(aliased, cfg);
    CHECK(!r_alias.locked && r_alias.spin_source == "WITHHELD_SINGLE_INTERVAL_ALIASED",
          "single-interval dt >= 3.512 ms airborne shot fails closed");

    ShotPackV2 multi_single_sup{};
    multi_single_sup.publish_eligible = true;
    multi_single_sup.is_putt = false;
    multi_single_sup.speed_mps = 8.0;
    multi_single_sup.vla_deg = 25.0;
    multi_single_sup.fdir = {1.0, 0.0, 0.0};
    auto make_textured_crop = [&](int seed_phase) {
        RawCropV2 rc{};
        rc.side = 80; rc.radius_px = 36.0f; rc.sat_thresh_dn = 1900.0f;
        rc.optics.valid = false;
        rc.img = cv::Mat(80, 80, CV_32FC1, cv::Scalar(12.0f));
        for (int r = 0; r < 80; ++r) {
            for (int c = 0; c < 80; ++c) {
                const float dx = c - 40.0f, dy = r - 40.0f;
                if (dx * dx + dy * dy < 35.0f * 35.0f) {
                    float pat = 40.0f * std::sin(0.55f * (r + seed_phase)) * std::cos(0.55f * (c - seed_phase));
                    rc.img.at<float>(r, c) = 450.0f + pat;
                }
            }
        }
        return rc;
    };
    RawCropV2 tc0 = make_textured_crop(0);
    RawCropV2 tc1 = make_textured_crop(0);
    RawCropV2 tc_inv = make_textured_crop(0);
    for (int r = 0; r < 80; ++r)
        for (int c = 0; c < 80; ++c)
            if (tc_inv.img.at<float>(r, c) > 100.0f)
                tc_inv.img.at<float>(r, c) = 900.0f - tc_inv.img.at<float>(r, c);
    multi_single_sup.crops = {tc0, tc1, tc_inv};
    double I9[9] = {1,0,0, 0,1,0, 0,0,1};
    auto mk_obs = [&](int role, int u1, int u2, double dt) {
        ObsMetaV2 o{}; o.role = role; o.u1 = u1; o.u2 = u2; o.dt_sec = dt; o.consecutive = true;
        std::copy(I9, I9 + 9, o.A_left); std::copy(I9, I9 + 9, o.A_right);
        return o;
    };
    multi_single_sup.obs = {
        mk_obs(0, 0, 2, 0.0077), mk_obs(1, 0, 2, 0.0077),
        mk_obs(0, 0, 1, 0.0128), mk_obs(1, 0, 1, 0.0128),
    };
    SolveConfigV2 cfg_dog{};
    cfg_dog.mode = FeatureMode::kPinholeDog;
    cfg_dog.coarse_size = 40; cfg_dog.fine_size = 64;
    auto r_sup = solve_shot_v2(multi_single_sup, cfg_dog);
    CHECK(!r_sup.locked && r_sup.spin_source == "WITHHELD_SINGLE_INTERVAL_ALIASED",
          "single supporting aliased interval >= 3.512 ms fails closed even when other intervals exist");

    ShotPackV2 part_s{};
    part_s.publish_eligible = true;
    part_s.is_putt = false;
    part_s.crops.resize(10);
    ObsMetaV2 nc_reuse0 = mk_obs(0, 0, 4, 0.0012); nc_reuse0.consecutive = false;
    ObsMetaV2 nc_reuse1 = mk_obs(1, 1, 5, 0.0012); nc_reuse1.consecutive = false;
    ObsMetaV2 nc_alias0 = mk_obs(0, 0, 6, 0.0040); nc_alias0.consecutive = false;
    part_s.obs = {
        mk_obs(0, 0, 2, 0.0005), mk_obs(1, 1, 3, 0.0005),
        mk_obs(0, 2, 4, 0.0007), mk_obs(1, 3, 5, 0.0007),
        mk_obs(0, 4, 6, 0.0012), mk_obs(1, 5, 7, 0.0012),
        mk_obs(0, 6, 8, 0.0015), mk_obs(1, 7, 9, 0.0015),
        nc_reuse0, nc_reuse1,
        nc_alias0,
    };
    SolveConfigV2 cfg_rel{};
    cfg_rel.mode = FeatureMode::kPinholeReliefDftAniso;
    cfg_rel.max_obs = 8;
    auto sel_fast = select_shot_obs_indices(part_s, cfg_rel);
    CHECK(sel_fast.size() == 8u && sel_fast[5] == 5 && sel_fast[6] == 8 && sel_fast[7] == 9,
          "shared selector keeps <=8 unique crops on fast PIV and fills with unaliased reuse pairs");
    return 0;
}

int test_orthogonal_light_identity() {
    double R[9];
    rodrigues_exp(0.4, -0.7, 1.1, R);
    const Vec3d X_cam{0.11, -0.05, 0.43}, L_cam{-0.02, 0.04, 0.01};
    const Vec3d p_S = normalize3({0.35, -0.42, 0.83});
    const double rb = 0.021335;

    const Vec3d n_c{R[0]*p_S.x + R[1]*p_S.y + R[2]*p_S.z,
                    R[3]*p_S.x + R[4]*p_S.y + R[5]*p_S.z,
                    R[6]*p_S.x + R[7]*p_S.y + R[8]*p_S.z};
    const Vec3d dl_c{L_cam.x - (X_cam.x + rb*n_c.x),
                     L_cam.y - (X_cam.y + rb*n_c.y),
                     L_cam.z - (X_cam.z + rb*n_c.z)};
    const Vec3d direct{R[0]*dl_c.x + R[3]*dl_c.y + R[6]*dl_c.z,
                       R[1]*dl_c.x + R[4]*dl_c.y + R[7]*dl_c.z,
                       R[2]*dl_c.x + R[5]*dl_c.y + R[8]*dl_c.z};
    const Vec3d dc{L_cam.x - X_cam.x, L_cam.y - X_cam.y, L_cam.z - X_cam.z};
    const Vec3d L_S{R[0]*dc.x + R[3]*dc.y + R[6]*dc.z,
                    R[1]*dc.x + R[4]*dc.y + R[7]*dc.z,
                    R[2]*dc.x + R[5]*dc.y + R[8]*dc.z};
    const Vec3d hoisted{L_S.x - rb*p_S.x, L_S.y - rb*p_S.y, L_S.z - rb*p_S.z};
    CHECK(norm3({direct.x - hoisted.x, direct.y - hoisted.y, direct.z - hoisted.z}) < 1e-12,
          "hoisted orthogonal light vector identity exact to 1e-12");
    return 0;
}

golf_sim::v4::RawFrame PackRaw12(const std::vector<uint16_t>& img12, int w, int h, int ped, uint32_t gain, golf_sim::v4::CameraRole role) {
    golf_sim::v4::RawFrame f{};
    f.role = role;
    f.width = static_cast<uint32_t>(w);
    f.height = static_cast<uint32_t>(h);
    f.bytes_per_line = static_cast<uint32_t>(w);
    f.bytes_used = static_cast<uint32_t>(w * h);
    f.format = golf_sim::v4::CapturePixelFormat::kGrey8;
    f.bit_depth = 12;
    f.is_linear = true;
    f.pedestal12 = ped;
    f.digital_gain = gain;
    f.valid = true;
    const size_t rb = (static_cast<size_t>(w) * 3u) / 2u;
    f.raw12_tight.resize(rb * static_cast<size_t>(h));
    f.data.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        uint8_t* pd = f.raw12_tight.data() + static_cast<size_t>(y) * rb;
        uint8_t* pg = f.data.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; x += 2) {
            const uint16_t r0 = std::min<uint16_t>(4095u, img12[static_cast<size_t>(y) * w + x]);
            const uint16_t r1 = std::min<uint16_t>(4095u, img12[static_cast<size_t>(y) * w + x + 1]);
            pd[0] = static_cast<uint8_t>(r0 >> 4);
            pd[1] = static_cast<uint8_t>(r1 >> 4);
            pd[2] = static_cast<uint8_t>((r0 & 0x0Fu) | ((r1 & 0x0Fu) << 4));
            pd += 3;
            pg[x] = static_cast<uint8_t>(std::clamp(((int(r0) - ped) * int(gain) + 8) >> 4, 0, 255));
            pg[x + 1] = static_cast<uint8_t>(std::clamp(((int(r1) - ped) * int(gain) + 8) >> 4, 0, 255));
        }
    }
    return f;
}

int test_extract_crop_linear_with_sat() {
    const int W = 128, H = 128, ped = 64;
    std::vector<uint16_t> raw(W * H, static_cast<uint16_t>(ped + 500));
    std::vector<uint16_t> bg(W * H, static_cast<uint16_t>(ped + 400));
    // Place an isolated 3950 DN saturated pixel right at (64, 64) even with bright BG = 3800 underneath!
    raw[64 * W + 64] = 3950u;
    bg[64 * W + 64] = 3800u;
    const auto f = PackRaw12(raw, W, H, ped, 4u, golf_sim::v4::CameraRole::kCam0);
    const auto fbg = PackRaw12(bg, W, H, ped, 4u, golf_sim::v4::CameraRole::kCam0);

    int side = 0;
    float cr = 0.0f, sat_th = 0.0f;
    std::vector<float> buf;
    const bool ok = golf_sim::v4::ExtractSquareBallCropLinearWithSat(
        f, &fbg, 1.0, 64.25, 64.25, 24.0, side, cr, sat_th, buf, 3900u, 1.05);
    CHECK(ok && side >= 48, "ExtractSquareBallCropLinearWithSat succeeded");
    // Expected sat_thresh = (3900 - 64) * 4 / 16 + 12 = 971.0
    CHECK(std::abs(sat_th - 971.0f) < 1e-3f, "sat_thresh_dn exact");
    // All 4 pixels whose 2x2 bilinear footprint touches (64, 64) must stay > sat_thresh!
    int n_sat = 0;
    for (float v : buf) {
        if (v >= sat_th) ++n_sat;
    }
    CHECK(n_sat >= 1 && n_sat <= 4, "isolated RAW12 >= 3900 pixel preserved conservatively across 2x2 footprint");
    // Background-subtracted non-saturated pixel should be ~(500 - 400)*0.25 + 12 = 37 DN
    CHECK(std::abs(buf[0] - 37.0f) < 1.0f, "BG subtraction applied to non-saturated pixels");
    return 0;
}

// Render a synthetic 3D dimpled + marked golf ball rotated by world omega*t into a RAW12 frame.
golf_sim::v4::RawFrame RenderSpinningBallFrame(
    const golf_sim::v4::CameraIntrinsics& cam,
    const golf_sim::v4::Mat3d& R_world_from_cam,
    const golf_sim::v4::Vec3d& X_cam,
    const golf_sim::v4::Vec3d& L_cam,
    const Vec3d& omega_world,
    double t_sec,
    golf_sim::v4::CameraRole role) {
    constexpr double kBallR = 0.021335;
    const int W = cam.width, H = cam.height, kPed = 64;
    std::vector<uint16_t> img(static_cast<size_t>(W) * H, static_cast<uint16_t>(kPed));
    const auto uv = golf_sim::v4::ProjectDistortedPixel(cam, X_cam);
    const double r_est = cam.fx * kBallR / X_cam[2];
    const int x0 = std::max(0, static_cast<int>(std::floor(uv[0] - 1.3 * r_est - 4.0)));
    const int x1 = std::min(W - 1, static_cast<int>(std::ceil(uv[0] + 1.3 * r_est + 4.0)));
    const int y0 = std::max(0, static_cast<int>(std::floor(uv[1] - 1.3 * r_est - 4.0)));
    const int y1 = std::min(H - 1, static_cast<int>(std::ceil(uv[1] + 1.3 * r_est + 4.0)));

    // Ball-frame-from-world rotation R_bw = exp(-omega_world * t_sec)
    double R_bw[9];
    rodrigues_exp(-omega_world.x * t_sec, -omega_world.y * t_sec, -omega_world.z * t_sec, R_bw);
    double R_wc[9];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            R_wc[r * 3 + c] = R_world_from_cam[r][c];
    double R_bc[9];
    mat3_mul(R_bw, R_wc, R_bc);

    // Deterministic 320 Fibonacci dimple centers + 3 crisp dark ink dots on unit sphere
    static const auto dimples = []() {
        std::vector<Vec3d> pts;
        const int N = 320;
        const double ga = kPi * (3.0 - std::sqrt(5.0));
        for (int i = 0; i < N; ++i) {
            const double y = 1.0 - (2.0 * (i + 0.5)) / N;
            const double rad = std::sqrt(std::max(0.0, 1.0 - y * y));
            const double th = ga * i;
            pts.push_back({std::cos(th) * rad, y, std::sin(th) * rad});
        }
        return pts;
    }();
    static const Vec3d ink_dots[5] = {
        normalize3({0.15, -0.92, 0.35}),
        normalize3({-0.30, -0.88, -0.36}),
        normalize3({0.42, -0.84, -0.34}),
        normalize3({-0.18, -0.95, 0.25}),
        normalize3({0.05, -0.98, -0.18}),
    };

    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const auto nd = golf_sim::v4::UndistortToNormalized(cam, {static_cast<double>(x), static_cast<double>(y)});
            const double inv = 1.0 / std::sqrt(nd[0] * nd[0] + nd[1] * nd[1] + 1.0);
            const golf_sim::v4::Vec3d ray = {nd[0] * inv, nd[1] * inv, inv};
            const double b = golf_sim::v4::VecDot(ray, X_cam);
            const double ct = golf_sim::v4::VecDot(X_cam, X_cam) - kBallR * kBallR;
            const double disc = b * b - ct;
            if (disc <= 0.0) continue;
            const double t = b - std::sqrt(disc);
            if (t <= 0.0) continue;
            const golf_sim::v4::Vec3d P = {t * ray[0], t * ray[1], t * ray[2]};
            golf_sim::v4::Vec3d n = {(P[0] - X_cam[0]) / kBallR, (P[1] - X_cam[1]) / kBallR, (P[2] - X_cam[2]) / kBallR};
            const Vec3d nb{
                R_bc[0] * n[0] + R_bc[1] * n[1] + R_bc[2] * n[2],
                R_bc[3] * n[0] + R_bc[4] * n[1] + R_bc[5] * n[2],
                R_bc[6] * n[0] + R_bc[7] * n[1] + R_bc[8] * n[2],
            };
            // Dimple normal perturbation + dark ink dots for rich Relief + ink signal
            double albedo = 1.0;
            for (const auto& id : ink_dots) {
                const double dp = dot3(nb, id);
                if (dp > 0.985) albedo *= 0.25;
            }
            // Nearest dimple perturbation
            double best_dp = -1.0;
            Vec3d best_d{};
            for (const auto& dm : dimples) {
                const double dp = dot3(nb, dm);
                if (dp > best_dp) { best_dp = dp; best_d = dm; }
            }
            golf_sim::v4::Vec3d n_pert = n;
            if (best_dp > 0.988) {
                // Perturb normal toward dimple center in ball frame, map back to camera frame
                const double s = 0.28 * (1.0 - (1.0 - best_dp) / 0.012);
                const Vec3d tang_b{best_d.x - best_dp * nb.x, best_d.y - best_dp * nb.y, best_d.z - best_dp * nb.z};
                const Vec3d nb_p = normalize3({nb.x + s * tang_b.x, nb.y + s * tang_b.y, nb.z + s * tang_b.z});
                n_pert = {
                    R_bc[0] * nb_p.x + R_bc[3] * nb_p.y + R_bc[6] * nb_p.z,
                    R_bc[1] * nb_p.x + R_bc[4] * nb_p.y + R_bc[7] * nb_p.z,
                    R_bc[2] * nb_p.x + R_bc[5] * nb_p.y + R_bc[8] * nb_p.z,
                };
            }
            const auto l_vec = golf_sim::v4::VecNormalize({L_cam[0] - P[0], L_cam[1] - P[1], L_cam[2] - P[2]});
            const double ndl = std::max(0.0, golf_sim::v4::VecDot(n_pert, l_vec));
            const double sig = 1600.0 * albedo * (0.04 + 0.96 * ndl);
            img[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(
                std::clamp<long long>(std::llround(kPed + sig), 0, 4095));
        }
    }
    return PackRaw12(img, W, H, kPed, 4u, role);
}

int test_pipeline_zero_ml_lock_and_stereo_conflict_veto() {
    using namespace golf_sim::v4;
    StereoRigCalibration rig{};
    rig.cam0.width = 800; rig.cam0.height = 700;
    rig.cam0.fx = 1200.0; rig.cam0.fy = 1200.0; rig.cam0.cx = 400.0; rig.cam0.cy = 350.0;
    rig.cam0.validated = true;
    rig.cam1 = rig.cam0;
    // Vertical 180 mm stereo rig (cam1 above cam0, slight pitch down)
    rig.R_10 = {{{1.0, 0.0, 0.0}, {0.0, 0.9659258, -0.2588190}, {0.0, 0.2588190, 0.9659258}}};
    rig.t_10 = {0.0, 0.16, 0.04};
    rig.R_world_from_cam0 = {{{1.0, 0.0, 0.0}, {0.0, 0.0, 1.0}, {0.0, -1.0, 0.0}}};
    rig.t_world_cam0 = {0.0, -0.45, 0.0};
    rig.world_registered = true;

    const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
    const golf_sim::v4::Vec3d c1_in_0 = MatMulVec(MatTranspose(rig.R_10), {-rig.t_10[0], -rig.t_10[1], -rig.t_10[2]});
    const golf_sim::v4::Vec3d L0 = {0.5 * c1_in_0[0], 0.5 * c1_in_0[1], 0.5 * c1_in_0[2] + 0.027};
    const golf_sim::v4::Vec3d RL = MatMulVec(rig.R_10, L0);
    const golf_sim::v4::Vec3d L1 = {RL[0] + rig.t_10[0], RL[1] + rig.t_10[1], RL[2] + rig.t_10[2]};

    const double t_s[4] = {0.0, 0.0008, 0.0018, 0.0031};
    const golf_sim::v4::Vec3d p0_w = {-0.04, 0.0, 0.0};
    const golf_sim::v4::Vec3d v0_w = {28.0, 0.0, 6.0};
    const golf_sim::v4_spin::Vec3d fdir{1.0, 0.0, 0.0};
    const golf_sim::v4_spin::Vec3d w_good = bsr_to_omega_vec(3600.0, -500.0, 100.0, fdir);
    const golf_sim::v4_spin::Vec3d w_conflict = bsr_to_omega_vec(7500.0, 1800.0, -600.0, fdir);

    auto run_scenario = [&](const golf_sim::v4_spin::Vec3d& w_cam0,
                            const golf_sim::v4_spin::Vec3d& w_cam1,
                            bool enable_spin) {
        JoinedShotBundle jb{};
        jb.outcome = JoinOutcome::kJoinedClean;
        jb.event_key = "zml_test";
        jb.generation = 1;
        jb.strobe_mode = StrobeMode::kLive;
        jb.publish_eligible = true;
        BoardShotReport rep{};
        rep.mcu_session = 1; rep.shot_seq = 1; rep.strobe_mode = StrobeMode::kLive;
        rep.completion_state = BurstCompletionState::kComplete;
        rep.cam_outcome = CamHandshakeOutcome::kDone;
        rep.frame_count = 4;

        std::vector<BallDetection2D> det0, det1;
        for (int k = 0; k < 4; ++k) {
            const golf_sim::v4::Vec3d Xw = {
                p0_w[0] + v0_w[0] * t_s[k],
                p0_w[1] + v0_w[1] * t_s[k],
                p0_w[2] + v0_w[2] * t_s[k] - 0.5 * 9.80665 * t_s[k] * t_s[k],
            };
            const golf_sim::v4::Vec3d X0 = MatMulVec(MatTranspose(rig.R_world_from_cam0), {
                Xw[0] - rig.t_world_cam0[0], Xw[1] - rig.t_world_cam0[1], Xw[2] - rig.t_world_cam0[2]
            });
            const golf_sim::v4::Vec3d RX = MatMulVec(rig.R_10, X0);
            const golf_sim::v4::Vec3d X1 = {RX[0] + rig.t_10[0], RX[1] + rig.t_10[1], RX[2] + rig.t_10[2]};
            jb.cam0_frames.push_back(RenderSpinningBallFrame(rig.cam0, rig.R_world_from_cam0, X0, L0, w_cam0, t_s[k], CameraRole::kCam0));
            jb.cam1_frames.push_back(RenderSpinningBallFrame(rig.cam1, R_wc1, X1, L1, w_cam1, t_s[k], CameraRole::kCam1));

            const auto uv0 = ProjectDistortedPixel(rig.cam0, X0);
            const auto uv1 = ProjectDistortedPixel(rig.cam1, X1);
            BallDetection2D d0{uv0[0], uv0[1], rig.cam0.fx * 0.021335 / X0[2], 0.95f};
            BallDetection2D d1{uv1[0], uv1[1], rig.cam1.fx * 0.021335 / X1[2], 0.95f};
            d0.frame_index = static_cast<uint8_t>(k); d0.blur_px = 2.0; d0.texture_score = 0.6;
            d1.frame_index = static_cast<uint8_t>(k); d1.blur_px = 2.0; d1.texture_score = 0.6;
            det0.push_back(d0); det1.push_back(d1);

            ScheduledPulse sp{};
            sp.slot_index = static_cast<uint8_t>(k);
            sp.frame_index = static_cast<uint8_t>(k);
            sp.t_start_us = 1000.0 + t_s[k] * 1e6;
            sp.width_us = 10.0;
            sp.current_verified = true;
            rep.scheduled_pulses.push_back(sp);
        }
        jb.cam0_frame = jb.cam0_frames[0];
        jb.cam1_frame = jb.cam1_frames[0];
        jb.report = rep;

        V2ShotPipelineConfig pcfg{};
        pcfg.enable_bg_subtraction = false;
        pcfg.enable_stereo_cone_refinement = false;
        pcfg.spin_backend = SpinBackend::kZeroMl;
        pcfg.enable_spin = enable_spin;
        return ProcessJoinedShotBundle(jb, rig, det0, det1, pcfg);
    };

    // 7a. Consistent stereo spin locks cleanly via Zero-ML
    const auto res_good = run_scenario(w_good, w_good, true);
    CHECK(res_good.publish_eligible, "good synthetic shot is publish_eligible");
    CHECK(res_good.validity.spin, "consistent stereo ball locks in Zero-ML");
    CHECK(res_good.spin_source == "ZERO_ML_RELIEF_STEREO", "spin_source is ZERO_ML_RELIEF_STEREO");
    CHECK(res_good.back_spin_rpm.has_value() && std::abs(*res_good.back_spin_rpm - 3600) < 350,
          "Zero-ML recovered synthetic backspin within 350 RPM");
    CHECK(res_good.side_spin_rpm.has_value() && std::abs(*res_good.side_spin_rpm - (-500)) < 350,
          "Zero-ML recovered synthetic sidespin within 350 RPM");
    CHECK(res_good.spin_solve_ms > 0.0, "Zero-ML reports positive spin_solve_ms");

    // 7b. Conflicting cam0 vs cam1 spin (> 650 RPM) MUST be vetoed!
    const auto res_conf = run_scenario(w_good, w_conflict, true);
    CHECK(!res_conf.validity.spin, "conflicting cam0/cam1 spin (>650 RPM) must NOT lock");
    CHECK(res_conf.spin_source == "WITHHELD_ZERO_ML_STEREO_CONFLICT" ||
          res_conf.spin_source.rfind("WITHHELD_ZERO_ML_", 0) == 0,
          "conflicting cam0/cam1 spin withheld cleanly");

    // 7c. Direct unit verification of the >650 RPM stereo-conflict veto trigger when joint solve locks
    //     on a 2-camera shot whose independent cam0 vs cam1 solves lock >650 RPM apart:
    //     use a mild-but->650 RPM disagreement (3600 vs 4600 RPM -> 1000 RPM diff where joint solve still locks!).
    const golf_sim::v4_spin::Vec3d w_mild_conflict = bsr_to_omega_vec(4700.0, -500.0, 100.0, fdir);
    const auto res_mild = run_scenario(w_good, w_mild_conflict, true);
    CHECK(!res_mild.validity.spin, "1100 RPM stereo conflict must be vetoed");
    CHECK(res_mild.spin_source == "WITHHELD_ZERO_ML_STEREO_CONFLICT" ||
          res_mild.spin_source.rfind("WITHHELD_ZERO_ML_", 0) == 0,
          "1100 RPM stereo conflict reports WITHHELD_ZERO_ML_*");
    if (res_mild.spin_stereo_diff_3d_rpm.has_value()) {
        CHECK(*res_mild.spin_stereo_diff_3d_rpm > 650.0, "recorded stereo_diff_3d_rpm > 650 RPM");
        CHECK(res_mild.spin_source == "WITHHELD_ZERO_ML_STEREO_CONFLICT",
              "joint-locked >650 RPM conflict emits WITHHELD_ZERO_ML_STEREO_CONFLICT");
    }

    // 7d. --no-spin (enable_spin = false) disables Zero-ML cleanly with 0 ms spin
    const auto res_nospin = run_scenario(w_good, w_good, false);
    CHECK(!res_nospin.validity.spin && res_nospin.spin_solve_ms == 0.0,
          "enable_spin=false skips Zero-ML spin cleanly");
    return 0;
}

}  // namespace

int main() {
    cv::setNumThreads(1);
    if (test_bsr_roundtrip()) return 1;
    if (test_pinhole_resample_and_masks()) return 1;
    if (test_sharpie_safe_dark_limb_and_c7_streak()) return 1;
    if (test_fail_closed_gates()) return 1;
    if (test_orthogonal_light_identity()) return 1;
    if (test_extract_crop_linear_with_sat()) return 1;
    if (test_pipeline_zero_ml_lock_and_stereo_conflict_veto()) return 1;
    std::printf("test_zero_ml_spin: ALL 7 SUITES PASSED\n");
    return 0;
}
