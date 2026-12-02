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


def detect_charuco_corners(
    gray_u8: np.ndarray,
    board: Any,
    detector: Any,
    min_corners: int = 12,
) -> Optional[Tuple[np.ndarray, np.ndarray]]:
    charuco_corners, charuco_ids, _, _ = detector.detectBoard(gray_u8)
    if charuco_corners is None or charuco_ids is None or len(charuco_ids) < min_corners:
        return None
    obj_pts, img_pts = board.matchImagePoints(charuco_corners, charuco_ids)
    if obj_pts is None or img_pts is None or len(obj_pts) < min_corners:
        return None
    return obj_pts.astype(np.float32), img_pts.astype(np.float32)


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
