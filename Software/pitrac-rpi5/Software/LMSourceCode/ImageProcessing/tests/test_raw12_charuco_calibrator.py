# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Synthetic unit test for M5a RAW12 ChArUco calibrator + v2_calibration_importer round-trip."""

from __future__ import annotations

import pathlib
import sys
import unittest

import cv2
import numpy as np

IMGPROC_DIR = pathlib.Path(__file__).resolve().parents[1]
WEB_DIR = IMGPROC_DIR.parents[1] / "web-server"
sys.path.insert(0, str(IMGPROC_DIR / "CameraTools"))
sys.path.insert(0, str(WEB_DIR))

from raw12_charuco_calibrator import (
    MIRA220_HEIGHT,
    MIRA220_WIDTH,
    calibrate_with_pose_disjoint_holdout,
    create_v2_charuco_board,
    unpack_y12p_to_u16,
)
from v2_calibration_importer import validate_v2_intrinsics_payload


class TestRaw12CharucoCalibratorM5a(unittest.TestCase):
    def test_y12p_unpack_exact_roundtrip(self) -> None:
        # 4x2 synthetic 12-bit image
        p = np.array([[0xABC, 0x123, 0xFFF, 0x001], [0x456, 0x789, 0x0F0, 0xF0F]], dtype=np.uint16)
        packed = bytearray()
        for row in p:
            for c in range(0, 4, 2):
                a, b = int(row[c]), int(row[c + 1])
                packed.append((a >> 4) & 0xFF)
                packed.append((b >> 4) & 0xFF)
                packed.append((a & 0x0F) | ((b & 0x0F) << 4))
        unpacked = unpack_y12p_to_u16(bytes(packed), width=4, height=2)
        np.testing.assert_array_equal(unpacked, p)

    def test_synthetic_mira220_charuco_fit_passes_pose_disjoint_holdout_and_importer(self) -> None:
        board, _ = create_v2_charuco_board()
        # Render crisp synthetic board texture with exact square aspect ratio:
        # 11*90 + 2*40 = 1070 px wide, 8*90 + 2*40 = 800 px high -> exactly 90.0 px/square!
        sq_px = 90
        margin_px = 40
        w_b = 11 * sq_px + 2 * margin_px
        h_b = 8 * sq_px + 2 * margin_px
        board_img = board.generateImage((w_b, h_b), marginSize=margin_px, borderBits=1)

        # True synthetic Mira220 intrinsics (1600x1400)
        K_true = np.array([[2350.0, 0.0, 800.0], [0.0, 2350.0, 700.0], [0.0, 0.0, 1.0]], dtype=np.float64)
        dist_true = np.array([-0.06, 0.02, 0.0, 0.0, 0.0], dtype=np.float64)

        # World coordinates of the 4 board texture corners (exact 90.0 px / 0.020 m scale)
        px_per_m = sq_px / 0.020
        m_margin = margin_px / px_per_m
        obj_corners = np.array(
            [
                [-m_margin, -m_margin, 0.0],
                [11 * 0.020 + m_margin, -m_margin, 0.0],
                [11 * 0.020 + m_margin, 8 * 0.020 + m_margin, 0.0],
                [-m_margin, 8 * 0.020 + m_margin, 0.0],
            ],
            dtype=np.float64,
        )
        src_pts = np.array([[0, 0], [w_b - 1, 0], [w_b - 1, h_b - 1], [0, h_b - 1]], dtype=np.float32)

        # Generate 15 varied tilted 3D poses across the 1600x1400 Mira220 FOV
        poses = [
            (0.00, 0.00, 0.00, -0.11, -0.08, 0.52),
            (0.25, 0.15, 0.05, -0.15, -0.10, 0.56),
            (-0.25, 0.18, -0.04, -0.07, -0.06, 0.55),
            (0.20, -0.22, 0.08, -0.12, -0.11, 0.60),
            (-0.22, -0.20, -0.07, -0.09, -0.05, 0.58),
            (0.32, 0.05, 0.12, -0.14, -0.09, 0.54),
            (-0.30, 0.08, -0.10, -0.08, -0.09, 0.57),
            (0.05, 0.30, 0.06, -0.11, -0.12, 0.59),
            (0.08, -0.28, -0.06, -0.13, -0.06, 0.62),
            (0.22, 0.24, 0.15, -0.16, -0.07, 0.53),
            (-0.24, 0.22, -0.14, -0.06, -0.10, 0.56),
            (0.18, -0.26, 0.10, -0.10, -0.04, 0.61),
            (-0.18, -0.24, -0.12, -0.14, -0.11, 0.55),
            (0.28, -0.12, -0.05, -0.07, -0.07, 0.58),
            (-0.12, 0.26, 0.09, -0.13, -0.08, 0.54),
        ]

        # Precompute undistorted->distorted remap grid for realistic lens distortion
        grid_x, grid_y = np.meshgrid(
            np.arange(MIRA220_WIDTH, dtype=np.float32),
            np.arange(MIRA220_HEIGHT, dtype=np.float32),
        )
        # Forward-distort ideal image via inverse map: map_x(u_d, v_d) = u_ideal
        pts_d = np.stack([grid_x.ravel(), grid_y.ravel()], axis=-1).reshape(-1, 1, 2)
        pts_u = cv2.undistortPoints(pts_d, K_true, dist_true, P=K_true).reshape(MIRA220_HEIGHT, MIRA220_WIDTH, 2)
        map_x = pts_u[:, :, 0].astype(np.float32)
        map_y = pts_u[:, :, 1].astype(np.float32)

        frames = []
        for rx, ry, rz, tx, ty, tz in poses:
            rvec = np.array([rx, ry, rz], dtype=np.float64)
            tvec = np.array([tx, ty, tz], dtype=np.float64)
            proj, _ = cv2.projectPoints(obj_corners, rvec, tvec, K_true, np.zeros(5))
            H = cv2.getPerspectiveTransform(src_pts, proj.reshape(4, 2).astype(np.float32))
            ideal = cv2.warpPerspective(
                board_img,
                H,
                (MIRA220_WIDTH, MIRA220_HEIGHT),
                flags=cv2.INTER_LINEAR,
                borderMode=cv2.BORDER_CONSTANT,
                borderValue=200,
            )
            distorted = cv2.remap(ideal, map_x, map_y, interpolation=cv2.INTER_LINEAR, borderValue=200)
            frames.append(distorted)

        result = calibrate_with_pose_disjoint_holdout(
            frames,
            camera_role="CAM0",
            physical_witness={"i2c_bus": 10, "module_id": "mira220-0", "lens_id": "6mm-f14", "focus_mark": "F3"},
        )
        self.assertEqual(result["status"], "validated")
        self.assertLessEqual(result["holdout_validation"]["rms_px"], 0.50)
        self.assertAlmostEqual(result["camera_matrix"][0][0], 2350.0, delta=35.0)

        # Must pass strict v2_calibration_importer gate cleanly!
        validated = validate_v2_intrinsics_payload(result, expected_camera_role="CAM0")
        self.assertEqual(validated["status"], "validated")


if __name__ == "__main__":
    unittest.main()
