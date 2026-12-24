// SPDX-License-Identifier: GPL-2.0-only
// Reusable Zero-ML 3D Spin Solver (Track 5 v2) — C++20 + OpenCV + OpenMP + ARM64 NEON
//
// Upgrades over Track 5 v1 (bench_c5_pi5.cpp):
//   1. Exact Brown-Conrady pinhole ray-sphere projection onto canonical unit-hemisphere
//      textures (C2-geom), eliminating off-axis perspective sidespin bias with zero
//      per-rotation distortion math inside the SO(3) correlation inner loop.
//   2. Full optical masking: outer grazing angle (cos_view > 0.35), raw ADC saturation
//      (RAW12 >= 3900), C7 elongated glare-streak + bloom-free envelope, and C2
//      Sharpie-safe dilated SNR dark-limb mask.
//   3. Lighting-invariant directional dimple-relief + dark-ink separation (Relief),
//      integrating normalized shading contrast along the exact per-pixel tangential
//      strobe direction l_t (spatial odd-FIR, 2-IFFT Poisson DFT, and 8-orientation
//      anisotropic DFT variants for controlled ablation) plus Relief+Grad hybrid.
//   4. Fail-closed Guard-C / stationary-halo / stereo-corroboration gates and
//      disjoint per-camera & adjacent-interval consistency diagnostics.

#pragma once

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define V4_SPIN_HAVE_NEON 1
#else
#define V4_SPIN_HAVE_NEON 0
#endif

namespace golf_sim {
namespace v4_spin {

constexpr double kPi = 3.14159265358979323846;
constexpr double kRadPerSecToRpm = 60.0 / (2.0 * kPi);
constexpr double kRpmToRadPerSec = (2.0 * kPi) / 60.0;
constexpr float kDarkFloorDn = 12.0f;
constexpr float kCropPadding = 1.05f;
constexpr float kMinCosView = 0.35f;

struct Vec3d {
    double x = 0.0, y = 0.0, z = 0.0;
};

inline double norm3(const Vec3d& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
inline double dot3(const Vec3d& a, const Vec3d& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3d cross3(const Vec3d& a, const Vec3d& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline Vec3d normalize3(const Vec3d& v) {
    const double n = norm3(v);
    return (n > 1e-12) ? Vec3d{v.x / n, v.y / n, v.z / n} : Vec3d{0.0, 0.0, 0.0};
}

inline void rodrigues_exp(double wx, double wy, double wz, double R[9]) {
    const double th = std::sqrt(wx * wx + wy * wy + wz * wz);
    if (th < 1e-12) {
        R[0] = 1.0;  R[1] = -wz;  R[2] = wy;
        R[3] = wz;   R[4] = 1.0;  R[5] = -wx;
        R[6] = -wy;  R[7] = wx;   R[8] = 1.0;
        return;
    }
    const double inv = 1.0 / th;
    const double kx = wx * inv, ky = wy * inv, kz = wz * inv;
    const double c = std::cos(th), s = std::sin(th), v = 1.0 - c;
    R[0] = c + kx * kx * v;      R[1] = kx * ky * v - kz * s; R[2] = kx * kz * v + ky * s;
    R[3] = ky * kx * v + kz * s; R[4] = c + ky * ky * v;      R[5] = ky * kz * v - kx * s;
    R[6] = kz * kx * v - ky * s; R[7] = kz * ky * v + kx * s; R[8] = c + kz * kz * v;
}

inline void mat3_mul(const double A[9], const double B[9], double C[9]) {
    for (int i = 0; i < 3; ++i) {
        const double a0 = A[i * 3 + 0], a1 = A[i * 3 + 1], a2 = A[i * 3 + 2];
        C[i * 3 + 0] = a0 * B[0] + a1 * B[3] + a2 * B[6];
        C[i * 3 + 1] = a0 * B[1] + a1 * B[4] + a2 * B[7];
        C[i * 3 + 2] = a0 * B[2] + a1 * B[5] + a2 * B[8];
    }
}

inline void flight_basis(const Vec3d& fdir, Vec3d& v_hat, Vec3d& right, Vec3d& up) {
    up = {0.0, 0.0, 1.0};
    Vec3d vh{fdir.x, fdir.y, 0.0};
    if (norm3(vh) < 1e-6) vh = {1.0, 0.0, 0.0};
    v_hat = normalize3(vh);
    right = normalize3(cross3(v_hat, up));
}

inline void decompose_omega_bsr(const Vec3d& omega, const Vec3d& fdir,
                                double& back_rpm, double& side_rpm,
                                double& rifle_rpm, double& total_rpm) {
    Vec3d v_hat, right, up;
    flight_basis(fdir, v_hat, right, up);
    back_rpm = dot3(omega, right) * kRadPerSecToRpm;
    side_rpm = -dot3(omega, up) * kRadPerSecToRpm;
    rifle_rpm = dot3(omega, v_hat) * kRadPerSecToRpm;
    total_rpm = norm3(omega) * kRadPerSecToRpm;
}

inline Vec3d bsr_to_omega_vec(double back_rpm, double side_rpm, double rifle_rpm,
                              const Vec3d& fdir) {
    Vec3d v_hat, right, up;
    flight_basis(fdir, v_hat, right, up);
    return {
        (back_rpm * right.x - side_rpm * up.x + rifle_rpm * v_hat.x) * kRpmToRadPerSec,
        (back_rpm * right.y - side_rpm * up.y + rifle_rpm * v_hat.y) * kRpmToRadPerSec,
        (back_rpm * right.z - side_rpm * up.z + rifle_rpm * v_hat.z) * kRpmToRadPerSec,
    };
}

inline double process_cpu_ms() {
#ifdef _WIN32
    return static_cast<double>(std::clock()) * 1000.0 / static_cast<double>(CLOCKS_PER_SEC);
#else
    struct timespec ts{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
#endif
}

// Per-crop exact calibrated optics (matches Track 2 BallOptics + strobe position L_cam).
struct BallOpticsV2 {
    bool valid = false;
    double fx = 0.0, fy = 0.0, cx = 0.0, cy = 0.0;
    double k1 = 0.0, k2 = 0.0, p1 = 0.0, p2 = 0.0, k3 = 0.0;
    double crop_cx_px = 0.0, crop_cy_px = 0.0, crop_side_px = 0.0;
    double ball_dist_m = 0.0;
    double ball_radius_m = 0.021335;
    double X_cam[3] = {0.0, 0.0, 1.0};
    double R_c_S[9] = {1,0,0, 0,1,0, 0,0,1};  // row-major camera-from-spin-surface
    double L_cam[3] = {0.0, 0.0, 0.0};       // strobe 3D position in camera frame (m)
};

struct RawCropV2 {
    int side = 0;
    int role = 0;     // 0=cam0, 1=cam1
    int obs_idx = 0;
    float radius_px = 0.0f;
    float sat_thresh_dn = 1e9f;
    BallOpticsV2 optics{};
    cv::Mat img;      // CV_32FC1 linear RAW12 crop
};

struct ObsMetaV2 {
    int role = 0;
    int u1 = 0;
    int u2 = 0;
    int obs_idx1 = 0;
    int obs_idx2 = 0;
    bool consecutive = true;
    double dt_sec = 0.0;
    double A_left[9]{};
    double A_right[9]{};
};

struct ShotPackV2 {
    std::string dataset;
    std::string shot_id;
    bool publish_eligible = false;
    bool is_putt = false;
    bool outdoor = false;
    std::string trajectory_model;
    double speed_mps = 0.0;
    double vla_deg = 0.0;
    double hla_deg = 0.0;
    Vec3d fdir{1.0, 0.0, 0.0};
    std::vector<RawCropV2> crops;
    std::vector<ObsMetaV2> obs;
};

inline std::vector<ShotPackV2> load_pack_v3(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Failed to open C5V3 pack: " + path);
    char magic[4];
    if (!in.read(magic, 4) || std::string(magic, 4) != "C5V3") {
        throw std::runtime_error("Invalid C5V3 pack magic in " + path);
    }
    in.exceptions(std::ios::badbit | std::ios::failbit);
    auto read_str = [&]() -> std::string {
        uint32_t len = 0;
        in.read(reinterpret_cast<char*>(&len), 4);
        std::string s(len, '\0');
        if (len > 0) in.read(s.data(), len);
        return s;
    };
    uint32_t n_shots = 0;
    in.read(reinterpret_cast<char*>(&n_shots), 4);
    std::vector<ShotPackV2> shots(n_shots);
    for (uint32_t i = 0; i < n_shots; ++i) {
        auto& s = shots[i];
        s.dataset = read_str();
        s.shot_id = read_str();
        int32_t flags[4];
        in.read(reinterpret_cast<char*>(flags), sizeof flags);
        s.publish_eligible = (flags[0] != 0);
        s.is_putt = (flags[1] != 0);
        s.outdoor = (flags[2] != 0);
        const int n_crops = flags[3];
        s.trajectory_model = read_str();
        double kin[6];
        in.read(reinterpret_cast<char*>(kin), sizeof kin);
        s.speed_mps = kin[0];
        s.vla_deg = kin[1];
        s.hla_deg = kin[2];
        s.fdir = {kin[3], kin[4], kin[5]};

        s.crops.resize(n_crops);
        for (int c = 0; c < n_crops; ++c) {
            auto& cp = s.crops[c];
            int32_t ch[3];
            float cf[3];
            double opt[28];
            in.read(reinterpret_cast<char*>(ch), sizeof ch);
            in.read(reinterpret_cast<char*>(cf), sizeof cf);
            in.read(reinterpret_cast<char*>(opt), sizeof opt);
            cp.side = ch[0];
            cp.role = ch[1];
            cp.obs_idx = ch[2];
            cp.radius_px = cf[0];
            cp.sat_thresh_dn = cf[1];
            cp.optics.ball_radius_m = cf[2];
            cp.optics.valid = (opt[0] > 1.0 && opt[1] > 1.0 && opt[11] >= 8.0 && opt[12] > 2.0 * cf[2]);
            cp.optics.fx = opt[0]; cp.optics.fy = opt[1]; cp.optics.cx = opt[2]; cp.optics.cy = opt[3];
            cp.optics.k1 = opt[4]; cp.optics.k2 = opt[5]; cp.optics.p1 = opt[6]; cp.optics.p2 = opt[7]; cp.optics.k3 = opt[8];
            cp.optics.crop_cx_px = opt[9]; cp.optics.crop_cy_px = opt[10];
            cp.optics.crop_side_px = opt[11]; cp.optics.ball_dist_m = opt[12];
            for (int k = 0; k < 3; ++k) cp.optics.X_cam[k] = opt[13 + k];
            for (int k = 0; k < 9; ++k) cp.optics.R_c_S[k] = opt[16 + k];
            for (int k = 0; k < 3; ++k) cp.optics.L_cam[k] = opt[25 + k];
            cp.img = cv::Mat(cp.side, cp.side, CV_32FC1);
            in.read(reinterpret_cast<char*>(cp.img.data),
                    static_cast<std::streamsize>(cp.side) * cp.side * 4);
        }
        uint32_t n_obs = 0;
        in.read(reinterpret_cast<char*>(&n_obs), 4);
        s.obs.resize(n_obs);
        for (uint32_t p = 0; p < n_obs; ++p) {
            int32_t oi[6];
            in.read(reinterpret_cast<char*>(oi), sizeof oi);
            s.obs[p].role = oi[0];
            s.obs[p].u1 = oi[1];
            s.obs[p].u2 = oi[2];
            s.obs[p].obs_idx1 = oi[3];
            s.obs[p].obs_idx2 = oi[4];
            s.obs[p].consecutive = (oi[5] != 0);
            in.read(reinterpret_cast<char*>(&s.obs[p].dt_sec), 8);
            in.read(reinterpret_cast<char*>(s.obs[p].A_left), 72);
            in.read(reinterpret_cast<char*>(s.obs[p].A_right), 72);
        }
    }
    return shots;
}

enum class FeatureMode {
    kOrthoGrad = 0,            // v1 baseline: orthographic B_Grad + simple masks
    kPinholeGrad = 1,          // C2-geom exact pinhole + C7/C2/sat masks + B_Grad
    kPinholeDog = 2,           // C2-geom + full masks + normalized DoG
    kPinholeReliefSpatial = 3, // C2-geom + full masks + spatial 1D odd-FIR Relief + dark ink
    kPinholeReliefDftIso = 4,  // C2-geom + full masks + 2-IFFT Poisson DFT Relief + dark ink
    kPinholeReliefDftAniso = 5,// C2-geom + full masks + 4-ori anisotropic DFT Relief + dark ink
    kPinholeHybrid = 6,        // C2-geom + full masks + Relief + B_Grad hybrid
    kPinholeReliefGrad = 7,    // C2-geom + full masks + covariant 3D tangent gradient of Relief+Ink!
};

struct SolveConfigV2 {
    FeatureMode mode = FeatureMode::kPinholeReliefSpatial;
    int coarse_size = 40;
    int coarse_stride = 2;
    int fine_size = 80;
    int max_obs = 8;
    int max_anchors = 2;
    int top_k_stage1 = 20;
    int top_k_refine = 3;
    bool star_stage15 = true;
    bool fast_stage2 = true;
    bool adaptive_coarse_grid = true;  // tighten angular step slightly when dt is large
    bool enable_c7_streak_mask = true;
    bool enable_guard_c = true;        // negative-backspin + stationary-halo + corroboration
    bool enable_runtime_stereo_verify = true;
    float relief_lambda_lt = 0.30f;    // Wiener floor for |l_t| division
    float relief_ink_alpha = 1.40f;    // negative dark-ink anchor weight
    float relief_ink_drop_lo = 0.065f; // bandpass dipole-rejected ink evidence ramp start
    float relief_ink_drop_hi = 0.150f; // bandpass dipole-rejected ink evidence ramp end
    float hybrid_grad_weight = 0.30f;  // weight of B_Grad in kPinholeHybrid
    float lock_score_floor = -1.0f;    // <0 uses mode default
    float lock_margin_floor = 0.03f;
};

struct SolveTimingV2 {
    double prep_ms = 0.0;
    double stage1_ms = 0.0;
    double stage15_ms = 0.0;
    double stage2_ms = 0.0;
    double verify_ms = 0.0;
    double search_ms = 0.0;
    double total_ms = 0.0;
    double cpu_ms = 0.0;
};

struct SolveResultV2 {
    bool valid = false;
    bool locked = false;
    std::string spin_source = "NONE";
    Vec3d omega{};
    double backspin_rpm = 0.0;
    double sidespin_rpm = 0.0;
    double riflespin_rpm = 0.0;
    double total_spin_rpm = 0.0;
    double best_e2 = 0.0;
    double score_peak = -1.0;          // mean or max qualifying observation score at winner
    double score_margin = 0.0;
    int n_agree = 0;
    int n_cam0_agree = 0;
    int n_cam1_agree = 0;
    double runtime_stereo_diff_rpm = -1.0; // local independent per-cam refinement diff (<0 if unavailable)
    SolveTimingV2 timing{};
};

// --- Internal Surface Representations ---

struct alignas(8) ScalarTexel {
    float val, valid;
};

struct ScalarSurf {
    int size = 0;
    std::vector<ScalarTexel> tex;
};

struct ScalarPointsSoA {
    std::vector<float> x, y, z, val;
    int total_usable = 0;
};

struct alignas(16) GradTexel {
    float gx, gy, gz, valid;
};

struct GradSurf {
    int size = 0;
    std::vector<GradTexel> tex;
};

struct GradPointsSoA {
    std::vector<float> x, y, z, gx, gy, gz;
    int total_usable = 0;
};

// Canonical hemisphere data after exact Brown-Conrady pinhole resampling
struct HemiBall {
    int size = 0;
    float rad_s = 0.0f;
    cv::Mat img;        // CV_32FC1 resampled linear intensity on unit hemisphere
    cv::Mat on_disk;    // CV_8UC1 (255 where cos_view > 0.35 and inside native crop)
    cv::Mat sat_u8;     // CV_8UC1 (255 where any native 2x2 footprint pixel >= sat_thresh_dn)
    cv::Mat valid_u8;   // CV_8UC1 final valid mask after glare/C7/sat/dark-limb
    cv::Mat loc_full;   // CV_32FC1 smooth local envelope (bloom-free if C7 fired)
    cv::Mat flat;       // CV_32FC1 clamped I / loc_full
    float dark_bg = 0.0f;
    float ball_median = 0.0f;
    float lit_ref = 0.0f;
};

namespace detail {

inline float estimate_off_disk_dark_bg(const cv::Mat& native_img, float radius_px) {
    const int rows = native_img.rows;
    const int cols = native_img.cols;
    const float outer_r2 = (1.02f * radius_px) * (1.02f * radius_px);
    const float half_r = rows * 0.5f;
    const float half_c = cols * 0.5f;
    std::vector<float> vals;
    vals.reserve(static_cast<size_t>(rows * cols) / 4u + 16u);
    for (int r = 0; r < rows; r += 2) {
        const float dy = r - half_r;
        const float* cp = native_img.ptr<float>(r);
        for (int c = 0; c < cols; c += 2) {
            const float dx = c - half_c;
            if (dx * dx + dy * dy >= outer_r2 && std::isfinite(cp[c]) && cp[c] >= 0.0f) {
                vals.push_back(cp[c]);
            }
        }
    }
    if (vals.empty()) return 0.0f;
    const size_t p05 = vals.size() / 20u;
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(p05), vals.end());
    return vals[p05];
}

inline const cv::Mat& cached_ellipse_kernel(int k) {
    static const cv::Mat k3 = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3));
    static const cv::Mat k5 = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5));
    static const cv::Mat k7 = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7));
    static const cv::Mat k9 = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(9, 9));
    if (k == 3) return k3;
    if (k == 5) return k5;
    if (k == 7) return k7;
    if (k == 9) return k9;
    thread_local cv::Mat dyn;
    if (dyn.rows != k || dyn.cols != k) {
        dyn = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(k, k));
    }
    return dyn;
}

struct HemiGridLUT {
    int size = -1;
    std::vector<float> x, y, z, rr;
};

inline const HemiGridLUT& get_hemi_lut(int size) {
    thread_local HemiGridLUT lut{};
    if (lut.size != size) {
        lut.size = size;
        const size_t n = static_cast<size_t>(size * size);
        lut.x.resize(n);
        lut.y.resize(n);
        lut.z.assign(n, 0.0f);
        lut.rr.resize(n);
        const float center = size * 0.5f;
        const float inv_rad = kCropPadding / center;
        for (int r = 0; r < size; ++r) {
            const float xv = (r - center) * inv_rad;
            const float x2 = xv * xv;
            for (int c = 0; c < size; ++c) {
                const float yv = (c - center) * inv_rad;
                const float rrv = x2 + yv * yv;
                const size_t idx = static_cast<size_t>(r * size + c);
                lut.x[idx] = xv;
                lut.y[idx] = yv;
                lut.rr[idx] = rrv;
                if (rrv < 1.0f) lut.z[idx] = std::sqrt(1.0f - rrv);
            }
        }
    }
    return lut;
}

// Exact Brown-Conrady pinhole resampling from native crop onto canonical (x,y) hemisphere grid.
inline void resample_pinhole_hemisphere(const RawCropV2& rc, int size, HemiBall& out) {
    out.size = size;
    const float center = size * 0.5f;
    const float rad_s = center / kCropPadding;
    out.rad_s = rad_s;
    out.img = cv::Mat(size, size, CV_32FC1, cv::Scalar(0.0f));
    out.on_disk = cv::Mat(size, size, CV_8UC1, cv::Scalar(0));
    out.sat_u8 = cv::Mat(size, size, CV_8UC1, cv::Scalar(0));

    const int n_rows = rc.img.rows;
    const int n_cols = rc.img.cols;
    const float sat_thr = rc.sat_thresh_dn;
    const auto& opt = rc.optics;

    if (!opt.valid) {
        // Fallback orthographic resize if optics not provided
        cv::resize(rc.img, out.img, cv::Size(size, size), 0, 0,
                   size < rc.side ? cv::INTER_AREA : cv::INTER_LINEAR);
        const float r_scale = static_cast<float>(size) / static_cast<float>(rc.side);
        const float r_w = rc.radius_px * r_scale;
        const float max_rr = (0.97f * r_w) * (0.97f * r_w);
        for (int r = 0; r < size; ++r) {
            const float dy = r - center;
            const float* ip = out.img.ptr<float>(r);
            uchar* dp = out.on_disk.ptr<uchar>(r);
            uchar* sp = out.sat_u8.ptr<uchar>(r);
            for (int c = 0; c < size; ++c) {
                const float dx = c - center;
                if (dx * dx + dy * dy < max_rr && std::isfinite(ip[c])) {
                    dp[c] = 255;
                    if (ip[c] >= sat_thr) sp[c] = 255;
                }
            }
        }
        return;
    }

    const float rb = static_cast<float>(opt.ball_radius_m);
    const float px0 = static_cast<float>(opt.X_cam[0]);
    const float py0 = static_cast<float>(opt.X_cam[1]);
    const float pz0 = static_cast<float>(opt.X_cam[2]);
    const float R00 = static_cast<float>(opt.R_c_S[0]), R01 = static_cast<float>(opt.R_c_S[1]), R02 = static_cast<float>(opt.R_c_S[2]);
    const float R10 = static_cast<float>(opt.R_c_S[3]), R11 = static_cast<float>(opt.R_c_S[4]), R12 = static_cast<float>(opt.R_c_S[5]);
    const float R20 = static_cast<float>(opt.R_c_S[6]), R21 = static_cast<float>(opt.R_c_S[7]), R22 = static_cast<float>(opt.R_c_S[8]);
    const float fx = static_cast<float>(opt.fx), fy = static_cast<float>(opt.fy);
    const float k1 = static_cast<float>(opt.k1), k2 = static_cast<float>(opt.k2);
    const float p1 = static_cast<float>(opt.p1), p2 = static_cast<float>(opt.p2), k3 = static_cast<float>(opt.k3);
    const float off_u = static_cast<float>(opt.cx - opt.crop_cx_px + 0.5 * opt.crop_side_px - 0.5);
    const float off_v = static_cast<float>(opt.cy - opt.crop_cy_px + 0.5 * opt.crop_side_px - 0.5);
    const unsigned max_r = (n_rows > 1) ? static_cast<unsigned>(n_rows - 1) : 0u;
    const unsigned max_c = (n_cols > 1) ? static_cast<unsigned>(n_cols - 1) : 0u;

    const float* raw_data = rc.img.ptr<float>(0);
    cv::Mat pre_blur;
    const float* src_data_use = raw_data;
    const float ds_ratio = static_cast<float>(std::min(n_rows, n_cols)) / static_cast<float>(size);
    if (ds_ratio > 1.25f) {
        const double sig_aa = std::clamp(0.45 * static_cast<double>(ds_ratio - 1.0f), 0.35, 1.05);
        const int k_aa = (sig_aa <= 0.65) ? 3 : 5;
        cv::GaussianBlur(rc.img, pre_blur, cv::Size(k_aa, k_aa), sig_aa);
        src_data_use = pre_blur.ptr<float>(0);
    }

    const auto& hlut = get_hemi_lut(size);
    for (int r = 0; r < size; ++r) {
        const float* lx = hlut.x.data() + r * size;
        const float* ly = hlut.y.data() + r * size;
        const float* lz = hlut.z.data() + r * size;
        const float* lrr = hlut.rr.data() + r * size;
        float* ip = out.img.ptr<float>(r);
        uchar* dp = out.on_disk.ptr<uchar>(r);
        uchar* sp = out.sat_u8.ptr<uchar>(r);
        for (int c = 0; c < size; ++c) {
            if (lrr[c] >= 0.96f) continue;
            const float x = lx[c], y = ly[c], z = lz[c];
            // Unit outward normal in camera frame
            const float nx = R00 * x + R01 * y + R02 * z;
            const float ny = R10 * x + R11 * y + R12 * z;
            const float nz = R20 * x + R21 * y + R22 * z;
            // 3D sphere surface point in camera frame
            const float xc = px0 + rb * nx;
            const float yc = py0 + rb * ny;
            const float zc = pz0 + rb * nz;
            if (zc <= 1e-4f) continue;
            // Exact pinhole viewing-angle cosine check without sqrt/div: -n · P_cam > 0.35 * ||P_cam||
            const float dot_nP = -(nx * xc + ny * yc + nz * zc);
            constexpr float kMinCosViewSq = kMinCosView * kMinCosView;
            if (dot_nP <= 0.0f || dot_nP * dot_nP <= kMinCosViewSq * (xc * xc + yc * yc + zc * zc)) continue;

            // Exact Brown-Conrady distorted pixel projection
            const float invz = 1.0f / zc;
            const float xn = xc * invz;
            const float yn = yc * invz;
            const float r2 = xn * xn + yn * yn;
            const float rad_d = 1.0f + r2 * (k1 + r2 * (k2 + r2 * k3));
            const float xd = xn * rad_d + 2.0f * p1 * xn * yn + p2 * (r2 + 2.0f * xn * xn);
            const float yd = yn * rad_d + p1 * (r2 + 2.0f * yn * yn) + 2.0f * p2 * xn * yn;
            const float col_f = fx * xd + off_u;
            const float row_f = fy * yd + off_v;

            const int r0 = static_cast<int>(std::floor(row_f));
            const int c0 = static_cast<int>(std::floor(col_f));
            if (static_cast<unsigned>(r0) >= max_r || static_cast<unsigned>(c0) >= max_c) continue;

            const int idx0 = r0 * n_cols + c0;
            const int idx1 = idx0 + n_cols;
            const float fr = row_f - static_cast<float>(r0);
            const float fc = col_f - static_cast<float>(c0);
            const float w00 = (1.0f - fr) * (1.0f - fc);
            const float w01 = (1.0f - fr) * fc;
            const float w10 = fr * (1.0f - fc);
            const float w11 = fr * fc;

            const float val = w00 * src_data_use[idx0] + w01 * src_data_use[idx0 + 1] +
                              w10 * src_data_use[idx1] + w11 * src_data_use[idx1 + 1];
            if (!std::isfinite(val)) continue;
            ip[c] = std::max(val, 0.0f);
            dp[c] = 255;
            if (raw_data[idx0] >= sat_thr || raw_data[idx0 + 1] >= sat_thr ||
                raw_data[idx1] >= sat_thr || raw_data[idx1 + 1] >= sat_thr) {
                sp[c] = 255;
            }
        }
    }
}

// Compute fast downsampled broad local illumination envelope on canonical hemisphere.
template <int kEnv = 32>
inline cv::Mat compute_local_env_ds(const cv::Mat& num_img, const cv::Mat& mask_f,
                                    int size, float rad_s) {
    cv::Mat num_s, m_s, w_s, cov_s, loc_s(kEnv, kEnv, CV_32F), loc_full;
    cv::resize(num_img, num_s, cv::Size(kEnv, kEnv), 0, 0, cv::INTER_AREA);
    cv::resize(mask_f, m_s, cv::Size(kEnv, kEnv), 0, 0, cv::INTER_AREA);
    const double sig_s = std::max(0.5, 0.22 * rad_s * static_cast<double>(kEnv) / static_cast<double>(size));
    const int ks = std::max(3, static_cast<int>(sig_s * 6.0)) | 1;
    cv::GaussianBlur(num_s, w_s, cv::Size(ks, ks), sig_s);
    cv::GaussianBlur(m_s, cov_s, cv::Size(ks, ks), sig_s);
    for (int r = 0; r < kEnv; ++r) {
        const float* wp = w_s.ptr<float>(r);
        const float* cp = cov_s.ptr<float>(r);
        float* lp = loc_s.ptr<float>(r);
        for (int c = 0; c < kEnv; ++c) lp[c] = wp[c] / std::max(cp[c], 1e-3f);
    }
    cv::resize(loc_s, loc_full, cv::Size(size, size), 0, 0, cv::INTER_LINEAR);
    return loc_full;
}

inline cv::Mat compute_local_env_32(const cv::Mat& num_img, const cv::Mat& mask_f,
                                    int size, float rad_s) {
    return compute_local_env_ds<32>(num_img, mask_f, size, rad_s);
}

// Full Track 2 C2-geom + C7 glare-streak + raw-saturation + Sharpie-safe C2 dark-limb preparation.
inline void prepare_pinhole_hemi(const RawCropV2& rc, int size, bool enable_c7,
                                 float glare_level, HemiBall& hb) {
    resample_pinhole_hemisphere(rc, size, hb);
    const float center = size * 0.5f;
    const float r_med_sq = (0.85f * hb.rad_s) * (0.85f * hb.rad_s);

    cv::Mat disk_f(size, size, CV_32F, cv::Scalar(0.0f));
    std::vector<float> inner;
    inner.reserve(static_cast<size_t>(size * size) / 4u + 16u);
    int disk_px = 0;
    for (int r = 0; r < size; ++r) {
        const float dy = r - center;
        const float* ip = hb.img.ptr<float>(r);
        const uchar* dp = hb.on_disk.ptr<uchar>(r);
        const uchar* sp = hb.sat_u8.ptr<uchar>(r);
        float* dfp = disk_f.ptr<float>(r);
        const bool sample_r = ((r & 1) == 0);
        for (int c = 0; c < size; ++c) {
            if (!dp[c]) continue;
            ++disk_px;
            dfp[c] = 1.0f;
            if (sample_r && (c & 1) == 0 && !sp[c] && ip[c] > 0.0f) {
                const float dx = c - center;
                if (dx * dx + dy * dy < r_med_sq) inner.push_back(ip[c]);
            }
        }
    }

    float ball_med = 0.0f, ball_p75 = 0.0f;
    if (!inner.empty()) {
        const size_t mid = inner.size() / 2u;
        std::nth_element(inner.begin(), inner.begin() + static_cast<std::ptrdiff_t>(mid), inner.end());
        ball_med = inner[mid];
        const size_t p75 = (3u * inner.size()) / 4u;
        std::nth_element(inner.begin() + static_cast<std::ptrdiff_t>(mid),
                         inner.begin() + static_cast<std::ptrdiff_t>(p75), inner.end());
        ball_p75 = inner[p75];
    }
    hb.ball_median = ball_med;
    hb.lit_ref = std::max(ball_med, ball_p75);
    const float local_floor = std::max(1.0f, 0.02f * ball_med);
    const float pre_cap = 2.0f * hb.lit_ref;

    const float off_p05 = estimate_off_disk_dark_bg(rc.img, rc.radius_px);
    hb.dark_bg = (off_p05 >= 0.0f && off_p05 < 0.35f * ball_med) ? off_p05 : 0.0f;
    const float signal_ref = std::max(0.0f, hb.lit_ref - hb.dark_bg);
    const float dark_limb_floor = (ball_med > 1e-3f) ? (hb.dark_bg + 0.15f * signal_ref) : 0.0f;
    const float shadow_loc_cap = hb.dark_bg + 0.35f * signal_ref;

    cv::Mat capped(size, size, CV_32F, cv::Scalar(0.0f));
    for (int r = 0; r < size; ++r) {
        const float* ip = hb.img.ptr<float>(r);
        const uchar* dp = hb.on_disk.ptr<uchar>(r);
        float* cp = capped.ptr<float>(r);
        for (int c = 0; c < size; ++c) {
            if (dp[c]) cp[c] = std::min(ip[c], pre_cap);
        }
    }
    hb.loc_full = compute_local_env_32(capped, disk_f, size, hb.rad_s);

    cv::Mat glare(size, size, CV_8UC1, cv::Scalar(0));
    hb.flat = cv::Mat(size, size, CV_32F, cv::Scalar(0.0f));
    int n_glare = 0;
    for (int r = 0; r < size; ++r) {
        const float* ip = hb.img.ptr<float>(r);
        const uchar* dp = hb.on_disk.ptr<uchar>(r);
        const uchar* sp = hb.sat_u8.ptr<uchar>(r);
        const float* lp = hb.loc_full.ptr<float>(r);
        uchar* gp = glare.ptr<uchar>(r);
        float* fp = hb.flat.ptr<float>(r);
        for (int c = 0; c < size; ++c) {
            const float fr = ip[c] / std::max(lp[c], local_floor);
            const float fr_ok = std::isfinite(fr) ? fr : 0.0f;
            if (dp[c] && (fr_ok > glare_level || sp[c])) {
                gp[c] = 255;
                ++n_glare;
            }
            fp[c] = std::clamp(fr_ok, 0.0f, glare_level);
        }
    }

    const int dil_k = (size >= 72) ? 5 : 3;
    cv::Mat glare_dil;
    cv::dilate(glare, glare_dil, cached_ellipse_kernel(dil_k));

    // C7 elongated glare-streak detection + bloom-resistant local envelope recomputation
    const int min_cc_area = std::max(6, static_cast<int>(std::lround(12.0 * (hb.rad_s / 60.0) * (hb.rad_s / 60.0))));
    if (enable_c7 && ball_med > 1e-3f && n_glare >= min_cc_area) {
        cv::Mat glare_ext(size, size, CV_8UC1, cv::Scalar(0));
        for (int r = 0; r < size; ++r) {
            const float* ip = hb.img.ptr<float>(r);
            const uchar* dp = hb.on_disk.ptr<uchar>(r);
            const float* lp = hb.loc_full.ptr<float>(r);
            uchar* gep = glare_ext.ptr<uchar>(r);
            for (int c = 0; c < size; ++c) {
                if (!dp[c]) continue;
                const float fr = ip[c] / std::max(lp[c], local_floor);
                if (std::isfinite(fr) && fr > 1.25f && ip[c] > 1.50f * hb.lit_ref) gep[c] = 255;
            }
        }
        cv::Mat labels, stats, centroids;
        const int n_cc = cv::connectedComponentsWithStats(glare_ext, labels, stats, centroids, 8, CV_32S);
        std::vector<uchar> is_streak(static_cast<size_t>(std::max(1, n_cc)), 0);
        bool has_streak = false;
        const double inv_diam = 1.0 / std::max(2.0, 2.0 * static_cast<double>(hb.rad_s));
        const double inv_disk = 1.0 / std::max(1.0, static_cast<double>(disk_px));
        const float spec_core_thr = 2.2f * hb.lit_ref;

        for (int cid = 1; cid < n_cc; ++cid) {
            const int area = stats.at<int>(cid, cv::CC_STAT_AREA);
            if (area < min_cc_area) continue;
            const int x0 = stats.at<int>(cid, cv::CC_STAT_LEFT);
            const int y0 = stats.at<int>(cid, cv::CC_STAT_TOP);
            const int bw = stats.at<int>(cid, cv::CC_STAT_WIDTH);
            const int bh = stats.at<int>(cid, cv::CC_STAT_HEIGHT);
            bool has_core = false, has_spec = false;
            double sx = 0.0, sy = 0.0;
            std::vector<std::pair<double, double>> pts;
            pts.reserve(static_cast<size_t>(area));
            for (int r = y0; r < y0 + bh; ++r) {
                const int* ll = labels.ptr<int>(r);
                const uchar* gl = glare.ptr<uchar>(r);
                const float* ip = hb.img.ptr<float>(r);
                for (int c = x0; c < x0 + bw; ++c) {
                    if (ll[c] != cid) continue;
                    if (gl[c]) has_core = true;
                    if (ip[c] > spec_core_thr) has_spec = true;
                    sx += c; sy += r;
                    pts.emplace_back(static_cast<double>(c), static_cast<double>(r));
                }
            }
            if (!has_core || !has_spec || static_cast<int>(pts.size()) < min_cc_area) continue;
            const double mx = sx / pts.size(), my = sy / pts.size();
            double cxx = 0.0, cxy = 0.0, cyy = 0.0;
            for (const auto& pt : pts) {
                const double dx = pt.first - mx, dy = pt.second - my;
                cxx += dx * dx; cxy += dx * dy; cyy += dy * dy;
            }
            const double inv_n = 1.0 / pts.size();
            cxx *= inv_n; cxy *= inv_n; cyy *= inv_n;
            const double tr = cxx + cyy, diff = cxx - cyy;
            const double disc = std::sqrt(std::max(0.0, diff * diff + 4.0 * cxy * cxy));
            const double lmax = std::max(0.25, 0.5 * (tr + disc));
            const double lmin = std::max(0.25, 0.5 * (tr - disc));
            const double aspect = std::sqrt(lmax / lmin);
            double vx = 1.0, vy = 0.0;
            if (std::abs(cxy) > 1e-9 || std::abs(cxx - lmax) > 1e-9) {
                const double ax = lmax - cyy, ay = cxy, an = std::hypot(ax, ay);
                if (an > 1e-9) { vx = ax / an; vy = ay / an; }
                else {
                    const double bx = cxy, by = lmax - cxx, bn = std::hypot(bx, by);
                    if (bn > 1e-9) { vx = bx / bn; vy = by / bn; }
                }
            }
            double pmin = 1e9, pmax = -1e9;
            for (const auto& pt : pts) {
                const double proj = (pt.first - mx) * vx + (pt.second - my) * vy;
                pmin = std::min(pmin, proj); pmax = std::max(pmax, proj);
            }
            const double span_frac = (pmax - pmin) * inv_diam;
            const double area_frac = static_cast<double>(area) * inv_disk;
            if (span_frac >= 0.20 && (aspect >= 2.3 || area_frac >= 0.020)) {
                is_streak[static_cast<size_t>(cid)] = 1;
                has_streak = true;
            }
        }

        if (has_streak) {
            const float bloom_thr = 1.65f * hb.lit_ref;
            cv::Mat streak_u8(size, size, CV_8UC1, cv::Scalar(0));
            for (int r = 0; r < size; ++r) {
                const uchar* dp = hb.on_disk.ptr<uchar>(r);
                const int* ll = labels.ptr<int>(r);
                uchar* stp = streak_u8.ptr<uchar>(r);
                for (int c = 0; c < size; ++c) {
                    if (dp[c] && ll[c] > 0 && is_streak[static_cast<size_t>(ll[c])]) stp[c] = 255;
                }
            }
            const int near_k = std::max(7, static_cast<int>(std::lround(19.0 * hb.rad_s / 60.0))) | 1;
            const int st_dil_k = std::max(5, static_cast<int>(std::lround(9.0 * hb.rad_s / 60.0))) | 1;
            cv::Mat near_streak;
            cv::dilate(streak_u8, near_streak, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(near_k, near_k)));

            cv::Mat cap_clean(size, size, CV_32F, cv::Scalar(0.0f));
            cv::Mat disk_clean(size, size, CV_32F, cv::Scalar(0.0f));
            for (int r = 0; r < size; ++r) {
                const float* ip = hb.img.ptr<float>(r);
                const uchar* dp = hb.on_disk.ptr<uchar>(r);
                const uchar* stp = streak_u8.ptr<uchar>(r);
                const uchar* nsp = near_streak.ptr<uchar>(r);
                float* ccp = cap_clean.ptr<float>(r);
                float* dcp = disk_clean.ptr<float>(r);
                for (int c = 0; c < size; ++c) {
                    if (!dp[c]) continue;
                    const bool is_bloom = (stp[c] != 0) || (nsp[c] != 0 && ip[c] > bloom_thr);
                    if (!is_bloom) {
                        ccp[c] = std::min(ip[c], pre_cap);
                        dcp[c] = 1.0f;
                    }
                }
            }
            cv::Mat loc2 = compute_local_env_32(cap_clean, disk_clean, size, hb.rad_s);
            cv::Mat glare2(size, size, CV_8UC1, cv::Scalar(0));
            for (int r = 0; r < size; ++r) {
                const float* ip = hb.img.ptr<float>(r);
                const uchar* dp = hb.on_disk.ptr<uchar>(r);
                const uchar* sp = hb.sat_u8.ptr<uchar>(r);
                const uchar* nsp = near_streak.ptr<uchar>(r);
                const float* l2p = loc2.ptr<float>(r);
                float* l1p = hb.loc_full.ptr<float>(r);
                uchar* g2p = glare2.ptr<uchar>(r);
                float* fp = hb.flat.ptr<float>(r);
                for (int c = 0; c < size; ++c) {
                    const float loc = (l2p[c] > local_floor) ? l2p[c] : l1p[c];
                    l1p[c] = loc;
                    const float fr = ip[c] / std::max(loc, local_floor);
                    const float fr_ok = std::isfinite(fr) ? fr : 0.0f;
                    const bool bloom_px = (nsp[c] != 0 && ip[c] > bloom_thr);
                    if (dp[c] && (fr_ok > glare_level || bloom_px || sp[c])) g2p[c] = 255;
                    fp[c] = std::clamp(fr_ok, 0.0f, glare_level);
                }
            }
            cv::Mat g2_dil, st_dil;
            cv::dilate(glare2, g2_dil, cached_ellipse_kernel(dil_k));
            cv::dilate(streak_u8, st_dil, cached_ellipse_kernel(st_dil_k));
            cv::max(g2_dil, st_dil, glare_dil);
        }
    }

    // C2 Sharpie-safe dilated SNR dark-limb mask
    cv::Mat dark_dil;
    if (dark_limb_floor > 0.0f) {
        cv::Mat dark_raw(size, size, CV_8UC1, cv::Scalar(0));
        bool any_dark = false;
        for (int r = 0; r < size; ++r) {
            const uchar* dp = hb.on_disk.ptr<uchar>(r);
            const float* ip = hb.img.ptr<float>(r);
            const float* lp = hb.loc_full.ptr<float>(r);
            uchar* dkp = dark_raw.ptr<uchar>(r);
            for (int c = 0; c < size; ++c) {
                if (!dp[c]) continue;
                if (lp[c] < dark_limb_floor || (ip[c] < dark_limb_floor && lp[c] < shadow_loc_cap)) {
                    dkp[c] = 255;
                    any_dark = true;
                }
            }
        }
        if (any_dark) {
            cv::dilate(dark_raw, dark_dil, cached_ellipse_kernel(dil_k));
        }
    }

    hb.valid_u8 = cv::Mat(size, size, CV_8UC1);
    for (int r = 0; r < size; ++r) {
        const uchar* dp = hb.on_disk.ptr<uchar>(r);
        const uchar* gdp = glare_dil.ptr<uchar>(r);
        const uchar* dkp = dark_dil.empty() ? nullptr : dark_dil.ptr<uchar>(r);
        uchar* vp = hb.valid_u8.ptr<uchar>(r);
        for (int c = 0; c < size; ++c) {
            vp[c] = (dp[c] != 0 && gdp[c] == 0 && (dkp == nullptr || dkp[c] == 0)) ? 255 : 0;
        }
    }
}

// Legacy v1 orthographic preparation (for exact Milestone 0 / Milestone 2 v1_baseline parity).
inline void prepare_ortho_v1(const RawCropV2& rc, int work_size,
                             cv::Mat& anscombe_out, cv::Mat& valid_u8_out, float& rad_work_out) {
    cv::Mat crop;
    const float scale_to_work = static_cast<float>(work_size) / static_cast<float>(rc.side);
    rad_work_out = rc.radius_px * scale_to_work;
    if (rc.side == work_size) crop = rc.img;
    else cv::resize(rc.img, crop, cv::Size(work_size, work_size), 0, 0,
                    work_size < rc.side ? cv::INTER_AREA : cv::INTER_LINEAR);

    const float half = work_size * 0.5f;
    const float r_disk_sq = (0.97f * rad_work_out) * (0.97f * rad_work_out);
    const float r_med_sq = (0.85f * rad_work_out) * (0.85f * rad_work_out);
    cv::Mat disk_f(work_size, work_size, CV_32F);
    std::vector<float> inner;
    inner.reserve(static_cast<size_t>(work_size * work_size));
    for (int r = 0; r < work_size; ++r) {
        const float dy = r - half;
        const float* cp = crop.ptr<float>(r);
        float* dp = disk_f.ptr<float>(r);
        for (int c = 0; c < work_size; ++c) {
            const float dx = c - half;
            const float r2 = dx * dx + dy * dy;
            const bool on = (r2 < r_disk_sq);
            dp[c] = on ? 1.0f : 0.0f;
            if (on && r2 < r_med_sq && cp[c] > 0.0f) inner.push_back(cp[c]);
        }
    }
    float ball_med = 0.0f;
    if (!inner.empty()) {
        size_t mid = inner.size() / 2;
        std::nth_element(inner.begin(), inner.begin() + static_cast<std::ptrdiff_t>(mid), inner.end());
        ball_med = inner[mid];
    }
    const float local_floor = std::max(1.0f, 0.02f * ball_med);
    const float pre_cap = 2.0f * ball_med;
    cv::Mat capped(work_size, work_size, CV_32F);
    for (int r = 0; r < work_size; ++r) {
        const float* cp = crop.ptr<float>(r);
        const float* dp = disk_f.ptr<float>(r);
        float* cap_p = capped.ptr<float>(r);
        for (int c = 0; c < work_size; ++c) {
            cap_p[c] = (dp[c] > 0.5f) ? std::min(std::max(cp[c], 0.0f), pre_cap) : 0.0f;
        }
    }
    cv::Mat loc_full = compute_local_env_32(capped, disk_f, work_size, rad_work_out);

    cv::Mat glare(work_size, work_size, CV_8UC1, cv::Scalar(0));
    cv::Mat flat(work_size, work_size, CV_32F);
    const float dark_thr = kDarkFloorDn + 0.15f * std::max(0.0f, ball_med - kDarkFloorDn);
    for (int r = 0; r < work_size; ++r) {
        const float* cp = crop.ptr<float>(r);
        const float* dp = disk_f.ptr<float>(r);
        const float* lp = loc_full.ptr<float>(r);
        uchar* gp = glare.ptr<uchar>(r);
        float* fp = flat.ptr<float>(r);
        for (int c = 0; c < work_size; ++c) {
            const float fr = std::max(cp[c], 0.0f) / std::max(lp[c], local_floor);
            if (dp[c] > 0.5f && fr > 1.35f) gp[c] = 255;
            fp[c] = std::clamp(fr, 0.0f, 1.35f);
        }
    }
    cv::Mat glare_dil;
    cv::dilate(glare, glare_dil, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
    valid_u8_out = cv::Mat(work_size, work_size, CV_8UC1);
    anscombe_out = cv::Mat(work_size, work_size, CV_32F);
    for (int r = 0; r < work_size; ++r) {
        const float* cp = crop.ptr<float>(r);
        const float* dp = disk_f.ptr<float>(r);
        const uchar* gdp = glare_dil.ptr<uchar>(r);
        const float* fp = flat.ptr<float>(r);
        uchar* vp = valid_u8_out.ptr<uchar>(r);
        float* ap = anscombe_out.ptr<float>(r);
        for (int c = 0; c < work_size; ++c) {
            const bool ok = (dp[c] > 0.5f) && (gdp[c] == 0) && (cp[c] >= dark_thr);
            vp[c] = ok ? 255 : 0;
            ap[c] = ok ? std::sqrt(fp[c]) : 0.0f;
        }
    }
}

// Solve 7x7 symmetric positive definite system A*x = b (Cholesky with tiny ridge).
inline bool solve_spd_7(double A[7][7], double b[7], double x[7]) {
    double L[7][7]{};
    for (int i = 0; i < 7; ++i) A[i][i] += 1e-6;
    for (int i = 0; i < 7; ++i) {
        for (int j = 0; j <= i; ++j) {
            double s = A[i][j];
            for (int k = 0; k < j; ++k) s -= L[i][k] * L[j][k];
            if (i == j) {
                if (s <= 1e-12) return false;
                L[i][j] = std::sqrt(s);
            } else {
                L[i][j] = s / L[j][j];
            }
        }
    }
    double y[7]{};
    for (int i = 0; i < 7; ++i) {
        double s = b[i];
        for (int k = 0; k < i; ++k) s -= L[i][k] * y[k];
        y[i] = s / L[i][i];
    }
    for (int i = 6; i >= 0; --i) {
        double s = y[i];
        for (int k = i + 1; k < 7; ++k) s -= L[k][i] * x[k];
        x[i] = s / L[i][i];
    }
    return true;
}

// Robust 2-pass IRLS 7-term spherical shading fit S0(x, y) on background-subtracted signal
// I_sig = max(0, I - dark_bg), using stride-2 subsampling (4x faster, ~1000+ points for 7 params).
inline cv::Mat compute_robust_shading_s0(const HemiBall& hb, float bg_sub) {
    const int size = hb.size;
    const float sig_ref = std::max(1.0f, hb.lit_ref - bg_sub);
    const float floor_s0 = std::max(1.0f, 0.05f * sig_ref);

    const auto& hlut = get_hemi_lut(size);
    double coef[7]{};
    bool ok_fit = false;

    auto run_fit = [&](const cv::Mat* prev_s0) -> bool {
        double A[7][7]{};
        double b[7]{};
        int n_in = 0;
        for (int r = 0; r < size; r += 2) {
            const float* lx = hlut.x.data() + r * size;
            const float* ly = hlut.y.data() + r * size;
            const float* lz = hlut.z.data() + r * size;
            const float* lrr = hlut.rr.data() + r * size;
            const uchar* vp = hb.valid_u8.ptr<uchar>(r);
            const float* ip = hb.img.ptr<float>(r);
            const float* sp = prev_s0 ? prev_s0->ptr<float>(r) : nullptr;
            for (int c = 0; c < size; c += 2) {
                if (!vp[c] || lrr[c] >= 0.94f) continue;
                const float val = std::max(0.0f, ip[c] - bg_sub);
                if (prev_s0 != nullptr) {
                    const float s = sp[c];
                    if (s <= floor_s0) continue;
                    const float rat = val / s;
                    if (rat < 0.84f || rat > 1.20f) continue;
                } else {
                    if (val > 1.8f * sig_ref) continue;
                }
                const double x = lx[c], y = ly[c], z = lz[c];
                const double phi[7] = {1.0, x, y, z, x * x, x * y, y * y};
                for (int i = 0; i < 7; ++i) {
                    b[i] += phi[i] * val;
                    for (int j = 0; j <= i; ++j) A[i][j] += phi[i] * phi[j];
                }
                ++n_in;
            }
        }
        if (n_in < 35) return false;
        for (int i = 0; i < 7; ++i)
            for (int j = i + 1; j < 7; ++j) A[i][j] = A[j][i];
        return solve_spd_7(A, b, coef);
    };

    cv::Mat s0_poly(size, size, CV_32F, cv::Scalar(0.0f));
    auto eval_poly = [&]() {
        const float c0 = static_cast<float>(coef[0]), c1 = static_cast<float>(coef[1]);
        const float c2 = static_cast<float>(coef[2]), c3 = static_cast<float>(coef[3]);
        const float c4 = static_cast<float>(coef[4]), c5 = static_cast<float>(coef[5]), c6 = static_cast<float>(coef[6]);
        for (int r = 0; r < size; ++r) {
            const float* lx = hlut.x.data() + r * size;
            const float* ly = hlut.y.data() + r * size;
            const float* lz = hlut.z.data() + r * size;
            const float* lrr = hlut.rr.data() + r * size;
            const uchar* dp = hb.on_disk.ptr<uchar>(r);
            float* sp = s0_poly.ptr<float>(r);
            for (int c = 0; c < size; ++c) {
                if (!dp[c] || lrr[c] >= 0.99f) continue;
                const float x = lx[c], y = ly[c], z = lz[c];
                const float v = c0 + c1 * x + c2 * y + c3 * z + c4 * x * x + c5 * x * y + c6 * y * y;
                sp[c] = std::max(v, floor_s0);
            }
        }
    };

    if (run_fit(nullptr)) {
        eval_poly();
        if (run_fit(&s0_poly)) {
            eval_poly();
            ok_fit = true;
        }
    }
    if (!ok_fit) {
        cv::Mat fb(size, size, CV_32F);
        for (int r = 0; r < size; ++r) {
            const float* lp = hb.loc_full.ptr<float>(r);
            float* fp = fb.ptr<float>(r);
            for (int c = 0; c < size; ++c) fp[c] = std::max(lp[c] - bg_sub, floor_s0);
        }
        return fb;
    }
    return s0_poly;
}

inline void lift_grad_to_tex(const cv::Mat& fx_m, const cv::Mat& fy_m, const cv::Mat& valid_u8,
                             int size, GradSurf& out) {
    out.size = size;
    out.tex.resize(static_cast<size_t>(size * size));
    const float center = size * 0.5f;
    const float rad_s = center / kCropPadding;
    const float inv_rad = 1.0f / rad_s;
    const float max_rr = 0.90f * 0.90f;
    for (int r = 0; r < size; ++r) {
        const float x = (r - center) * inv_rad;
        const float* fxp = fx_m.ptr<float>(r);
        const float* fyp = fy_m.ptr<float>(r);
        const uchar* vp = valid_u8.ptr<uchar>(r);
        GradTexel* dst = out.tex.data() + r * size;
        for (int c = 0; c < size; ++c) {
            const float y = (c - center) * inv_rad;
            const float rr = x * x + y * y;
            if (!vp[c] || rr >= max_rr) {
                dst[c] = {0.f, 0.f, 0.f, 0.f};
            } else {
                const float z = std::sqrt(std::max(1.0f - rr, 1e-4f));
                const float fx = fxp[c], fy = fyp[c];
                const float dot_pf = x * fx + y * fy;
                dst[c] = {fx - x * dot_pf, fy - y * dot_pf, -z * dot_pf, 1.0f};
            }
        }
    }
}

inline void build_grad_from_flat(const cv::Mat& flat, const cv::Mat& valid_u8,
                                 float rad_w, int fine_size, int coarse_size,
                                 GradSurf& fine_out, GradSurf& coarse_out,
                                 bool flat_is_anscombe = false) {
    cv::Mat ansc(fine_size, fine_size, CV_32F);
    cv::Mat vf(fine_size, fine_size, CV_32F);
    for (int r = 0; r < fine_size; ++r) {
        const uchar* vp = valid_u8.ptr<uchar>(r);
        const float* fp = flat.ptr<float>(r);
        float* ap = ansc.ptr<float>(r);
        float* vfp = vf.ptr<float>(r);
        for (int c = 0; c < fine_size; ++c) {
            if (vp[c]) {
                ap[c] = flat_is_anscombe ? fp[c] : std::sqrt(std::max(fp[c], 0.0f));
                vfp[c] = 1.0f;
            } else {
                ap[c] = 0.0f;
                vfp[c] = 0.0f;
            }
        }
    }

    const double scale = rad_w / 58.0;
    const double sig_s = std::max(0.9, 1.4 * scale);
    const double sig_bg = std::max(3.0, 5.5 * scale);
    cv::Mat sn, sd, bn, bd;
    cv::GaussianBlur(ansc, sn, cv::Size(0, 0), sig_s);
    cv::GaussianBlur(vf, sd, cv::Size(0, 0), sig_s);
    cv::GaussianBlur(ansc, bn, cv::Size(0, 0), sig_bg);
    cv::GaussianBlur(vf, bd, cv::Size(0, 0), sig_bg);

    cv::Mat hp(fine_size, fine_size, CV_32F);
    for (int r = 0; r < fine_size; ++r) {
        const uchar* vp = valid_u8.ptr<uchar>(r);
        const float* snp = sn.ptr<float>(r);
        const float* sdp = sd.ptr<float>(r);
        const float* bnp = bn.ptr<float>(r);
        const float* bdp = bd.ptr<float>(r);
        float* hpp = hp.ptr<float>(r);
        for (int c = 0; c < fine_size; ++c) {
            hpp[c] = vp[c] ? (snp[c] / std::max(sdp[c], 1e-3f) - bnp[c] / std::max(bdp[c], 1e-3f)) : 0.0f;
        }
    }
    cv::Mat valid_grad;
    cv::erode(valid_u8, valid_grad, cv::Mat::ones(3, 3, CV_8UC1));
    cv::Mat fx, fy;
    cv::Scharr(hp, fx, CV_32F, 0, 1);
    cv::Scharr(hp, fy, CV_32F, 1, 0);
    const float gscale = rad_w / 32.0f;
    for (int r = 0; r < fine_size; ++r) {
        const uchar* vp = valid_grad.ptr<uchar>(r);
        float* fxp = fx.ptr<float>(r);
        float* fyp = fy.ptr<float>(r);
        for (int c = 0; c < fine_size; ++c) {
            if (vp[c]) { fxp[c] *= gscale; fyp[c] *= gscale; }
            else { fxp[c] = 0.0f; fyp[c] = 0.0f; }
        }
    }
    lift_grad_to_tex(fx, fy, valid_grad, fine_size, fine_out);

    cv::Mat fx_c, fy_c, vg_c;
    cv::resize(fx, fx_c, cv::Size(coarse_size, coarse_size), 0, 0, cv::INTER_AREA);
    cv::resize(fy, fy_c, cv::Size(coarse_size, coarse_size), 0, 0, cv::INTER_AREA);
    cv::resize(valid_grad, vg_c, cv::Size(coarse_size, coarse_size), 0, 0, cv::INTER_NEAREST);
    lift_grad_to_tex(fx_c, fy_c, vg_c, coarse_size, coarse_out);
}

inline void finalize_scalar_pyramid(const cv::Mat& detail, const cv::Mat& valid_u8,
                                    int fine_size, int coarse_size,
                                    ScalarSurf& fine_out, ScalarSurf& coarse_out) {
    fine_out.size = fine_size;
    fine_out.tex.resize(static_cast<size_t>(fine_size * fine_size));
    for (int r = 0; r < fine_size; ++r) {
        const float* dp = detail.ptr<float>(r);
        const uchar* vp = valid_u8.ptr<uchar>(r);
        ScalarTexel* dst = fine_out.tex.data() + r * fine_size;
        for (int c = 0; c < fine_size; ++c) {
            const bool g = (vp[c] != 0) && std::isfinite(dp[c]);
            dst[c] = g ? ScalarTexel{dp[c], 1.0f} : ScalarTexel{0.0f, 0.0f};
        }
    }
    cv::Mat det_c, v_c;
    cv::resize(detail, det_c, cv::Size(coarse_size, coarse_size), 0, 0, cv::INTER_AREA);
    cv::resize(valid_u8, v_c, cv::Size(coarse_size, coarse_size), 0, 0, cv::INTER_NEAREST);
    coarse_out.size = coarse_size;
    coarse_out.tex.resize(static_cast<size_t>(coarse_size * coarse_size));
    for (int r = 0; r < coarse_size; ++r) {
        const float* dp = det_c.ptr<float>(r);
        const uchar* vp = v_c.ptr<uchar>(r);
        ScalarTexel* dst = coarse_out.tex.data() + r * coarse_size;
        for (int c = 0; c < coarse_size; ++c) {
            const bool g = (vp[c] != 0) && std::isfinite(dp[c]);
            dst[c] = g ? ScalarTexel{dp[c], 1.0f} : ScalarTexel{0.0f, 0.0f};
        }
    }
}

inline void build_dog_from_hemi(const HemiBall& hb, int fine_size, int coarse_size,
                                ScalarSurf& fine_out, ScalarSurf& coarse_out) {
    cv::Mat ansc(fine_size, fine_size, CV_32F), vf(fine_size, fine_size, CV_32F);
    for (int r = 0; r < fine_size; ++r) {
        const uchar* vp = hb.valid_u8.ptr<uchar>(r);
        const float* fp = hb.flat.ptr<float>(r);
        float* ap = ansc.ptr<float>(r);
        float* vfp = vf.ptr<float>(r);
        for (int c = 0; c < fine_size; ++c) {
            ap[c] = vp[c] ? std::sqrt(std::max(fp[c], 0.0f)) : 0.0f;
            vfp[c] = vp[c] ? 1.0f : 0.0f;
        }
    }
    const double sf = std::max(0.8, 0.021 * hb.rad_s);
    const double sc = std::max(2.4, 0.069 * hb.rad_s);
    cv::Mat fn, fd, cn, cd;
    cv::GaussianBlur(ansc, fn, cv::Size(0, 0), sf);
    cv::GaussianBlur(vf, fd, cv::Size(0, 0), sf);
    cv::GaussianBlur(ansc, cn, cv::Size(0, 0), sc);
    cv::GaussianBlur(vf, cd, cv::Size(0, 0), sc);
    cv::Mat detail(fine_size, fine_size, CV_32F);
    for (int r = 0; r < fine_size; ++r) {
        const uchar* vp = hb.valid_u8.ptr<uchar>(r);
        const float* fnp = fn.ptr<float>(r);
        const float* fdp = fd.ptr<float>(r);
        const float* cnp = cn.ptr<float>(r);
        const float* cdp = cd.ptr<float>(r);
        float* dp = detail.ptr<float>(r);
        for (int c = 0; c < fine_size; ++c) {
            dp[c] = vp[c] ? std::clamp((fnp[c] / std::max(fdp[c], 1e-3f) -
                                        cnp[c] / std::max(cdp[c], 1e-3f)) / 0.1f, -1.0f, 1.0f)
                          : 0.0f;
        }
    }
    finalize_scalar_pyramid(detail, hb.valid_u8, fine_size, coarse_size, fine_out, coarse_out);
}

// Upgrade 3: Lighting-invariant dimple-relief + dark-ink separation on canonical hemisphere!
// Supports 3 integration backends for controlled Milestone 1/2 ablation:
//   - kPinholeReliefSpatial  (Option 3b: fast 1D spatial odd-FIR along exact continuous l_t)
//   - kPinholeReliefDftIso   (Option 3a-iso: 1 forward + 2 inverse FFT Poisson depth filter)
//   - kPinholeReliefDftAniso (Option 3a-aniso: 1 forward + 8 inverse FFT directional k_u/(k_u^2+eps^2))
inline void build_relief_from_hemi(const HemiBall& hb, const BallOpticsV2& opt,
                                   const SolveConfigV2& cfg, FeatureMode relief_backend,
                                   ScalarSurf& fine_out, ScalarSurf& coarse_out) {
    const int size = hb.size;
    const float rad_s = hb.rad_s;

    // 1. Subtract ambient/dark floor so true strobe-lit albedo contrast is preserved, then fit
    //    fast stride-2 robust spherical shading S0.
    const float bg_sub = (hb.dark_bg > 0.0f && hb.dark_bg < 0.45f * hb.lit_ref) ? hb.dark_bg : 0.0f;
    cv::Mat s0 = compute_robust_shading_s0(hb, bg_sub);
    const float sig_ref = std::max(1.0f, hb.lit_ref - bg_sub);
    const float s0_floor = std::max(1.0f, 0.04f * sig_ref);

    // Thread-local workspace eliminates ~20 OpenMP-contended heap allocations per crop (100% bit-exact).
    struct ReliefWS {
        int sz = -1, dn = -1;
        cv::Mat ratio_num, valid_f, r_fn, r_fd, r_bg_num, r_bg_msk, c_bp;
        cv::Mat c_norm, v_dimp, ink_w_mat, h_ink_mat, ux_mat, uy_mat, ltn_mat;
        cv::Mat F_c, Fm, h_dimp, combined;
        cv::Mat h_ori_s[4];
        void ensure(int s, int dft_n) {
            if (sz != s) {
                sz = s;
                ratio_num.create(s, s, CV_32F); valid_f.create(s, s, CV_32F);
                r_fn.create(s, s, CV_32F);      r_fd.create(s, s, CV_32F);
                r_bg_num.create(s, s, CV_32F);  r_bg_msk.create(s, s, CV_32F);
                c_bp.create(s, s, CV_32F);      c_norm.create(s, s, CV_32F);
                v_dimp.create(s, s, CV_32F);    ink_w_mat.create(s, s, CV_32F);
                h_ink_mat.create(s, s, CV_32F); ux_mat.create(s, s, CV_32F);
                uy_mat.create(s, s, CV_32F);    ltn_mat.create(s, s, CV_32F);
                h_dimp.create(s, s, CV_32F);    combined.create(s, s, CV_32F);
            }
            if (dn != dft_n) {
                dn = dft_n;
                Fm.create(dft_n, dft_n, CV_32FC2);
            }
        }
    };
    const int dft_n_ws = cv::getOptimalDFTSize(size);
    thread_local ReliefWS ws{};
    ws.ensure(size, dft_n_ws);

    // 2. Normalized zero-mean bandpass contrast c_bp = fine(ratio) - coarse(ratio).
    //    Smooth shadow-terminator rolloff has c_bp ~ 0 (ZERO false limb crescents!), while both
    //    dimple dipoles and sharp/motion-blurred dark ink logos appear cleanly in c_bp!
    cv::Mat& ratio_num = ws.ratio_num;
    cv::Mat& valid_f = ws.valid_f;
    cv::Mat& r_bg_num = ws.r_bg_num;
    cv::Mat& r_bg_msk = ws.r_bg_msk;
    for (int r = 0; r < size; ++r) {
        const uchar* vp = hb.valid_u8.ptr<uchar>(r);
        const float* ip = hb.img.ptr<float>(r);
        const float* sp = s0.ptr<float>(r);
        float* rnp = ratio_num.ptr<float>(r);
        float* vfp = valid_f.ptr<float>(r);
        float* bnp = r_bg_num.ptr<float>(r);
        float* bmp = r_bg_msk.ptr<float>(r);
        for (int c = 0; c < size; ++c) {
            if (vp[c]) {
                const float isig = std::max(0.0f, ip[c] - bg_sub);
                const float rv = std::clamp(isig / std::max(sp[c], s0_floor), 0.0f, 1.35f);
                rnp[c] = rv;
                vfp[c] = 1.0f;
                if (rv >= 0.82f && rv <= 1.22f) { bnp[c] = rv; bmp[c] = 1.0f; }
                else { bnp[c] = 0.0f; bmp[c] = 0.0f; }
            } else {
                rnp[c] = 0.0f; vfp[c] = 0.0f; bnp[c] = 0.0f; bmp[c] = 0.0f;
            }
        }
    }
    cv::Mat& r_fn = ws.r_fn;
    cv::Mat& r_fd = ws.r_fd;
    const double sig_f = std::max(0.75, 0.019 * rad_s);
    const int kf = (sig_f <= 0.85) ? 5 : (std::max(5, static_cast<int>(sig_f * 6.0)) | 1);
    cv::GaussianBlur(ratio_num, r_fn, cv::Size(kf, kf), sig_f);
    cv::GaussianBlur(valid_f, r_fd, cv::Size(kf, kf), sig_f);
    // Broad baseline via 32x32 proxy (sigma ~ 0.14 * rad_s, ignoring deep ink < 0.80 so large logos keep full contrast!)
    cv::Mat r_coarse = compute_local_env_32(r_bg_num, r_bg_msk, size, rad_s * 0.70f);
    cv::Mat& c_bp = ws.c_bp;
    for (int r = 0; r < size; ++r) {
        const uchar* vp = hb.valid_u8.ptr<uchar>(r);
        const float* fnp = r_fn.ptr<float>(r);
        const float* fdp = r_fd.ptr<float>(r);
        const float* cp = r_coarse.ptr<float>(r);
        float* bp = c_bp.ptr<float>(r);
        for (int c = 0; c < size; ++c) {
            if (!vp[c]) { bp[c] = 0.0f; continue; }
            const float rf = fnp[c] / std::max(fdp[c], 1e-3f);
            const float rc_val = (cp[c] > 0.4f && cp[c] < 1.5f) ? cp[c] : 1.0f;
            bp[c] = std::clamp(rf - rc_val, -0.65f, 0.35f);
        }
    }

    // 3. Per-pixel tangential light vector l_t(x, y) + dipole-rejected dark-ink separation!
    //    At a white dimple's dark wall, moving ~0.4*dimp_d UP-LIGHT (-u) hits its bright twin wall
    //    (c_bp_up > 0). At a dark printed logo / Sharpie dot / 7-px blurred mark, there is NO bright
    //    up-light twin wall, so ink_ev = (-c_bp) - 0.85 * max(0, c_bp_up) cleanly isolates even albedo
    //    from odd dimple shading with ZERO limb-shadow false positives!
    cv::Mat& c_norm = ws.c_norm;     c_norm.setTo(0.0f);
    cv::Mat& v_dimp = ws.v_dimp;     v_dimp.setTo(0.0f);
    cv::Mat& ink_w_mat = ws.ink_w_mat; ink_w_mat.setTo(0.0f);
    cv::Mat& h_ink_mat = ws.h_ink_mat; h_ink_mat.setTo(0.0f);
    cv::Mat& ux_mat = ws.ux_mat;     ux_mat.setTo(0.0f);
    cv::Mat& uy_mat = ws.uy_mat;     uy_mat.setTo(0.0f);
    cv::Mat& ltn_mat = ws.ltn_mat;   ltn_mat.setTo(0.0f);

    const float rb = static_cast<float>(opt.ball_radius_m);
    const float R00 = static_cast<float>(opt.R_c_S[0]), R01 = static_cast<float>(opt.R_c_S[1]), R02 = static_cast<float>(opt.R_c_S[2]);
    const float R10 = static_cast<float>(opt.R_c_S[3]), R11 = static_cast<float>(opt.R_c_S[4]), R12 = static_cast<float>(opt.R_c_S[5]);
    const float R20 = static_cast<float>(opt.R_c_S[6]), R21 = static_cast<float>(opt.R_c_S[7]), R22 = static_cast<float>(opt.R_c_S[8]);
    // Exact orthogonal identity: R_c_S^T * (L_cam - (X_cam + R_ball * R_c_S * p_S)) == L_S - R_ball * p_S
    // Hoists BOTH 3x3 matrix multiplies completely outside the size x size pixel loop!
    const float dcx = static_cast<float>(opt.L_cam[0] - opt.X_cam[0]);
    const float dcy = static_cast<float>(opt.L_cam[1] - opt.X_cam[1]);
    const float dcz = static_cast<float>(opt.L_cam[2] - opt.X_cam[2]);
    const float Lsx0 = R00 * dcx + R10 * dcy + R20 * dcz;
    const float Lsy0 = R01 * dcx + R11 * dcy + R21 * dcz;
    const float Lsz0 = R02 * dcx + R12 * dcy + R22 * dcz;
    const float lam2 = cfg.relief_lambda_lt * cfg.relief_lambda_lt;
    const float dimp_d = std::max(4.0f, 0.188f * rad_s);
    const float s_wall = 0.40f * dimp_d;
    const float drop_lo = cfg.relief_ink_drop_lo;
    const float drop_inv = 1.0f / std::max(cfg.relief_ink_drop_hi - cfg.relief_ink_drop_lo, 0.02f);
    const float* cbp_data = c_bp.ptr<float>(0);
    const uchar* v8_data = hb.valid_u8.ptr<uchar>(0);

    const auto& hlut = get_hemi_lut(size);
    for (int r = 0; r < size; ++r) {
        const float* lx = hlut.x.data() + r * size;
        const float* ly = hlut.y.data() + r * size;
        const float* lz = hlut.z.data() + r * size;
        const float* lrr = hlut.rr.data() + r * size;
        const uchar* vp = hb.valid_u8.ptr<uchar>(r);
        const float* bp = c_bp.ptr<float>(r);
        float* cnp = c_norm.ptr<float>(r);
        float* vdp = v_dimp.ptr<float>(r);
        float* iwp = ink_w_mat.ptr<float>(r);
        float* hip = h_ink_mat.ptr<float>(r);
        float* uxp = ux_mat.ptr<float>(r);
        float* uyp = uy_mat.ptr<float>(r);
        float* ltp = ltn_mat.ptr<float>(r);
        for (int c = 0; c < size; ++c) {
            if (!vp[c] || lrr[c] >= 0.96f) continue;
            const float x = lx[c], y = ly[c], z = lz[c];

            const float dlsx = Lsx0 - rb * x;
            const float dlsy = Lsy0 - rb * y;
            const float dlsz = Lsz0 - rb * z;
            const float inv_dl = 1.0f / std::max(std::sqrt(dlsx * dlsx + dlsy * dlsy + dlsz * dlsz), 1e-6f);
            const float lsx = dlsx * inv_dl;
            const float lsy = dlsy * inv_dl;
            const float lsz = dlsz * inv_dl;
            const float mu = x * lsx + y * lsy + z * lsz;
            const float inv_mu = 1.0f / std::max(mu, 0.15f);
            const float ltx = (lsx - mu * x) * inv_mu;
            const float lty = (lsy - mu * y) * inv_mu;
            const float ltn = std::sqrt(ltx * ltx + lty * lty);

            float ux = 0.0f, uy = 0.0f;
            ltp[c] = ltn;
            if (ltn > 1e-5f) {
                ux = ltx / ltn;
                uy = lty / ltn;
                uxp[c] = ux;
                uyp[c] = uy;
            }

            // Dipole-rejected ink evidence: check up-light neighbor at -s_wall * u
            float up_bright = 0.0f;
            if (ltn > 0.06f) {
                const int ru = std::clamp(static_cast<int>(r - s_wall * ux + 0.5f), 0, size - 1);
                const int cu = std::clamp(static_cast<int>(c - s_wall * uy + 0.5f), 0, size - 1);
                if (v8_data[ru * size + cu]) {
                    up_bright = std::max(0.0f, cbp_data[ru * size + cu]);
                }
            }
            const float val_bp = bp[c];
            const float ink_ev = (-val_bp) - 0.85f * up_bright;
            const float iw = std::clamp((ink_ev - drop_lo) * drop_inv, 0.0f, 1.0f);
            iwp[c] = iw;
            if (iw > 0.0f) {
                hip[c] = -iw * std::clamp((ink_ev - 0.04f) / 0.28f, 0.0f, 1.0f);
            }
            if (iw < 0.5f) {
                const float w_amp = ltn / (ltn * ltn + lam2);
                cnp[c] = (1.0f - iw) * std::clamp(val_bp, -0.22f, 0.22f) * w_amp;
                vdp[c] = 1.0f;
            }
        }
    }

    // 4. Directional inverse-derivative integration along l_t -> h_dimp (dimple cups NEGATIVE!)
    const bool use_dft = (relief_backend != FeatureMode::kPinholeReliefSpatial);
    cv::Mat& h_dimp = ws.h_dimp;
    h_dimp.setTo(0.0f);

    if (relief_backend == FeatureMode::kPinholeReliefSpatial) {
        // Option 3b: Fast 1D spatial odd-FIR along exact continuous local (ux, uy)
        const int L = std::clamp(static_cast<int>(std::lround(1.05f * dimp_d)), 5, 11);
        float w_tap[16]{};
        const float tau_dec = 0.45f * dimp_d;
        const float tau_rise = 0.16f * dimp_d;
        for (int k = 1; k <= L; ++k) {
            const float s = static_cast<float>(k);
            w_tap[k] = std::exp(-s / tau_dec) * (1.0f - std::exp(-s / tau_rise));
        }
        const float* cn_d = c_norm.ptr<float>(0);
        const float* vd_d = v_dimp.ptr<float>(0);
        const unsigned max_rc = static_cast<unsigned>(size - 1);

        auto sample_pair = [&](float rf, float cf, float& val_out, float& ok_out) {
            const int r0 = static_cast<int>(std::floor(rf));
            const int c0 = static_cast<int>(std::floor(cf));
            if (static_cast<unsigned>(r0) >= max_rc || static_cast<unsigned>(c0) >= max_rc) {
                val_out = 0.0f; ok_out = 0.0f; return;
            }
            const float fr = rf - static_cast<float>(r0);
            const float fc = cf - static_cast<float>(c0);
            const float w00 = (1.0f - fr) * (1.0f - fc);
            const float w01 = (1.0f - fr) * fc;
            const float w10 = fr * (1.0f - fc);
            const float w11 = fr * fc;
            const int i0 = r0 * size + c0;
            const int i1 = i0 + size;
            ok_out = w00 * vd_d[i0] + w01 * vd_d[i0 + 1] + w10 * vd_d[i1] + w11 * vd_d[i1 + 1];
            val_out = w00 * cn_d[i0] + w01 * cn_d[i0 + 1] + w10 * cn_d[i1] + w11 * cn_d[i1 + 1];
        };

        for (int r = 0; r < size; ++r) {
            const float* vdp = v_dimp.ptr<float>(r);
            const float* uxp = ux_mat.ptr<float>(r);
            const float* uyp = uy_mat.ptr<float>(r);
            const float* ltp = ltn_mat.ptr<float>(r);
            float* hp = h_dimp.ptr<float>(r);
            for (int c = 0; c < size; ++c) {
                if (vdp[c] < 0.5f || ltp[c] < 0.04f) continue;
                const float ux = uxp[c], uy = uyp[c];
                float num = 0.0f, den = 0.0f;
                for (int k = 1; k <= L; ++k) {
                    const float s = static_cast<float>(k);
                    float cp, vp, cm, vm;
                    sample_pair(r + s * ux, c + s * uy, cp, vp);
                    sample_pair(r - s * ux, c - s * uy, cm, vm);
                    if (vp > 0.75f && vm > 0.75f) {
                        const float wk = w_tap[k];
                        // Verified sign: down-light side (c<0) minus up-light side (c>0) => negative cup!
                        num += wk * (cp - cm);
                        den += wk;
                    }
                }
                hp[c] = (den > 1e-4f) ? (num / den) : 0.0f;
            }
        }
    } else {
        // Option 3a: Exact full-resolution 2D DFT frequency-domain directional inverse-derivative
        const int dft_n = cv::getOptimalDFTSize(size);
        const float dimp_d_dft = dimp_d;
        cv::Mat padded;
        if (dft_n == size) {
            padded = c_norm;
        } else {
            padded = cv::Mat(dft_n, dft_n, CV_32F, cv::Scalar(0.0f));
            c_norm.copyTo(padded(cv::Rect(0, 0, size, size)));
        }
        cv::Mat F_c;
        cv::dft(padded, F_c, cv::DFT_COMPLEX_OUTPUT);

        const float two_pi_over_n = static_cast<float>(2.0 * kPi / dft_n);
        const float k_eps = static_cast<float>(2.0 * kPi / (1.8 * dimp_d_dft));
        const float sig_hp_k = static_cast<float>(0.65 * dimp_d_dft);  // suppresses low-freq drift
        const float sig_lp_k = static_cast<float>(0.10 * dimp_d_dft);  // crisp high-freq rolloff

        if (relief_backend == FeatureMode::kPinholeReliefDftIso) {
            cv::Mat Fx(dft_n, dft_n, CV_32FC2), Fy(dft_n, dft_n, CV_32FC2);
            for (int r = 0; r < dft_n; ++r) {
                const int kr = (r <= dft_n / 2) ? r : (r - dft_n);
                const float kx = kr * two_pi_over_n;
                const cv::Vec2f* fp = F_c.ptr<cv::Vec2f>(r);
                cv::Vec2f* fxp = Fx.ptr<cv::Vec2f>(r);
                cv::Vec2f* fyp = Fy.ptr<cv::Vec2f>(r);
                for (int c = 0; c < dft_n; ++c) {
                    const int kc = (c <= dft_n / 2) ? c : (c - dft_n);
                    const float ky = kc * two_pi_over_n;
                    const float k2 = kx * kx + ky * ky;
                    const float bp = std::exp(-0.5f * sig_lp_k * sig_lp_k * k2) *
                                     (1.0f - std::exp(-0.5f * sig_hp_k * sig_hp_k * k2));
                    const float inv_d = bp / (k2 + k_eps * k_eps);
                    const float re = fp[c][0], im = fp[c][1];
                    const float ax = kx * inv_d, ay = ky * inv_d;
                    fxp[c] = {-ax * im, ax * re};
                    fyp[c] = {-ay * im, ay * re};
                }
            }
            cv::Mat hx_s, hy_s, hx_full, hy_full;
            cv::dft(Fx, hx_s, cv::DFT_INVERSE | cv::DFT_REAL_OUTPUT | cv::DFT_SCALE);
            cv::dft(Fy, hy_s, cv::DFT_INVERSE | cv::DFT_REAL_OUTPUT | cv::DFT_SCALE);
            if (dft_n < size) {
                cv::resize(hx_s, hx_full, cv::Size(size, size), 0, 0, cv::INTER_LINEAR);
                cv::resize(hy_s, hy_full, cv::Size(size, size), 0, 0, cv::INTER_LINEAR);
            } else {
                hx_full = hx_s; hy_full = hy_s;
            }
            for (int r = 0; r < size; ++r) {
                const float* vdp = v_dimp.ptr<float>(r);
                const float* uxp = ux_mat.ptr<float>(r);
                const float* uyp = uy_mat.ptr<float>(r);
                const float* hxp = hx_full.ptr<float>(r);
                const float* hyp = hy_full.ptr<float>(r);
                float* hp = h_dimp.ptr<float>(r);
                for (int c = 0; c < size; ++c) {
                    if (vdp[c] > 0.5f) hp[c] = uxp[c] * hxp[c] + uyp[c] * hyp[c];
                }
            }
        } else {
            // Option 3a-aniso: 4 orientations in [0, pi) (0, 45, 90, 135 deg) with radix-2 64x64 FFTs
            // and thread_local cached filter tables -> zero per-crop std::exp!
            constexpr int kM = 4;
            struct AnisoCache {
                int cached_size = -1;
                int dft_n = 0;
                float cos_m[kM]{}, sin_m[kM]{};
                std::vector<float> a_tab[kM];
            };
            thread_local AnisoCache cache{};
            if (cache.cached_size != size || cache.dft_n != dft_n) {
                cache.cached_size = size;
                cache.dft_n = dft_n;
                std::vector<float> kx_tab(static_cast<size_t>(dft_n));
                for (int i = 0; i < dft_n; ++i) {
                    const int ki = (i <= dft_n / 2) ? i : (i - dft_n);
                    kx_tab[i] = ki * two_pi_over_n;
                }
                const float lp2 = -0.5f * sig_lp_k * sig_lp_k;
                const float hp2 = -0.5f * sig_hp_k * sig_hp_k;
                const float eps2 = k_eps * k_eps;
                for (int m = 0; m < kM; ++m) {
                    const float th = static_cast<float>(m * kPi / kM);
                    cache.cos_m[m] = std::cos(th);
                    cache.sin_m[m] = std::sin(th);
                    cache.a_tab[m].resize(static_cast<size_t>(dft_n * dft_n));
                    for (int r = 0; r < dft_n; ++r) {
                        const float kx2 = kx_tab[r] * kx_tab[r];
                        const float kx_c = kx_tab[r] * cache.cos_m[m];
                        float* dst = cache.a_tab[m].data() + r * dft_n;
                        for (int c = 0; c < dft_n; ++c) {
                            const float k2 = kx2 + kx_tab[c] * kx_tab[c];
                            const float bp = std::exp(lp2 * k2) * (1.0f - std::exp(hp2 * k2));
                            const float ku = kx_c + kx_tab[c] * cache.sin_m[m];
                            dst[c] = ku * bp / (ku * ku + eps2);
                        }
                    }
                }
            }

            cv::Mat h_ori[kM];
            cv::Mat& Fm = ws.Fm;
            const int total_bins = dft_n * dft_n;
            const float* fc_raw = reinterpret_cast<const float*>(F_c.ptr<cv::Vec2f>(0));
            float* fm_raw = reinterpret_cast<float*>(Fm.ptr<cv::Vec2f>(0));
            for (int m = 0; m < kM; ++m) {
                const float* atab = cache.a_tab[m].data();
                int idx = 0;
#if V4_SPIN_HAVE_NEON
                for (; idx + 4 <= total_bins; idx += 4) {
                    const float32x4_t va = vld1q_f32(atab + idx);
                    const float32x4x2_t vf = vld2q_f32(fc_raw + 2 * idx);
                    float32x4x2_t vo;
                    vo.val[0] = vnegq_f32(vmulq_f32(va, vf.val[1]));
                    vo.val[1] = vmulq_f32(va, vf.val[0]);
                    vst2q_f32(fm_raw + 2 * idx, vo);
                }
#endif
                for (; idx < total_bins; ++idx) {
                    const float a = atab[idx];
                    fm_raw[2 * idx]     = -a * fc_raw[2 * idx + 1];
                    fm_raw[2 * idx + 1] =  a * fc_raw[2 * idx];
                }
                cv::dft(Fm, ws.h_ori_s[m], cv::DFT_INVERSE | cv::DFT_REAL_OUTPUT | cv::DFT_SCALE);
                if (dft_n < size) {
                    cv::resize(ws.h_ori_s[m], h_ori[m], cv::Size(size, size), 0, 0, cv::INTER_LINEAR);
                } else {
                    h_ori[m] = ws.h_ori_s[m];
                }
            }
            const float c0m = cache.cos_m[0], s0m = cache.sin_m[0];
            const float c1m = cache.cos_m[1], s1m = cache.sin_m[1];
            const float c2m = cache.cos_m[2], s2m = cache.sin_m[2];
            const float c3m = cache.cos_m[3], s3m = cache.sin_m[3];
            for (int r = 0; r < size; ++r) {
                const float* vdp = v_dimp.ptr<float>(r);
                const float* uxp = ux_mat.ptr<float>(r);
                const float* uyp = uy_mat.ptr<float>(r);
                const float* ltp = ltn_mat.ptr<float>(r);
                const float* h0 = h_ori[0].ptr<float>(r);
                const float* h1 = h_ori[1].ptr<float>(r);
                const float* h2 = h_ori[2].ptr<float>(r);
                const float* h3 = h_ori[3].ptr<float>(r);
                float* hp = h_dimp.ptr<float>(r);
                for (int c = 0; c < size; ++c) {
                    if (vdp[c] < 0.5f || ltp[c] < 0.04f) continue;
                    const float ux = uxp[c], uy = uyp[c];
                    const float cs0 = ux * c0m + uy * s0m;
                    const float cs1 = ux * c1m + uy * s1m;
                    const float cs2 = ux * c2m + uy * s2m;
                    const float cs3 = ux * c3m + uy * s3m;
                    const float w0 = cs0 * cs0 * std::abs(cs0);
                    const float w1 = cs1 * cs1 * std::abs(cs1);
                    const float w2 = cs2 * cs2 * std::abs(cs2);
                    const float w3 = cs3 * cs3 * std::abs(cs3);
                    const float den = w0 + w1 + w2 + w3;
                    if (den > 1e-6f) {
                        const float num = ((cs0 >= 0.f) ? w0 : -w0) * h0[c]
                                        + ((cs1 >= 0.f) ? w1 : -w1) * h1[c]
                                        + ((cs2 >= 0.f) ? w2 : -w2) * h2[c]
                                        + ((cs3 >= 0.f) ? w3 : -w3) * h3[c];
                        hp[c] = num / den;
                    }
                }
            }
        }
    }

    // 5. Bandpass zero-mean + robust RMS normalization of h_dimp, then burn dark ink back in!
    //    For DFT modes h_dimp is already bandpass-filtered so skip allocating a redundant h_bp copy.
    cv::Mat h_bg = use_dft ? cv::Mat() : compute_local_env_32(h_dimp, v_dimp, size, rad_s * 0.65f);
    double sum_sq = 0.0, sum_v = 0.0;
    int n_d = 0;
    if (!h_bg.empty()) {
        for (int r = 0; r < size; ++r) {
            const float* vdp = v_dimp.ptr<float>(r);
            float* hp = h_dimp.ptr<float>(r);
            const float* bgp = h_bg.ptr<float>(r);
            for (int c = 0; c < size; ++c) {
                if (vdp[c] < 0.5f) continue;
                const float v = hp[c] - bgp[c];
                hp[c] = v;
                sum_v += static_cast<double>(v);
                sum_sq += static_cast<double>(v) * v;
                ++n_d;
            }
        }
    } else {
        for (int r = 0; r < size; ++r) {
            const float* vdp = v_dimp.ptr<float>(r);
            const float* hp = h_dimp.ptr<float>(r);
            for (int c = 0; c < size; ++c) {
                if (vdp[c] < 0.5f) continue;
                const float v = hp[c];
                sum_v += static_cast<double>(v);
                sum_sq += static_cast<double>(v) * v;
                ++n_d;
            }
        }
    }
    const float mean_d = (n_d > 30) ? static_cast<float>(sum_v / n_d) : 0.0f;
    const float var_d = (n_d > 30) ? std::max(0.0f, static_cast<float>(sum_sq / n_d) - mean_d * mean_d) : 0.0025f;
    const float rms_d = std::sqrt(var_d);
    const float norm_scale = 0.35f / std::max(rms_d, 0.015f);

    cv::Mat& combined = ws.combined;
    combined.setTo(0.0f);
    for (int r = 0; r < size; ++r) {
        const uchar* vp = hb.valid_u8.ptr<uchar>(r);
        const float* bp = h_dimp.ptr<float>(r);
        const float* iwp = ink_w_mat.ptr<float>(r);
        const float* hip = h_ink_mat.ptr<float>(r);
        float* cp = combined.ptr<float>(r);
        for (int c = 0; c < size; ++c) {
            if (!vp[c]) continue;
            const float hd = std::clamp((bp[c] - mean_d) * norm_scale, -1.0f, 1.0f);
            const float iw = iwp[c];
            cp[c] = std::clamp((1.0f - iw) * hd + cfg.relief_ink_alpha * hip[c], -2.0f, 1.0f);
        }
    }

    finalize_scalar_pyramid(combined, hb.valid_u8, size, cfg.coarse_size, fine_out, coarse_out);
}

// Covariant 3D tangent gradient of the lighting-invariant dimple-relief + dark-ink field (ReliefGrad):
// 100% strobe-flip invariant, zero DC/limb offset, 3-component tangent vector per pixel, NEON-fast!
inline void build_relief_grad_from_hemi(const HemiBall& hb, const BallOpticsV2& opt,
                                        const SolveConfigV2& cfg,
                                        GradSurf& fine_out, GradSurf& coarse_out) {
    ScalarSurf rel_f, rel_c;
    build_relief_from_hemi(hb, opt, cfg, FeatureMode::kPinholeReliefDftAniso, rel_f, rel_c);
    const int size = hb.size;
    cv::Mat h_mat(size, size, CV_32F);
    for (int r = 0; r < size; ++r) {
        const ScalarTexel* src = rel_f.tex.data() + r * size;
        float* dst = h_mat.ptr<float>(r);
        for (int c = 0; c < size; ++c) dst[c] = src[c].val;
    }
    cv::Mat valid_grad;
    cv::erode(hb.valid_u8, valid_grad, cv::Mat::ones(3, 3, CV_8UC1));
    cv::Mat fx, fy;
    cv::Scharr(h_mat, fx, CV_32F, 0, 1);
    cv::Scharr(h_mat, fy, CV_32F, 1, 0);
    const float gscale = hb.rad_s / 32.0f;
    for (int r = 0; r < size; ++r) {
        const uchar* vp = valid_grad.ptr<uchar>(r);
        float* fxp = fx.ptr<float>(r);
        float* fyp = fy.ptr<float>(r);
        for (int c = 0; c < size; ++c) {
            if (vp[c]) { fxp[c] *= gscale; fyp[c] *= gscale; }
            else { fxp[c] = 0.0f; fyp[c] = 0.0f; }
        }
    }
    lift_grad_to_tex(fx, fy, valid_grad, size, fine_out);

    cv::Mat fx_c, fy_c, vg_c;
    cv::resize(fx, fx_c, cv::Size(cfg.coarse_size, cfg.coarse_size), 0, 0, cv::INTER_AREA);
    cv::resize(fy, fy_c, cv::Size(cfg.coarse_size, cfg.coarse_size), 0, 0, cv::INTER_AREA);
    cv::resize(valid_grad, vg_c, cv::Size(cfg.coarse_size, cfg.coarse_size), 0, 0, cv::INTER_NEAREST);
    lift_grad_to_tex(fx_c, fy_c, vg_c, cfg.coarse_size, coarse_out);
}

inline ScalarPointsSoA build_scalar_soa(const ScalarSurf& b, float usable_radius, int stride) {
    ScalarPointsSoA pb{};
    const int size = b.size;
    const float center = size * 0.5f;
    const float radius = center / kCropPadding;
    const float usable_sq = usable_radius * usable_radius;
    const int step = std::max(1, stride);
    const size_t cap = static_cast<size_t>(size / step + 1) * static_cast<size_t>(size / step + 1);
    pb.x.reserve(cap); pb.y.reserve(cap); pb.z.reserve(cap); pb.val.reserve(cap);
    for (int r = 0; r < size; r += step) {
        const float x = (r - center) / radius;
        const ScalarTexel* tr = b.tex.data() + r * size;
        for (int c = 0; c < size; c += step) {
            const float y = (c - center) / radius;
            const float rr = x * x + y * y;
            if (rr > usable_sq) continue;
            ++pb.total_usable;
            if (tr[c].valid > 0.9f) {
                pb.x.push_back(x);
                pb.y.push_back(y);
                pb.z.push_back(std::sqrt(1.0f - rr));
                pb.val.push_back(tr[c].val);
            }
        }
    }
    return pb;
}

inline GradPointsSoA build_grad_soa(const GradSurf& b, float usable_radius, int stride) {
    GradPointsSoA pb{};
    const int size = b.size;
    const float center = size * 0.5f;
    const float radius = center / kCropPadding;
    const float usable_sq = usable_radius * usable_radius;
    const int step = std::max(1, stride);
    const size_t cap = static_cast<size_t>(size / step + 1) * static_cast<size_t>(size / step + 1);
    pb.x.reserve(cap); pb.y.reserve(cap); pb.z.reserve(cap);
    pb.gx.reserve(cap); pb.gy.reserve(cap); pb.gz.reserve(cap);
    for (int r = 0; r < size; r += step) {
        const float x = (r - center) / radius;
        const GradTexel* tr = b.tex.data() + r * size;
        for (int c = 0; c < size; c += step) {
            const float y = (c - center) / radius;
            const float rr = x * x + y * y;
            if (rr > usable_sq) continue;
            ++pb.total_usable;
            if (tr[c].valid > 0.9f) {
                pb.x.push_back(x);
                pb.y.push_back(y);
                pb.z.push_back(std::sqrt(1.0f - rr));
                pb.gx.push_back(tr[c].gx);
                pb.gy.push_back(tr[c].gy);
                pb.gz.push_back(tr[c].gz);
            }
        }
    }
    return pb;
}

inline float score_scalar_one(const ScalarSurf& a, const ScalarPointsSoA& pb, const double R[9],
                              float usable_sq, float min_overlap) {
    const size_t K = pb.val.size();
    if (pb.total_usable == 0 || K == 0) return -1.0f;
    const int size = a.size;
    const float center = size * 0.5f;
    const float radius = center / kCropPadding;
    const unsigned max_rc = static_cast<unsigned>(size - 1);
    const float r00 = static_cast<float>(R[0]), r01 = static_cast<float>(R[1]), r02 = static_cast<float>(R[2]);
    const float r10 = static_cast<float>(R[3]), r11 = static_cast<float>(R[4]), r12 = static_cast<float>(R[5]);
    const float r20 = static_cast<float>(R[6]), r21 = static_cast<float>(R[7]), r22 = static_cast<float>(R[8]);
    const ScalarTexel* tex = a.tex.data();
    const float* px = pb.x.data();
    const float* py = pb.y.data();
    const float* pz = pb.z.data();
    const float* pval = pb.val.data();

    int n_int = 0;
    float sa = 0.f, sb = 0.f, saa = 0.f, sbb = 0.f, sab = 0.f;
#if V4_SPIN_HAVE_NEON
    const float32x4_t vr00 = vdupq_n_f32(r00), vr01 = vdupq_n_f32(r01), vr02 = vdupq_n_f32(r02);
    const float32x4_t vr10 = vdupq_n_f32(r10), vr11 = vdupq_n_f32(r11), vr12 = vdupq_n_f32(r12);
    const float32x4_t vr20 = vdupq_n_f32(r20), vr21 = vdupq_n_f32(r21), vr22 = vdupq_n_f32(r22);
    const float32x4_t vrad = vdupq_n_f32(radius), vctr = vdupq_n_f32(center);
    const float32x4_t vusq = vdupq_n_f32(usable_sq), vhalf = vdupq_n_f32(0.5f);
    size_t i = 0;
    for (; i + 4 <= K; i += 4) {
        const float32x4_t vx = vld1q_f32(px + i);
        const float32x4_t vy = vld1q_f32(py + i);
        const float32x4_t vz = vld1q_f32(pz + i);
        const float32x4_t vsz = vfmaq_f32(vfmaq_f32(vmulq_f32(vr02, vx), vr12, vy), vr22, vz);
        const uint32x4_t m_sz = vcgtq_f32(vsz, vhalf);
        if (vmaxvq_u32(m_sz) == 0u) continue;
        const float32x4_t vsx = vfmaq_f32(vfmaq_f32(vmulq_f32(vr00, vx), vr10, vy), vr20, vz);
        const float32x4_t vsy = vfmaq_f32(vfmaq_f32(vmulq_f32(vr01, vx), vr11, vy), vr21, vz);
        const float32x4_t vrr = vfmaq_f32(vmulq_f32(vsx, vsx), vsy, vsy);
        const uint32x4_t m_vis = vandq_u32(m_sz, vcleq_f32(vrr, vusq));
        if (vmaxvq_u32(m_vis) == 0u) continue;
        const float32x4_t vrow = vfmaq_f32(vctr, vsx, vrad);
        const float32x4_t vcol = vfmaq_f32(vctr, vsy, vrad);
        alignas(16) float rows4[4], cols4[4];
        alignas(16) uint32_t vis4[4];
        vst1q_f32(rows4, vrow);
        vst1q_f32(cols4, vcol);
        vst1q_u32(vis4, m_vis);
        for (int lane = 0; lane < 4; ++lane) {
            if (!vis4[lane]) continue;
            const float row = rows4[lane], col = cols4[lane];
            const int r0 = static_cast<int>(row);
            const int c0 = static_cast<int>(col);
            if (static_cast<unsigned>(r0) >= max_rc || static_cast<unsigned>(c0) >= max_rc || row < 0.f || col < 0.f) continue;
            const float fr = row - static_cast<float>(r0);
            const float fc = col - static_cast<float>(c0);
            const float wr0 = 1.f - fr, wc0 = 1.f - fc;
            const float w00 = wr0 * wc0, w01 = wr0 * fc, w10 = fr * wc0, w11 = fr * fc;
            const int idx0 = r0 * size + c0;
            const int idx1 = idx0 + size;
            float32x4_t t0 = vld1q_f32(&tex[idx0].val);
            float32x4_t t1 = vld1q_f32(&tex[idx1].val);
            float32x2_t acc = vmul_n_f32(vget_low_f32(t0), w00);
            acc = vfma_n_f32(acc, vget_high_f32(t0), w01);
            acc = vfma_n_f32(acc, vget_low_f32(t1), w10);
            acc = vfma_n_f32(acc, vget_high_f32(t1), w11);
            if (vget_lane_f32(acc, 1) <= 0.9f) continue;
            const float va = vget_lane_f32(acc, 0);
            const float vb = pval[i + lane];
            ++n_int;
            sa += va; sb += vb; saa += va * va; sbb += vb * vb; sab += va * vb;
        }
    }
    for (; i < K; ++i) {
#else
    for (size_t i = 0; i < K; ++i) {
#endif
        const float x = px[i], y = py[i], z = pz[i];
        const float sz = r02 * x + r12 * y + r22 * z;
        if (sz <= 0.5f) continue;
        const float sx = r00 * x + r10 * y + r20 * z;
        const float sy = r01 * x + r11 * y + r21 * z;
        if (sx * sx + sy * sy > usable_sq) continue;
        const float row = sx * radius + center;
        const float col = sy * radius + center;
        const int r0 = static_cast<int>(row);
        const int c0 = static_cast<int>(col);
        if (static_cast<unsigned>(r0) >= max_rc || static_cast<unsigned>(c0) >= max_rc || row < 0.f || col < 0.f) continue;
        const float fr = row - static_cast<float>(r0);
        const float fc = col - static_cast<float>(c0);
        const float wr0 = 1.f - fr, wc0 = 1.f - fc;
        const float w00 = wr0 * wc0, w01 = wr0 * fc, w10 = fr * wc0, w11 = fr * fc;
        const int idx0 = r0 * size + c0;
        const int idx1 = idx0 + size;
#if V4_SPIN_HAVE_NEON
        float32x4_t t0 = vld1q_f32(&tex[idx0].val);      // {val00, ok00, val01, ok01}
        float32x4_t t1 = vld1q_f32(&tex[idx1].val);      // {val10, ok10, val11, ok11}
        float32x2_t acc = vmul_n_f32(vget_low_f32(t0), w00);
        acc = vfma_n_f32(acc, vget_high_f32(t0), w01);
        acc = vfma_n_f32(acc, vget_low_f32(t1), w10);
        acc = vfma_n_f32(acc, vget_high_f32(t1), w11);
        if (vget_lane_f32(acc, 1) <= 0.9f) continue;
        const float va = vget_lane_f32(acc, 0);
#else
        const float v_ok = w00 * tex[idx0].valid + w01 * tex[idx0 + 1].valid +
                           w10 * tex[idx1].valid + w11 * tex[idx1 + 1].valid;
        if (v_ok <= 0.9f) continue;
        const float va = w00 * tex[idx0].val + w01 * tex[idx0 + 1].val +
                         w10 * tex[idx1].val + w11 * tex[idx1 + 1].val;
#endif
        const float vb = pval[i];
        ++n_int;
        sa += va; sb += vb; saa += va * va; sbb += vb * vb; sab += va * vb;
    }
    const float n = static_cast<float>(n_int);
    if (n < min_overlap * static_cast<float>(pb.total_usable)) return -1.0f;
    const float ma = sa / n, mb = sb / n;
    const float vara = std::max(saa - n * ma * ma, 0.0f);
    const float varb = std::max(sbb - n * mb * mb, 0.0f);
    return (sab - n * ma * mb) / (std::sqrt(vara * varb) + 1e-6f);
}

inline float score_grad_one(const GradSurf& a, const GradPointsSoA& pb, const double R[9],
                            float usable_sq, float min_overlap) {
    const size_t K = pb.x.size();
    if (pb.total_usable == 0 || K == 0) return -1.0f;
    const int size = a.size;
    const float center = size * 0.5f;
    const float radius = center / kCropPadding;
    const unsigned max_rc = static_cast<unsigned>(size - 1);
    const float r00 = static_cast<float>(R[0]), r01 = static_cast<float>(R[1]), r02 = static_cast<float>(R[2]);
    const float r10 = static_cast<float>(R[3]), r11 = static_cast<float>(R[4]), r12 = static_cast<float>(R[5]);
    const float r20 = static_cast<float>(R[6]), r21 = static_cast<float>(R[7]), r22 = static_cast<float>(R[8]);
    const GradTexel* tex = a.tex.data();
    const float* px = pb.x.data();
    const float* py = pb.y.data();
    const float* pz = pb.z.data();
    const float* bgx = pb.gx.data();
    const float* bgy = pb.gy.data();
    const float* bgz = pb.gz.data();

    int n_int = 0;
    float sab = 0.f, saa = 0.f, sbb = 0.f;
    for (size_t i = 0; i < K; ++i) {
        const float x = px[i], y = py[i], z = pz[i];
        const float sz = r02 * x + r12 * y + r22 * z;
        if (sz <= 0.5f) continue;
        const float sx = r00 * x + r10 * y + r20 * z;
        const float sy = r01 * x + r11 * y + r21 * z;
        if (sx * sx + sy * sy > usable_sq) continue;
        const float row = sx * radius + center;
        const float col = sy * radius + center;
        const int r0 = static_cast<int>(row);
        const int c0 = static_cast<int>(col);
        if (static_cast<unsigned>(r0) >= max_rc || static_cast<unsigned>(c0) >= max_rc || row < 0.f || col < 0.f) continue;
        const float fr = row - static_cast<float>(r0);
        const float fc = col - static_cast<float>(c0);
        const float wr0 = 1.f - fr, wc0 = 1.f - fc;
        const float w00 = wr0 * wc0, w01 = wr0 * fc, w10 = fr * wc0, w11 = fr * fc;
        const int idx0 = r0 * size + c0;
        const int idx1 = idx0 + size;

#if V4_SPIN_HAVE_NEON
        float32x4_t t00 = vld1q_f32(&tex[idx0].gx);
        float32x4_t t01 = vld1q_f32(&tex[idx0 + 1].gx);
        float32x4_t t10 = vld1q_f32(&tex[idx1].gx);
        float32x4_t t11 = vld1q_f32(&tex[idx1 + 1].gx);
        float32x4_t acc = vmulq_n_f32(t00, w00);
        acc = vfmaq_n_f32(acc, t01, w01);
        acc = vfmaq_n_f32(acc, t10, w10);
        acc = vfmaq_n_f32(acc, t11, w11);
        if (vgetq_lane_f32(acc, 3) <= 0.9f) continue;
        const float gax = vgetq_lane_f32(acc, 0);
        const float gay = vgetq_lane_f32(acc, 1);
        const float gaz = vgetq_lane_f32(acc, 2);
#else
        const float v_ok = w00 * tex[idx0].valid + w01 * tex[idx0 + 1].valid +
                           w10 * tex[idx1].valid + w11 * tex[idx1 + 1].valid;
        if (v_ok <= 0.9f) continue;
        const float gax = w00 * tex[idx0].gx + w01 * tex[idx0 + 1].gx + w10 * tex[idx1].gx + w11 * tex[idx1 + 1].gx;
        const float gay = w00 * tex[idx0].gy + w01 * tex[idx0 + 1].gy + w10 * tex[idx1].gy + w11 * tex[idx1 + 1].gy;
        const float gaz = w00 * tex[idx0].gz + w01 * tex[idx0 + 1].gz + w10 * tex[idx1].gz + w11 * tex[idx1 + 1].gz;
#endif
        const float grx = r00 * gax + r01 * gay + r02 * gaz;
        const float gry = r10 * gax + r11 * gay + r12 * gaz;
        const float grz = r20 * gax + r21 * gay + r22 * gaz;
        const float gbx = bgx[i], gby = bgy[i], gbz = bgz[i];
        ++n_int;
        sab += grx * gbx + gry * gby + grz * gbz;
        saa += grx * grx + gry * gry + grz * grz;
        sbb += gbx * gbx + gby * gby + gbz * gbz;
    }
    if (static_cast<float>(n_int) < min_overlap * static_cast<float>(pb.total_usable)) return -1.0f;
    return sab / (std::sqrt(saa * sbb) + 1e-6f);
}

inline std::vector<int> select_top_k(const std::vector<Vec3d>& omegas, const std::vector<double>& objs,
                                     int k, double min_sep_rpm) {
    std::vector<int> ord(omegas.size());
    std::iota(ord.begin(), ord.end(), 0);
    std::sort(ord.begin(), ord.end(), [&](int a, int b) {
        if (objs[a] != objs[b]) return objs[a] > objs[b];
        return a < b;
    });
    std::vector<int> chosen;
    const double min_sep_rad = min_sep_rpm * kRpmToRadPerSec;
    for (int idx : ord) {
        if (objs[idx] <= 0.0 && !chosen.empty()) break;
        bool ok = true;
        for (int c : chosen) {
            Vec3d d{omegas[idx].x - omegas[c].x, omegas[idx].y - omegas[c].y, omegas[idx].z - omegas[c].z};
            if (norm3(d) < min_sep_rad) { ok = false; break; }
        }
        if (ok) {
            chosen.push_back(idx);
            if (static_cast<int>(chosen.size()) >= k) break;
        }
    }
    return chosen;
}

inline bool is_relief_mode(FeatureMode m) {
    return m == FeatureMode::kPinholeReliefSpatial ||
           m == FeatureMode::kPinholeReliefDftIso ||
           m == FeatureMode::kPinholeReliefDftAniso ||
           m == FeatureMode::kPinholeReliefGrad;
}
inline bool uses_scalar(FeatureMode m) {
    return m == FeatureMode::kPinholeDog ||
           m == FeatureMode::kPinholeReliefSpatial ||
           m == FeatureMode::kPinholeReliefDftIso ||
           m == FeatureMode::kPinholeReliefDftAniso ||
           m == FeatureMode::kPinholeHybrid;
}
inline bool uses_grad(FeatureMode m) {
    return m == FeatureMode::kOrthoGrad ||
           m == FeatureMode::kPinholeGrad ||
           m == FeatureMode::kPinholeReliefGrad ||
           m == FeatureMode::kPinholeHybrid;
}

struct PreparedShot {
    std::vector<ScalarSurf> sc_fine, sc_coarse;
    std::vector<GradSurf> gr_fine, gr_coarse;
    // Indexed by unique crop id u2 (built in parallel ONCE per unique crop!)
    std::vector<ScalarPointsSoA> sc_pb_c, sc_pb_c3, sc_pb_f2, sc_pb_f1;
    std::vector<GradPointsSoA> gr_pb_c, gr_pb_c3, gr_pb_f2, gr_pb_f1;
};

inline PreparedShot prepare_shot_features(const ShotPackV2& s, const std::vector<int>& obs_indices,
                                          const SolveConfigV2& cfg, bool parallel_crops = true) {
    PreparedShot ps{};
    const int n_crops = static_cast<int>(s.crops.size());
    const bool do_sc = uses_scalar(cfg.mode);
    const bool do_gr = uses_grad(cfg.mode);

    std::vector<uint8_t> needed(static_cast<size_t>(n_crops), 0);
    std::vector<uint8_t> is_u2(static_cast<size_t>(n_crops), 0);
    for (int idx : obs_indices) {
        needed[static_cast<size_t>(s.obs[idx].u1)] = 1;
        needed[static_cast<size_t>(s.obs[idx].u2)] = 1;
        is_u2[static_cast<size_t>(s.obs[idx].u2)] = 1;
    }

    if (do_sc) {
        ps.sc_fine.resize(n_crops); ps.sc_coarse.resize(n_crops);
        ps.sc_pb_c.resize(n_crops); ps.sc_pb_c3.resize(n_crops);
        ps.sc_pb_f2.resize(n_crops); ps.sc_pb_f1.resize(n_crops);
    }
    if (do_gr) {
        ps.gr_fine.resize(n_crops); ps.gr_coarse.resize(n_crops);
        ps.gr_pb_c.resize(n_crops); ps.gr_pb_c3.resize(n_crops);
        ps.gr_pb_f2.resize(n_crops); ps.gr_pb_f1.resize(n_crops);
    }

    const float sc_r = 0.86f;
    const float gr_r = 0.84f;
    auto process_crop = [&](int c) {
        if (!needed[static_cast<size_t>(c)]) return;
        const auto& rc = s.crops[c];
        if (cfg.mode == FeatureMode::kOrthoGrad) {
            cv::Mat ansc, valid_u8;
            float rad_w = 0.0f;
            prepare_ortho_v1(rc, cfg.fine_size, ansc, valid_u8, rad_w);
            build_grad_from_flat(ansc, valid_u8, rad_w, cfg.fine_size, cfg.coarse_size,
                                 ps.gr_fine[c], ps.gr_coarse[c], /*flat_is_anscombe=*/true);
        } else {
            HemiBall hb{};
            prepare_pinhole_hemi(rc, cfg.fine_size, cfg.enable_c7_streak_mask, 1.35f, hb);
            if (cfg.mode == FeatureMode::kPinholeGrad) {
                build_grad_from_flat(hb.flat, hb.valid_u8, hb.rad_s, cfg.fine_size, cfg.coarse_size,
                                     ps.gr_fine[c], ps.gr_coarse[c], false);
            } else if (cfg.mode == FeatureMode::kPinholeReliefGrad) {
                build_relief_grad_from_hemi(hb, rc.optics, cfg, ps.gr_fine[c], ps.gr_coarse[c]);
            } else if (cfg.mode == FeatureMode::kPinholeDog) {
                build_dog_from_hemi(hb, cfg.fine_size, cfg.coarse_size, ps.sc_fine[c], ps.sc_coarse[c]);
            } else if (is_relief_mode(cfg.mode)) {
                build_relief_from_hemi(hb, rc.optics, cfg, cfg.mode, ps.sc_fine[c], ps.sc_coarse[c]);
            } else if (cfg.mode == FeatureMode::kPinholeHybrid) {
                build_relief_from_hemi(hb, rc.optics, cfg, FeatureMode::kPinholeReliefDftAniso,
                                       ps.sc_fine[c], ps.sc_coarse[c]);
                build_grad_from_flat(hb.flat, hb.valid_u8, hb.rad_s, cfg.fine_size, cfg.coarse_size,
                                     ps.gr_fine[c], ps.gr_coarse[c], false);
            }
        }
        if (is_u2[static_cast<size_t>(c)]) {
            const bool need_c3 = do_gr || cfg.coarse_size >= 48;
            if (do_sc) {
                ps.sc_pb_c[c]  = build_scalar_soa(ps.sc_coarse[c], sc_r, cfg.coarse_stride);
                if (need_c3) ps.sc_pb_c3[c] = build_scalar_soa(ps.sc_coarse[c], sc_r, cfg.coarse_stride + 1);
                ps.sc_pb_f2[c] = build_scalar_soa(ps.sc_fine[c], sc_r, 2);
                ps.sc_pb_f1[c] = build_scalar_soa(ps.sc_fine[c], sc_r, 1);
            }
            if (do_gr) {
                ps.gr_pb_c[c]  = build_grad_soa(ps.gr_coarse[c], gr_r, cfg.coarse_stride);
                ps.gr_pb_c3[c] = build_grad_soa(ps.gr_coarse[c], gr_r, cfg.coarse_stride + 1);
                ps.gr_pb_f2[c] = build_grad_soa(ps.gr_fine[c], gr_r, 2);
                ps.gr_pb_f1[c] = build_grad_soa(ps.gr_fine[c], gr_r, 1);
            }
        }
    };

    if (parallel_crops && n_crops > 1) {
        #pragma omp parallel for schedule(dynamic)
        for (int c = 0; c < n_crops; ++c) process_crop(c);
    } else {
        for (int c = 0; c < n_crops; ++c) process_crop(c);
    }
    return ps;
}

inline float score_obs(const PreparedShot& ps, const ShotPackV2& s, const std::vector<int>& obs_indices,
                       int p, const double Rloc[9], int level, const SolveConfigV2& cfg) {
    // level: -1 = coarse stride+1 (fast wide Stage 1), 0 = coarse stride, 1 = fine stride-2, 2 = fine stride-1
    const auto& om = s.obs[obs_indices[p]];
    const int u2 = om.u2;
    const float min_ov = (cfg.mode == FeatureMode::kOrthoGrad)
        ? 0.25f
        : ((om.dt_sec >= 0.0025) ? 0.22f : 0.25f);
    if (cfg.mode == FeatureMode::kOrthoGrad ||
        cfg.mode == FeatureMode::kPinholeGrad ||
        cfg.mode == FeatureMode::kPinholeReliefGrad) {
        const auto& surf = (level <= 0) ? ps.gr_coarse[om.u1] : ps.gr_fine[om.u1];
        const auto& pb = (level < 0) ? ps.gr_pb_c3[u2]
                       : (level == 0 ? ps.gr_pb_c[u2] : (level == 1 ? ps.gr_pb_f2[u2] : ps.gr_pb_f1[u2]));
        return score_grad_one(surf, pb, Rloc, 0.84f * 0.84f, min_ov);
    }
    if (cfg.mode == FeatureMode::kPinholeHybrid) {
        const auto& s_surf = (level <= 0) ? ps.sc_coarse[om.u1] : ps.sc_fine[om.u1];
        const auto& s_pb = (level < 0) ? ps.sc_pb_c3[u2]
                         : (level == 0 ? ps.sc_pb_c[u2] : (level == 1 ? ps.sc_pb_f2[u2] : ps.sc_pb_f1[u2]));
        const float s_rel = score_scalar_one(s_surf, s_pb, Rloc, 0.86f * 0.86f, min_ov);
        if (level <= 0) return s_rel;
        const auto& g_surf = ps.gr_fine[om.u1];
        const auto& g_pb = (level == 1) ? ps.gr_pb_f2[u2] : ps.gr_pb_f1[u2];
        const float s_gr = score_grad_one(g_surf, g_pb, Rloc, 0.84f * 0.84f, min_ov);
        if (s_rel <= -0.99f && s_gr <= -0.99f) return -1.0f;
        if (s_rel <= -0.99f) return s_gr;
        if (s_gr <= -0.99f) return s_rel;
        const float wg = cfg.hybrid_grad_weight;
        const float g_eff = std::max(s_gr, 0.5f * s_rel);
        return (1.0f - wg) * s_rel + wg * g_eff;
    }
    const auto& surf = (level <= 0) ? ps.sc_coarse[om.u1] : ps.sc_fine[om.u1];
    const auto& pb = (level < 0) ? ps.sc_pb_c3[u2]
                   : (level == 0 ? ps.sc_pb_c[u2] : (level == 1 ? ps.sc_pb_f2[u2] : ps.sc_pb_f1[u2]));
    return score_scalar_one(surf, pb, Rloc, 0.86f * 0.86f, min_ov);
}

inline SolveResultV2 solve_obs_subset(const ShotPackV2& s, const std::vector<int>& obs_indices,
                                      const SolveConfigV2& cfg, bool do_stereo_verify,
                                      const PreparedShot* prepped_in = nullptr) {
    using clk = std::chrono::steady_clock;
    auto t_all0 = clk::now();
    const double cpu_all0 = process_cpu_ms();
    SolveResultV2 res{};
    const int P = static_cast<int>(obs_indices.size());
    if (P == 0) return res;

    const bool is_grad_only = (cfg.mode == FeatureMode::kOrthoGrad ||
                               cfg.mode == FeatureMode::kPinholeGrad ||
                               cfg.mode == FeatureMode::kPinholeReliefGrad);
    const bool is_rel = is_relief_mode(cfg.mode) || cfg.mode == FeatureMode::kPinholeHybrid;
    const float s1_floor = is_grad_only ? 0.15f : (is_rel ? 0.16f : 0.20f);
    const float e2_floor = (cfg.mode == FeatureMode::kPinholeReliefGrad) ? 0.25f
                         : (is_grad_only ? 0.30f : (is_rel ? 0.26f : 0.40f));
    const float lock_floor = (cfg.lock_score_floor > 0.0f)
        ? cfg.lock_score_floor
        : ((cfg.mode == FeatureMode::kPinholeReliefGrad) ? 0.33f
           : (is_grad_only ? 0.35f : (is_rel ? 0.35f : 0.45f)));
    const bool use_l15 = (cfg.mode != FeatureMode::kOrthoGrad);
    auto excess_score = [&](float sc, float flr) -> double {
        if (sc <= flr) return 0.0;
        const double ex = static_cast<double>(sc - flr);
        return use_l15 ? (ex * std::sqrt(ex)) : (ex * ex);
    };

    auto t0 = clk::now();
    PreparedShot local_ps;
    const PreparedShot& ps = prepped_in ? *prepped_in : (local_ps = prepare_shot_features(s, obs_indices, cfg, true));
    res.timing.prep_ms = prepped_in ? 0.0 : std::chrono::duration<double, std::milli>(clk::now() - t0).count();

    Vec3d v_hat, right, up;
    flight_basis(s.fdir, v_hat, right, up);
    auto bsr_to_omega = [&](double b, double sd, double rf) -> Vec3d {
        return {
            (b * right.x - sd * up.x + rf * v_hat.x) * kRpmToRadPerSec,
            (b * right.y - sd * up.y + rf * v_hat.y) * kRpmToRadPerSec,
            (b * right.z - sd * up.z + rf * v_hat.z) * kRpmToRadPerSec,
        };
    };

    double dt_min = 1e9, dt_max = 0.0;
    for (int p = 0; p < P; ++p) {
        const double dt = s.obs[obs_indices[p]].dt_sec;
        dt_min = std::min(dt_min, dt);
        dt_max = std::max(dt_max, dt);
    }

    // Fail-closed single-interval aliasing guard (matches production kSingleIntervalAliasedDtSec = 3.512 ms):
    // When an airborne shot has ONLY a single aliased interval (e.g. 185_q3 at 8.003 ms with no second
    // distinct interval to disambiguate 360/dt wrap branches), abstain cleanly instead of publishing an alias!
    if (cfg.enable_guard_c && !s.is_putt && dt_min >= 0.003512 && (dt_max - dt_min) < 0.0002) {
        res.valid = false;
        res.locked = false;
        res.spin_source = "WITHHELD_SINGLE_INTERVAL_ALIASED";
        res.timing.total_ms = std::chrono::duration<double, std::milli>(clk::now() - t_all0).count();
        res.timing.search_ms = res.timing.total_ms - res.timing.prep_ms;
        res.timing.cpu_ms = process_cpu_ms() - cpu_all0;
        return res;
    }

    // Stage 1: Coarse world-omega grid on shortest stereo anchor pair(s)
    auto t1 = clk::now();
    const bool long_dt_air = (!s.is_putt && dt_min >= 0.0015 && cfg.mode != FeatureMode::kOrthoGrad);
    const int eff_max_anchors = long_dt_air ? std::max(cfg.max_anchors, 4) : cfg.max_anchors;
    // On long-dt shots (e.g. yaw0_179, 185), only pull extra anchors up to 3.85 ms so 4.64 ms pairs
    // don't double anchor count when 3.42 ms pairs are already present (q21_g24)!
    const double anchor_cap = s.is_putt
        ? std::max(dt_min * 1.25, 0.004)
        : (long_dt_air ? std::min(std::max(dt_min * 1.75, 0.0038), 0.00385)
                       : (dt_min >= 0.002 ? dt_min * 1.15 : std::max(dt_min * 2.2, 0.0016)));
    std::vector<int> anchors;
    for (int p = 0; p < P && static_cast<int>(anchors.size()) < eff_max_anchors; ++p) {
        if (s.obs[obs_indices[p]].dt_sec <= anchor_cap + 1e-6) anchors.push_back(p);
    }
    const double second_anchor_cap = long_dt_air ? 0.00385 : 0.0026;
    if (anchors.size() < 2u && P >= 2 && s.obs[obs_indices[1]].dt_sec <= second_anchor_cap &&
        cfg.mode != FeatureMode::kOrthoGrad) {
        if (std::find(anchors.begin(), anchors.end(), 1) == anchors.end()) anchors.push_back(1);
    }
    // Never split a stereo pair on the last anchor (e.g. yaw0_179 q20_g23 obs[3]+obs[4] at 2.53 ms!)
    if (!anchors.empty() && cfg.mode != FeatureMode::kOrthoGrad) {
        const int last_p = anchors.back();
        if (last_p + 1 < P) {
            const auto& ol = s.obs[obs_indices[last_p]];
            const auto& on = s.obs[obs_indices[last_p + 1]];
            if (ol.role != on.role && std::abs(ol.dt_sec - on.dt_sec) < 1e-5) {
                anchors.push_back(last_p + 1);
            }
        }
    }
    if (anchors.empty()) anchors.push_back(0);
    double dt_anc_max = 0.0;
    for (int p : anchors) dt_anc_max = std::max(dt_anc_max, s.obs[obs_indices[p]].dt_sec);

    double bmin = -3500.0, bmax = 12500.0, smax = 5000.0, rmax = 2500.0;
    if (s.is_putt) {
        const double pure_roll = (s.speed_mps / 0.021335) * kRadPerSecToRpm;
        bmin = -std::min(2500.0, std::max(800.0, 1.5 * pure_roll + 400.0));
        bmax = 600.0; smax = 1000.0; rmax = 800.0;
    } else if (cfg.mode != FeatureMode::kOrthoGrad && s.speed_mps > 0.5) {
        const double spd = s.speed_mps;
        bmax = std::clamp(380.0 * spd + 1800.0, 3500.0, 12500.0);
        bmin = -std::clamp(130.0 * spd + 800.0, 1500.0, 3500.0);
        smax = std::clamp(160.0 * spd + 900.0, 1500.0, 5000.0);
        rmax = std::clamp(80.0 * spd + 500.0, 800.0, 2500.0);
    }

    // Use dt_min for angular step on long-dt shots so 6.8 deg spacing never skips 2-3.5 ms peaks,
    // and switch to fast stride+1 coarse SoA (~2.2x faster per eval!) when M1*anchors > 9000!
    const double deg_grid = (cfg.adaptive_coarse_grid && !s.is_putt && dt_anc_max >= 0.0018) ? 6.8 : 7.0;
    const double min_step = s.is_putt ? 70.0 : (cfg.mode == FeatureMode::kOrthoGrad ? 250.0 : 120.0);
    const double max_step = s.is_putt ? 220.0 : 800.0;
    const double dt_step_ref = long_dt_air ? std::max(dt_min, 0.8 * dt_anc_max) : dt_anc_max;
    double step_rpm = std::clamp(deg_grid / (6.0 * std::max(dt_step_ref, 1e-4)), min_step, max_step);

    int s1_level = 0;
    if (cfg.mode != FeatureMode::kOrthoGrad) {
        auto est_m1 = [&](double st) {
            const double nb = std::floor((bmax - bmin) / st) + 1.5;
            const double ns = std::floor((2.0 * smax) / st) + 1.5;
            const double nr = std::floor((2.0 * rmax) / st) + 1.5;
            return nb * ns * nr;
        };
        const double m1_est = est_m1(step_rpm);
        const double work_est = m1_est * static_cast<double>(anchors.size());
        const bool allow_stride3 = uses_grad(cfg.mode) || cfg.coarse_size >= 48;
        if (work_est > 9000.0 && allow_stride3) {
            // Vector modes carry 3 components/sample (255+ scalars at c=40 stride=3!), so stride+1 stays rock-solid!
            s1_level = -1;
            const double max_m1_fast = std::max(3600.0, 20000.0 / std::max(1.0, static_cast<double>(anchors.size())));
            if (m1_est > max_m1_fast) {
                step_rpm *= std::cbrt(m1_est / max_m1_fast);
            }
        } else if (work_est > 11500.0) {
            // Strict Stage-1 work budget (<= 11500 coarse evals) preserves 8/12 yaw0_179 while keeping
            // every single call cleanly <= 20 ms even on 5-anchor long-dt shots!
            const double max_m1_s = std::max(2200.0, 11500.0 / std::max(1.0, static_cast<double>(anchors.size())));
            if (m1_est > max_m1_s) {
                step_rpm *= std::cbrt(m1_est / max_m1_s);
            }
        }
    }

    auto bounded = [&](const Vec3d& w) {
        const double b = dot3(w, right) * kRadPerSecToRpm;
        const double sd = -w.z * kRadPerSecToRpm;
        const double rf = dot3(w, v_hat) * kRadPerSecToRpm;
        if (b >= bmin && b <= bmax && std::abs(sd) <= smax && std::abs(rf) <= rmax) return w;
        return bsr_to_omega(std::clamp(b, bmin, bmax), std::clamp(sd, -smax, smax), std::clamp(rf, -rmax, rmax));
    };

    std::vector<Vec3d> grid;
    for (double b = bmin; b <= bmax + 0.5 * step_rpm; b += step_rpm) {
        for (double sd = -smax; sd <= smax + 0.5 * step_rpm; sd += step_rpm) {
            for (double rf = -rmax; rf <= rmax + 0.5 * step_rpm; rf += step_rpm) {
                grid.push_back(bounded(bsr_to_omega(b, sd, rf)));
            }
        }
    }
    const int M1 = static_cast<int>(grid.size());
    std::vector<double> obj1(M1, 0.0);

    #pragma omp parallel for schedule(static)
    for (int m = 0; m < M1; ++m) {
        const Vec3d& w = grid[m];
        double e2 = 0.0;
        for (int p : anchors) {
            const auto& om = s.obs[obs_indices[p]];
            double Rw[9], tmp[9], Rloc[9];
            rodrigues_exp(w.x * om.dt_sec, w.y * om.dt_sec, w.z * om.dt_sec, Rw);
            mat3_mul(om.A_left, Rw, tmp);
            mat3_mul(tmp, om.A_right, Rloc);
            const float sc = score_obs(ps, s, obs_indices, p, Rloc, s1_level, cfg);
            e2 += excess_score(sc, s1_floor);
        }
        obj1[m] = e2;
    }

    const double sep1 = s.is_putt ? 180.0 : std::max(500.0, 1.2 * step_rpm);
    auto top1 = select_top_k(grid, obj1, cfg.top_k_stage1, sep1);
    res.timing.stage1_ms = std::chrono::duration<double, std::milli>(clk::now() - t1).count();

    // Stage 1.5: Multi-interval + stereo joint disambiguation across all P observations (coarse)
    auto t15 = clk::now();
    static constexpr int kStar15[15][3] = {
        {0,0,0},
        {-1,0,0},{1,0,0},{0,-1,0},{0,1,0},{0,0,-1},{0,0,1},
        {-1,-1,-1},{-1,-1,1},{-1,1,-1},{-1,1,1},{1,-1,-1},{1,-1,1},{1,1,-1},{1,1,1},
    };
    std::vector<Vec3d> cands15;
    const double sub_rpm = 0.45 * step_rpm;
    cands15.reserve(top1.size() * (cfg.star_stage15 ? 15u : 27u));
    for (int idx : top1) {
        const Vec3d& w0 = grid[idx];
        if (cfg.star_stage15) {
            for (int k = 0; k < 15; ++k) {
                Vec3d dw = bsr_to_omega(kStar15[k][0] * sub_rpm, kStar15[k][1] * sub_rpm, kStar15[k][2] * sub_rpm);
                cands15.push_back(bounded({w0.x + dw.x, w0.y + dw.y, w0.z + dw.z}));
            }
        } else {
            for (int db = -1; db <= 1; ++db)
                for (int ds = -1; ds <= 1; ++ds)
                    for (int dr = -1; dr <= 1; ++dr) {
                        Vec3d dw = bsr_to_omega(db * sub_rpm, ds * sub_rpm, dr * sub_rpm);
                        cands15.push_back(bounded({w0.x + dw.x, w0.y + dw.y, w0.z + dw.z}));
                    }
        }
    }
    const int M15 = static_cast<int>(cands15.size());
    std::vector<double> obj15(M15, 0.0);

    #pragma omp parallel for schedule(static)
    for (int m = 0; m < M15; ++m) {
        const Vec3d& w = cands15[m];
        double e2 = 0.0;
        int n_pos = 0;
        for (int p = 0; p < P; ++p) {
            const auto& om = s.obs[obs_indices[p]];
            double Rw[9], tmp[9], Rloc[9];
            rodrigues_exp(w.x * om.dt_sec, w.y * om.dt_sec, w.z * om.dt_sec, Rw);
            mat3_mul(om.A_left, Rw, tmp);
            mat3_mul(tmp, om.A_right, Rloc);
            const float sc = score_obs(ps, s, obs_indices, p, Rloc, 0, cfg);
            if (sc > e2_floor) {
                e2 += excess_score(sc, e2_floor);
                ++n_pos;
            }
        }
        obj15[m] = (P >= 2 && n_pos >= 2) ? (e2 + 0.04) : e2;
    }

    const double distinct_rpm = s.is_putt ? 150.0 : 500.0;
    const int eff_top_k_ref = long_dt_air ? cfg.top_k_refine : std::min(cfg.top_k_refine, 2);
    auto top15 = select_top_k(cands15, obj15, eff_top_k_ref, distinct_rpm);
    res.timing.stage15_ms = std::chrono::duration<double, std::milli>(clk::now() - t15).count();

    // Stage 2: Sub-degree joint refinement on fine_size
    auto t2 = clk::now();
    static constexpr int kAxis7[7][3] = {
        {0,0,0}, {-1,0,0}, {1,0,0}, {0,-1,0}, {0,1,0}, {0,0,-1}, {0,0,1}
    };
    const double dt_scale = std::max(dt_min, 0.5 * dt_max);

    auto eval_batch_fine = [&](const Vec3d* cands, int n_c, bool stride1,
                               double* e2_out, int* ag_out, std::vector<float>* sc_all_out = nullptr,
                               int cam_only = -1) {
        const int total_tasks = n_c * P;
        std::vector<float> sc_flat(static_cast<size_t>(total_tasks), -1.0f);
        const int lvl = stride1 ? 2 : 1;
        #pragma omp parallel for schedule(static)
        for (int t = 0; t < total_tasks; ++t) {
            const int k = t / P;
            const int p = t % P;
            const auto& om = s.obs[obs_indices[p]];
            if (cam_only >= 0 && om.role != cam_only) continue;
            const Vec3d& w = cands[k];
            double Rw[9], tmp[9], Rloc[9];
            rodrigues_exp(w.x * om.dt_sec, w.y * om.dt_sec, w.z * om.dt_sec, Rw);
            mat3_mul(om.A_left, Rw, tmp);
            mat3_mul(tmp, om.A_right, Rloc);
            sc_flat[t] = score_obs(ps, s, obs_indices, p, Rloc, lvl, cfg);
        }
        for (int k = 0; k < n_c; ++k) {
            double e2 = 0.0;
            int ag = 0;
            for (int p = 0; p < P; ++p) {
                const float sc = sc_flat[k * P + p];
                e2 += excess_score(sc, e2_floor);
                if (sc >= lock_floor) ++ag;
            }
            e2_out[k] = e2;
            ag_out[k] = ag;
        }
        if (sc_all_out) *sc_all_out = std::move(sc_flat);
    };

    struct RefinedPeak { double e2; Vec3d w; int n_agree; };
    std::vector<RefinedPeak> peaks;
    peaks.reserve(top15.size());

    for (size_t bi_idx = 0; bi_idx < top15.size(); ++bi_idx) {
        Vec3d best_w = cands15[top15[bi_idx]];
        double best_e2 = -1.0;
        int best_ag = 0;

        if (cfg.fast_stage2) {
            {
                const double step_r = std::max(2.5 / (6.0 * std::max(dt_scale, 1e-4)), 0.55 * sub_rpm);
                Vec3d cands[15]; double e2s[15]; int ags[15];
                for (int k = 0; k < 15; ++k) {
                    Vec3d dw = bsr_to_omega(kStar15[k][0] * step_r, kStar15[k][1] * step_r, kStar15[k][2] * step_r);
                    cands[k] = bounded({best_w.x + dw.x, best_w.y + dw.y, best_w.z + dw.z});
                }
                eval_batch_fine(cands, 15, false, e2s, ags);
                for (int k = 0; k < 15; ++k) if (e2s[k] > best_e2) { best_e2 = e2s[k]; best_w = cands[k]; best_ag = ags[k]; }
            }
            {
                const double step_r = std::max(0.9 / (6.0 * std::max(dt_scale, 1e-4)), 0.22 * sub_rpm);
                if (bi_idx == 0u) {
                    Vec3d cands[15]; double e2s[15]; int ags[15];
                    for (int k = 0; k < 15; ++k) {
                        Vec3d dw = bsr_to_omega(kStar15[k][0] * step_r, kStar15[k][1] * step_r, kStar15[k][2] * step_r);
                        cands[k] = bounded({best_w.x + dw.x, best_w.y + dw.y, best_w.z + dw.z});
                    }
                    eval_batch_fine(cands, 15, false, e2s, ags);
                    for (int k = 0; k < 15; ++k) if (e2s[k] > best_e2) { best_e2 = e2s[k]; best_w = cands[k]; best_ag = ags[k]; }
                } else {
                    Vec3d cands[7]; double e2s[7]; int ags[7];
                    for (int k = 0; k < 7; ++k) {
                        Vec3d dw = bsr_to_omega(kAxis7[k][0] * step_r, kAxis7[k][1] * step_r, kAxis7[k][2] * step_r);
                        cands[k] = bounded({best_w.x + dw.x, best_w.y + dw.y, best_w.z + dw.z});
                    }
                    eval_batch_fine(cands, 7, false, e2s, ags);
                    for (int k = 0; k < 7; ++k) if (e2s[k] > best_e2) { best_e2 = e2s[k]; best_w = cands[k]; best_ag = ags[k]; }
                }
            }
            // Evaluate once at stride=1 for exact apples-to-apples ranking & margin across all top-K peaks
            eval_batch_fine(&best_w, 1, true, &best_e2, &best_ag);
        } else {
            for (double deg_step : {2.8, 1.0, 0.35, 0.14}) {
                const double step_r = deg_step / (6.0 * std::max(dt_scale, 1e-4));
                Vec3d cands[15]; double e2s[15]; int ags[15];
                for (int k = 0; k < 15; ++k) {
                    Vec3d dw = bsr_to_omega(kStar15[k][0] * step_r, kStar15[k][1] * step_r, kStar15[k][2] * step_r);
                    cands[k] = bounded({best_w.x + dw.x, best_w.y + dw.y, best_w.z + dw.z});
                }
                eval_batch_fine(cands, 15, true, e2s, ags);
                for (int k = 0; k < 15; ++k) if (e2s[k] > best_e2) { best_e2 = e2s[k]; best_w = cands[k]; best_ag = ags[k]; }
            }
        }
        peaks.push_back({best_e2, best_w, best_ag});
    }
    std::sort(peaks.begin(), peaks.end(), [&](const RefinedPeak& a, const RefinedPeak& b) {
        const bool a_multi = (P >= 2 && a.n_agree >= 2);
        const bool b_multi = (P >= 2 && b.n_agree >= 2);
        if (a_multi != b_multi) return a_multi;
        return a.e2 > b.e2;
    });
    // Final sub-degree stride-1 polish (0.85 deg 14-pt star + 0.36 deg 6-pt axis + parabolic) on winning peak,
    // capturing per-observation scores directly (zero redundant stride-1 re-evaluations!).
    std::vector<float> win_sc;
    if (cfg.fast_stage2 && !peaks.empty()) {
        Vec3d best_w = peaks[0].w;
        double best_e2 = peaks[0].e2;
        int best_ag = peaks[0].n_agree;
        {
            const double step_r = 0.85 / (6.0 * std::max(dt_scale, 1e-4));
            Vec3d cands[14]; double e2s[14]; int ags[14];
            for (int k = 1; k < 15; ++k) {
                Vec3d dw = bsr_to_omega(kStar15[k][0] * step_r, kStar15[k][1] * step_r, kStar15[k][2] * step_r);
                cands[k - 1] = bounded({best_w.x + dw.x, best_w.y + dw.y, best_w.z + dw.z});
            }
            std::vector<float> sc_s;
            eval_batch_fine(cands, 14, true, e2s, ags, &sc_s);
            int bk = -1;
            for (int k = 0; k < 14; ++k) if (e2s[k] > best_e2) { best_e2 = e2s[k]; best_w = cands[k]; best_ag = ags[k]; bk = k; }
            if (bk >= 0) win_sc.assign(sc_s.begin() + bk * P, sc_s.begin() + (bk + 1) * P);
        }
        const double step_r = 0.36 / (6.0 * std::max(dt_scale, 1e-4));
        Vec3d cands[6]; double e2s[6]; int ags[6];
        for (int k = 1; k < 7; ++k) {
            Vec3d dw = bsr_to_omega(kAxis7[k][0] * step_r, kAxis7[k][1] * step_r, kAxis7[k][2] * step_r);
            cands[k - 1] = bounded({best_w.x + dw.x, best_w.y + dw.y, best_w.z + dw.z});
        }
        std::vector<float> sc_ax;
        eval_batch_fine(cands, 6, true, e2s, ags, &sc_ax);
        const double f0 = best_e2;
        int best_k = -1;
        for (int k = 0; k < 6; ++k) if (e2s[k] > best_e2) { best_e2 = e2s[k]; best_k = k; best_ag = ags[k]; }
        if (best_k >= 0) win_sc.assign(sc_ax.begin() + best_k * P, sc_ax.begin() + (best_k + 1) * P);

        double frac[3] = {0.0, 0.0, 0.0};
        for (int a = 0; a < 3; ++a) {
            const double fm = e2s[2 * a], fp = e2s[1 + 2 * a];
            const double denom = 2.0 * (fm - 2.0 * f0 + fp);
            if (denom < -1e-9) frac[a] = std::clamp((fm - fp) / denom, -1.25, 1.25);
        }
        Vec3d dw_p = bsr_to_omega(frac[0] * step_r, frac[1] * step_r, frac[2] * step_r);
        Vec3d w_par = bounded({best_w.x + dw_p.x, best_w.y + dw_p.y, best_w.z + dw_p.z});
        double e2_p = 0.0; int ag_p = 0;
        std::vector<float> sc_par;
        eval_batch_fine(&w_par, 1, true, &e2_p, &ag_p, &sc_par);
        if (e2_p >= best_e2) {
            peaks[0] = {e2_p, w_par, ag_p};
            win_sc = std::move(sc_par);
        } else {
            peaks[0] = {best_e2, (best_k >= 0) ? cands[best_k] : best_w, best_ag};
        }
    }
    res.timing.stage2_ms = std::chrono::duration<double, std::milli>(clk::now() - t2).count();

    auto tv = clk::now();
    if (!peaks.empty()) {
        res.valid = true;
        res.omega = peaks[0].w;
        res.best_e2 = peaks[0].e2;
        res.n_agree = peaks[0].n_agree;
        decompose_omega_bsr(res.omega, s.fdir, res.backspin_rpm, res.sidespin_rpm,
                            res.riflespin_rpm, res.total_spin_rpm);

        double sec = 0.0;
        for (size_t i = 1; i < peaks.size(); ++i) {
            // On >=4-obs shots where winner is multi-obs corroborated, ignore un-lockable 1-obs single-crop
            // glare spikes as competing hypotheses; genuine dimple aliases have n_agree >= 2 and always compete.
            if (P >= 4 && peaks[0].n_agree >= 2 && peaks[i].n_agree < 2) continue;
            Vec3d d{peaks[i].w.x - peaks[0].w.x, peaks[i].w.y - peaks[0].w.y, peaks[i].w.z - peaks[0].w.z};
            if (norm3(d) * kRadPerSecToRpm >= distinct_rpm) sec = std::max(sec, peaks[i].e2);
        }
        res.score_margin = res.best_e2 - sec;

        // Fetch per-observation scores at winning omega only if not already captured during polish
        if (static_cast<int>(win_sc.size()) != P) {
            double e2_chk = 0.0;
            int ag_chk = 0;
            eval_batch_fine(&res.omega, 1, true, &e2_chk, &ag_chk, &win_sc);
            res.n_agree = ag_chk;
        }
        float max_sc = -1.0f;
        double sum_pos = 0.0;
        int n_pos = 0;
        int c0_tot = 0, c1_tot = 0, c0_ag = 0, c1_ag = 0;
        for (int p = 0; p < P; ++p) {
            const float sc = win_sc[p];
            max_sc = std::max(max_sc, sc);
            if (sc >= lock_floor) { sum_pos += sc; ++n_pos; }
            if (s.obs[obs_indices[p]].role == 0) {
                ++c0_tot;
                if (sc >= lock_floor) ++c0_ag;
            } else {
                ++c1_tot;
                if (sc >= lock_floor) ++c1_ag;
            }
        }
        res.n_cam0_agree = c0_ag;
        res.n_cam1_agree = c1_ag;
        res.score_peak = (n_pos > 0) ? (sum_pos / n_pos) : static_cast<double>(max_sc);

        const bool fast_neg_back = (!s.is_putt && s.speed_mps >= 10.0 && s.vla_deg >= 3.0 && res.backspin_rpm < 0.0);

        // On-demand local independent per-camera verification (only when Guard-C needs it on fast_neg_back!)
        if (do_stereo_verify && cfg.enable_runtime_stereo_verify && fast_neg_back && c0_tot > 0 && c1_tot > 0) {
            auto local_cam_refine = [&](int cam_role) -> Vec3d {
                Vec3d cw = res.omega;
                const double step_r = 1.2 / (6.0 * std::max(dt_scale, 1e-4));
                Vec3d cands[7]; double e2s[7]; int ags[7];
                for (int k = 0; k < 7; ++k) {
                    Vec3d dw = bsr_to_omega(kAxis7[k][0] * step_r, kAxis7[k][1] * step_r, kAxis7[k][2] * step_r);
                    cands[k] = bounded({cw.x + dw.x, cw.y + dw.y, cw.z + dw.z});
                }
                eval_batch_fine(cands, 7, false, e2s, ags, nullptr, cam_role);
                double be = e2s[0];
                int bk = 0;
                for (int k = 1; k < 7; ++k) if (e2s[k] > be) { be = e2s[k]; bk = k; }
                double frac[3] = {0.0, 0.0, 0.0};
                for (int a = 0; a < 3; ++a) {
                    const double fm = e2s[1 + 2 * a], f0 = e2s[0], fp = e2s[2 + 2 * a];
                    const double denom = 2.0 * (fm - 2.0 * f0 + fp);
                    if (denom < -1e-9) frac[a] = std::clamp((fm - fp) / denom, -1.25, 1.25);
                }
                Vec3d dw_p = bsr_to_omega(frac[0] * step_r, frac[1] * step_r, frac[2] * step_r);
                return (be > e2s[0]) ? cands[bk] : bounded({cw.x + dw_p.x, cw.y + dw_p.y, cw.z + dw_p.z});
            };
            const Vec3d w0 = local_cam_refine(0);
            const Vec3d w1 = local_cam_refine(1);
            Vec3d diff{w0.x - w1.x, w0.y - w1.y, w0.z - w1.z};
            res.runtime_stereo_diff_rpm = norm3(diff) * kRadPerSecToRpm;
        }

        // Fail-closed lock & Guard-C gates
        int n_distinct_dt_agree = 0;
        double ag_dt_min = 1e9;
        std::vector<double> ag_dts;
        for (int p = 0; p < P; ++p) {
            if (win_sc[p] >= lock_floor) {
                const double dt = s.obs[obs_indices[p]].dt_sec;
                ag_dt_min = std::min(ag_dt_min, dt);
                bool is_new = true;
                for (double prev : ag_dts) {
                    if (std::abs(dt - prev) <= 0.12 * std::min(dt, prev)) { is_new = false; break; }
                }
                if (is_new) { ag_dts.push_back(dt); ++n_distinct_dt_agree; }
            }
        }
        const bool base_ok = (res.n_agree >= 2) && (res.score_margin >= cfg.lock_margin_floor);
        const bool stereo_corrob = (res.n_cam0_agree >= 1 && res.n_cam1_agree >= 1);
        const bool multi_int_corrob =
            (res.n_agree >= 3 && res.score_margin >= 0.05) ||
            (n_distinct_dt_agree >= 2 && res.score_margin >= 0.08 && res.score_peak >= lock_floor + 0.08);
        const bool stationary_halo = (!s.is_putt && s.speed_mps > 20.0 && res.total_spin_rpm <= 450.0);
        // Supporting-interval aliasing guard: even when shorter intervals exist in the shot, if ALL
        // qualifying (supporting) observations lie on a single aliased interval >= 3.512 ms (e.g.
        // 185_q4_g5 supporting only on 12.789 ms), fail closed instead of publishing a wrap alias!
        const bool supporting_aliased_single_dt =
            (!s.is_putt && n_distinct_dt_agree < 2 && ag_dt_min >= 0.003512);
        const bool strong_stereo_neg_ok =
            stereo_corrob && (res.n_agree >= 4) && (res.score_margin >= 0.08) &&
            (res.runtime_stereo_diff_rpm < 0.0 ||
             res.runtime_stereo_diff_rpm <= std::max(450.0, 0.25 * res.total_spin_rpm));

        if (!base_ok) {
            res.locked = false;
            res.spin_source = (res.n_agree < 2) ? "WITHHELD_WEAK_MATCH" : "WITHHELD_LOW_MARGIN";
        } else if (cfg.enable_guard_c && supporting_aliased_single_dt) {
            res.locked = false;
            res.spin_source = "WITHHELD_SINGLE_INTERVAL_ALIASED";
        } else if (cfg.enable_guard_c && stationary_halo) {
            res.locked = false;
            res.spin_source = "WITHHELD_GUARD_C_HALO";
        } else if (cfg.enable_guard_c && !stereo_corrob && !multi_int_corrob) {
            res.locked = false;
            res.spin_source = "WITHHELD_NO_CORROBORATION";
        } else if (cfg.enable_guard_c && fast_neg_back && !strong_stereo_neg_ok) {
            res.locked = false;
            res.spin_source = "WITHHELD_GUARD_C_NEG_BACKSPIN";
        } else {
            res.locked = true;
            res.spin_source = stereo_corrob ? "C5_V2_STEREO_JOINT" : "C5_V2_MULTI_INTERVAL";
        }
    }

    res.timing.verify_ms = std::chrono::duration<double, std::milli>(clk::now() - tv).count();
    res.timing.total_ms = std::chrono::duration<double, std::milli>(clk::now() - t_all0).count();
    res.timing.search_ms = res.timing.total_ms - res.timing.prep_ms;
    res.timing.cpu_ms = process_cpu_ms() - cpu_all0;
    return res;
}

}  // namespace detail

// Shared observation selector used identically by BOTH solve_shot_v2 and
// compute_independent_stereo_diff_rpm so stereo consistency evaluates the exact same partition!
// On fast PIV (dt_min < 1.5 ms) and putts, cap unique crops to <= 8 (exactly 2 OpenMP waves on
// Pi 5's 4 cores -> prep ~3.5 ms) while filling up to cfg.max_obs with unaliased cross-interval
// reuse pairs (e.g. 0->2, 1->3 using crops already in the 2 waves -> 0 extra prep cost!).
// Long-dt airborne shots (dt_min >= 1.5 ms, e.g. yaw0_179) and kOrthoGrad retain plain 0..max_obs-1.
inline std::vector<int> select_shot_obs_indices(const ShotPackV2& s, const SolveConfigV2& cfg) {
    const int n_all = static_cast<int>(s.obs.size());
    const int lim = std::min(n_all, cfg.max_obs);
    if (lim <= 0) return {};
    if (cfg.mode == FeatureMode::kOrthoGrad || (!s.is_putt && s.obs[0].dt_sec >= 0.0015)) {
        std::vector<int> out(lim);
        std::iota(out.begin(), out.end(), 0);
        return out;
    }
    constexpr int kMaxWaveCrops = 8;
    std::vector<uint8_t> used(s.crops.size(), 0);
    int n_used = 0;
    std::vector<int> out;
    out.reserve(static_cast<size_t>(lim));
    for (int i = 0; i < n_all && static_cast<int>(out.size()) < lim; ++i) {
        const auto& o = s.obs[i];
        // For non-consecutive airborne pairs, only pull unaliased (< 3.512 ms) reuse pairs.
        if (!o.consecutive && !s.is_putt && o.dt_sec >= 0.003512) continue;
        const int add = (o.u1 >= 0 && static_cast<size_t>(o.u1) < used.size() && !used[o.u1] ? 1 : 0)
                      + (o.u2 >= 0 && static_cast<size_t>(o.u2) < used.size() && o.u2 != o.u1 && !used[o.u2] ? 1 : 0);
        if (n_used + add > kMaxWaveCrops) continue;
        if (o.u1 >= 0 && static_cast<size_t>(o.u1) < used.size() && !used[o.u1]) { used[o.u1] = 1; ++n_used; }
        if (o.u2 >= 0 && static_cast<size_t>(o.u2) < used.size() && !used[o.u2]) { used[o.u2] = 1; ++n_used; }
        out.push_back(i);
    }
    return out;
}

// Primary timed entry point: solves a shot end-to-end (including unique-crop preprocessing!).
inline SolveResultV2 solve_shot_v2(const ShotPackV2& s, const SolveConfigV2& cfg,
                                   detail::PreparedShot* prepped_out = nullptr) {
    const auto obs_idx = select_shot_obs_indices(s, cfg);
    if (obs_idx.empty()) {
        SolveResultV2 empty{};
        empty.spin_source = s.publish_eligible ? "NONE" : "NOT_PUBLISHABLE";
        return empty;
    }
    if (prepped_out != nullptr) {
        using clk = std::chrono::steady_clock;
        const auto t_p0 = clk::now();
        *prepped_out = detail::prepare_shot_features(s, obs_idx, cfg, true);
        const double prep_ms = std::chrono::duration<double, std::milli>(clk::now() - t_p0).count();
        SolveResultV2 res = detail::solve_obs_subset(s, obs_idx, cfg, /*do_stereo_verify=*/true, prepped_out);
        res.timing.prep_ms = prep_ms;
        res.timing.total_ms += prep_ms;
        return res;
    }
    return detail::solve_obs_subset(s, obs_idx, cfg, /*do_stereo_verify=*/true, nullptr);
}

// Offline/runtime self-consistency diagnostic: COMPLETELY INDEPENDENT cam0-only vs cam1-only global solves
// on the EXACT disjoint camera partition of solve_shot_v2's observations (zero shared seeding!).
inline double compute_independent_stereo_diff_rpm(const ShotPackV2& s, const SolveConfigV2& cfg,
                                                  SolveResultV2* cam0_out = nullptr,
                                                  SolveResultV2* cam1_out = nullptr,
                                                  const detail::PreparedShot* prepped_in = nullptr) {
    const auto obs_idx = select_shot_obs_indices(s, cfg);
    std::vector<int> idx0, idx1;
    for (int idx : obs_idx) {
        if (s.obs[idx].role == 0) idx0.push_back(idx);
        else idx1.push_back(idx);
    }
    if (idx0.empty() || idx1.empty()) return -1.0;

    SolveConfigV2 scfg = cfg;
    scfg.enable_guard_c = false;
    scfg.enable_runtime_stereo_verify = false;
    scfg.max_anchors = std::min<int>(2, static_cast<int>(std::min(idx0.size(), idx1.size())));
    SolveResultV2 r0 = detail::solve_obs_subset(s, idx0, scfg, false, prepped_in);
    SolveResultV2 r1 = detail::solve_obs_subset(s, idx1, scfg, false, prepped_in);
    if (cam0_out) *cam0_out = r0;
    if (cam1_out) *cam1_out = r1;
    if (!r0.valid || !r1.valid) return -1.0;
    Vec3d d{r0.omega.x - r1.omega.x, r0.omega.y - r1.omega.y, r0.omega.z - r1.omega.z};
    return norm3(d) * kRadPerSecToRpm;
}

struct TemporalConsistencyDiag {
    std::vector<double> qualified_diffs;   // adjacent non-aliased intervals where both intervals lock (n_agree>=2, margin>=0.03)
    std::vector<double> all_short_dt_diffs;// ALL adjacent non-aliased intervals with valid fits (unfiltered denominator)
};

// Offline self-consistency diagnostic: independent consecutive-interval 3D world-omega consistency
// across adjacent clean consecutive non-aliased intervals (k -> k+1) vs (k+1 -> k+2).
inline TemporalConsistencyDiag compute_adjacent_temporal_diag(const ShotPackV2& s,
                                                              const SolveConfigV2& cfg) {
    TemporalConsistencyDiag out{};
    if (s.obs.empty()) return out;

    int max_k = -1;
    for (const auto& o : s.obs) {
        if (o.consecutive) max_k = std::max(max_k, o.obs_idx1);
    }
    if (max_k < 1) return out;

    std::vector<std::vector<int>> by_k(static_cast<size_t>(max_k + 1));
    for (int i = 0; i < static_cast<int>(s.obs.size()); ++i) {
        if (s.obs[i].consecutive) by_k[static_cast<size_t>(s.obs[i].obs_idx1)].push_back(i);
    }

    SolveConfigV2 tcfg = cfg;
    tcfg.enable_guard_c = false;
    tcfg.enable_runtime_stereo_verify = false;

    std::vector<bool> have_valid(static_cast<size_t>(max_k + 1), false);
    std::vector<bool> have_qual(static_cast<size_t>(max_k + 1), false);
    std::vector<Vec3d> omegas(static_cast<size_t>(max_k + 1));
    for (int k = 0; k <= max_k; ++k) {
        if (by_k[k].size() < 2u) continue;
        const double dt_k = s.obs[by_k[k][0]].dt_sec;
        if (!s.is_putt && dt_k >= 0.003512) continue;
        if (s.is_putt && dt_k > 0.020) continue;
        SolveResultV2 rk = detail::solve_obs_subset(s, by_k[k], tcfg, false, nullptr);
        if (rk.valid) {
            have_valid[k] = true;
            omegas[k] = rk.omega;
            if (rk.n_agree >= 2 && rk.score_margin >= 0.03) have_qual[k] = true;
        }
    }
    for (int k = 0; k < max_k; ++k) {
        if (have_valid[k] && have_valid[k + 1]) {
            Vec3d d{omegas[k].x - omegas[k + 1].x,
                    omegas[k].y - omegas[k + 1].y,
                    omegas[k].z - omegas[k + 1].z};
            const double drpm = norm3(d) * kRadPerSecToRpm;
            out.all_short_dt_diffs.push_back(drpm);
            if (have_qual[k] && have_qual[k + 1]) out.qualified_diffs.push_back(drpm);
        }
    }
    return out;
}

inline std::vector<double> compute_adjacent_temporal_diffs_rpm(const ShotPackV2& s,
                                                               const SolveConfigV2& cfg) {
    return compute_adjacent_temporal_diag(s, cfg).qualified_diffs;
}

}  // namespace v4_spin
}  // namespace golf_sim
