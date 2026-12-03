#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""M5a Offline RAW12 ChArUco Intrinsics Calibrator (Rev 3.1 §7 D4).

Implements Hardware/Calibration/DISTORTION_PROCEDURE.md:
- Target: OpenCV DICT_5X5_250, 11x8 squares, 20 mm square / 15 mm marker, legacy_pattern=False.
- Native Mira220 sensor resolution: 1600x1400 (accepts packed Y12P raw frames or linear PNG/TIFF).
- Pose-disjoint train/holdout split (default 80/20): emits `status == "validated"` ONLY
  when pose-disjoint holdout reprojection RMS <= 0.50 native px; otherwise emits `status == "fitted"`
  so `v2_calibration_importer.py` refuses to import unvalidated intrinsics!
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import cv2
import numpy as np

MIRA220_WIDTH = 1600
MIRA220_HEIGHT = 1400
CHARUCO_SQUARES_X = 11
CHARUCO_SQUARES_Y = 8
CHARUCO_SQUARE_LEN_M = 0.020
CHARUCO_MARKER_LEN_M = 0.015
HOLDOUT_RMS_RELEASE_LIMIT_PX = 0.50
WORLD_3D_RMS_RELEASE_LIMIT_MM = 3.0
MIN_STEREO_BASELINE_M = 0.02

# Mapping from OpenCV ChArUco board coordinates (+X_b right across 11 cols,
# +Y_b down across 8 rows, +Z_b = +X_b x +Y_b into board) into PiTrac V2 world
# coordinates (+X target, +Y depth away from LM, +Z vertical up).
BOARD_TO_WORLD_ROTATIONS: Dict[str, np.ndarray] = {
    # Board standing upright facing LM (-Y_world), bottom edge level on mat,
    # left-to-right pointing toward target (+X_world):
    #   +X_b -> +X_world, +Y_b -> -Z_world, +Z_b -> +Y_world (det = +1)
    "vertical_facing_lm": np.array(
        [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]], dtype=np.float64
    ),
    # Board lying flat face-up on the level hitting mat, bottom edge closest to LM,
    # left-to-right pointing toward target (+X_world):
    #   +X_b -> +X_world, +Y_b -> -Y_world, +Z_b -> -Z_world (det = +1)
    "mat_flat": np.array(
        [[1.0, 0.0, 0.0], [0.0, -1.0, 0.0], [0.0, 0.0, -1.0]], dtype=np.float64
    ),
}


def unpack_y12p_to_u16(raw_bytes: bytes, width: int = MIRA220_WIDTH, height: int = MIRA220_HEIGHT,
                       stride_bytes: Optional[int] = None) -> np.ndarray:
    """Unpack V4L2_PIX_FMT_Y12P (packed 12-bit MIPI/CFE: 2 pixels per 3 bytes) to uint16."""
    row_bytes = (width * 3) // 2
    stride = stride_bytes if stride_bytes is not None else row_bytes
    expected_size = stride * height
    if len(raw_bytes) < expected_size:
        raise ValueError(f"RAW12 buffer too small: {len(raw_bytes)} < {expected_size}")
    buf = np.frombuffer(raw_bytes[:expected_size], dtype=np.uint8).reshape((height, stride))
    packed = buf[:, :row_bytes].reshape((height, width // 2, 3)).astype(np.uint16)
    p0 = (packed[:, :, 0] << 4) | (packed[:, :, 2] & 0x0F)
    p1 = (packed[:, :, 1] << 4) | ((packed[:, :, 2] >> 4) & 0x0F)
    out = np.empty((height, width), dtype=np.uint16)
    out[:, 0::2] = p0
    out[:, 1::2] = p1
    return out


def u16_to_linear_u8(img16: np.ndarray) -> np.ndarray:
    """Convert 12-bit linear sensor data (0..4095) to 8-bit grayscale for ChArUco detection."""
    if img16.dtype == np.uint8:
        return img16
    max_val = int(img16.max()) if img16.size else 4095
    if max_val <= 4095:
        return np.clip(img16 >> 4, 0, 255).astype(np.uint8)
    return np.clip(img16 >> 8, 0, 255).astype(np.uint8)


def create_v2_charuco_board() -> Tuple[Any, Any]:
    dictionary = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_5X5_250)
    board = cv2.aruco.CharucoBoard(
        (CHARUCO_SQUARES_X, CHARUCO_SQUARES_Y),
        CHARUCO_SQUARE_LEN_M,
        CHARUCO_MARKER_LEN_M,
        dictionary,
    )
    board.setLegacyPattern(False)
    detector = cv2.aruco.CharucoDetector(board)
    return board, detector


def detect_charuco_corners_with_ids(
    gray_u8: np.ndarray,
    board: Any,
    detector: Any,
    min_corners: int = 10,
) -> Optional[Tuple[np.ndarray, np.ndarray, np.ndarray]]:
    """Detect ChArUco corners returning (ids_1d, obj_pts_Nx3, img_pts_Nx2)."""
    charuco_corners, charuco_ids, _, _ = detector.detectBoard(gray_u8)
    if charuco_corners is None or charuco_ids is None or len(charuco_ids) < min_corners:
        return None
    obj_pts, img_pts = board.matchImagePoints(charuco_corners, charuco_ids)
    if obj_pts is None or img_pts is None or len(obj_pts) < min_corners:
        return None
    return (
        charuco_ids.reshape(-1).astype(np.int32),
        obj_pts.reshape(-1, 3).astype(np.float32),
        img_pts.reshape(-1, 2).astype(np.float32),
    )


def detect_charuco_corners(
    gray_u8: np.ndarray,
    board: Any,
    detector: Any,
    min_corners: int = 12,
) -> Optional[Tuple[np.ndarray, np.ndarray]]:
    found = detect_charuco_corners_with_ids(gray_u8, board, detector, min_corners=min_corners)
    if found is None:
        return None
    _, obj_pts, img_pts = found
    return obj_pts.reshape(-1, 1, 3), img_pts.reshape(-1, 1, 2)


def calibrate_with_pose_disjoint_holdout(
    frames_gray_u8: Sequence[np.ndarray],
    *,
    camera_role: str,
    physical_witness: Dict[str, Any],
    holdout_fraction: float = 0.20,
    min_train_frames: int = 8,
    min_holdout_frames: int = 3,
    holdout_rms_limit_px: float = HOLDOUT_RMS_RELEASE_LIMIT_PX,
) -> Dict[str, Any]:
    """Fit intrinsics on train poses and evaluate strictly on pose-disjoint holdout frames."""
    board, detector = create_v2_charuco_board()

    detections: List[Tuple[int, np.ndarray, np.ndarray]] = []
    image_size: Optional[Tuple[int, int]] = None
    for idx, img in enumerate(frames_gray_u8):
        if img.ndim != 2:
            img = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY)
        h, w = img.shape[:2]
        if image_size is None:
            image_size = (w, h)
        elif (w, h) != image_size:
            raise ValueError(f"Inconsistent frame geometry {(w, h)} vs {image_size}")
        found = detect_charuco_corners(img, board, detector)
        if found is not None:
            detections.append((idx, found[0], found[1]))

    if image_size is None or len(detections) < (min_train_frames + min_holdout_frames):
        raise ValueError(
            f"Insufficient valid ChArUco frames: found {len(detections)}, "
            f"need >= {min_train_frames + min_holdout_frames}"
        )

    # Deterministic pose-disjoint split (every Nth frame held out, never seen by calibrateCamera)
    n_holdout = max(min_holdout_frames, int(round(len(detections) * holdout_fraction)))
    step = max(2, len(detections) // n_holdout)
    holdout_indices = set(range(step - 1, len(detections), step))
    while len(holdout_indices) > n_holdout:
        holdout_indices.pop()
    while len(holdout_indices) < n_holdout:
        for k in range(len(detections)):
            if k not in holdout_indices:
                holdout_indices.add(k)
                break

    train_obj, train_img = [], []
    hold_obj, hold_img = [], []
    for k, (_, obj, img_p) in enumerate(detections):
        if k in holdout_indices:
            hold_obj.append(obj)
            hold_img.append(img_p)
        else:
            train_obj.append(obj)
            train_img.append(img_p)

    train_rms, k_mat, dist_coeffs, _, _ = cv2.calibrateCamera(
        train_obj, train_img, image_size, None, None
    )

    # Evaluate pose-disjoint holdout RMS via solvePnP per held-out frame
    sq_err_total = 0.0
    point_count = 0
    per_frame_rms: List[float] = []
    for obj, img_p in zip(hold_obj, hold_img):
        ok, rvec, tvec = cv2.solvePnP(obj, img_p, k_mat, dist_coeffs, flags=cv2.SOLVEPNP_ITERATIVE)
        if not ok:
            raise RuntimeError("solvePnP failed on pose-disjoint holdout frame")
        proj, _ = cv2.projectPoints(obj, rvec, tvec, k_mat, dist_coeffs)
        diff = proj.reshape(-1, 2) - img_p.reshape(-1, 2)
        sq = float(np.sum(diff * diff))
        sq_err_total += sq
        point_count += len(diff)
        per_frame_rms.append(math.sqrt(sq / len(diff)))

    holdout_rms_px = math.sqrt(sq_err_total / max(1, point_count))
    validated = holdout_rms_px <= holdout_rms_limit_px

    result = {
        "schema_version": "1.0",
        "status": "validated" if validated else "fitted",
        "camera_role": camera_role.upper(),
        "image_size": [int(image_size[0]), int(image_size[1])],
        "charuco_target": {
            "dictionary": "DICT_5X5_250",
            "squares_x": CHARUCO_SQUARES_X,
            "squares_y": CHARUCO_SQUARES_Y,
            "square_length_m": CHARUCO_SQUARE_LEN_M,
            "marker_length_m": CHARUCO_MARKER_LEN_M,
            "legacy_pattern": False,
        },
        "camera_matrix": [[float(v) for v in row] for row in k_mat.tolist()],
        "dist_coeffs": [float(v) for v in dist_coeffs.reshape(-1).tolist()],
        "train_fit": {
            "num_frames": len(train_obj),
            "rms_px": float(train_rms),
        },
        "holdout_validation": {
            "pose_disjoint": True,
            "num_frames": len(hold_obj),
            "rms_px": float(holdout_rms_px),
            "max_frame_rms_px": float(max(per_frame_rms)),
            "limit_px": float(holdout_rms_limit_px),
            "passed": bool(validated),
        },
        "physical_witness": dict(physical_witness),
        "generated_at": datetime.now(timezone.utc).isoformat(),
    }
    canonical = json.dumps(result, sort_keys=True).encode("utf-8")
    result["source_sha256"] = hashlib.sha256(canonical).hexdigest()
    return result


def _skew(v: np.ndarray) -> np.ndarray:
    x, y, z = float(v[0]), float(v[1]), float(v[2])
    return np.array([[0.0, -z, y], [z, 0.0, -x], [-y, x, 0.0]], dtype=np.float64)


def _sampson_distance_px(F: np.ndarray, uv0_ideal: np.ndarray, uv1_ideal: np.ndarray) -> np.ndarray:
    """Pixel-unit Sampson epipolar distance sqrt(d_Sampson^2) on Nx2 undistorted ideal pixels."""
    n = uv0_ideal.shape[0]
    x0 = np.concatenate([uv0_ideal, np.ones((n, 1), dtype=np.float64)], axis=1)
    x1 = np.concatenate([uv1_ideal, np.ones((n, 1), dtype=np.float64)], axis=1)
    Fx0 = (F @ x0.T).T
    Ftx1 = (F.T @ x1.T).T
    num = np.sum(x1 * Fx0, axis=1)
    denom = Fx0[:, 0] ** 2 + Fx0[:, 1] ** 2 + Ftx1[:, 0] ** 2 + Ftx1[:, 1] ** 2
    return np.abs(num) / np.sqrt(np.maximum(denom, 1e-18))


def _triangulate_cam0_points(
    uv0_dist: np.ndarray,
    uv1_dist: np.ndarray,
    K0: np.ndarray,
    D0: np.ndarray,
    K1: np.ndarray,
    D1: np.ndarray,
    R_10: np.ndarray,
    t_10: np.ndarray,
) -> np.ndarray:
    """Triangulate Nx2 distorted native pixel pairs into Nx3 CAM0 optical 3D points (meters)."""
    u0 = cv2.undistortPoints(uv0_dist.reshape(-1, 1, 2).astype(np.float64), K0, D0, P=K0).reshape(-1, 2)
    u1 = cv2.undistortPoints(uv1_dist.reshape(-1, 1, 2).astype(np.float64), K1, D1, P=K1).reshape(-1, 2)
    P0 = K0 @ np.hstack([np.eye(3, dtype=np.float64), np.zeros((3, 1), dtype=np.float64)])
    P1 = K1 @ np.hstack([R_10, t_10.reshape(3, 1)])
    pts4 = cv2.triangulatePoints(P0, P1, u0.T, u1.T)
    return (pts4[:3, :] / np.maximum(pts4[3:4, :], 1e-12)).T


def _kabsch_rigid_transform(src_pts: np.ndarray, dst_pts: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
    """Exact least-squares proper rigid transform (R, t) with det(R)=+1 minimizing ||R*src + t - dst||."""
    mu_s = np.mean(src_pts, axis=0)
    mu_d = np.mean(dst_pts, axis=0)
    S = src_pts - mu_s
    D = dst_pts - mu_d
    H = S.T @ D
    U, _, Vt = np.linalg.svd(H)
    R = Vt.T @ U.T
    if np.linalg.det(R) < 0.0:
        Vt[-1, :] *= -1.0
        R = Vt.T @ U.T
    t = mu_d - R @ mu_s
    return R, t


def _extract_common_stereo_corners(
    img0: np.ndarray,
    img1: np.ndarray,
    board: Any,
    detector: Any,
    min_common_corners: int = 10,
) -> Optional[Tuple[np.ndarray, np.ndarray, np.ndarray]]:
    """Find ChArUco corners visible in BOTH CAM0 and CAM1, matched strictly by corner ID."""
    if img0.ndim != 2:
        img0 = cv2.cvtColor(img0, cv2.COLOR_BGR2GRAY)
    if img1.ndim != 2:
        img1 = cv2.cvtColor(img1, cv2.COLOR_BGR2GRAY)
    d0 = detect_charuco_corners_with_ids(img0, board, detector, min_corners=min_common_corners)
    d1 = detect_charuco_corners_with_ids(img1, board, detector, min_corners=min_common_corners)
    if d0 is None or d1 is None:
        return None
    ids0, obj0, pts0 = d0
    ids1, _, pts1 = d1
    map0 = {int(cid): idx for idx, cid in enumerate(ids0)}
    map1 = {int(cid): idx for idx, cid in enumerate(ids1)}
    common = sorted(set(map0.keys()) & set(map1.keys()))
    if len(common) < min_common_corners:
        return None
    idx0 = [map0[c] for c in common]
    idx1 = [map1[c] for c in common]
    return (
        obj0[idx0].reshape(-1, 1, 3).astype(np.float32),
        pts0[idx0].reshape(-1, 1, 2).astype(np.float32),
        pts1[idx1].reshape(-1, 1, 2).astype(np.float32),
    )


def calibrate_stereo_extrinsics(
    pairs_gray_u8: Sequence[Tuple[np.ndarray, np.ndarray]],
    cam0_intrinsics: Dict[str, Any],
    cam1_intrinsics: Dict[str, Any],
    *,
    holdout_fraction: float = 0.25,
    min_train_pairs: int = 6,
    min_holdout_pairs: int = 3,
    min_common_corners: int = 10,
    holdout_rms_limit_px: float = HOLDOUT_RMS_RELEASE_LIMIT_PX,
) -> Dict[str, Any]:
    """Fit fixed-intrinsic stereo extrinsics (R_10, t_10) with pose-disjoint holdout validation."""
    if cam0_intrinsics.get("status") != "validated" or cam1_intrinsics.get("status") != "validated":
        raise ValueError("Both CAM0 and CAM1 intrinsics must have status=='validated' before stereo solve")

    K0 = np.asarray(cam0_intrinsics["camera_matrix"], dtype=np.float64)
    D0 = np.asarray(cam0_intrinsics["dist_coeffs"], dtype=np.float64).reshape(-1)
    K1 = np.asarray(cam1_intrinsics["camera_matrix"], dtype=np.float64)
    D1 = np.asarray(cam1_intrinsics["dist_coeffs"], dtype=np.float64).reshape(-1)

    board, detector = create_v2_charuco_board()
    matched_pairs: List[Tuple[int, np.ndarray, np.ndarray, np.ndarray]] = []
    image_size: Optional[Tuple[int, int]] = None

    for idx, (im0, im1) in enumerate(pairs_gray_u8):
        h0, w0 = im0.shape[:2]
        h1, w1 = im1.shape[:2]
        if (w0, h0) != (w1, h1):
            raise ValueError(f"Stereo pair {idx} size mismatch: CAM0 {(w0, h0)} vs CAM1 {(w1, h1)}")
        if image_size is None:
            image_size = (w0, h0)
        elif (w0, h0) != image_size:
            raise ValueError(f"Inconsistent stereo pair size {(w0, h0)} vs {image_size}")
        common = _extract_common_stereo_corners(im0, im1, board, detector, min_common_corners=min_common_corners)
        if common is not None:
            matched_pairs.append((idx, common[0], common[1], common[2]))

    if image_size is None or len(matched_pairs) < (min_train_pairs + min_holdout_pairs):
        raise ValueError(
            f"Insufficient valid stereo ChArUco pairs: found {len(matched_pairs)}, "
            f"need >= {min_train_pairs + min_holdout_pairs}"
        )

    # Deterministic pose-disjoint split
    n_hold = max(min_holdout_pairs, int(round(len(matched_pairs) * holdout_fraction)))
    n_hold = min(n_hold, len(matched_pairs) - min_train_pairs)
    step = max(2, len(matched_pairs) // n_hold)
    hold_set = set(range(step - 1, len(matched_pairs), step))
    while len(hold_set) > n_hold:
        hold_set.pop()
    while len(hold_set) < n_hold:
        for k in range(len(matched_pairs)):
            if k not in hold_set:
                hold_set.add(k)
                break

    tr_obj, tr_0, tr_1 = [], [], []
    ho_obj, ho_0, ho_1 = [], [], []
    for k, (_, obj, p0, p1) in enumerate(matched_pairs):
        if k in hold_set:
            ho_obj.append(obj)
            ho_0.append(p0)
            ho_1.append(p1)
        else:
            tr_obj.append(obj)
            tr_0.append(p0)
            tr_1.append(p1)

    train_rms, _, _, _, _, R_10, t_10, E_mat, F_cv = cv2.stereoCalibrate(
        tr_obj,
        tr_0,
        tr_1,
        K0,
        D0,
        K1,
        D1,
        image_size,
        criteria=(cv2.TERM_CRITERIA_EPS + cv2.TERM_CRITERIA_MAX_ITER, 100, 1e-6),
        flags=cv2.CALIB_FIX_INTRINSIC,
    )
    t_10_vec = t_10.reshape(3).astype(np.float64)
    baseline_m = float(np.linalg.norm(t_10_vec))

    # Fundamental matrix in ideal-pixel space for pixel-unit Sampson evaluation
    E_exact = _skew(t_10_vec) @ R_10
    F_ideal = np.linalg.inv(K1).T @ E_exact @ np.linalg.inv(K0)

    # Pose-disjoint holdout validation: triangulate held-out corners, reproject into both
    # native distorted views, evaluate Sampson epipolar distance, and measure 3D board metric scale!
    sq_reproj = 0.0
    n_reproj = 0
    sampson_all: List[float] = []
    metric_err_mm_all: List[float] = []
    zero_r = np.zeros(3, dtype=np.float64)
    zero_t = np.zeros(3, dtype=np.float64)
    rvec_10, _ = cv2.Rodrigues(R_10)

    for obj, p0, p1 in zip(ho_obj, ho_0, ho_1):
        uv0 = p0.reshape(-1, 2).astype(np.float64)
        uv1 = p1.reshape(-1, 2).astype(np.float64)
        pts_c0 = _triangulate_cam0_points(uv0, uv1, K0, D0, K1, D1, R_10, t_10_vec)

        proj0, _ = cv2.projectPoints(pts_c0, zero_r, zero_t, K0, D0)
        proj1, _ = cv2.projectPoints(pts_c0, rvec_10, t_10_vec, K1, D1)
        d0 = proj0.reshape(-1, 2) - uv0
        d1 = proj1.reshape(-1, 2) - uv1
        sq_reproj += float(np.sum(d0 * d0) + np.sum(d1 * d1))
        n_reproj += 2 * len(uv0)

        u0_id = cv2.undistortPoints(uv0.reshape(-1, 1, 2), K0, D0, P=K0).reshape(-1, 2)
        u1_id = cv2.undistortPoints(uv1.reshape(-1, 1, 2), K1, D1, P=K1).reshape(-1, 2)
        sampson_all.extend(_sampson_distance_px(F_ideal, u0_id, u1_id).tolist())

        # Metric 3D accuracy check: align triangulated corners to exact board coordinates via Kabsch
        obj3 = obj.reshape(-1, 3).astype(np.float64)
        R_fit, t_fit = _kabsch_rigid_transform(pts_c0, obj3)
        aligned = (R_fit @ pts_c0.T).T + t_fit
        errs_mm = np.linalg.norm(aligned - obj3, axis=1) * 1000.0
        metric_err_mm_all.extend(errs_mm.tolist())

    holdout_rms_px = math.sqrt(sq_reproj / max(1, n_reproj))
    holdout_sampson_rms_px = math.sqrt(float(np.mean(np.square(sampson_all)))) if sampson_all else float("inf")
    holdout_3d_rms_mm = math.sqrt(float(np.mean(np.square(metric_err_mm_all)))) if metric_err_mm_all else float("inf")
    passed = (holdout_rms_px <= holdout_rms_limit_px) and (baseline_m >= MIN_STEREO_BASELINE_M)

    return {
        "status": "validated" if passed else "fitted",
        "baseline_m": baseline_m,
        "R_10": [[float(v) for v in row] for row in R_10.tolist()],
        "t_10": [float(v) for v in t_10_vec.tolist()],
        "train_fit": {
            "num_pairs": len(tr_obj),
            "rms_px": float(train_rms),
        },
        "holdout_validation": {
            "pose_disjoint": True,
            "num_pairs": len(ho_obj),
            "rms_px": float(holdout_rms_px),
            "sampson_rms_px": float(holdout_sampson_rms_px),
            "metric_3d_rms_mm": float(holdout_3d_rms_mm),
            "limit_px": float(holdout_rms_limit_px),
            "passed": bool(passed),
        },
    }


def solve_world_registration(
    world_cam0_gray_u8: np.ndarray,
    world_cam1_gray_u8: Optional[np.ndarray],
    cam0_intrinsics: Dict[str, Any],
    cam1_intrinsics: Optional[Dict[str, Any]],
    R_10: np.ndarray,
    t_10: np.ndarray,
    *,
    board_placement: str = "vertical_facing_lm",
    origin_offset_world_m: Sequence[float] = (0.0, 0.0, 0.0),
    max_world_3d_rms_mm: float = WORLD_3D_RMS_RELEASE_LIMIT_MM,
    min_corners: int = 10,
) -> Dict[str, Any]:
    """Solve R_world_from_cam0 & t_world_cam0 from a leveled target-line ChArUco pose.

    When CAM1 also observes >= min_corners shared corners in the synchronized pair,
    triangulates 3D corners in CAM0 frame using (R_10, t_10) and fits an exact proper
    rigid Kabsch transform to the known board geometry, directly measuring 3D world
    registration accuracy against the <= 3.0 mm release criterion.
    """
    placement = board_placement.strip().lower()
    if placement not in BOARD_TO_WORLD_ROTATIONS:
        raise ValueError(
            f"Unsupported board_placement={board_placement!r}; expected one of {sorted(BOARD_TO_WORLD_ROTATIONS)}"
        )
    R_w_b = BOARD_TO_WORLD_ROTATIONS[placement]
    origin_shift = np.asarray(origin_offset_world_m, dtype=np.float64).reshape(3)
    # Place board center at world (0,0,0) + origin_offset_world_m so tee/center coordinates are natural
    board_center_m = np.array(
        [0.5 * CHARUCO_SQUARES_X * CHARUCO_SQUARE_LEN_M, 0.5 * CHARUCO_SQUARES_Y * CHARUCO_SQUARE_LEN_M, 0.0],
        dtype=np.float64,
    )

    K0 = np.asarray(cam0_intrinsics["camera_matrix"], dtype=np.float64)
    D0 = np.asarray(cam0_intrinsics["dist_coeffs"], dtype=np.float64).reshape(-1)
    board, detector = create_v2_charuco_board()

    method = "stereo_kabsch"
    common = None
    if world_cam1_gray_u8 is not None and cam1_intrinsics is not None:
        common = _extract_common_stereo_corners(
            world_cam0_gray_u8, world_cam1_gray_u8, board, detector, min_common_corners=min_corners
        )

    if common is not None and cam1_intrinsics is not None:
        obj_b, p0, p1 = common
        obj_b3 = obj_b.reshape(-1, 3).astype(np.float64)
        uv0 = p0.reshape(-1, 2).astype(np.float64)
        uv1 = p1.reshape(-1, 2).astype(np.float64)
        K1 = np.asarray(cam1_intrinsics["camera_matrix"], dtype=np.float64)
        D1 = np.asarray(cam1_intrinsics["dist_coeffs"], dtype=np.float64).reshape(-1)

        pts_c0 = _triangulate_cam0_points(uv0, uv1, K0, D0, K1, D1, R_10, t_10.reshape(3))
        pts_world_true = (R_w_b @ (obj_b3 - board_center_m).T).T + origin_shift
        R_w_c0, t_w_c0 = _kabsch_rigid_transform(pts_c0, pts_world_true)
        pts_world_est = (R_w_c0 @ pts_c0.T).T + t_w_c0
        errs_mm = np.linalg.norm(pts_world_est - pts_world_true, axis=1) * 1000.0
        rms_mm = math.sqrt(float(np.mean(np.square(errs_mm))))
        max_mm = float(np.max(errs_mm))
        n_corners = int(len(obj_b3))
    else:
        method = "cam0_pnp"
        if world_cam0_gray_u8.ndim != 2:
            world_cam0_gray_u8 = cv2.cvtColor(world_cam0_gray_u8, cv2.COLOR_BGR2GRAY)
        d0 = detect_charuco_corners_with_ids(world_cam0_gray_u8, board, detector, min_corners=min_corners)
        if d0 is None:
            raise ValueError(f"World-reference CAM0 image has fewer than {min_corners} ChArUco corners")
        _, obj_b3, uv0 = d0
        ok, rvec, tvec = cv2.solvePnP(
            obj_b3.reshape(-1, 1, 3), uv0.reshape(-1, 1, 2), K0, D0, flags=cv2.SOLVEPNP_ITERATIVE
        )
        if not ok:
            raise RuntimeError("solvePnP failed on world-reference CAM0 pose")
        R_c0_b, _ = cv2.Rodrigues(rvec)
        t_c0_b = tvec.reshape(3).astype(np.float64)
        # X_board = R_c0_b^T * (X_cam0 - t_c0_b)
        # X_world = R_w_b * (X_board - board_center_m) + origin_shift
        R_w_c0 = R_w_b @ R_c0_b.T
        t_w_c0 = -(R_w_c0 @ t_c0_b) - (R_w_b @ board_center_m) + origin_shift
        # Verify reprojection consistency in mm at board depth
        proj, _ = cv2.projectPoints(obj_b3, rvec, tvec, K0, D0)
        px_err = np.linalg.norm(proj.reshape(-1, 2) - uv0.reshape(-1, 2), axis=1)
        depth_m = float(np.mean(t_c0_b[2]))
        f_px = 0.5 * (float(K0[0, 0]) + float(K0[1, 1]))
        errs_mm = px_err * (abs(depth_m) / max(f_px, 1.0)) * 1000.0
        rms_mm = math.sqrt(float(np.mean(np.square(errs_mm))))
        max_mm = float(np.max(errs_mm))
        n_corners = int(len(obj_b3))

    passed = rms_mm <= max_world_3d_rms_mm
    return {
        "method": method,
        "board_placement": placement,
        "num_corners": n_corners,
        "R_world_from_cam0": [[float(v) for v in row] for row in R_w_c0.tolist()],
        "t_world_cam0": [float(v) for v in t_w_c0.tolist()],
        "world_3d_rms_mm": float(rms_mm),
        "world_3d_max_mm": float(max_mm),
        "limit_mm": float(max_world_3d_rms_mm),
        "passed": bool(passed),
    }


def calibrate_stereo_and_world(
    pairs_gray_u8: Sequence[Tuple[np.ndarray, np.ndarray]],
    world_pair_gray_u8: Tuple[np.ndarray, Optional[np.ndarray]],
    cam0_intrinsics: Dict[str, Any],
    cam1_intrinsics: Dict[str, Any],
    *,
    board_placement: str = "vertical_facing_lm",
    origin_offset_world_m: Sequence[float] = (0.0, 0.0, 0.0),
    holdout_rms_limit_px: float = HOLDOUT_RMS_RELEASE_LIMIT_PX,
    max_world_3d_rms_mm: float = WORLD_3D_RMS_RELEASE_LIMIT_MM,
) -> Dict[str, Any]:
    """Combined M6 stereo extrinsics + world-frame registration solver producing v4_rig_loader JSON."""
    stereo = calibrate_stereo_extrinsics(
        pairs_gray_u8,
        cam0_intrinsics,
        cam1_intrinsics,
        holdout_rms_limit_px=holdout_rms_limit_px,
    )
    R_10 = np.asarray(stereo["R_10"], dtype=np.float64)
    t_10 = np.asarray(stereo["t_10"], dtype=np.float64)
    world = solve_world_registration(
        world_pair_gray_u8[0],
        world_pair_gray_u8[1],
        cam0_intrinsics,
        cam1_intrinsics,
        R_10,
        t_10,
        board_placement=board_placement,
        origin_offset_world_m=origin_offset_world_m,
        max_world_3d_rms_mm=max_world_3d_rms_mm,
    )
    both_ok = (stereo["status"] == "validated") and bool(world["passed"])
    result = {
        "schema_version": "1.0",
        "status": "validated" if both_ok else "fitted",
        "baseline_m": stereo["baseline_m"],
        "holdout_rms_px": stereo["holdout_validation"]["rms_px"],
        "sampson_rms_px": stereo["holdout_validation"]["sampson_rms_px"],
        "world_3d_rms_mm": world["world_3d_rms_mm"],
        "world_3d_max_mm": world["world_3d_max_mm"],
        "board_placement": world["board_placement"],
        "world_method": world["method"],
        "R_10": stereo["R_10"],
        "t_10": stereo["t_10"],
        "R_world_from_cam0": world["R_world_from_cam0"],
        "t_world_cam0": world["t_world_cam0"],
        "stereo_train_fit": stereo["train_fit"],
        "stereo_holdout_validation": stereo["holdout_validation"],
        "world_registration": world,
        "cam0_witness": dict(cam0_intrinsics.get("physical_witness", {})),
        "cam1_witness": dict(cam1_intrinsics.get("physical_witness", {})),
        "generated_at": datetime.now(timezone.utc).isoformat(),
    }
    canonical = json.dumps(result, sort_keys=True).encode("utf-8")
    result["source_sha256"] = hashlib.sha256(canonical).hexdigest()
    return result


def main() -> int:
    ap = argparse.ArgumentParser(description="Board v4 M5a offline RAW12 ChArUco calibrator")
    ap.add_argument("--input-dir", required=True, help="Directory of .raw (Y12P) or .png frames")
    ap.add_argument("--camera-role", required=True, choices=["CAM0", "CAM1"])
    ap.add_argument("--i2c-bus", required=True, type=int)
    ap.add_argument("--module-id", required=True)
    ap.add_argument("--lens-id", required=True)
    ap.add_argument("--focus-mark", default="")
    ap.add_argument("--output", required=True, help="Output result.json path")
    args = ap.parse_args()

    in_dir = Path(args.input_dir)
    frames: List[np.ndarray] = []
    for p in sorted(in_dir.iterdir()):
        if p.suffix.lower() in (".raw", ".raw12", ".y12p"):
            frames.append(u16_to_linear_u8(unpack_y12p_to_u16(p.read_bytes())))
        elif p.suffix.lower() in (".png", ".tif", ".tiff"):
            img = cv2.imread(str(p), cv2.IMREAD_UNCHANGED)
            if img is not None:
                frames.append(u16_to_linear_u8(img))

    res = calibrate_with_pose_disjoint_holdout(
        frames,
        camera_role=args.camera_role,
        physical_witness={
            "i2c_bus": args.i2c_bus,
            "module_id": args.module_id,
            "lens_id": args.lens_id,
            "focus_mark": args.focus_mark,
        },
    )
    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(res, indent=2), encoding="utf-8")
    print(f"Wrote {out_path} (status={res['status']}, holdout_rms_px={res['holdout_validation']['rms_px']:.4f})")
    return 0 if res["status"] == "validated" else 2


if __name__ == "__main__":
    raise SystemExit(main())
