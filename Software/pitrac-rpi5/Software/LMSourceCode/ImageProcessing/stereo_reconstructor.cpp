/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "stereo_reconstructor.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace golf_sim::v4 {

namespace {

constexpr double kPi = 3.14159265358979323846;

Mat3d Skew(const Vec3d& t) {
    return {{
        {0.0, -t[2], t[1]},
        {t[2], 0.0, -t[0]},
        {-t[1], t[0], 0.0},
    }};
}

// Smallest-eigenvalue unit eigenvector of symmetric 4x4 matrix A^T A via cyclic Jacobi.
std::array<double, 4> SmallestEigenvector4x4(std::array<std::array<double, 4>, 4> M) {
    std::array<std::array<double, 4>, 4> V{};
    for (int i = 0; i < 4; ++i) V[i][i] = 1.0;

    for (int sweep = 0; sweep < 40; ++sweep) {
        double off = 0.0;
        for (int p = 0; p < 4; ++p) {
            for (int q = p + 1; q < 4; ++q) {
                off += std::abs(M[p][q]);
            }
        }
        if (off < 1e-15) break;

        for (int p = 0; p < 4; ++p) {
            for (int q = p + 1; q < 4; ++q) {
                const double apq = M[p][q];
                if (std::abs(apq) < 1e-18) continue;
                const double tau = (M[q][q] - M[p][p]) / (2.0 * apq);
                const double t = (tau >= 0.0)
                    ? (1.0 / (tau + std::sqrt(1.0 + tau * tau)))
                    : (-1.0 / (-tau + std::sqrt(1.0 + tau * tau)));
                const double c = 1.0 / std::sqrt(1.0 + t * t);
                const double s = t * c;

                const double app = M[p][p] - t * apq;
                const double aqq = M[q][q] + t * apq;
                M[p][p] = app;
                M[q][q] = aqq;
                M[p][q] = M[q][p] = 0.0;

                for (int r = 0; r < 4; ++r) {
                    if (r == p || r == q) continue;
                    const double arp = M[r][p];
                    const double arq = M[r][q];
                    M[r][p] = M[p][r] = c * arp - s * arq;
                    M[r][q] = M[q][r] = s * arp + c * arq;
                }
                for (int r = 0; r < 4; ++r) {
                    const double vrp = V[r][p];
                    const double vrq = V[r][q];
                    V[r][p] = c * vrp - s * vrq;
                    V[r][q] = s * vrp + c * vrq;
                }
            }
        }
    }

    int min_idx = 0;
    double min_val = M[0][0];
    for (int i = 1; i < 4; ++i) {
        if (M[i][i] < min_val) {
            min_val = M[i][i];
            min_idx = i;
        }
    }
    return {V[0][min_idx], V[1][min_idx], V[2][min_idx], V[3][min_idx]};
}

// Linear DLT triangulation from two 3x4 projection matrices P0, P1 and 2D observations (x0, y0), (x1, y1).
bool TriangulateDLT(
    const std::array<std::array<double, 4>, 3>& P0,
    const std::array<std::array<double, 4>, 3>& P1,
    const Vec2d& pt0,
    const Vec2d& pt1,
    Vec3d& X_out) {

    std::array<std::array<double, 4>, 4> A{};
    for (int j = 0; j < 4; ++j) {
        A[0][j] = pt0[0] * P0[2][j] - P0[0][j];
        A[1][j] = pt0[1] * P0[2][j] - P0[1][j];
        A[2][j] = pt1[0] * P1[2][j] - P1[0][j];
        A[3][j] = pt1[1] * P1[2][j] - P1[1][j];
    }
    // Row-normalize for numerical conditioning (critical for K[R|t] ideal-pixel path!)
    for (int r = 0; r < 4; ++r) {
        double nrm = 0.0;
        for (int j = 0; j < 4; ++j) nrm += A[r][j] * A[r][j];
        nrm = std::sqrt(nrm);
        if (nrm > 1e-15) {
            for (int j = 0; j < 4; ++j) A[r][j] /= nrm;
        }
    }

    std::array<std::array<double, 4>, 4> AtA{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) s += A[k][i] * A[k][j];
            AtA[i][j] = s;
        }
    }

    const auto h = SmallestEigenvector4x4(AtA);
    if (std::abs(h[3]) < 1e-12) return false;
    X_out = {h[0] / h[3], h[1] / h[3], h[2] / h[3]};
    return true;
}

std::array<std::array<double, 4>, 3> BuildProjMat(const Mat3d& K, const Mat3d& R, const Vec3d& t) {
    const Mat3d KR = MatMul(K, R);
    const Vec3d Kt = MatMulVec(K, t);
    std::array<std::array<double, 4>, 3> P{};
    for (int r = 0; r < 3; ++r) {
        P[r][0] = KR[r][0];
        P[r][1] = KR[r][1];
        P[r][2] = KR[r][2];
        P[r][3] = Kt[r];
    }
    return P;
}

}  // namespace

Vec3d MatMulVec(const Mat3d& M, const Vec3d& v) {
    return {
        M[0][0] * v[0] + M[0][1] * v[1] + M[0][2] * v[2],
        M[1][0] * v[0] + M[1][1] * v[1] + M[1][2] * v[2],
        M[2][0] * v[0] + M[2][1] * v[1] + M[2][2] * v[2],
    };
}

Mat3d MatMul(const Mat3d& A, const Mat3d& B) {
    Mat3d C{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            double s = 0.0;
            for (int k = 0; k < 3; ++k) s += A[i][k] * B[k][j];
            C[i][j] = s;
        }
    }
    return C;
}

Mat3d MatTranspose(const Mat3d& A) {
    return {{
        {A[0][0], A[1][0], A[2][0]},
        {A[0][1], A[1][1], A[2][1]},
        {A[0][2], A[1][2], A[2][2]},
    }};
}

double VecDot(const Vec3d& a, const Vec3d& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

Vec3d VecCross(const Vec3d& a, const Vec3d& b) {
    return {
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    };
}

double VecNorm(const Vec3d& v) {
    return std::sqrt(VecDot(v, v));
}

Vec3d VecNormalize(const Vec3d& v) {
    const double n = VecNorm(v);
    if (n <= 1e-15) return {0.0, 0.0, 0.0};
    return {v[0] / n, v[1] / n, v[2] / n};
}

Mat3d CameraIntrinsics::K() const {
    return {{
        {fx, 0.0, cx},
        {0.0, fy, cy},
        {0.0, 0.0, 1.0},
    }};
}

Mat3d CameraIntrinsics::KInv() const {
    return {{
        {1.0 / fx, 0.0, -cx / fx},
        {0.0, 1.0 / fy, -cy / fy},
        {0.0, 0.0, 1.0},
    }};
}

Mat3d StereoRigCalibration::EssentialMatrix() const {
    return MatMul(Skew(t_10), R_10);
}

Mat3d StereoRigCalibration::FundamentalMatrix() const {
    const Mat3d E = EssentialMatrix();
    return MatMul(MatMul(MatTranspose(cam1.KInv()), E), cam0.KInv());
}

Vec2d DisplayRotated180ToNative(const Vec2d& uv_display, int width, int height) {
    return {
        static_cast<double>(width - 1) - uv_display[0],
        static_cast<double>(height - 1) - uv_display[1],
    };
}

Vec2d ProjectDistortedPixel(const CameraIntrinsics& cam, const Vec3d& p_cam) {
    const double x = p_cam[0] / p_cam[2];
    const double y = p_cam[1] / p_cam[2];
    const double r2 = x * x + y * y;
    const double r4 = r2 * r2;
    const double r6 = r4 * r2;
    const double k1 = cam.dist[0], k2 = cam.dist[1], p1 = cam.dist[2], p2 = cam.dist[3], k3 = cam.dist[4];
    const double radial = 1.0 + k1 * r2 + k2 * r4 + k3 * r6;
    const double xd = x * radial + 2.0 * p1 * x * y + p2 * (r2 + 2.0 * x * x);
    const double yd = y * radial + p1 * (r2 + 2.0 * y * y) + 2.0 * p2 * x * y;
    return {cam.fx * xd + cam.cx, cam.fy * yd + cam.cy};
}

Vec2d UndistortToNormalized(const CameraIntrinsics& cam, const Vec2d& uv_native) {
    const double xd = (uv_native[0] - cam.cx) / cam.fx;
    const double yd = (uv_native[1] - cam.cy) / cam.fy;
    const double k1 = cam.dist[0], k2 = cam.dist[1], p1 = cam.dist[2], p2 = cam.dist[3], k3 = cam.dist[4];

    double x = xd;
    double y = yd;
    for (int it = 0; it < 20; ++it) {
        const double r2 = x * x + y * y;
        const double r4 = r2 * r2;
        const double r6 = r4 * r2;
        const double icdist = 1.0 / (1.0 + k1 * r2 + k2 * r4 + k3 * r6);
        const double dx = 2.0 * p1 * x * y + p2 * (r2 + 2.0 * x * x);
        const double dy = p1 * (r2 + 2.0 * y * y) + 2.0 * p2 * x * y;
        const double nx = (xd - dx) * icdist;
        const double ny = (yd - dy) * icdist;
        if (std::hypot(nx - x, ny - y) < 1e-12) {
            x = nx;
            y = ny;
            break;
        }
        x = nx;
        y = ny;
    }
    return {x, y};
}

Vec2d UndistortToIdealPixel(const CameraIntrinsics& cam, const Vec2d& uv_native) {
    const Vec2d n = UndistortToNormalized(cam, uv_native);
    return {cam.fx * n[0] + cam.cx, cam.fy * n[1] + cam.cy};
}

double ComputeSampsonDistancePx(const Mat3d& F, const Vec2d& uv0_ideal, const Vec2d& uv1_ideal) {
    const Vec3d x0 = {uv0_ideal[0], uv0_ideal[1], 1.0};
    const Vec3d x1 = {uv1_ideal[0], uv1_ideal[1], 1.0};
    const Vec3d Fx0 = MatMulVec(F, x0);
    const Vec3d Ftx1 = MatMulVec(MatTranspose(F), x1);
    const double num = VecDot(x1, Fx0);
    const double denom = Fx0[0] * Fx0[0] + Fx0[1] * Fx0[1] + Ftx1[0] * Ftx1[0] + Ftx1[1] * Ftx1[1];
    if (denom <= 1e-18) return std::numeric_limits<double>::infinity();
    return std::sqrt((num * num) / denom);
}

TriangulatedPoint TriangulateStereoPoint(
    const StereoRigCalibration& rig,
    const Vec2d& uv0_native,
    const Vec2d& uv1_native,
    TriangulationMode mode,
    double max_sampson_px,
    double max_reproj_px) {

    TriangulatedPoint out{};
    const Vec2d n0 = UndistortToNormalized(rig.cam0, uv0_native);
    const Vec2d n1 = UndistortToNormalized(rig.cam1, uv1_native);
    const Vec2d id0 = {rig.cam0.fx * n0[0] + rig.cam0.cx, rig.cam0.fy * n0[1] + rig.cam0.cy};
    const Vec2d id1 = {rig.cam1.fx * n1[0] + rig.cam1.cx, rig.cam1.fy * n1[1] + rig.cam1.cy};

    // Pixel-unit Sampson epipolar check evaluated strictly in ideal-pixel space with F!
    const Mat3d F = rig.FundamentalMatrix();
    out.sampson_px = ComputeSampsonDistancePx(F, id0, id1);
    if (!std::isfinite(out.sampson_px) || out.sampson_px > max_sampson_px) {
        out.reason = "Epipolar Sampson residual exceeds pixel gate";
        return out;
    }

    static constexpr Mat3d kEye = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    static constexpr Vec3d kZero = {0.0, 0.0, 0.0};

    Vec3d X_cam0{};
    bool ok = false;
    if (mode == TriangulationMode::kNormalizedRay) {
        // Consistent pairing #1: normalized rays (x_n, y_n, 1) with [R|t]
        const auto P0 = BuildProjMat(kEye, kEye, kZero);
        const auto P1 = BuildProjMat(kEye, rig.R_10, rig.t_10);
        ok = TriangulateDLT(P0, P1, n0, n1, X_cam0);
    } else {
        // Consistent pairing #2: ideal pixels (u, v, 1) with K[R|t]
        const auto P0 = BuildProjMat(rig.cam0.K(), kEye, kZero);
        const auto P1 = BuildProjMat(rig.cam1.K(), rig.R_10, rig.t_10);
        ok = TriangulateDLT(P0, P1, id0, id1, X_cam0);
    }
    if (!ok) {
        out.reason = "DLT triangulation degenerate (point at infinity)";
        return out;
    }

    const Vec3d R_X0 = MatMulVec(rig.R_10, X_cam0);
    const Vec3d X_cam1 = {R_X0[0] + rig.t_10[0], R_X0[1] + rig.t_10[1], R_X0[2] + rig.t_10[2]};

    // Enforce positive depth in BOTH cameras!
    if (X_cam0[2] <= 1e-4 || X_cam1[2] <= 1e-4) {
        out.reason = "Negative or zero depth in one or both cameras";
        return out;
    }

    const Vec2d proj0 = ProjectDistortedPixel(rig.cam0, X_cam0);
    const Vec2d proj1 = ProjectDistortedPixel(rig.cam1, X_cam1);
    out.reproj_cam0_px = std::hypot(proj0[0] - uv0_native[0], proj0[1] - uv0_native[1]);
    out.reproj_cam1_px = std::hypot(proj1[0] - uv1_native[0], proj1[1] - uv1_native[1]);

    if (out.reproj_cam0_px > max_reproj_px || out.reproj_cam1_px > max_reproj_px) {
        out.reason = "2D reprojection residual exceeds gate";
        return out;
    }

    out.point_cam0_m = X_cam0;
    out.point_cam1_m = X_cam1;
    const Vec3d rw = MatMulVec(rig.R_world_from_cam0, X_cam0);
    out.point_world_m = {
        rw[0] + rig.t_world_cam0[0],
        rw[1] + rig.t_world_cam0[1],
        rw[2] + rig.t_world_cam0[2],
    };
    out.valid = true;
    return out;
}

MonocularStage1Estimate ReconstructMonocularStage1(
    const CameraIntrinsics& cam0,
    const Mat3d& R_world_from_cam0,
    const Vec3d& t_world_cam0,
    const std::vector<Vec2d>& uv0_native_obs,
    const std::vector<double>& rel_dt_us,
    double nominal_flight_plane_y_m,
    double gravity_mps2) {

    MonocularStage1Estimate out{};
    out.mode = ReconstructionMode::kMonoEstimate;
    out.hla_valid = false;
    out.hla_deg = std::nullopt;  // NEVER fabricate HLA = 0.0 on a constant-Y plane!

    if (uv0_native_obs.size() < 2 || uv0_native_obs.size() != rel_dt_us.size()) {
        out.reason = "Need >= 2 monocular observations with matching timestamps";
        return out;
    }
    if (!std::isfinite(cam0.fx) || !std::isfinite(cam0.fy) || cam0.fx <= 0.0 || cam0.fy <= 0.0) {
        out.reason = "Invalid CAM0 intrinsics for monocular estimate";
        return out;
    }
    if (!std::isfinite(t_world_cam0[0]) || !std::isfinite(t_world_cam0[1]) || !std::isfinite(t_world_cam0[2]) ||
        VecNorm(t_world_cam0) < 1e-4) {
        out.reason = "Zero or invalid CAM0 world origin (camera pose unconfigured)";
        return out;
    }
    if (!std::isfinite(nominal_flight_plane_y_m) || std::abs(nominal_flight_plane_y_m - t_world_cam0[1]) < 1e-3) {
        out.reason = "CAM0 lies on nominal flight plane (degenerate monocular intersection)";
        return out;
    }

    std::vector<Vec3d> pts_world;
    pts_world.reserve(uv0_native_obs.size());
    for (const auto& uv : uv0_native_obs) {
        const Vec2d n = UndistortToNormalized(cam0, uv);
        const Vec3d ray_world = MatMulVec(R_world_from_cam0, {n[0], n[1], 1.0});
        if (std::abs(ray_world[1]) < 1e-6) {
            out.reason = "Camera ray parallel to nominal flight plane";
            return out;
        }
        const double lam = (nominal_flight_plane_y_m - t_world_cam0[1]) / ray_world[1];
        if (lam <= 1e-4) {
            out.reason = "Plane intersection behind camera";
            return out;
        }
        pts_world.push_back({
            t_world_cam0[0] + lam * ray_world[0],
            nominal_flight_plane_y_m,
            t_world_cam0[2] + lam * ray_world[2],
        });
    }

    // Fit (vx, vz) in constant-Y plane with gravity
    const size_t n = pts_world.size();
    double sum_t = 0.0, sum_tt = 0.0, sum_x = 0.0, sum_tx = 0.0, sum_z = 0.0, sum_tz = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double t = rel_dt_us[i] * 1e-6;
        const double z_corr = pts_world[i][2] + 0.5 * gravity_mps2 * t * t;
        sum_t += t;
        sum_tt += t * t;
        sum_x += pts_world[i][0];
        sum_tx += t * pts_world[i][0];
        sum_z += z_corr;
        sum_tz += t * z_corr;
    }
    const double dn = static_cast<double>(n);
    const double det = dn * sum_tt - sum_t * sum_t;
    if (det <= 1e-18) {
        out.reason = "Degenerate timestamps in monocular estimate";
        return out;
    }
    const double vx = (dn * sum_tx - sum_t * sum_x) / det;
    const double vz = (dn * sum_tz - sum_t * sum_z) / det;

    out.valid = true;
    out.speed_valid = true;
    out.vla_valid = true;
    out.speed_mps = std::hypot(vx, vz);
    out.vla_deg = std::atan2(vz, std::abs(vx)) * (180.0 / kPi);
    // hla_valid remains FALSE and hla_deg remains std::nullopt!
    return out;
}

}  // namespace golf_sim::v4
