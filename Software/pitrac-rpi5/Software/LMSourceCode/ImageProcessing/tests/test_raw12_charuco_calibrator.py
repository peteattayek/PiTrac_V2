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
    BOARD_TO_WORLD_ROTATIONS,
    CHARUCO_SQUARE_LEN_M,
    CHARUCO_SQUARES_X,
    CHARUCO_SQUARES_Y,
    MIRA220_HEIGHT,
    MIRA220_WIDTH,
    calibrate_stereo_and_world,
    calibrate_with_pose_disjoint_holdout,
    create_v2_charuco_board,
    unpack_y12p_to_u16,
)
from v2_calibration_importer import (
    validate_v2_intrinsics_payload,
    validate_v2_stereo_payload,
)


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

    def test_synthetic_stereo_extrinsics_and_world_registration_roundtrip(self) -> None:
        board, _ = create_v2_charuco_board()
        sq_px = 90
        margin_px = 40
        w_b = CHARUCO_SQUARES_X * sq_px + 2 * margin_px
        h_b = CHARUCO_SQUARES_Y * sq_px + 2 * margin_px
        board_img = board.generateImage((w_b, h_b), marginSize=margin_px, borderBits=1)

        px_per_m = sq_px / CHARUCO_SQUARE_LEN_M
        m_margin = margin_px / px_per_m
        obj_corners = np.array(
            [
                [-m_margin, -m_margin, 0.0],
                [CHARUCO_SQUARES_X * CHARUCO_SQUARE_LEN_M + m_margin, -m_margin, 0.0],
                [CHARUCO_SQUARES_X * CHARUCO_SQUARE_LEN_M + m_margin, CHARUCO_SQUARES_Y * CHARUCO_SQUARE_LEN_M + m_margin, 0.0],
                [-m_margin, CHARUCO_SQUARES_Y * CHARUCO_SQUARE_LEN_M + m_margin, 0.0],
            ],
            dtype=np.float64,
        )
        src_pts = np.array([[0, 0], [w_b - 1, 0], [w_b - 1, h_b - 1], [0, h_b - 1]], dtype=np.float32)

        K0 = np.array([[2350.0, 0.0, 800.0], [0.0, 2350.0, 700.0], [0.0, 0.0, 1.0]], dtype=np.float64)
        D0 = np.array([-0.05, 0.015, 0.0, 0.0, 0.0], dtype=np.float64)
        K1 = np.array([[2365.0, 0.0, 795.0], [0.0, 2365.0, 706.0], [0.0, 0.0, 1.0]], dtype=np.float64)
        D1 = np.array([-0.06, 0.020, 0.0, 0.0, 0.0], dtype=np.float64)

        # True stereo relative pose: CAM1 shifted +220 mm right along +X_cam0 with 4 deg toe-in around Y
        toe_rad = np.deg2rad(4.0)
        R_10_true = np.array(
            [[np.cos(toe_rad), 0.0, np.sin(toe_rad)], [0.0, 1.0, 0.0], [-np.sin(toe_rad), 0.0, np.cos(toe_rad)]],
            dtype=np.float64,
        )
        t_10_true = np.array([-0.220, 0.004, 0.008], dtype=np.float64)

        # True world pose: CAM0 at (-0.11, -0.78, 0.24) looking along +Y with 6 deg downward pitch
        pitch_rad = np.deg2rad(-6.0)
        R_pitch = np.array(
            [[1.0, 0.0, 0.0], [0.0, np.cos(pitch_rad), -np.sin(pitch_rad)], [0.0, np.sin(pitch_rad), np.cos(pitch_rad)]],
            dtype=np.float64,
        )
        R_base = np.array([[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]], dtype=np.float64)
        R_w_c0_true = R_pitch @ R_base
        t_w_c0_true = np.array([-0.11, -0.78, 0.24], dtype=np.float64)

        grid_x, grid_y = np.meshgrid(
            np.arange(MIRA220_WIDTH, dtype=np.float32),
            np.arange(MIRA220_HEIGHT, dtype=np.float32),
        )
        pts_d = np.stack([grid_x.ravel(), grid_y.ravel()], axis=-1).reshape(-1, 1, 2)

        def make_remap(K: np.ndarray, D: np.ndarray):
            pts_u = cv2.undistortPoints(pts_d, K, D, P=K).reshape(MIRA220_HEIGHT, MIRA220_WIDTH, 2)
            return pts_u[:, :, 0].astype(np.float32), pts_u[:, :, 1].astype(np.float32)

        map0 = make_remap(K0, D0)
        map1 = make_remap(K1, D1)

        def render_view(R_c_b: np.ndarray, t_c_b: np.ndarray, K: np.ndarray, remap_xy) -> np.ndarray:
            rvec, _ = cv2.Rodrigues(R_c_b)
            proj, _ = cv2.projectPoints(obj_corners, rvec, t_c_b, K, np.zeros(5))
            H = cv2.getPerspectiveTransform(src_pts, proj.reshape(4, 2).astype(np.float32))
            ideal = cv2.warpPerspective(
                board_img,
                H,
                (MIRA220_WIDTH, MIRA220_HEIGHT),
                flags=cv2.INTER_LINEAR,
                borderMode=cv2.BORDER_CONSTANT,
                borderValue=200,
            )
            return cv2.remap(ideal, remap_xy[0], remap_xy[1], interpolation=cv2.INTER_LINEAR, borderValue=200)

        def render_stereo_pair(R_c0_b: np.ndarray, t_c0_b: np.ndarray):
            R_c1_b = R_10_true @ R_c0_b
            t_c1_b = R_10_true @ t_c0_b + t_10_true
            return render_view(R_c0_b, t_c0_b, K0, map0), render_view(R_c1_b, t_c1_b, K1, map1)

        # 14 synchronized stereo poses centered inside BOTH cameras' overlapping FOV (~0.75 m depth)
        stereo_poses = [
            (0.00, 0.00, 0.00, 0.00, -0.08, 0.72),
            (0.22, 0.14, 0.04, -0.02, -0.09, 0.75),
            (-0.22, 0.16, -0.04, 0.02, -0.07, 0.76),
            (0.18, -0.20, 0.06, -0.01, -0.10, 0.80),
            (-0.18, -0.18, -0.06, 0.01, -0.06, 0.78),
            (0.26, 0.05, 0.09, -0.03, -0.08, 0.74),
            (-0.25, 0.07, -0.08, 0.03, -0.09, 0.77),
            (0.05, 0.24, 0.05, 0.00, -0.11, 0.81),
            (0.07, -0.22, -0.05, -0.02, -0.06, 0.82),
            (0.20, 0.20, 0.11, 0.01, -0.07, 0.73),
            (-0.20, 0.18, -0.10, -0.01, -0.10, 0.79),
            (0.15, -0.22, 0.08, 0.02, -0.05, 0.83),
            (-0.16, -0.20, -0.09, -0.02, -0.10, 0.75),
            (0.24, -0.10, -0.04, 0.00, -0.08, 0.78),
        ]
        pairs = []
        for rx, ry, rz, tx, ty, tz in stereo_poses:
            R_c0_b, _ = cv2.Rodrigues(np.array([rx, ry, rz], dtype=np.float64))
            pairs.append(render_stereo_pair(R_c0_b, np.array([tx, ty, tz], dtype=np.float64)))

        # Validate per-camera intrinsics first (using ground-truth validated payloads so stereo error is isolated)
        cam0_intr = {
            "status": "validated",
            "camera_role": "CAM0",
            "image_size": [MIRA220_WIDTH, MIRA220_HEIGHT],
            "camera_matrix": K0.tolist(),
            "dist_coeffs": D0.tolist(),
            "holdout_validation": {"pose_disjoint": True, "rms_px": 0.12},
            "physical_witness": {"i2c_bus": 10, "module_id": "m0", "lens_id": "6mm", "focus_mark": "F3"},
        }
        cam1_intr = {
            "status": "validated",
            "camera_role": "CAM1",
            "image_size": [MIRA220_WIDTH, MIRA220_HEIGHT],
            "camera_matrix": K1.tolist(),
            "dist_coeffs": D1.tolist(),
            "holdout_validation": {"pose_disjoint": True, "rms_px": 0.14},
            "physical_witness": {"i2c_bus": 11, "module_id": "m1", "lens_id": "6mm", "focus_mark": "F3"},
        }

        board_center = np.array(
            [0.5 * CHARUCO_SQUARES_X * CHARUCO_SQUARE_LEN_M, 0.5 * CHARUCO_SQUARES_Y * CHARUCO_SQUARE_LEN_M, 0.0],
            dtype=np.float64,
        )

        # Test BOTH world placements: upright facing LM AND flat face-up on mat (with pitched-down rig for mat_flat)
        for placement, rig_pitch_deg, rig_t_w in (
            ("vertical_facing_lm", -6.0, np.array([-0.11, -0.78, 0.00], dtype=np.float64)),
            ("mat_flat", -35.0, np.array([-0.11, -0.62, 0.48], dtype=np.float64)),
        ):
            pr = np.deg2rad(rig_pitch_deg)
            Rp = np.array([[1.0, 0.0, 0.0], [0.0, np.cos(pr), -np.sin(pr)], [0.0, np.sin(pr), np.cos(pr)]])
            Rw_c0 = Rp @ R_base
            R_w_b = BOARD_TO_WORLD_ROTATIONS[placement]
            # X_world = R_w_b * (X_board - board_center) = Rw_c0 * X_cam0 + rig_t_w
            # => X_cam0 = Rw_c0^T * (R_w_b * X_board - R_w_b * board_center - rig_t_w)
            R_c0_b_w = Rw_c0.T @ R_w_b
            t_c0_b_w = Rw_c0.T @ (-(R_w_b @ board_center) - rig_t_w)
            world_pair = render_stereo_pair(R_c0_b_w, t_c0_b_w)

            solved = calibrate_stereo_and_world(
                pairs,
                world_pair,
                cam0_intr,
                cam1_intr,
                board_placement=placement,
            )
            self.assertEqual(solved["status"], "validated", f"Failed for placement={placement}: {solved}")
            self.assertLessEqual(solved["holdout_rms_px"], 0.50)
            self.assertLessEqual(solved["world_3d_rms_mm"], 1.0)
            self.assertEqual(solved["world_method"], "stereo_kabsch")
            self.assertAlmostEqual(solved["baseline_m"], float(np.linalg.norm(t_10_true)), delta=0.003)

            R_10_est = np.asarray(solved["R_10"], dtype=np.float64)
            err_10_deg = np.rad2deg(np.arccos(np.clip((np.trace(R_10_est @ R_10_true.T) - 1.0) * 0.5, -1.0, 1.0)))
            self.assertLess(err_10_deg, 0.5, f"R_10 angle error {err_10_deg:.3f} deg")

            Rw_est = np.asarray(solved["R_world_from_cam0"], dtype=np.float64)
            tw_est = np.asarray(solved["t_world_cam0"], dtype=np.float64)
            err_w_deg = np.rad2deg(np.arccos(np.clip((np.trace(Rw_est @ Rw_c0.T) - 1.0) * 0.5, -1.0, 1.0)))
            self.assertLess(err_w_deg, 0.5, f"R_world error {err_w_deg:.3f} deg for {placement}")
            self.assertLess(float(np.linalg.norm(tw_est - rig_t_w)), 0.005, f"t_world error too large for {placement}")

            # Must pass strict v2_calibration_importer stereo gate!
            validated_st = validate_v2_stereo_payload(solved)
            self.assertEqual(validated_st["status"], "validated")


if __name__ == "__main__":
    unittest.main()
