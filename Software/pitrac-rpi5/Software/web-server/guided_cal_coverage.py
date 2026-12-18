# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Guided Dual-Camera ChArUco FOV Coverage Heatmap & Smart Keyframe Filter.

Pure Python + NumPy + OpenCV module (100% offline unit-testable, zero hardware I/O).
Keeps exact Board v4 ChArUco geometry parity with the standalone GPL-3.0-or-later
`raw12_charuco_calibrator.py` CLI without importing it across the GPL-2.0-only /
GPL-3.0-or-later process boundary.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

import cv2
import numpy as np

# Exact Board v4 Mira220 + ChArUco constants (must match raw12_charuco_calibrator.py).
MIRA220_WIDTH = 1600
MIRA220_HEIGHT = 1400
CHARUCO_DICTIONARY_NAME = "DICT_5X5_250"
CHARUCO_SQUARES_X = 11
CHARUCO_SQUARES_Y = 8
CHARUCO_SQUARE_LEN_M = 0.020
CHARUCO_MARKER_LEN_M = 0.015
CHARUCO_LEGACY_PATTERN = False

_ROW_LABELS = ("top", "upper-mid", "lower-mid", "bottom")
_COL_LABELS = ("far-left", "left", "center", "right", "far-right")


def _cell_label(row: int, col: int, grid_rows: int, grid_cols: int) -> str:
    if grid_rows == 4 and grid_cols == 5:
        r_lbl = _ROW_LABELS[row]
        c_lbl = _COL_LABELS[col]
        if row in (0, 3) and col in (0, 4):
            return f"{'top' if row == 0 else 'bottom'}-{'left' if col == 0 else 'right'}"
        return f"{r_lbl} {c_lbl}"
    return f"row {row + 1}, col {col + 1}"


def unpack_y12p_tight_to_u16(
    raw_bytes: bytes,
    width: int = MIRA220_WIDTH,
    height: int = MIRA220_HEIGHT,
) -> np.ndarray:
    """Unpack tightly packed V4L2_PIX_FMT_Y12P bytes to uint16 (0..4095)."""
    row_bytes = (width * 3) // 2
    expected = row_bytes * height
    if len(raw_bytes) != expected:
        raise ValueError(f"Expected {expected} bytes for {width}x{height} tight Y12P, got {len(raw_bytes)}")
    packed = np.frombuffer(raw_bytes, dtype=np.uint8).reshape((height, width // 2, 3)).astype(np.uint16)
    p0 = (packed[:, :, 0] << 4) | (packed[:, :, 2] & 0x0F)
    p1 = (packed[:, :, 1] << 4) | ((packed[:, :, 2] >> 4) & 0x0F)
    out = np.empty((height, width), dtype=np.uint16)
    out[:, 0::2] = p0
    out[:, 1::2] = p1
    return out


def _u16_to_detect_u8(img16: np.ndarray, digital_gain: int = 1) -> np.ndarray:
    """Convert 12-bit linear image to 8-bit grayscale for ChArUco detection."""
    if img16.dtype == np.uint8:
        return img16
    if digital_gain <= 1:
        max_val = int(img16.max()) if img16.size else 4095
        if max_val <= 4095:
            return np.clip(img16 >> 4, 0, 255).astype(np.uint8)
        return np.clip(img16 >> 8, 0, 255).astype(np.uint8)
    ped = float(np.percentile(img16[::16, ::16], 25))
    scaled = np.maximum(0.0, img16.astype(np.float32) - ped) * (float(digital_gain) / 16.0) + 12.0
    return np.clip(scaled, 0.0, 255.0).astype(np.uint8)


def _u16_to_affine_detect_u8(
    img16: np.ndarray,
    *,
    p1: Optional[float] = None,
    p99_5: Optional[float] = None,
) -> np.ndarray:
    """Apply sub-pixel-preserving affine linear stretch I' = a*I + b to dim 12-bit frames."""
    if img16.dtype == np.uint8:
        return img16
    if img16.size == 0:
        return img16.astype(np.uint8)
    if p1 is None or p99_5 is None:
        sample = (
            img16[::8, ::8]
            if (img16.ndim >= 2 and img16.shape[0] >= 64 and img16.shape[1] >= 64)
            else img16
        )
        p1_v, p99_5_v = [float(v) for v in np.percentile(sample, [1.0, 99.5])]
    else:
        p1_v, p99_5_v = float(p1), float(p99_5)
    span = p99_5_v - p1_v
    if span < 80.0:
        return _u16_to_detect_u8(img16, digital_gain=1)
    scale = 235.0 / max(1.0, span)
    stretched = (img16.astype(np.float32) - p1_v) * scale + 8.0
    return np.clip(stretched, 0.0, 255.0).astype(np.uint8)


@dataclass
class CameraDetectionInfo:
    corner_count: int = 0
    corner_ids: List[int] = field(default_factory=list)
    corners_px: List[List[float]] = field(default_factory=list)
    board_outline_px: List[List[float]] = field(default_factory=list)
    centroid_px: Optional[Tuple[float, float]] = None
    scale: float = 0.0
    tilt_x_deg: float = 0.0
    tilt_y_deg: float = 0.0
    roll_deg: float = 0.0
    sharpness: float = 0.0
    contrast_u8: float = 0.0
    sat_frac: Optional[float] = None
    max12: Optional[float] = None
    mean12: Optional[float] = None
    clipped: bool = False
    too_dark: bool = False
    blurry: bool = False
    rank2_ok: bool = False
    cells_hit: List[Tuple[int, int]] = field(default_factory=list)

    def to_public_dict(self) -> Dict[str, Any]:
        return {
            "corner_count": self.corner_count,
            "corners_px": self.corners_px,
            "board_outline_px": self.board_outline_px,
            "centroid_px": list(self.centroid_px) if self.centroid_px is not None else None,
            "scale": round(self.scale, 4),
            "tilt_x_deg": round(self.tilt_x_deg, 1),
            "tilt_y_deg": round(self.tilt_y_deg, 1),
            "roll_deg": round(self.roll_deg, 1),
            "sharpness": round(self.sharpness, 1),
            "contrast_u8": round(self.contrast_u8, 1),
            "sat_frac": round(self.sat_frac, 6) if self.sat_frac is not None else None,
            "max12": round(self.max12, 1) if self.max12 is not None else None,
            "mean12": round(self.mean12, 1) if self.mean12 is not None else None,
            "clipped": self.clipped,
            "too_dark": self.too_dark,
            "blurry": self.blurry,
            "rank2_ok": self.rank2_ok,
        }


@dataclass
class _AcceptedPoseRecord:
    kind: str  # "stereo" | "mono_edge_cam0" | "mono_edge_cam1"
    cam0_centroid: Optional[Tuple[float, float]]
    cam0_scale: float
    cam0_tilt_x: float
    cam0_tilt_y: float
    cam1_centroid: Optional[Tuple[float, float]]
    cam1_scale: float
    cam1_tilt_x: float
    cam1_tilt_y: float


class GuidedStereoCoverageTracker:
    """Real-time dual-camera ChArUco coverage heatmap, smart keyframe gate & coaching engine."""

    def __init__(
        self,
        width: int = MIRA220_WIDTH,
        height: int = MIRA220_HEIGHT,
        grid_cols: int = 5,
        grid_rows: int = 4,
        cell_target: int = 3,
        *,
        max_cell_hits: int = 4,
        target_stereo_pairs: int = 20,
        target_fov_pct: float = 75.0,
        max_mono_edge_frames: int = 8,
        min_stereo_corners_per_cam: int = 12,
        min_common_stereo_corners: int = 10,
        min_mono_edge_corners: int = 14,
        min_sharpness: float = 25.0,
        min_contrast_u8: float = 25.0,
        max_sat_frac: float = 0.005,
        max_12bit_dn: float = 3950.0,
        min_centroid_shift_px: float = 110.0,
        min_scale_delta_frac: float = 0.12,
        min_tilt_delta_deg: float = 10.0,
        tilt_bin_threshold_deg: float = 12.0,
        min_scale_ratio: float = 1.25,
        detect_max_width: int = 800,
    ) -> None:
        if width <= 0 or height <= 0 or grid_cols <= 0 or grid_rows <= 0 or cell_target <= 0:
            raise ValueError("Tracker dimensions, grid size, and cell_target must be positive integers")
        if isinstance(max_cell_hits, bool):
            raise ValueError("max_cell_hits must be an integer, not bool")

        self.width = int(width)
        self.height = int(height)
        self.grid_cols = int(grid_cols)
        self.grid_rows = int(grid_rows)
        self.cell_target = int(cell_target)
        self.max_cell_hits = max(2, min(10, int(max_cell_hits)))

        self.target_stereo_pairs = int(target_stereo_pairs)
        self.target_fov_pct = float(target_fov_pct)
        self.max_mono_edge_frames = int(max_mono_edge_frames)
        self.min_stereo_corners_per_cam = int(min_stereo_corners_per_cam)
        self.min_common_stereo_corners = int(min_common_stereo_corners)
        self.min_mono_edge_corners = int(min_mono_edge_corners)
        self.min_sharpness = float(min_sharpness)
        self.min_contrast_u8 = float(min_contrast_u8)
        self.max_sat_frac = float(max_sat_frac)
        self.max_12bit_dn = float(max_12bit_dn)
        self.min_centroid_shift_px = float(min_centroid_shift_px)
        self.min_scale_delta_frac = float(min_scale_delta_frac)
        self.min_tilt_delta_deg = float(min_tilt_delta_deg)
        self.tilt_bin_threshold_deg = float(tilt_bin_threshold_deg)
        self.min_scale_ratio = float(min_scale_ratio)
        self.detect_max_width = int(detect_max_width)

        dictionary = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_5X5_250)
        self._board = cv2.aruco.CharucoBoard(
            (CHARUCO_SQUARES_X, CHARUCO_SQUARES_Y),
            CHARUCO_SQUARE_LEN_M,
            CHARUCO_MARKER_LEN_M,
            dictionary,
        )
        self._board.setLegacyPattern(CHARUCO_LEGACY_PATTERN)
        self._detector = cv2.aruco.CharucoDetector(self._board)

        # Approximate Mira220 pinhole matrix for solvePnP-free homography tilt/normal proxy.
        f_nom = 0.5 * (self.width + self.height) * 1.5
        self._k_approx_inv = np.linalg.inv(
            np.array(
                [[f_nom, 0.0, self.width * 0.5], [0.0, f_nom, self.height * 0.5], [0.0, 0.0, 1.0]],
                dtype=np.float64,
            )
        )
        self._board_w_m = CHARUCO_SQUARES_X * CHARUCO_SQUARE_LEN_M
        self._board_h_m = CHARUCO_SQUARES_Y * CHARUCO_SQUARE_LEN_M
        self._board_outer_corners_m = np.array(
            [
                [0.0, 0.0],
                [self._board_w_m, 0.0],
                [self._board_w_m, self._board_h_m],
                [0.0, self._board_h_m],
            ],
            dtype=np.float64,
        )

        self.reset()

    def reset(self) -> None:
        self._heatmap_cam0 = np.zeros((self.grid_rows, self.grid_cols), dtype=np.int32)
        self._heatmap_cam1 = np.zeros((self.grid_rows, self.grid_cols), dtype=np.int32)
        self._accepted_poses: List[_AcceptedPoseRecord] = []
        self.accepted_stereo: int = 0
        self.accepted_mono_cam0: int = 0
        self.accepted_mono_cam1: int = 0
        self.world_pose_captured: bool = False
        self._tilt_left_count: int = 0
        self._tilt_right_count: int = 0
        self._tilt_up_count: int = 0
        self._tilt_down_count: int = 0
        self._scales: List[float] = []

    def set_world_pose_captured(self, captured: bool) -> None:
        self.world_pose_captured = bool(captured)

    def _is_outer_rim_cell(self, row: int, col: int) -> bool:
        return row == 0 or row == (self.grid_rows - 1) or col == 0 or col == (self.grid_cols - 1)

    def _point_to_cell(self, x: float, y: float) -> Tuple[int, int]:
        col = int(math.floor((x / float(self.width)) * self.grid_cols))
        row = int(math.floor((y / float(self.height)) * self.grid_rows))
        col = max(0, min(self.grid_cols - 1, col))
        row = max(0, min(self.grid_rows - 1, row))
        return row, col

    def _analyze_camera(
        self,
        gray_in: Optional[np.ndarray],
        stats: Optional[Dict[str, Any]] = None,
    ) -> CameraDetectionInfo:
        info = CameraDetectionInfo()
        if isinstance(stats, dict):
            if stats.get("sat_frac") is not None:
                try:
                    sf = float(stats["sat_frac"])
                    if math.isfinite(sf):
                        info.sat_frac = sf
                except (TypeError, ValueError):
                    pass
            if stats.get("max12") is not None:
                try:
                    mx = float(stats["max12"])
                    if math.isfinite(mx):
                        info.max12 = mx
                except (TypeError, ValueError):
                    pass
            if stats.get("mean12") is not None:
                try:
                    mn = float(stats["mean12"])
                    if math.isfinite(mn):
                        info.mean12 = mn
                except (TypeError, ValueError):
                    pass

        if gray_in is None or not isinstance(gray_in, np.ndarray) or gray_in.size == 0:
            return info

        gray = gray_in
        if gray.ndim == 3:
            gray = cv2.cvtColor(gray, cv2.COLOR_BGR2GRAY)
        if gray.dtype != np.uint8:
            gray = _u16_to_detect_u8(gray)

        in_h, in_w = gray.shape[:2]
        if in_w <= 0 or in_h <= 0:
            return info

        # Normalize to detection resolution (<= detect_max_width) for consistent sharpness & 8 fps speed.
        if self.detect_max_width > 0 and in_w > self.detect_max_width:
            det_w = self.detect_max_width
            det_h = max(1, int(round(in_h * (det_w / float(in_w)))))
            det_img = cv2.resize(gray, (det_w, det_h), interpolation=cv2.INTER_AREA)
        else:
            det_img = gray
            det_w, det_h = in_w, in_h

        scale_to_native_x = float(self.width) / float(det_w)
        scale_to_native_y = float(self.height) / float(det_h)

        charuco_corners, charuco_ids, _, _ = self._detector.detectBoard(det_img)
        if charuco_corners is None or charuco_ids is None or len(charuco_ids) == 0:
            return info

        obj_pts, img_pts_det = self._board.matchImagePoints(charuco_corners, charuco_ids)
        if obj_pts is None or img_pts_det is None or len(obj_pts) == 0:
            return info

        ids_1d = charuco_ids.reshape(-1).astype(np.int32)
        obj_3d = obj_pts.reshape(-1, 3).astype(np.float64)
        pts_det = img_pts_det.reshape(-1, 2).astype(np.float64)

        pts_native = np.empty_like(pts_det)
        pts_native[:, 0] = pts_det[:, 0] * scale_to_native_x
        pts_native[:, 1] = pts_det[:, 1] * scale_to_native_y

        info.corner_count = int(len(ids_1d))
        info.corner_ids = [int(c) for c in ids_1d.tolist()]
        info.corners_px = [[round(float(p[0]), 1), round(float(p[1]), 1)] for p in pts_native]
        cx = float(np.mean(pts_native[:, 0]))
        cy = float(np.mean(pts_native[:, 1]))
        info.centroid_px = (cx, cy)

        # Unique 5x4 cells touched by detected corners.
        cells_set = {self._point_to_cell(float(p[0]), float(p[1])) for p in pts_native}
        info.cells_hit = sorted(cells_set)

        # Check rank-2 board spread (at least 2 distinct rows and 2 distinct cols).
        n_cols = len({int(round(v / CHARUCO_SQUARE_LEN_M)) for v in obj_3d[:, 0].tolist()})
        n_rows = len({int(round(v / CHARUCO_SQUARE_LEN_M)) for v in obj_3d[:, 1].tolist()})
        info.rank2_ok = n_cols >= 2 and n_rows >= 2

        # Board ROI sharpness and contrast evaluated on the detection-scale grayscale image.
        pad = 12
        x0 = max(0, int(math.floor(float(np.min(pts_det[:, 0])))) - pad)
        y0 = max(0, int(math.floor(float(np.min(pts_det[:, 1])))) - pad)
        x1 = min(det_w, int(math.ceil(float(np.max(pts_det[:, 0])))) + pad)
        y1 = min(det_h, int(math.ceil(float(np.max(pts_det[:, 1])))) + pad)
        roi = det_img[y0:y1, x0:x1]
        if roi.size >= 16:
            lap = cv2.Laplacian(roi, cv2.CV_64F)
            info.sharpness = float(lap.var())
            p10, p90 = np.percentile(roi, [10.0, 90.0])
            info.contrast_u8 = float(p90 - p10)
        else:
            info.sharpness = 0.0
            info.contrast_u8 = 0.0

        # Exposure health: 12-bit saturation metrics take precedence when present.
        clipped_12 = (
            (info.sat_frac is not None and info.sat_frac >= self.max_sat_frac)
            or (info.max12 is not None and info.max12 >= self.max_12bit_dn)
        )
        washed_out_8 = (
            info.sat_frac is None
            and info.max12 is None
            and roi.size >= 16
            and float(np.percentile(roi, 10.0)) >= 240.0
            and float(np.percentile(roi, 99.0)) >= 254.0
        )
        info.clipped = bool(clipped_12 or washed_out_8)
        info.too_dark = bool(info.contrast_u8 < self.min_contrast_u8)
        info.blurry = bool(info.sharpness < self.min_sharpness)

        # SolvePnP-free homography for occlusion-invariant scale, outline, tilt, and roll.
        bbox_diag = math.hypot(
            float(np.max(pts_native[:, 0]) - np.min(pts_native[:, 0])),
            float(np.max(pts_native[:, 1]) - np.min(pts_native[:, 1])),
        )
        info.scale = bbox_diag / float(self.width)
        fallback_outline = [
            [round(float(np.min(pts_native[:, 0])), 1), round(float(np.min(pts_native[:, 1])), 1)],
            [round(float(np.max(pts_native[:, 0])), 1), round(float(np.min(pts_native[:, 1])), 1)],
            [round(float(np.max(pts_native[:, 0])), 1), round(float(np.max(pts_native[:, 1])), 1)],
            [round(float(np.min(pts_native[:, 0])), 1), round(float(np.max(pts_native[:, 1])), 1)],
        ]
        info.board_outline_px = fallback_outline

        if info.corner_count >= 4 and info.rank2_ok:
            h_mat, _ = cv2.findHomography(obj_3d[:, :2], pts_native, method=0)
            if h_mat is not None and h_mat.shape == (3, 3) and np.all(np.isfinite(h_mat)):
                # Project outer board boundary for UI overlay + occlusion-invariant scale.
                outer_proj = cv2.perspectiveTransform(
                    self._board_outer_corners_m.reshape(1, 4, 2), h_mat
                ).reshape(4, 2)
                if np.all(np.isfinite(outer_proj)):
                    diag_a = float(np.linalg.norm(outer_proj[2] - outer_proj[0]))
                    diag_b = float(np.linalg.norm(outer_proj[3] - outer_proj[1]))
                    avg_diag = 0.5 * (diag_a + diag_b)
                    if avg_diag > 10.0 and avg_diag < 6.0 * self.width:
                        info.scale = avg_diag / float(self.width)
                        info.board_outline_px = [
                            [round(float(p[0]), 1), round(float(p[1]), 1)] for p in outer_proj
                        ]

                # Normalize homography through approximate pinhole K to recover board normal.
                h_norm = self._k_approx_inv @ h_mat
                r1 = h_norm[:, 0].copy()
                r2 = h_norm[:, 1].copy()
                t_vec = h_norm[:, 2].copy()
                if t_vec[2] < 0.0:
                    r1 = -r1
                    r2 = -r2
                n1 = float(np.linalg.norm(r1))
                n2 = float(np.linalg.norm(r2))
                s_norm = 0.5 * (n1 + n2)
                if s_norm > 1e-9:
                    r1 /= s_norm
                    r2 /= s_norm
                    # Gram-Schmidt orthogonalize to suppress minor focal-length error.
                    r1_u = r1 / max(float(np.linalg.norm(r1)), 1e-12)
                    r2_orth = r2 - float(np.dot(r1_u, r2)) * r1_u
                    r2_n = float(np.linalg.norm(r2_orth))
                    if r2_n > 1e-9:
                        r2_u = r2_orth / r2_n
                        normal = np.cross(r1_u, r2_u)
                        if normal[2] < 0.0:
                            normal = -normal
                        nz = max(float(normal[2]), 1e-6)
                        info.tilt_x_deg = math.degrees(math.atan2(float(normal[0]), nz))
                        info.tilt_y_deg = math.degrees(math.atan2(float(normal[1]), nz))
                        info.roll_deg = math.degrees(math.atan2(float(r1_u[1]), float(r1_u[0])))
        return info

    def _has_zero_hit_cell(self, cells: Sequence[Tuple[int, int]], heatmap: np.ndarray) -> bool:
        return any(int(heatmap[r, c]) == 0 for (r, c) in cells)

    def _contributes_missing_diversity(self, d0: CameraDetectionInfo, d1: CameraDetectionInfo) -> bool:
        div = self._diversity_metrics()
        if div["ok"]:
            return False
        if self._tilt_left_count == 0 and any(d.tilt_x_deg <= -self.tilt_bin_threshold_deg for d in (d0, d1)):
            return True
        if self._tilt_right_count == 0 and any(d.tilt_x_deg >= self.tilt_bin_threshold_deg for d in (d0, d1)):
            return True
        if self._tilt_up_count == 0 and any(d.tilt_y_deg <= -self.tilt_bin_threshold_deg for d in (d0, d1)):
            return True
        if self._tilt_down_count == 0 and any(d.tilt_y_deg >= self.tilt_bin_threshold_deg for d in (d0, d1)):
            return True
        if not div["scale_ok"]:
            # Match _record_diversity and _diversity_metrics, not the display-rounded
            # ratio. Even a small change can complete the missing depth spread.
            scales = self._scales + [d.scale for d in (d0, d1) if d.scale > 0.0]
            if len(scales) >= 4 and min(scales) > 1e-6 and max(scales) / min(scales) >= self.min_scale_ratio:
                return True
            if not self._scales:
                return any(d.scale > 0.0 for d in (d0, d1))
            cur_min = min(self._scales)
            cur_max = max(self._scales)
            # Require a meaningful relative expansion so constant-depth jitter cannot bypass REGION_FULL.
            margin = min(0.03, 0.25 * max(0.0, self.min_scale_ratio - 1.0))
            if any(
                d.scale > 0.0 and (d.scale < cur_min * (1.0 - margin) or d.scale > cur_max * (1.0 + margin))
                for d in (d0, d1)
            ):
                return True
        return False

    def _passes_cell_cap(
        self,
        accept_kind: str,
        d0: CameraDetectionInfo,
        d1: CameraDetectionInfo,
    ) -> bool:
        if accept_kind == "stereo":
            if any(int(self._heatmap_cam0[r, c]) < self.max_cell_hits for (r, c) in d0.cells_hit):
                return True
            if any(int(self._heatmap_cam1[r, c]) < self.max_cell_hits for (r, c) in d1.cells_hit):
                return True
            return self._contributes_missing_diversity(d0, d1)
        if accept_kind == "mono_edge_cam0":
            return any(
                self._is_outer_rim_cell(r, c) and int(self._heatmap_cam0[r, c]) < self.max_cell_hits
                for (r, c) in d0.cells_hit
            )
        if accept_kind == "mono_edge_cam1":
            return any(
                self._is_outer_rim_cell(r, c) and int(self._heatmap_cam1[r, c]) < self.max_cell_hits
                for (r, c) in d1.cells_hit
            )
        return False

    def _is_novel_vs_single(
        self,
        det: CameraDetectionInfo,
        prev_centroid: Optional[Tuple[float, float]],
        prev_scale: float,
        prev_tx: float,
        prev_ty: float,
    ) -> bool:
        if det.centroid_px is None or prev_centroid is None:
            return True
        shift = math.hypot(det.centroid_px[0] - prev_centroid[0], det.centroid_px[1] - prev_centroid[1])
        if shift >= self.min_centroid_shift_px:
            return True
        if prev_scale > 1e-6 and abs(det.scale - prev_scale) / prev_scale >= self.min_scale_delta_frac:
            return True
        tilt_delta = math.hypot(det.tilt_x_deg - prev_tx, det.tilt_y_deg - prev_ty)
        if tilt_delta >= self.min_tilt_delta_deg:
            return True
        return False

    def _is_pose_novel(
        self,
        accept_kind: str,
        d0: CameraDetectionInfo,
        d1: CameraDetectionInfo,
    ) -> bool:
        if accept_kind == "stereo":
            if self._has_zero_hit_cell(d0.cells_hit, self._heatmap_cam0) or self._has_zero_hit_cell(
                d1.cells_hit, self._heatmap_cam1
            ):
                return True
            if not self._accepted_poses:
                return True
            for prev in self._accepted_poses:
                if prev.kind != "stereo":
                    continue
                nov0 = self._is_novel_vs_single(
                    d0, prev.cam0_centroid, prev.cam0_scale, prev.cam0_tilt_x, prev.cam0_tilt_y
                )
                nov1 = self._is_novel_vs_single(
                    d1, prev.cam1_centroid, prev.cam1_scale, prev.cam1_tilt_x, prev.cam1_tilt_y
                )
                if not (nov0 or nov1):
                    return False
            return True

        if accept_kind == "mono_edge_cam0":
            if self._has_zero_hit_cell(d0.cells_hit, self._heatmap_cam0):
                return True
            for prev in self._accepted_poses:
                if prev.cam0_centroid is None:
                    continue
                if not self._is_novel_vs_single(
                    d0, prev.cam0_centroid, prev.cam0_scale, prev.cam0_tilt_x, prev.cam0_tilt_y
                ):
                    return False
            return True

        if accept_kind == "mono_edge_cam1":
            if self._has_zero_hit_cell(d1.cells_hit, self._heatmap_cam1):
                return True
            for prev in self._accepted_poses:
                if prev.cam1_centroid is None:
                    continue
                if not self._is_novel_vs_single(
                    d1, prev.cam1_centroid, prev.cam1_scale, prev.cam1_tilt_x, prev.cam1_tilt_y
                ):
                    return False
            return True

        return False

    def evaluate_pair(
        self,
        cam0_gray: Optional[np.ndarray],
        cam1_gray: Optional[np.ndarray],
        cam0_stats: Optional[Dict[str, Any]] = None,
        cam1_stats: Optional[Dict[str, Any]] = None,
        *,
        strobe_expected: bool = False,
        strobe_detected: bool = True,
        auto_commit: bool = True,
        enforce_cell_cap: bool = True,
    ) -> Dict[str, Any]:
        """Evaluate a dual-camera frame pair against exposure, sharpness, coverage & novelty gates."""
        d0 = self._analyze_camera(cam0_gray, cam0_stats)
        d1 = self._analyze_camera(cam1_gray, cam1_stats)
        shared = set(d0.corner_ids) & set(d1.corner_ids)
        common_stereo_corners = len(shared)
        # A single shared row can contain ten corners but cannot constrain
        # the board normal. World registration also needs >=2 squares of span.
        cols = [i % (CHARUCO_SQUARES_X - 1) for i in shared]
        rows = [i // (CHARUCO_SQUARES_X - 1) for i in shared]

        stereo_corners_ok = (
            d0.corner_count >= self.min_stereo_corners_per_cam
            and d1.corner_count >= self.min_stereo_corners_per_cam
            and common_stereo_corners >= self.min_common_stereo_corners
            and bool(shared) and min(max(cols) - min(cols), max(rows) - min(rows)) > 0
            and d0.rank2_ok and d1.rank2_ok
        )
        stereo_quality_ok = (
            stereo_corners_ok
            and not d0.clipped
            and not d1.clipped
            and not d0.too_dark
            and not d1.too_dark
            and not d0.blurry
            and not d1.blurry
            and min(max(cols) - min(cols), max(rows) - min(rows)) >= 2
            and (not strobe_expected or strobe_detected)
        )

        accepted = False
        accept_kind: Optional[str] = None
        reason = "NO_BOARD"

        if strobe_expected and not strobe_detected:
            reason = "NO_STROBE"
        elif d0.corner_count == 0 and d1.corner_count == 0:
            reason = "NO_BOARD"
        else:
            # Determine candidate type: stereo preferred; mono-edge fallback if bounded.
            candidate_kind: Optional[str] = None
            per_cam_mono_cap = max(1, self.max_mono_edge_frames // 2)
            total_mono = self.accepted_mono_cam0 + self.accepted_mono_cam1

            if stereo_corners_ok:
                candidate_kind = "stereo"
            elif total_mono < self.max_mono_edge_frames:
                # The green-cell target is not a capture limit. Prefer an open
                # rim on either camera, but keep a full candidate for diagnostics.
                for kind, det, count in (
                    ("mono_edge_cam0", d0, self.accepted_mono_cam0),
                    ("mono_edge_cam1", d1, self.accepted_mono_cam1),
                ):
                    if (det.corner_count < self.min_mono_edge_corners or count >= per_cam_mono_cap
                            or not any(self._is_outer_rim_cell(r, c) for r, c in det.cells_hit)):
                        continue
                    if not enforce_cell_cap or self._passes_cell_cap(kind, d0, d1):
                        candidate_kind = kind
                        break
                    candidate_kind = candidate_kind or kind

            if candidate_kind is None:
                reason = "TOO_FEW_CORNERS"
            else:
                active = (d0, d1) if candidate_kind == "stereo" else ((d0,) if candidate_kind == "mono_edge_cam0" else (d1,))
                if any(c.clipped for c in active):
                    reason = "CLIPPED"
                elif any(c.too_dark for c in active):
                    reason = "TOO_DARK"
                elif any(c.blurry for c in active):
                    reason = "BLURRY"
                elif enforce_cell_cap and not self._passes_cell_cap(candidate_kind, d0, d1):
                    reason = "REGION_FULL"
                elif not self._is_pose_novel(candidate_kind, d0, d1):
                    reason = "DUPLICATE_POSE"
                else:
                    accepted = True
                    accept_kind = candidate_kind
                    reason = "ACCEPTED"

        pending_record = {
            "accept_kind": accept_kind,
            "d0": d0,
            "d1": d1,
        }
        result: Dict[str, Any] = {
            "accepted": accepted,
            "accept_kind": accept_kind,
            "reason": reason,
            "common_stereo_corners": int(common_stereo_corners),
            "world_candidate_ok": bool(stereo_quality_ok),
            "cam0": d0.to_public_dict(),
            "cam1": d1.to_public_dict(),
            "_pending": pending_record,
        }
        if accepted and auto_commit:
            self.commit_evaluation(result)
        result["state"] = self.get_state()
        return result

    def commit_evaluation(self, eval_result: Dict[str, Any]) -> None:
        """Commit an accepted evaluation into heatmaps, pose history & diversity bins.

        Allows callers to defer state updates until `v4_camd` confirms `commit_last` wrote to disk.
        """
        if not eval_result.get("accepted"):
            return
        pending = eval_result.get("_pending")
        if not isinstance(pending, dict) or pending.get("committed"):
            return
        accept_kind = str(pending["accept_kind"])
        d0: CameraDetectionInfo = pending["d0"]
        d1: CameraDetectionInfo = pending["d1"]

        if accept_kind == "stereo":
            self.accepted_stereo += 1
            for r, c in d0.cells_hit:
                self._heatmap_cam0[r, c] += 1
            for r, c in d1.cells_hit:
                self._heatmap_cam1[r, c] += 1
            self._record_diversity(d0)
            self._record_diversity(d1)
            self._accepted_poses.append(
                _AcceptedPoseRecord(
                    kind="stereo",
                    cam0_centroid=d0.centroid_px,
                    cam0_scale=d0.scale,
                    cam0_tilt_x=d0.tilt_x_deg,
                    cam0_tilt_y=d0.tilt_y_deg,
                    cam1_centroid=d1.centroid_px,
                    cam1_scale=d1.scale,
                    cam1_tilt_x=d1.tilt_x_deg,
                    cam1_tilt_y=d1.tilt_y_deg,
                )
            )
        elif accept_kind == "mono_edge_cam0":
            self.accepted_mono_cam0 += 1
            for r, c in d0.cells_hit:
                self._heatmap_cam0[r, c] += 1
            self._record_diversity(d0)
            self._accepted_poses.append(
                _AcceptedPoseRecord(
                    kind="mono_edge_cam0",
                    cam0_centroid=d0.centroid_px,
                    cam0_scale=d0.scale,
                    cam0_tilt_x=d0.tilt_x_deg,
                    cam0_tilt_y=d0.tilt_y_deg,
                    cam1_centroid=None,
                    cam1_scale=0.0,
                    cam1_tilt_x=0.0,
                    cam1_tilt_y=0.0,
                )
            )
        elif accept_kind == "mono_edge_cam1":
            self.accepted_mono_cam1 += 1
            for r, c in d1.cells_hit:
                self._heatmap_cam1[r, c] += 1
            self._record_diversity(d1)
            self._accepted_poses.append(
                _AcceptedPoseRecord(
                    kind="mono_edge_cam1",
                    cam0_centroid=None,
                    cam0_scale=0.0,
                    cam0_tilt_x=0.0,
                    cam0_tilt_y=0.0,
                    cam1_centroid=d1.centroid_px,
                    cam1_scale=d1.scale,
                    cam1_tilt_x=d1.tilt_x_deg,
                    cam1_tilt_y=d1.tilt_y_deg,
                )
            )
        pending["committed"] = True
        eval_result["state"] = self.get_state()

    def _record_diversity(self, det: CameraDetectionInfo) -> None:
        if det.scale > 0.0:
            self._scales.append(det.scale)
        if det.tilt_x_deg <= -self.tilt_bin_threshold_deg:
            self._tilt_left_count += 1
        elif det.tilt_x_deg >= self.tilt_bin_threshold_deg:
            self._tilt_right_count += 1
        if det.tilt_y_deg <= -self.tilt_bin_threshold_deg:
            self._tilt_up_count += 1
        elif det.tilt_y_deg >= self.tilt_bin_threshold_deg:
            self._tilt_down_count += 1

    def _fov_metrics(self, heatmap: np.ndarray) -> Dict[str, Any]:
        total = self.grid_rows * self.grid_cols
        covered = int(np.count_nonzero(heatmap >= 1))
        green = int(np.count_nonzero(heatmap >= self.cell_target))
        outer_total = 0
        outer_covered = 0
        for r in range(self.grid_rows):
            for c in range(self.grid_cols):
                if self._is_outer_rim_cell(r, c):
                    outer_total += 1
                    if int(heatmap[r, c]) >= 1:
                        outer_covered += 1
        top_ok = bool(np.any(heatmap[0, :] >= 1))
        bot_ok = bool(np.any(heatmap[-1, :] >= 1))
        left_ok = bool(np.any(heatmap[:, 0] >= 1))
        right_ok = bool(np.any(heatmap[:, -1] >= 1))
        fov_pct = 100.0 * covered / float(total)
        green_pct = 100.0 * green / float(total)
        outer_pct = 100.0 * outer_covered / float(max(1, outer_total))
        ok = (fov_pct >= self.target_fov_pct) and top_ok and bot_ok and left_ok and right_ok
        return {
            "fov_pct": round(fov_pct, 1),
            "green_pct": round(green_pct, 1),
            "outer_rim_pct": round(outer_pct, 1),
            "covered_cells": covered,
            "green_cells": green,
            "total_cells": total,
            "all_four_edges": bool(top_ok and bot_ok and left_ok and right_ok),
            "ok": bool(ok),
        }

    def _diversity_metrics(self) -> Dict[str, Any]:
        min_scale = min(self._scales) if self._scales else 0.0
        max_scale = max(self._scales) if self._scales else 0.0
        scale_ratio = (max_scale / min_scale) if min_scale > 1e-6 else 1.0
        scale_ok = len(self._scales) >= 4 and (scale_ratio >= self.min_scale_ratio)
        tilt_ok = (
            self._tilt_left_count >= 1
            and self._tilt_right_count >= 1
            and self._tilt_up_count >= 1
            and self._tilt_down_count >= 1
        )
        return {
            "tilt_left": self._tilt_left_count,
            "tilt_right": self._tilt_right_count,
            "tilt_up": self._tilt_up_count,
            "tilt_down": self._tilt_down_count,
            "tilt_ok": bool(tilt_ok),
            "min_scale": round(min_scale, 4),
            "max_scale": round(max_scale, 4),
            "scale_ratio": round(scale_ratio, 3),
            "scale_ok": bool(scale_ok),
            "ok": bool(tilt_ok and scale_ok),
        }

    def _pick_priority_cell(
        self,
        cam0_fov: Dict[str, Any],
        cam1_fov: Dict[str, Any],
        *,
        max_hits: int,
        outer_only: bool,
    ) -> Optional[Tuple[str, int, int]]:
        order = (
            (("cam0", self._heatmap_cam0), ("cam1", self._heatmap_cam1))
            if cam0_fov["fov_pct"] <= cam1_fov["fov_pct"]
            else (("cam1", self._heatmap_cam1), ("cam0", self._heatmap_cam0))
        )
        best: Optional[Tuple[int, int, str, int, int]] = None
        for cam_name, hm in order:
            for r in range(self.grid_rows):
                for c in range(self.grid_cols):
                    if outer_only and not self._is_outer_rim_cell(r, c):
                        continue
                    hits = int(hm[r, c])
                    if hits > max_hits:
                        continue
                    # Prioritize corners first, then lowest hit count, then weaker camera.
                    is_corner = 0 if (r in (0, self.grid_rows - 1) and c in (0, self.grid_cols - 1)) else 1
                    cam_rank = 0 if cam_name == order[0][0] else 1
                    key = (hits, cam_rank, is_corner, r, c)
                    if best is None or key < (best[0], best[1], 0 if (best[3] in (0, self.grid_rows - 1) and best[4] in (0, self.grid_cols - 1)) else 1, best[3], best[4]):
                        best = (hits, cam_rank, cam_name, r, c)
        if best is None:
            return None
        return best[2], best[3], best[4]

    def get_coaching_target(
        self,
        cam0_fov: Optional[Dict[str, Any]] = None,
        cam1_fov: Optional[Dict[str, Any]] = None,
        div: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        c0_fov = cam0_fov if cam0_fov is not None else self._fov_metrics(self._heatmap_cam0)
        c1_fov = cam1_fov if cam1_fov is not None else self._fov_metrics(self._heatmap_cam1)
        d = div if div is not None else self._diversity_metrics()

        # 1. Cover 0-hit outer-rim cells first (drives radial distortion observability).
        target = self._pick_priority_cell(c0_fov, c1_fov, max_hits=0, outer_only=True)
        if target is not None and not (c0_fov["ok"] and c1_fov["ok"]):
            cam, r, c = target
            loc = _cell_label(r, c, self.grid_rows, self.grid_cols)
            return {
                "camera": cam,
                "row": r,
                "col": c,
                "message": f"Move board to {cam.upper()} {loc}",
            }

        # 2. Cover any remaining 0-hit interior cells.
        target = self._pick_priority_cell(c0_fov, c1_fov, max_hits=0, outer_only=False)
        if target is not None and not (c0_fov["ok"] and c1_fov["ok"]):
            cam, r, c = target
            loc = _cell_label(r, c, self.grid_rows, self.grid_cols)
            return {
                "camera": cam,
                "row": r,
                "col": c,
                "message": f"Move board to {cam.upper()} {loc}",
            }

        # 3. Tilt spread (left/right & up/down) for well-conditioned Zhang intrinsics.
        if not d["tilt_ok"]:
            missing = []
            if d["tilt_left"] < 1:
                missing.append("left")
            if d["tilt_right"] < 1:
                missing.append("right")
            if d["tilt_up"] < 1:
                missing.append("up")
            if d["tilt_down"] < 1:
                missing.append("down")
            return {
                "camera": "cam0",
                "row": self.grid_rows // 2,
                "col": self.grid_cols // 2,
                "message": f"Tilt board ~25° {' / '.join(missing)}",
            }

        # 4. Depth / scale spread (near & far) for focal-length / principal-point separation.
        if not d["scale_ok"]:
            return {
                "camera": "cam0",
                "row": self.grid_rows // 2,
                "col": self.grid_cols // 2,
                "message": "Move closer (~360 mm) then farther (~500 mm)",
            }

        # 5. Strengthen Amber cells or reach target stereo pair count.
        if self.accepted_stereo < self.target_stereo_pairs:
            amber_limit = min(self.cell_target, self.max_cell_hits) - 1
            amber = (
                self._pick_priority_cell(c0_fov, c1_fov, max_hits=amber_limit, outer_only=True)
                or self._pick_priority_cell(c0_fov, c1_fov, max_hits=amber_limit, outer_only=False)
                or self._pick_priority_cell(c0_fov, c1_fov, max_hits=self.max_cell_hits - 1, outer_only=True)
                or self._pick_priority_cell(c0_fov, c1_fov, max_hits=self.max_cell_hits - 1, outer_only=False)
            )
            if amber is not None:
                cam, r, c = amber
                loc = _cell_label(r, c, self.grid_rows, self.grid_cols)
                return {
                    "camera": cam,
                    "row": r,
                    "col": c,
                    "message": f"Add another tilted pose near {cam.upper()} {loc} ({self.accepted_stereo}/{self.target_stereo_pairs} pairs)",
                }
            return {
                "camera": None,
                "row": None,
                "col": None,
                "message": f"All cells full ({self.accepted_stereo}/{self.target_stereo_pairs} pairs). "
                           "Stop and resume with a higher Max/cell if available, or start a new sweep.",
            }

        # 6. World pose check.
        if not self.world_pose_captured:
            return {
                "camera": None,
                "row": None,
                "col": None,
                "message": "Coverage ready — capture or tag World Pose, then click Solve All!",
            }

        return {
            "camera": None,
            "row": None,
            "col": None,
            "message": "Coverage complete — click Solve All!",
        }

    def get_weak_regions(self) -> List[str]:
        weak: List[str] = []
        for cam_name, hm in (("CAM0", self._heatmap_cam0), ("CAM1", self._heatmap_cam1)):
            zeros = []
            for r in range(self.grid_rows):
                for c in range(self.grid_cols):
                    if int(hm[r, c]) == 0 and self._is_outer_rim_cell(r, c):
                        zeros.append(_cell_label(r, c, self.grid_rows, self.grid_cols))
            if zeros:
                preview = ", ".join(zeros[:4])
                more = f" (+{len(zeros) - 4} more)" if len(zeros) > 4 else ""
                weak.append(f"{cam_name} uncovered rim: {preview}{more}")
        d = self._diversity_metrics()
        if not d["tilt_ok"]:
            missing = [
                lbl
                for lbl, cnt in (
                    ("left", d["tilt_left"]),
                    ("right", d["tilt_right"]),
                    ("up", d["tilt_up"]),
                    ("down", d["tilt_down"]),
                )
                if cnt < 1
            ]
            weak.append(f"Missing board tilt directions: {', '.join(missing)}")
        if not d["scale_ok"]:
            weak.append(f"Depth/scale spread too narrow ({d['scale_ratio']:.2f}x < {self.min_scale_ratio:.2f}x)")
        if self.accepted_stereo < self.target_stereo_pairs:
            weak.append(f"Stereo pairs {self.accepted_stereo}/{self.target_stereo_pairs}")
        if not self.world_pose_captured:
            weak.append("World-line reference pose not captured")
        return weak

    def get_state(self) -> Dict[str, Any]:
        c0_fov = self._fov_metrics(self._heatmap_cam0)
        c1_fov = self._fov_metrics(self._heatmap_cam1)
        div = self._diversity_metrics()
        stereo_ok = self.accepted_stereo >= self.target_stereo_pairs
        all_ready = bool(
            self.world_pose_captured
            and stereo_ok
            and c0_fov["ok"]
            and c1_fov["ok"]
            and div["ok"]
        )
        return {
            "grid_cols": self.grid_cols,
            "grid_rows": self.grid_rows,
            "cell_target": self.cell_target,
            "max_cell_hits": self.max_cell_hits,
            "heatmaps": {
                "cam0": self._heatmap_cam0.tolist(),
                "cam1": self._heatmap_cam1.tolist(),
            },
            "readiness": {
                "world_pose_captured": bool(self.world_pose_captured),
                "stereo_pairs": int(self.accepted_stereo),
                "target_stereo_pairs": int(self.target_stereo_pairs),
                "stereo_pairs_ok": bool(stereo_ok),
                "mono_edge_cam0": int(self.accepted_mono_cam0),
                "mono_edge_cam1": int(self.accepted_mono_cam1),
                "cam0_fov_pct": c0_fov["fov_pct"],
                "cam0_green_pct": c0_fov["green_pct"],
                "cam0_outer_rim_pct": c0_fov["outer_rim_pct"],
                "cam0_fov_ok": c0_fov["ok"],
                "cam1_fov_pct": c1_fov["fov_pct"],
                "cam1_green_pct": c1_fov["green_pct"],
                "cam1_outer_rim_pct": c1_fov["outer_rim_pct"],
                "cam1_fov_ok": c1_fov["ok"],
                "diversity_ok": div["ok"],
                "diversity": div,
                "all_ready": all_ready,
            },
            "coaching": self.get_coaching_target(c0_fov, c1_fov, div),
            "weak_regions": self.get_weak_regions(),
        }

    def _load_disk_frame(self, path: Path) -> Optional[np.ndarray]:
        ext = path.suffix.lower()
        try:
            if ext in (".raw12", ".raw", ".y12p"):
                u16 = unpack_y12p_tight_to_u16(path.read_bytes(), self.width, self.height)
                img8 = _u16_to_detect_u8(u16, digital_gain=1)
                sample = (
                    u16[::8, ::8]
                    if (u16.ndim >= 2 and u16.shape[0] >= 64 and u16.shape[1] >= 64)
                    else u16
                )
                p1, p98, p99_5 = [float(v) for v in np.percentile(sample, [1.0, 98.0, 99.5])]
                if p98 < 2000.0 and (p99_5 - p1) >= 80.0:
                    def _rank(det: CameraDetectionInfo) -> Tuple[int, int, float]:
                        usable = (det.corner_count >= min(self.min_stereo_corners_per_cam, self.min_mono_edge_corners)
                                  and det.rank2_ok and not (det.too_dark or det.clipped or det.blurry))
                        return (int(usable), det.corner_count, det.contrast_u8)

                    best_img = img8
                    best_rank = _rank(self._analyze_camera(img8))

                    img8_aff = _u16_to_affine_detect_u8(u16, p1=p1, p99_5=p99_5)
                    rank_aff = _rank(self._analyze_camera(img8_aff))
                    if rank_aff > best_rank:
                        best_img, best_rank = img8_aff, rank_aff

                    full_board = (CHARUCO_SQUARES_X - 1) * (CHARUCO_SQUARES_Y - 1)
                    if not best_rank[0] or best_rank[1] < full_board:
                        img8_g4 = _u16_to_detect_u8(u16, digital_gain=4)
                        det_g4 = self._analyze_camera(img8_g4)
                        if _rank(det_g4) > best_rank:
                            best_img = img8_g4
                    return best_img
                return img8
            if ext in (".png", ".pgm", ".jpg", ".jpeg", ".tif", ".tiff"):
                img = cv2.imread(str(path), cv2.IMREAD_GRAYSCALE)
                return img
        except (OSError, ValueError):
            return None
        return None

    def load_existing_session(self, charuco_dir: Path | str) -> Dict[str, Any]:
        """Initialize coverage state from existing accepted frames on disk (Resume / Append)."""
        root = Path(charuco_dir)
        self.reset()
        w0 = root / "world" / "cam0" / "frame_0000.raw12"
        w1 = root / "world" / "cam1" / "frame_0000.raw12"
        self.world_pose_captured = w0.is_file() and w1.is_file()

        def _collect_role_files(role_dir: Path) -> Dict[str, Path]:
            out: Dict[str, Path] = {}
            if not role_dir.is_dir():
                return out
            for p in sorted(role_dir.iterdir()):
                if p.is_file() and p.suffix.lower() in (".raw12", ".png"):
                    out[p.stem] = p
            return out

        c0_files = _collect_role_files(root / "cam0")
        c1_files = _collect_role_files(root / "cam1")
        all_stems = sorted(set(c0_files.keys()) | set(c1_files.keys()))
        skipped = 0

        for stem in all_stems:
            p0 = c0_files.get(stem)
            p1 = c1_files.get(stem)
            im0 = self._load_disk_frame(p0) if p0 is not None else None
            im1 = self._load_disk_frame(p1) if p1 is not None else None
            # Disk may also contain manual captures. Do not turn repeats into
            # distinct poses or relabel a broken pair as a mono-edge capture,
            # and replay existing disk frames without cell-cap filtering so the
            # displayed heatmap truthfully reflects what is already saved.
            ev = self.evaluate_pair(im0, im1, auto_commit=False, enforce_cell_cap=False)
            if not ev["accepted"] or (p0 and p1 and ev["accept_kind"] != "stereo"):
                skipped += 1
                continue
            self.commit_evaluation(ev)

        return {
            "loaded_stereo": self.accepted_stereo,
            "loaded_mono_cam0": self.accepted_mono_cam0,
            "loaded_mono_cam1": self.accepted_mono_cam1,
            "skipped_files": skipped,
            "world_pose_captured": self.world_pose_captured,
            "state": self.get_state(),
        }
