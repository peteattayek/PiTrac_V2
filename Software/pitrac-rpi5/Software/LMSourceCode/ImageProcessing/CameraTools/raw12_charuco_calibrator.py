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
    """Unpack V4L2_PIX_FMT_Y12P (packed 12-bit MIPI/CFE: 2 pixels per 3 bytes) to uint16.

    Honors explicit padded `stride_bytes` (>= width*3//2) and rejects unannotated
    oversize/padded buffers when `stride_bytes` is omitted so row padding can never
    silently shear the image.
    """
    if type(width) is not int or type(height) is not int or width <= 0 or height <= 0 or (width % 2) != 0:
        raise ValueError(f"Invalid Y12P geometry: width={width}, height={height}")
    row_bytes = (width * 3) // 2
    if stride_bytes is None:
        stride = row_bytes
        expected_size = stride * height
        if len(raw_bytes) != expected_size:
            raise ValueError(
                f"RAW12 buffer size {len(raw_bytes)} does not match tightly packed {width}x{height} "
                f"size {expected_size}; supply stride_bytes explicitly for padded Y12P frames"
            )
    else:
        if type(stride_bytes) is not int or stride_bytes < row_bytes:
            raise ValueError(f"Invalid Y12P stride_bytes={stride_bytes} (must be int >= {row_bytes})")
        stride = stride_bytes
        expected_size = stride * height
        if len(raw_bytes) < expected_size:
            raise ValueError(f"RAW12 buffer too small: {len(raw_bytes)} < {expected_size}")
        if len(raw_bytes) != expected_size:
            raise ValueError(
                f"RAW12 buffer size {len(raw_bytes)} != stride_bytes({stride}) * height({height}) = {expected_size}"
            )
    buf = np.frombuffer(raw_bytes[:expected_size], dtype=np.uint8).reshape((height, stride))
    packed = buf[:, :row_bytes].reshape((height, width // 2, 3)).astype(np.uint16)
    p0 = (packed[:, :, 0] << 4) | (packed[:, :, 2] & 0x0F)
    p1 = (packed[:, :, 1] << 4) | ((packed[:, :, 2] >> 4) & 0x0F)
    out = np.empty((height, width), dtype=np.uint16)
    out[:, 0::2] = p0
    out[:, 1::2] = p1
    return out


def write_y12p_with_sidecar(
    path: Path,
    raw_bytes: bytes,
    *,
    width: int = MIRA220_WIDTH,
    height: int = MIRA220_HEIGHT,
    stride_bytes: int,
) -> Path:
    """Write a Y12P raw frame alongside a JSON sidecar persisting geometry and stride_bytes."""
    row_bytes = (width * 3) // 2
    if type(stride_bytes) is not int or stride_bytes < row_bytes:
        raise ValueError(f"Invalid stride_bytes={stride_bytes} < {row_bytes}")
    if len(raw_bytes) != stride_bytes * height:
        raise ValueError(f"raw_bytes length {len(raw_bytes)} != stride_bytes*height ({stride_bytes * height})")
    path.write_bytes(raw_bytes)
    sidecar = path.with_name(path.name + ".json")
    sidecar.write_text(
        json.dumps(
            {
                "pixel_format": "Y12P",
                "width": int(width),
                "height": int(height),
                "stride_bytes": int(stride_bytes),
                "bytes_per_line": int(stride_bytes),
            },
            indent=2,
            sort_keys=True,
        ),
        encoding="utf-8",
    )
    return sidecar


def _read_y12p_sidecar_meta(path: Path) -> Tuple[int, int, Optional[int]]:
    """Read optional Y12P sidecar metadata (<file>.json or <stem>.json) for width/height/stride_bytes."""
    for cand in (path.with_name(path.name + ".json"), path.with_suffix(".json")):
        if not cand.is_file():
            continue
        meta = json.loads(cand.read_text(encoding="utf-8"))
        if not isinstance(meta, dict):
            raise ValueError(f"Malformed Y12P sidecar metadata in {cand}")
        w = meta.get("width", MIRA220_WIDTH)
        h = meta.get("height", MIRA220_HEIGHT)
        stride = meta.get("stride_bytes", meta.get("bytes_per_line"))
        if type(w) is not int or type(h) is not int or w <= 0 or h <= 0 or (w % 2) != 0:
            raise ValueError(f"Invalid width/height in Y12P sidecar {cand}")
        if stride is not None and (type(stride) is not int or stride < (w * 3) // 2):
            raise ValueError(f"Invalid stride_bytes in Y12P sidecar {cand}: {stride!r}")
        return w, h, stride
    return MIRA220_WIDTH, MIRA220_HEIGHT, None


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


def _validate_holdout_params(holdout_fraction: float, min_train: int, min_holdout: int) -> float:
    if (
        isinstance(holdout_fraction, bool)
        or not isinstance(holdout_fraction, (int, float))
        or not math.isfinite(float(holdout_fraction))
        or not (0.0 < float(holdout_fraction) < 1.0)
    ):
        raise ValueError(
            f"holdout_fraction must be a finite float strictly in (0, 1); got {holdout_fraction!r}"
        )
    if type(min_train) is not int or min_train < 3:
        raise ValueError(f"min_train must be an int >= 3; got {min_train!r}")
    if type(min_holdout) is not int or min_holdout < 1:
        raise ValueError(f"min_holdout must be an int >= 1; got {min_holdout!r}")
    return float(holdout_fraction)


def _corner_map_rms_diff_px(
    map_a: Dict[int, np.ndarray],
    map_b: Dict[int, np.ndarray],
    min_shared: int = 6,
) -> Optional[float]:
    shared = sorted(set(map_a.keys()) & set(map_b.keys()))
    if len(shared) < min_shared:
        return None
    pts_a = np.array([map_a[cid] for cid in shared], dtype=np.float64)
    pts_b = np.array([map_b[cid] for cid in shared], dtype=np.float64)
    diff = pts_a - pts_b
    return math.sqrt(float(np.mean(np.sum(diff * diff, axis=1))))


def _group_distinct_physical_poses(
    item_signatures: Sequence[Sequence[Dict[int, np.ndarray]]],
    pose_ids: Optional[Sequence[str]] = None,
    duplicate_rms_px: float = 3.0,
) -> List[List[int]]:
    """Group frame indices by physical pose ID and geometric duplicate equivalence.

    Guarantees:
    - Frames sharing the same explicit pose_id stay in the same physical pose group.
    - Geometrically duplicate/static-repeat frames (common ChArUco corner RMS shift <= 3.0 px
      in every view) are merged into the same physical pose group so identical captures can
      never leak across train and holdout sets or pass as distinct poses.
    """
    n = len(item_signatures)
    if n == 0:
        return []
    if pose_ids is not None:
        if len(pose_ids) != n:
            raise ValueError(f"pose_ids length {len(pose_ids)} does not match frame count {n}")
        for pid in pose_ids:
            if not isinstance(pid, str) or not pid.strip():
                raise ValueError(f"Invalid empty/non-string pose_id: {pid!r}")

    parent = list(range(n))

    def find(x: int) -> int:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(a: int, b: int) -> None:
        ra, rb = find(a), find(b)
        if ra != rb:
            if ra < rb:
                parent[rb] = ra
            else:
                parent[ra] = rb

    # 1. Union frames sharing an explicit physical pose ID.
    if pose_ids is not None:
        first_by_pid: Dict[str, int] = {}
        for i, raw_pid in enumerate(pose_ids):
            pid = raw_pid.strip()
            if pid in first_by_pid:
                union(first_by_pid[pid], i)
            else:
                first_by_pid[pid] = i

    # 2. Union geometrically duplicate frames across views so duplicate captures never
    #    cheat pose-disjoint holdout validation (e.g., 15 copies of the same static pose).
    for i in range(n):
        for j in range(i + 1, n):
            if find(i) == find(j):
                continue
            views_i = item_signatures[i]
            views_j = item_signatures[j]
            if len(views_i) != len(views_j):
                continue
            all_dup = True
            for ma, mb in zip(views_i, views_j):
                rms = _corner_map_rms_diff_px(ma, mb)
                if rms is None or rms > duplicate_rms_px:
                    all_dup = False
                    break
            if all_dup:
                union(i, j)

    groups_by_root: Dict[int, List[int]] = {}
    for i in range(n):
        groups_by_root.setdefault(find(i), []).append(i)
    return [groups_by_root[k] for k in sorted(groups_by_root.keys())]


def _partition_pose_groups(
    n_groups: int,
    holdout_fraction: float,
    min_train_groups: int,
    min_holdout_groups: int,
) -> set[int]:
    """Deterministically select pose-disjoint holdout group indices (bounded, never loops infinitely)."""
    frac = _validate_holdout_params(holdout_fraction, min_train_groups, min_holdout_groups)
    if n_groups < (min_train_groups + min_holdout_groups):
        raise ValueError(
            f"Insufficient distinct physical poses: found {n_groups}, "
            f"need >= {min_train_groups + min_holdout_groups} "
            f"({min_train_groups} train + {min_holdout_groups} holdout)"
        )
    n_holdout = max(min_holdout_groups, int(round(n_groups * frac)))
    n_holdout = min(n_holdout, n_groups - min_train_groups)
    step = max(2, n_groups // n_holdout)
    hold_groups = set(range(step - 1, n_groups, step))
    while len(hold_groups) > n_holdout:
        hold_groups.remove(max(hold_groups))
    for g in range(n_groups):
        if len(hold_groups) >= n_holdout:
            break
        if g not in hold_groups:
            hold_groups.add(g)
    return hold_groups


def _split_pose_groups(groups, ids, fraction, min_train, min_holdout):
    # The calibration package reserves Tnn for fit and Vnn for fresh holdout.
    if ids and all(p.strip()[:1] in ("T", "V") and p.strip()[1:].isdigit() for p in ids):
        held = set()
        for i, group in enumerate(groups):
            labels = {ids[k].strip()[0] for k in group}
            if len(labels) != 1:
                raise ValueError("One physical pose appears in both fit and holdout evidence")
            if labels == {"V"}:
                held.add(i)
        if len(held) < min_holdout or len(groups) - len(held) < min_train:
            raise ValueError("Insufficient distinct physical poses in declared fit/holdout splits")
        return held
    return _partition_pose_groups(len(groups), fraction, min_train, min_holdout)


def _require_observable_intrinsics(objects, images, size) -> None:
    """Zhang's planar constraints need five independent directions (scale is free).

    Translate/scale pixel coordinates and normalize each constraint before the SVD:
    raw pixel units or the arbitrary scale of a homography must not set the cutoff.
    Pure translations/repeats can reproject well while leaving focal length unobservable.
    """
    def product(x, y):
        a, b, c = x
        d, e, f = y
        return np.array([a*d, a*e+b*d, b*e, a*f+c*d, b*f+c*e, c*f])

    rows = []
    for obj, pixels in zip(objects, images):
        xy = (pixels.reshape(-1, 2) - np.asarray(size) / 2) / max(size)
        h, _ = cv2.findHomography(obj.reshape(-1, 3)[:, :2], xy)
        if h is None or not np.isfinite(h).all():
            raise ValueError("Degenerate calibration plane")
        x, y = h[:, 0], h[:, 1]
        for row in (product(x, y), product(x, x) - product(y, y)):
            rows.append(row / max(float(np.linalg.norm(row)), 1e-15))
    singular = np.linalg.svd(rows, compute_uv=False)
    if len(singular) < 5 or singular[4] <= 1e-3 * singular[0]:
        raise ValueError("Degenerate calibration poses: capture tilted boards about different axes")


def calibrate_with_pose_disjoint_holdout(
    frames_gray_u8: Sequence[np.ndarray],
    *,
    camera_role: str,
    physical_witness: Dict[str, Any],
    holdout_fraction: float = 0.20,
    min_train_frames: int = 8,
    min_holdout_frames: int = 3,
    holdout_rms_limit_px: float = HOLDOUT_RMS_RELEASE_LIMIT_PX,
    pose_ids: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """Fit intrinsics on train poses and evaluate strictly on pose-disjoint holdout poses."""
    _validate_holdout_params(holdout_fraction, min_train_frames, min_holdout_frames)
    if pose_ids is not None and len(pose_ids) != len(frames_gray_u8):
        raise ValueError(f"pose_ids length {len(pose_ids)} != frames count {len(frames_gray_u8)}")

    board, detector = create_v2_charuco_board()

    detections: List[Tuple[int, np.ndarray, np.ndarray]] = []
    signatures: List[List[Dict[int, np.ndarray]]] = []
    det_pose_ids: Optional[List[str]] = [] if pose_ids is not None else None
    image_size: Optional[Tuple[int, int]] = None
    for idx, img in enumerate(frames_gray_u8):
        if img.ndim != 2:
            img = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY)
        h, w = img.shape[:2]
        if image_size is None:
            image_size = (w, h)
        elif (w, h) != image_size:
            raise ValueError(f"Inconsistent frame geometry {(w, h)} vs {image_size}")
        found = detect_charuco_corners_with_ids(img, board, detector, min_corners=12)
        if found is not None:
            cids, obj_pts, img_pts = found
            detections.append((idx, obj_pts.reshape(-1, 1, 3), img_pts.reshape(-1, 1, 2)))
            signatures.append([{int(c): img_pts[k].astype(np.float64) for k, c in enumerate(cids)}])
            if det_pose_ids is not None and pose_ids is not None:
                det_pose_ids.append(pose_ids[idx])

    if image_size is None or len(detections) < (min_train_frames + min_holdout_frames):
        raise ValueError(
            f"Insufficient valid ChArUco frames: found {len(detections)}, "
            f"need >= {min_train_frames + min_holdout_frames}"
        )

    # Strictly partition by distinct physical pose ID / geometric pose cluster
    # (rejects duplicate/degenerate datasets such as 15 identical frames).
    pose_groups = _group_distinct_physical_poses(signatures, pose_ids=det_pose_ids)
    holdout_group_indices = _split_pose_groups(
        pose_groups, det_pose_ids, holdout_fraction, min_train_frames, min_holdout_frames
    )

    holdout_indices: set[int] = set()
    for g_idx in holdout_group_indices:
        holdout_indices.update(pose_groups[g_idx])

    train_obj, train_img = [], []
    hold_obj, hold_img = [], []
    for k, (_, obj, img_p) in enumerate(detections):
        if k in holdout_indices:
            hold_obj.append(obj)
            hold_img.append(img_p)
        else:
            train_obj.append(obj)
            train_img.append(img_p)

    _require_observable_intrinsics(train_obj, train_img, image_size)
    train_rms, k_mat, dist_coeffs, _, _ = cv2.calibrateCamera(
        train_obj, train_img, image_size, None, None
    )

    # Evaluate pose-disjoint holdout RMS via solvePnP per held-out frame
    sq_err_total = 0.0
    point_count = 0
    per_frame_rms: List[float] = []
    max_error_px = 0.0
    for obj, img_p in zip(hold_obj, hold_img):
        ok, rvec, tvec = cv2.solvePnP(obj, img_p, k_mat, dist_coeffs, flags=cv2.SOLVEPNP_ITERATIVE)
        if not ok:
            raise RuntimeError("solvePnP failed on pose-disjoint holdout frame")
        proj, _ = cv2.projectPoints(obj, rvec, tvec, k_mat, dist_coeffs)
        diff = proj.reshape(-1, 2) - img_p.reshape(-1, 2)
        sq = float(np.sum(diff * diff))
        sq_err_total += sq
        point_count += len(diff)
        max_error_px = max(max_error_px, float(np.max(np.linalg.norm(diff, axis=1))))
        per_frame_rms.append(math.sqrt(sq / len(diff)))

    holdout_rms_px = math.sqrt(sq_err_total / max(1, point_count))
    validated = math.isfinite(holdout_rms_px) and (holdout_rms_px <= holdout_rms_limit_px)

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
            **({"pose_ids": sorted({pid.strip() for k, pid in enumerate(det_pose_ids) if k not in holdout_indices})}
               if det_pose_ids else {}),
            "num_poses": len(pose_groups) - len(holdout_group_indices),
            "rms_px": float(train_rms),
        },
        "holdout_validation": {
            "pose_disjoint": True,
            "num_frames": len(hold_obj),
            **({"pose_ids": sorted({det_pose_ids[k].strip() for k in holdout_indices})} if det_pose_ids else {}),
            "num_poses": len(holdout_group_indices),
            "rms_px": float(holdout_rms_px),
            "max_frame_rms_px": float(max(per_frame_rms)),
            "max_error_px": max_error_px,
            "limit_px": float(holdout_rms_limit_px),
            "passed": bool(validated),
        },
        "distinct_poses": len(pose_groups),
        "physical_witness": dict(physical_witness),
        "generated_at": datetime.now(timezone.utc).isoformat(),
    }
    canonical = json.dumps(result, sort_keys=True).encode("utf-8")
    result["source_sha256"] = hashlib.sha256(canonical).hexdigest()
    return result


def export_distortion_result_v1(
    mono_result: Dict[str, Any],
    *,
    evidence: Optional[Dict[str, Any]] = None,
    schema_file: Optional[Path] = None,
) -> Dict[str, Any]:
    """Export a fitted distortion record only with the independent physical/fit evidence.

    ``evidence`` supplies the result-v1 sections (including the actual fit/holdout pose
    IDs, per-pose residuals, provenance and report paths). The quick solve alone is not
    a schema-v1 fit. Never invent IDs, report files, or target measurements to fill gaps.
    The default importer artifact remains independent of this optional archive format.
    """
    if not evidence:
        raise ValueError("A fitted result-v1 export requires measured session and fit evidence")
    import copy
    from jsonschema import Draft202012Validator, FormatChecker

    record = copy.deepcopy(evidence)
    witness = mono_result["physical_witness"]
    camera = record["camera"]
    if (camera["role"] != mono_result["camera_role"] or camera["image_size"] != mono_result["image_size"]
            or any(camera[k] != witness[k] for k in ("module_id", "lens_id"))):
        raise ValueError("Schema-v1 evidence refers to a different camera")
    train, hold = mono_result["train_fit"], mono_result["holdout_validation"]
    for section, result in (("fit", train), ("validation", hold)):
        if (record[section]["accepted_image_count"] != result["num_frames"]
                or len(record[section]["pose_ids"]) != result["num_poses"]
                or sorted(record[section]["pose_ids"]) != result.get("pose_ids")):
            raise ValueError(f"Schema-v1 {section} evidence does not match the solve")
    record["schema"] = "pitrac-camera-distortion-result-v1"
    record["status"] = "fitted"  # Never promote the archive to 'validated' from a quick solve.
    record["created_utc"] = mono_result["generated_at"]
    record["model"]["camera_matrix"] = mono_result["camera_matrix"]
    record["model"]["distortion_coefficients"] = mono_result["dist_coeffs"]
    record["fit"]["rms_native_px"] = train["rms_px"]
    record["validation"]["heldout_rms_native_px"] = hold["rms_px"]
    record["validation"]["heldout_max_native_px"] = hold["max_error_px"]
    if schema_file is None:
        schema_file = next((candidate for parent in Path(__file__).resolve().parents
                            if (candidate := parent / "Hardware/Calibration/schemas/result.schema.json").is_file()), None)
    if schema_file is None:
        raise ValueError("Cannot locate Hardware/Calibration/schemas/result.schema.json; specify --result-schema")
    schema = json.loads(schema_file.read_text(encoding="utf-8"))
    json.dumps(record, allow_nan=False)
    Draft202012Validator(schema, format_checker=FormatChecker()).validate(record)
    return record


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


def _dehomogenize_triangulated_points(
    pts4: np.ndarray,
    R_10: np.ndarray,
    t_10: np.ndarray,
) -> np.ndarray:
    """Divide 4xN homogeneous points by signed W (rejecting |W| < 1e-12) and enforce cheirality."""
    pts4_arr = np.asarray(pts4, dtype=np.float64)
    if pts4_arr.ndim != 2 or pts4_arr.shape[0] != 4 or pts4_arr.shape[1] == 0:
        raise ValueError(f"Expected 4xN homogeneous triangulation array, got shape {pts4_arr.shape}")
    if not np.all(np.isfinite(pts4_arr)):
        raise ValueError("Triangulated homogeneous coordinates contain NaN/Inf")
    w = pts4_arr[3, :]
    if np.any(np.abs(w) < 1e-12):
        raise ValueError("Degenerate triangulated homogeneous coordinate (|W| < 1e-12)")
    pts_c0 = (pts4_arr[:3, :] / w[np.newaxis, :]).T
    pts_c1 = (np.asarray(R_10, dtype=np.float64) @ pts_c0.T).T + np.asarray(t_10, dtype=np.float64).reshape(1, 3)
    if np.any(pts_c0[:, 2] <= 0.0) or np.any(pts_c1[:, 2] <= 0.0):
        raise ValueError("Triangulated 3D point has non-positive depth in CAM0 or CAM1")
    return pts_c0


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
    return _dehomogenize_triangulated_points(pts4, R_10, t_10)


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
) -> Optional[Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]]:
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
        np.asarray(common, dtype=np.int32),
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
    max_holdout_3d_rms_mm: float = WORLD_3D_RMS_RELEASE_LIMIT_MM,
    pose_ids: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """Fit fixed-intrinsic stereo extrinsics (R_10, t_10) with pose-disjoint holdout validation."""
    _validate_holdout_params(holdout_fraction, min_train_pairs, min_holdout_pairs)
    if pose_ids is not None and len(pose_ids) != len(pairs_gray_u8):
        raise ValueError(f"pose_ids length {len(pose_ids)} != stereo pair count {len(pairs_gray_u8)}")
    if cam0_intrinsics.get("status") != "validated" or cam1_intrinsics.get("status") != "validated":
        raise ValueError("Both CAM0 and CAM1 intrinsics must have status=='validated' before stereo solve")

    K0 = np.asarray(cam0_intrinsics["camera_matrix"], dtype=np.float64)
    D0 = np.asarray(cam0_intrinsics["dist_coeffs"], dtype=np.float64).reshape(-1)
    K1 = np.asarray(cam1_intrinsics["camera_matrix"], dtype=np.float64)
    D1 = np.asarray(cam1_intrinsics["dist_coeffs"], dtype=np.float64).reshape(-1)

    board, detector = create_v2_charuco_board()
    matched_pairs: List[Tuple[int, np.ndarray, np.ndarray, np.ndarray]] = []
    signatures: List[List[Dict[int, np.ndarray]]] = []
    matched_pose_ids: Optional[List[str]] = [] if pose_ids is not None else None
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
            cids, obj, p0, p1 = common
            matched_pairs.append((idx, obj, p0, p1))
            p0_2d = p0.reshape(-1, 2).astype(np.float64)
            p1_2d = p1.reshape(-1, 2).astype(np.float64)
            signatures.append([
                {int(c): p0_2d[k] for k, c in enumerate(cids)},
                {int(c): p1_2d[k] for k, c in enumerate(cids)},
            ])
            if matched_pose_ids is not None and pose_ids is not None:
                matched_pose_ids.append(pose_ids[idx])

    if image_size is None or len(matched_pairs) < (min_train_pairs + min_holdout_pairs):
        raise ValueError(
            f"Insufficient valid stereo ChArUco pairs: found {len(matched_pairs)}, "
            f"need >= {min_train_pairs + min_holdout_pairs}"
        )

    # Strictly partition by physical pose ID / geometric pose cluster
    pose_groups = _group_distinct_physical_poses(signatures, pose_ids=matched_pose_ids)
    hold_groups = _split_pose_groups(
        pose_groups, matched_pose_ids, holdout_fraction, min_train_pairs, min_holdout_pairs
    )
    hold_set: set[int] = set()
    for g_idx in hold_groups:
        hold_set.update(pose_groups[g_idx])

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
    passed = (
        math.isfinite(holdout_rms_px)
        and (holdout_rms_px <= holdout_rms_limit_px)
        and math.isfinite(holdout_3d_rms_mm)
        and (holdout_3d_rms_mm <= max_holdout_3d_rms_mm)
        and math.isfinite(baseline_m)
        and (baseline_m >= MIN_STEREO_BASELINE_M)
    )

    return {
        "status": "validated" if passed else "fitted",
        "baseline_m": baseline_m,
        "R_10": [[float(v) for v in row] for row in R_10.tolist()],
        "t_10": [float(v) for v in t_10_vec.tolist()],
        "distinct_poses": len(pose_groups),
        "train_fit": {
            "num_pairs": len(tr_obj),
            "num_poses": len(pose_groups) - len(hold_groups),
            "rms_px": float(train_rms),
        },
        "holdout_validation": {
            "pose_disjoint": True,
            "num_pairs": len(ho_obj),
            "num_poses": len(hold_groups),
            "rms_px": float(holdout_rms_px),
            "sampson_rms_px": float(holdout_sampson_rms_px),
            "metric_3d_rms_mm": float(holdout_3d_rms_mm),
            "limit_px": float(holdout_rms_limit_px),
            "limit_3d_rms_mm": float(max_holdout_3d_rms_mm),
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

    When only CAM0 observes the board, monocular PnP produces an explicitly PROVISIONAL
    pose (`provisional=True`, `passed=False`, `world_3d_rms_mm=None`) — never labeling
    scaled 2D pixel error as 3D world RMS or certifying `passed=True`.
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

    common = None
    if world_cam1_gray_u8 is not None and cam1_intrinsics is not None:
        common = _extract_common_stereo_corners(
            world_cam0_gray_u8, world_cam1_gray_u8, board, detector, min_common_corners=min_corners
        )

    if common is not None and cam1_intrinsics is not None:
        _, obj_b, p0, p1 = common
        obj_b3 = obj_b.reshape(-1, 3).astype(np.float64)
        uv0 = p0.reshape(-1, 2).astype(np.float64)
        uv1 = p1.reshape(-1, 2).astype(np.float64)
        K1 = np.asarray(cam1_intrinsics["camera_matrix"], dtype=np.float64)
        D1 = np.asarray(cam1_intrinsics["dist_coeffs"], dtype=np.float64).reshape(-1)

        pts_c0 = _triangulate_cam0_points(uv0, uv1, K0, D0, K1, D1, R_10, t_10.reshape(3))

        # Finding 16: Planar Kabsch requires non-degenerate rank-2 spread across BOTH board
        # directions (reject single-row / collinear corner sets that leave roll unconstrained!).
        xs = obj_b3[:, 0]
        ys = obj_b3[:, 1]
        n_cols = len(set(int(round(v / CHARUCO_SQUARE_LEN_M)) for v in xs.tolist()))
        n_rows = len(set(int(round(v / CHARUCO_SQUARE_LEN_M)) for v in ys.tolist()))
        x_span_m = float(np.max(xs) - np.min(xs)) if len(xs) else 0.0
        y_span_m = float(np.max(ys) - np.min(ys)) if len(ys) else 0.0
        obj_xy_centered = obj_b3[:, :2] - np.mean(obj_b3[:, :2], axis=0, keepdims=True)
        sv_board = np.linalg.svd(obj_xy_centered, compute_uv=False)
        sv_b0 = float(sv_board[0]) if len(sv_board) >= 1 else 0.0
        sv_b1 = float(sv_board[1]) if len(sv_board) >= 2 else 0.0
        c0_centered = pts_c0 - np.mean(pts_c0, axis=0, keepdims=True)
        sv_c0 = np.linalg.svd(c0_centered, compute_uv=False)
        sv_c1 = float(sv_c0[1]) if len(sv_c0) >= 2 else 0.0
        min_span_m = 2.0 * CHARUCO_SQUARE_LEN_M - 1e-6
        min_sv2_m = 0.03
        min_aspect = 0.15
        degenerate_reason = ""
        if n_cols < 2 or n_rows < 2 or x_span_m < min_span_m or y_span_m < min_span_m:
            degenerate_reason = (
                f"Degenerate world corners: need >=2 board rows & cols spanning >= {min_span_m*1000:.0f} mm "
                f"(got cols={n_cols} span_x={x_span_m*1000:.1f} mm, rows={n_rows} span_y={y_span_m*1000:.1f} mm)"
            )
        elif sv_b1 < min_sv2_m or (sv_b0 > 1e-12 and (sv_b1 / sv_b0) < min_aspect) or sv_c1 < min_sv2_m:
            degenerate_reason = (
                f"Degenerate rank-1 world corners (sv_board=[{sv_b0*1000:.1f}, {sv_b1*1000:.1f}] mm, "
                f"sv_c0_2={sv_c1*1000:.1f} mm)"
            )

        pts_world_true = (R_w_b @ (obj_b3 - board_center_m).T).T + origin_shift
        R_w_c0, t_w_c0 = _kabsch_rigid_transform(pts_c0, pts_world_true)
        pts_world_est = (R_w_c0 @ pts_c0.T).T + t_w_c0
        errs_mm = np.linalg.norm(pts_world_est - pts_world_true, axis=1) * 1000.0
        rms_mm = math.sqrt(float(np.mean(np.square(errs_mm))))
        max_mm = float(np.max(errs_mm))
        n_corners = int(len(obj_b3))
        if degenerate_reason:
            return {
                "method": "stereo_kabsch_degenerate",
                "provisional": True,
                "board_placement": placement,
                "num_corners": n_corners,
                "num_board_cols": n_cols,
                "num_board_rows": n_rows,
                "board_sv_m": [sv_b0, sv_b1],
                "triangulated_sv2_m": sv_c1,
                "R_world_from_cam0": [[float(v) for v in row] for row in R_w_c0.tolist()],
                "t_world_cam0": [float(v) for v in t_w_c0.tolist()],
                "world_3d_rms_mm": None,
                "world_3d_max_mm": None,
                "limit_mm": float(max_world_3d_rms_mm),
                "passed": False,
                "error": degenerate_reason,
            }
        passed = math.isfinite(rms_mm) and (rms_mm <= max_world_3d_rms_mm)
        return {
            "method": "stereo_kabsch",
            "provisional": False,
            "board_placement": placement,
            "num_corners": n_corners,
            "num_board_cols": n_cols,
            "num_board_rows": n_rows,
            "board_sv_m": [sv_b0, sv_b1],
            "triangulated_sv2_m": sv_c1,
            "R_world_from_cam0": [[float(v) for v in row] for row in R_w_c0.tolist()],
            "t_world_cam0": [float(v) for v in t_w_c0.tolist()],
            "world_3d_rms_mm": float(rms_mm),
            "world_3d_max_mm": float(max_mm),
            "limit_mm": float(max_world_3d_rms_mm),
            "passed": bool(passed),
        }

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
    R_w_c0 = R_w_b @ R_c0_b.T
    t_w_c0 = -(R_w_c0 @ t_c0_b) - (R_w_b @ board_center_m) + origin_shift

    proj, _ = cv2.projectPoints(obj_b3, rvec, tvec, K0, D0)
    px_err = np.linalg.norm(proj.reshape(-1, 2) - uv0.reshape(-1, 2), axis=1)
    reproj_rms_px = math.sqrt(float(np.mean(np.square(px_err))))
    reproj_max_px = float(np.max(px_err))
    return {
        "method": "cam0_pnp",
        "provisional": True,
        "board_placement": placement,
        "num_corners": int(len(obj_b3)),
        "R_world_from_cam0": [[float(v) for v in row] for row in R_w_c0.tolist()],
        "t_world_cam0": [float(v) for v in t_w_c0.tolist()],
        "world_3d_rms_mm": None,
        "world_3d_max_mm": None,
        "pnp_reproj_rms_px": float(reproj_rms_px),
        "pnp_reproj_max_px": float(reproj_max_px),
        "limit_mm": float(max_world_3d_rms_mm),
        "passed": False,
    }


def _mono_intrinsics_input_digest(role: str, intrinsics: Dict[str, Any]) -> str:
    """Compute a deterministic SHA-256 digest of a mono calibration's matrix, distortion, and physical witness."""
    witness = intrinsics.get("physical_witness")
    if not isinstance(witness, dict):
        raise ValueError(f"{role}: missing physical witness")
    bus = witness.get("i2c_bus")
    if isinstance(bus, str) and bus.isascii() and bus.isdecimal():
        bus = int(bus)
    module, lens, focus = witness.get("module_id"), witness.get("lens_id"), witness.get("focus_mark", "")
    if (type(bus) is not int or bus < 0 or not isinstance(focus, str)
            or not all(isinstance(v, str) and v.strip() for v in (module, lens))):
        raise ValueError(f"{role}: invalid physical witness")
    payload = {
        "camera_role": role.upper(),
        "camera_matrix": [[float(x) for x in row] for row in intrinsics["camera_matrix"]],
        "dist_coeffs": [float(x) for x in intrinsics["dist_coeffs"]],
        "physical_witness": {
            "i2c_bus": bus,
            "module_id": module,
            "lens_id": lens,
            "focus_mark": focus,
        },
    }
    return hashlib.sha256(json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")).hexdigest()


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
    pose_ids: Optional[Sequence[str]] = None,
) -> Dict[str, Any]:
    """Combined M6 stereo extrinsics + world-frame registration solver producing v4_rig_loader JSON."""
    c0_digest = _mono_intrinsics_input_digest("CAM0", cam0_intrinsics)
    c1_digest = _mono_intrinsics_input_digest("CAM1", cam1_intrinsics)
    stereo = calibrate_stereo_extrinsics(
        pairs_gray_u8,
        cam0_intrinsics,
        cam1_intrinsics,
        holdout_rms_limit_px=holdout_rms_limit_px,
        max_holdout_3d_rms_mm=max_world_3d_rms_mm,
        pose_ids=pose_ids,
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
    both_ok = (
        (stereo["status"] == "validated")
        and bool(world["passed"])
        and not bool(world.get("provisional", False))
    )
    c0_rev = str(cam0_intrinsics.get("calibration_revision") or "").strip()
    c1_rev = str(cam1_intrinsics.get("calibration_revision") or "").strip()
    result = {
        "schema_version": "1.0",
        "status": "validated" if both_ok else "fitted",
        "baseline_m": stereo["baseline_m"],
        "holdout_rms_px": stereo["holdout_validation"]["rms_px"],
        "sampson_rms_px": stereo["holdout_validation"]["sampson_rms_px"],
        "world_3d_rms_mm": world["world_3d_rms_mm"],
        "world_3d_max_mm": world["world_3d_max_mm"],
        "world_provisional": bool(world.get("provisional", False)),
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
        "cam0_intrinsics_sha256": c0_digest,
        "cam1_intrinsics_sha256": c1_digest,
        **({"cam0_calibration_revision": c0_rev} if c0_rev else {}),
        **({"cam1_calibration_revision": c1_rev} if c1_rev else {}),
        "generated_at": datetime.now(timezone.utc).isoformat(),
    }
    canonical = json.dumps(result, sort_keys=True).encode("utf-8")
    result["source_sha256"] = hashlib.sha256(canonical).hexdigest()
    return result


def recalibrate_world_only(
    existing_stereo: Dict[str, Any],
    world_pair_gray_u8: Tuple[np.ndarray, Optional[np.ndarray]],
    cam0_intrinsics: Dict[str, Any],
    cam1_intrinsics: Dict[str, Any],
    *,
    board_placement: str = "vertical_facing_lm",
    origin_offset_world_m: Sequence[float] = (0.0, 0.0, 0.0),
    max_world_3d_rms_mm: float = WORLD_3D_RMS_RELEASE_LIMIT_MM,
) -> Dict[str, Any]:
    """Re-solve ONLY (R_world_from_cam0, t_world_cam0) while preserving validated rigid (R_10, t_10)."""
    if not isinstance(existing_stereo, dict) or existing_stereo.get("status") != "validated":
        raise ValueError("recalibrate_world_only requires an active status=='validated' stereo record")
    if "R_10" not in existing_stereo or "t_10" not in existing_stereo:
        raise ValueError("existing_stereo missing rigid R_10 / t_10")
    c0_digest = _mono_intrinsics_input_digest("CAM0", cam0_intrinsics)
    c1_digest = _mono_intrinsics_input_digest("CAM1", cam1_intrinsics)
    for role, mono, digest in (("CAM0", cam0_intrinsics, c0_digest), ("CAM1", cam1_intrinsics, c1_digest)):
        if mono.get("status") != "validated" or mono.get("camera_role") != role:
            raise ValueError(f"{role}: expected validated intrinsics for this camera")
        old_digest = existing_stereo.get(f"{role.lower()}_intrinsics_sha256")
        old_rev = existing_stereo.get(f"{role.lower()}_calibration_revision")
        if (not old_digest and not old_rev) or (old_digest and old_digest != digest) or (
            old_rev and old_rev != mono.get("calibration_revision")
        ):
            raise ValueError(f"{role}: existing stereo is not bound to these intrinsics")
    R_10_list = [[float(v) for v in row] for row in existing_stereo["R_10"]]
    t_10_list = [float(v) for v in existing_stereo["t_10"]]
    R_10 = np.asarray(R_10_list, dtype=np.float64)
    t_10 = np.asarray(t_10_list, dtype=np.float64)
    if R_10.shape != (3, 3) or t_10.shape != (3,):
        raise ValueError("existing_stereo R_10/t_10 have invalid shapes")
    if (not np.isfinite(R_10).all() or not np.isfinite(t_10).all()
            or not np.allclose(R_10.T @ R_10, np.eye(3), atol=1e-3, rtol=0)
            or abs(np.linalg.det(R_10) - 1.0) > 1e-3 or np.linalg.norm(t_10) < MIN_STEREO_BASELINE_M):
        raise ValueError("existing_stereo requires a proper rigid rotation and valid baseline")

    holdout_val = existing_stereo.get("stereo_holdout_validation")
    if holdout_val is None:
        # The imported record keeps only the validated holdout summary.
        holdout_val = {
            "pose_disjoint": existing_stereo.get("pose_disjoint"),
            "rms_px": existing_stereo.get("holdout_rms_px"),
            "sampson_rms_px": existing_stereo.get("sampson_rms_px"),
        }
    if (not isinstance(holdout_val, dict) or holdout_val.get("pose_disjoint") is not True
            or holdout_val.get("passed", True) is not True):
        raise ValueError("existing_stereo requires validated pose-disjoint holdout evidence")
    holdout_rms_px = float(holdout_val["rms_px"])
    sampson_rms_px = float(holdout_val["sampson_rms_px"])
    if not (0 <= holdout_rms_px <= HOLDOUT_RMS_RELEASE_LIMIT_PX and 0 <= sampson_rms_px < math.inf):
        raise ValueError("Invalid stereo holdout metrics")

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
    world_ok = bool(world["passed"]) and not bool(world.get("provisional", False))
    c0_rev = str(cam0_intrinsics.get("calibration_revision") or "").strip()
    c1_rev = str(cam1_intrinsics.get("calibration_revision") or "").strip()

    baseline_m = float(existing_stereo.get("baseline_m", float(np.linalg.norm(t_10))))

    result: Dict[str, Any] = {
        "schema_version": "1.0",
        "status": "validated" if world_ok else "fitted",
        "world_only_recalibrated": True,
        "preserved_stereo_revision": str(existing_stereo.get("calibration_revision") or ""),
        "baseline_m": baseline_m,
        "holdout_rms_px": holdout_rms_px,
        "sampson_rms_px": sampson_rms_px,
        "world_3d_rms_mm": world["world_3d_rms_mm"],
        "world_3d_max_mm": world["world_3d_max_mm"],
        "world_provisional": bool(world.get("provisional", False)),
        "board_placement": world["board_placement"],
        "world_method": world["method"],
        "R_10": R_10_list,
        "t_10": t_10_list,
        "R_world_from_cam0": world["R_world_from_cam0"],
        "t_world_cam0": world["t_world_cam0"],
        "stereo_holdout_validation": dict(holdout_val),
        "world_registration": world,
        "cam0_witness": dict(cam0_intrinsics.get("physical_witness", {})),
        "cam1_witness": dict(cam1_intrinsics.get("physical_witness", {})),
        "cam0_intrinsics_sha256": c0_digest,
        "cam1_intrinsics_sha256": c1_digest,
        **({"cam0_calibration_revision": c0_rev} if c0_rev else {}),
        **({"cam1_calibration_revision": c1_rev} if c1_rev else {}),
        "generated_at": datetime.now(timezone.utc).isoformat(),
    }
    if isinstance(existing_stereo.get("stereo_train_fit"), dict):
        result["stereo_train_fit"] = dict(existing_stereo["stereo_train_fit"])
    canonical = json.dumps(result, sort_keys=True).encode("utf-8")
    result["source_sha256"] = hashlib.sha256(canonical).hexdigest()
    return result


def _load_frame_gray_u8(path: Path, *, stride_bytes: Optional[int] = None) -> Optional[np.ndarray]:
    ext = path.suffix.lower()
    if ext in (".raw", ".raw12", ".y12p"):
        w, h, sidecar_stride = _read_y12p_sidecar_meta(path)
        eff_stride = stride_bytes if stride_bytes is not None else sidecar_stride
        return u16_to_linear_u8(unpack_y12p_to_u16(path.read_bytes(), width=w, height=h, stride_bytes=eff_stride))
    if ext in (".png", ".tif", ".tiff"):
        img = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
        if img is not None:
            return u16_to_linear_u8(img)
    return None


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Board v4 M5a/M6 offline RAW12 ChArUco calibrator")
    ap.add_argument("--stereo", action="store_true", help="Run joint stereo extrinsics + world registration")
    ap.add_argument("--world-only", action="store_true", help="Re-solve ONLY world registration while preserving validated rigid (R_10, t_10)")
    ap.add_argument("--existing-stereo", help="Path to existing validated stereo JSON (--world-only mode)")
    ap.add_argument("--stride-bytes", type=int, default=None, help="Explicit Y12P row stride in bytes for padded .raw12 files")
    ap.add_argument("--pose-map", help="JSON object mapping each input filename to its physical pose ID (repeats share one ID)")
    # Mono mode arguments
    ap.add_argument("--input-dir", help="Directory of .raw/.raw12 (Y12P) or .png frames (mono mode)")
    ap.add_argument("--camera-role", choices=["CAM0", "CAM1"], help="Camera role (mono mode)")
    ap.add_argument("--i2c-bus", type=int, help="I2C bus number (mono mode)")
    ap.add_argument("--module-id", help="Physical camera module ID (mono mode)")
    ap.add_argument("--lens-id", help="Lens ID (mono mode)")
    ap.add_argument("--focus-mark", default="", help="Focus mark annotation (mono mode)")
    ap.add_argument("--schema-v1-output", help="Optional path to also write result.schema.json v1 adapter output (mono mode)")
    ap.add_argument("--result-schema", type=Path, help="Path to the canonical result.schema.json when installed outside the repository")
    ap.add_argument("--schema-v1-evidence", help="Measured result-v1 evidence sections for this fit (required with --schema-v1-output)")
    # Stereo + world mode arguments
    ap.add_argument("--cam0-dir", help="Directory of synchronized CAM0 frames (--stereo mode)")
    ap.add_argument("--cam1-dir", help="Directory of synchronized CAM1 frames (--stereo mode)")
    ap.add_argument("--world-cam0", help="Path to world-reference CAM0 frame (--stereo mode)")
    ap.add_argument("--world-cam1", help="Optional path to world-reference CAM1 frame (--stereo mode)")
    ap.add_argument("--cam0-intrinsics", help="Path to validated CAM0 intrinsics JSON (--stereo mode)")
    ap.add_argument("--cam1-intrinsics", help="Path to validated CAM1 intrinsics JSON (--stereo mode)")
    ap.add_argument("--board-placement", default="vertical_facing_lm", help="World board placement (--stereo mode)")
    ap.add_argument("--output", required=True, help="Output result.json path")
    args = ap.parse_args(list(argv) if argv is not None else None)

    if args.stereo and args.world_only:
        ap.error("--stereo and --world-only are mutually exclusive")
    if bool(args.schema_v1_output) != bool(args.schema_v1_evidence) or ((args.stereo or args.world_only) and args.schema_v1_output):
        ap.error("--schema-v1-output and --schema-v1-evidence must be supplied together in mono mode")

    pose_map = json.loads(Path(args.pose_map).read_text(encoding="utf-8")) if args.pose_map else None
    if args.schema_v1_output and not args.pose_map:
        ap.error("Formal schema export requires --pose-map with the actual T/V physical pose IDs")
    if args.pose_map and not isinstance(pose_map, dict):
        ap.error("--pose-map must be a filename-to-pose-ID JSON object")
    pose_ids = [] if pose_map is not None else None

    def record_pose(name: str) -> None:
        if pose_ids is not None:
            pid = pose_map.get(name)
            if not isinstance(pid, str) or not pid.strip():
                ap.error(f"--pose-map missing physical pose ID for {name}")
            pose_ids.append(pid)

    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)

    if args.stereo:
        missing = [
            flag
            for flag, val in (
                ("--cam0-dir", args.cam0_dir),
                ("--cam1-dir", args.cam1_dir),
                ("--world-cam0", args.world_cam0),
                ("--cam0-intrinsics", args.cam0_intrinsics),
                ("--cam1-intrinsics", args.cam1_intrinsics),
            )
            if not val
        ]
        if missing:
            ap.error(f"--stereo requires: {', '.join(missing)}")

        cam0_dir = Path(args.cam0_dir)
        cam1_dir = Path(args.cam1_dir)
        cam0_map = {p.name: p for p in sorted(cam0_dir.iterdir()) if p.is_file()}
        cam1_map = {p.name: p for p in sorted(cam1_dir.iterdir()) if p.is_file()}
        common = sorted(set(cam0_map.keys()) & set(cam1_map.keys()))
        pairs: List[Tuple[np.ndarray, np.ndarray]] = []
        for name in common:
            im0 = _load_frame_gray_u8(cam0_map[name], stride_bytes=args.stride_bytes)
            im1 = _load_frame_gray_u8(cam1_map[name], stride_bytes=args.stride_bytes)
            if im0 is not None and im1 is not None:
                record_pose(name)
                pairs.append((im0, im1))
        w0_img = _load_frame_gray_u8(Path(args.world_cam0), stride_bytes=args.stride_bytes)
        if w0_img is None:
            raise ValueError(f"Unable to load --world-cam0 image: {args.world_cam0}")
        w1_img = _load_frame_gray_u8(Path(args.world_cam1), stride_bytes=args.stride_bytes) if args.world_cam1 else None
        if args.world_cam1 and w1_img is None:
            ap.error(f"Unable to load --world-cam1 image: {args.world_cam1}")
        c0_intr = json.loads(Path(args.cam0_intrinsics).read_text(encoding="utf-8"))
        c1_intr = json.loads(Path(args.cam1_intrinsics).read_text(encoding="utf-8"))
        res = calibrate_stereo_and_world(
            pairs,
            (w0_img, w1_img),
            c0_intr,
            c1_intr,
            board_placement=args.board_placement,
            pose_ids=pose_ids,
        )
        out_path.write_text(json.dumps(res, indent=2), encoding="utf-8")
        w_rms_str = (
            f"{res['world_3d_rms_mm']:.3f}"
            if res["world_3d_rms_mm"] is not None
            else "N/A(provisional)"
        )
        print(
            f"Wrote {out_path} (status={res['status']}, holdout_rms_px={res['holdout_rms_px']:.4f}, "
            f"world_3d_rms_mm={w_rms_str})"
        )
        return 0 if res["status"] == "validated" else 2

    if args.world_only:
        missing = [
            flag
            for flag, val in (
                ("--existing-stereo", args.existing_stereo),
                ("--world-cam0", args.world_cam0),
                ("--world-cam1", args.world_cam1),
                ("--cam0-intrinsics", args.cam0_intrinsics),
                ("--cam1-intrinsics", args.cam1_intrinsics),
            )
            if not val
        ]
        if missing:
            ap.error(f"--world-only requires: {', '.join(missing)}")
        w0_img = _load_frame_gray_u8(Path(args.world_cam0), stride_bytes=args.stride_bytes)
        if w0_img is None:
            raise ValueError(f"Unable to load --world-cam0 image: {args.world_cam0}")
        w1_img = _load_frame_gray_u8(Path(args.world_cam1), stride_bytes=args.stride_bytes)
        if w1_img is None:
            raise ValueError(f"Unable to load --world-cam1 image: {args.world_cam1}")
        existing_st = json.loads(Path(args.existing_stereo).read_text(encoding="utf-8"))
        c0_intr = json.loads(Path(args.cam0_intrinsics).read_text(encoding="utf-8"))
        c1_intr = json.loads(Path(args.cam1_intrinsics).read_text(encoding="utf-8"))
        res = recalibrate_world_only(
            existing_st,
            (w0_img, w1_img),
            c0_intr,
            c1_intr,
            board_placement=args.board_placement,
        )
        out_path.write_text(json.dumps(res, indent=2), encoding="utf-8")
        w_rms_str = (
            f"{res['world_3d_rms_mm']:.3f}"
            if res["world_3d_rms_mm"] is not None
            else "N/A(provisional/degenerate)"
        )
        print(f"Wrote {out_path} (world-only, status={res['status']}, world_3d_rms_mm={w_rms_str})")
        return 0 if res["status"] == "validated" else 2

    missing = [
        flag
        for flag, val in (
            ("--input-dir", args.input_dir),
            ("--camera-role", args.camera_role),
            ("--i2c-bus", args.i2c_bus),
            ("--module-id", args.module_id),
            ("--lens-id", args.lens_id),
        )
        if val is None or val == ""
    ]
    if missing:
        ap.error(f"Mono calibration requires: {', '.join(missing)}")

    in_dir = Path(args.input_dir)
    frames: List[np.ndarray] = []
    for p in sorted(in_dir.iterdir()):
        if not p.is_file():
            continue
        frame = _load_frame_gray_u8(p, stride_bytes=args.stride_bytes)
        if frame is not None:
            record_pose(p.name)
            frames.append(frame)

    res = calibrate_with_pose_disjoint_holdout(
        frames,
        camera_role=args.camera_role,
        pose_ids=pose_ids,
        physical_witness={
            "i2c_bus": args.i2c_bus,
            "module_id": args.module_id,
            "lens_id": args.lens_id,
            "focus_mark": args.focus_mark,
        },
    )
    out_path.write_text(json.dumps(res, indent=2), encoding="utf-8")
    if args.schema_v1_output:
        v1_path = Path(args.schema_v1_output)
        v1_path.parent.mkdir(parents=True, exist_ok=True)
        v1_path.write_text(json.dumps(export_distortion_result_v1(res, evidence=json.loads(
            Path(args.schema_v1_evidence).read_text(encoding="utf-8")
        ), schema_file=args.result_schema), indent=2, allow_nan=False), encoding="utf-8")
    print(f"Wrote {out_path} (status={res['status']}, holdout_rms_px={res['holdout_validation']['rms_px']:.4f})")
    return 0 if res["status"] == "validated" else 2


if __name__ == "__main__":
    raise SystemExit(main())
