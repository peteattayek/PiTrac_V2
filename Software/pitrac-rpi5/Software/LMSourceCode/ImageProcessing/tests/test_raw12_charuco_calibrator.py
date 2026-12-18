# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Synthetic unit test for M5a RAW12 ChArUco calibrator + v2_calibration_importer round-trip."""

from __future__ import annotations

import pathlib
import sys
import unittest
from unittest.mock import patch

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
    _dehomogenize_triangulated_points,
    _load_frame_gray_u8,
    _mono_intrinsics_input_digest,
    calibrate_all_mono_stereo_world,
    calibrate_stereo_and_world,
    calibrate_stereo_extrinsics,
    calibrate_with_pose_disjoint_holdout,
    create_v2_charuco_board,
    export_distortion_result_v1,
    main as calibrator_main,
    recalibrate_world_only,
    solve_world_registration,
    unpack_y12p_to_u16,
    write_y12p_with_sidecar,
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

        # Repeat captures sharing physical pose_ids (15 poses x 2 repeats = 30 frames) MUST stay
        # grouped strictly by pose ID (zero repeat leak across train/holdout)!
        rep_frames = [f for f in frames for _ in range(2)]
        rep_pose_ids = [f"POSE_{i:02d}" for i in range(len(frames)) for _ in range(2)]
        rep_res = calibrate_with_pose_disjoint_holdout(
            rep_frames,
            camera_role="CAM0",
            physical_witness={"i2c_bus": 10, "module_id": "mira220-0", "lens_id": "6mm-f14", "focus_mark": "F3"},
            pose_ids=rep_pose_ids,
        )
        self.assertEqual(rep_res["status"], "validated")
        self.assertEqual(rep_res["distinct_poses"], len(frames))
        self.assertEqual(rep_res["train_fit"]["num_frames"], 2 * rep_res["train_fit"]["num_poses"])
        self.assertEqual(rep_res["holdout_validation"]["num_frames"], 2 * rep_res["holdout_validation"]["num_poses"])
        self.assertEqual(
            rep_res["train_fit"]["num_poses"] + rep_res["holdout_validation"]["num_poses"],
            len(frames),
        )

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

            # Verify stereo holdout 3D metric error is enforced in `passed` AND monocular
            # world pose (world_cam1=None) stays explicitly provisional (`status=="fitted"`).
            if placement == "vertical_facing_lm":
                strict_st = calibrate_stereo_extrinsics(
                    pairs, cam0_intr, cam1_intr, max_holdout_3d_rms_mm=1e-6
                )
                self.assertEqual(strict_st["status"], "fitted")
                self.assertFalse(strict_st["holdout_validation"]["passed"])

                prov_solved = calibrate_stereo_and_world(
                    pairs, (world_pair[0], None), cam0_intr, cam1_intr, board_placement=placement
                )
                self.assertEqual(prov_solved["status"], "fitted")
                self.assertTrue(prov_solved["world_provisional"])
                self.assertFalse(prov_solved["world_registration"]["passed"])
                self.assertIsNone(prov_solved["world_3d_rms_mm"])

            # Verify standalone CLI --stereo subprocess path produces the same validated JSON
            if placement == "vertical_facing_lm":
                import json
                from pathlib import Path
                import subprocess
                import tempfile

                script_path = Path(__file__).resolve().parent.parent / "CameraTools" / "raw12_charuco_calibrator.py"
                with tempfile.TemporaryDirectory() as td:
                    td_p = Path(td)
                    c0_dir = td_p / "cam0"
                    c1_dir = td_p / "cam1"
                    c0_dir.mkdir()
                    c1_dir.mkdir()
                    for idx, (im0, im1) in enumerate(pairs):
                        cv2.imwrite(str(c0_dir / f"frame_{idx:04d}.png"), im0)
                        cv2.imwrite(str(c1_dir / f"frame_{idx:04d}.png"), im1)
                    w0_p = td_p / "world_cam0.png"
                    w1_p = td_p / "world_cam1.png"
                    cv2.imwrite(str(w0_p), world_pair[0])
                    cv2.imwrite(str(w1_p), world_pair[1])
                    c0_j = td_p / "cam0.json"
                    c1_j = td_p / "cam1.json"
                    c0_j.write_text(json.dumps(cam0_intr), encoding="utf-8")
                    c1_j.write_text(json.dumps(cam1_intr), encoding="utf-8")
                    out_j = td_p / "stereo_out.json"
                    proc = subprocess.run(
                        [
                            sys.executable,
                            "-B",
                            str(script_path),
                            "--stereo",
                            "--cam0-dir",
                            str(c0_dir),
                            "--cam1-dir",
                            str(c1_dir),
                            "--world-cam0",
                            str(w0_p),
                            "--world-cam1",
                            str(w1_p),
                            "--cam0-intrinsics",
                            str(c0_j),
                            "--cam1-intrinsics",
                            str(c1_j),
                            "--board-placement",
                            placement,
                            "--output",
                            str(out_j),
                        ],
                        capture_output=True,
                        text=True,
                        timeout=60,
                        check=False,
                    )
                    self.assertEqual(proc.returncode, 0, proc.stderr or proc.stdout)
                    cli_solved = json.loads(out_j.read_text(encoding="utf-8"))
                    self.assertEqual(cli_solved["status"], "validated")
                    self.assertLessEqual(cli_solved["holdout_rms_px"], 0.50)
                    self.assertLessEqual(cli_solved["world_3d_rms_mm"], 1.0)
                    self.assertEqual(len(cli_solved.get("cam0_intrinsics_sha256", "")), 64)
                    self.assertEqual(len(cli_solved.get("cam1_intrinsics_sha256", "")), 64)

                    # Check the independent web consumer against actual worker bytes, not a fabricated digest.
                    from v2_calibration_importer import CalibrationValidationError, _verify_stereo_mono_bindings
                    c0 = validate_v2_intrinsics_payload(cam0_intr)
                    c1 = validate_v2_intrinsics_payload(cam1_intr)
                    _verify_stereo_mono_bindings(cli_solved, c0, c1)
                    refocused = dict(c0, physical_witness=dict(c0["physical_witness"], focus_mark="F4"))
                    with self.assertRaises(CalibrationValidationError):
                        _verify_stereo_mono_bindings(cli_solved, refocused, c1)
                    bad_intr = dict(cam0_intr, physical_witness=dict(cam0_intr["physical_witness"], i2c_bus=10.9))
                    with self.assertRaisesRegex(ValueError, "physical witness"):
                        calibrate_stereo_and_world(pairs, world_pair, bad_intr, cam1_intr)

                    world_out = td_p / "world_only.json"
                    world_proc = subprocess.run(
                        [sys.executable, "-B", str(script_path), "--world-only", "--existing-stereo", str(out_j),
                         "--world-cam0", str(w0_p), "--world-cam1", str(w1_p),
                         "--cam0-intrinsics", str(c0_j), "--cam1-intrinsics", str(c1_j), "--output", str(world_out)],
                        capture_output=True, text=True, timeout=60, check=False,
                    )
                    self.assertEqual(world_proc.returncode, 0, world_proc.stderr or world_proc.stdout)
                    updated = json.loads(world_out.read_text(encoding="utf-8"))
                    self.assertTrue(updated["world_only_recalibrated"])
                    self.assertEqual(validate_v2_stereo_payload(updated)["status"], "validated")
                    _verify_stereo_mono_bindings(updated, c0, c1)
                    for key in ("R_10", "t_10", "baseline_m", "stereo_holdout_validation", "stereo_train_fit"):
                        self.assertEqual(updated[key], cli_solved[key])

                    # The actual CLI, not just the solver API, must honor repeated physical IDs.
                    pose_map = td_p / "pose-map.json"
                    pose_map.write_text(json.dumps({p.name: "one-pose" for p in c0_dir.iterdir()}))
                    same_pose = subprocess.run([*proc.args, "--pose-map", str(pose_map)],
                                               capture_output=True, text=True, timeout=60, check=False)
                    self.assertNotEqual(same_pose.returncode, 0)
                    self.assertIn("Insufficient distinct physical poses", same_pose.stderr)

                    # A named CAM1 reference must not silently become a successful
                    # single-camera PnP solve when decoding that file failed.
                    args = list(proc.args)
                    args[args.index("--world-cam1") + 1] = str(td_p / "missing.png")
                    bad_output = td_p / "bad-result.json"
                    args[args.index("--output") + 1] = str(bad_output)
                    bad = subprocess.run(args, capture_output=True, text=True, timeout=60, check=False)
                    self.assertNotEqual(bad.returncode, 0)
                    self.assertIn("--world-cam1", bad.stderr)
                    self.assertFalse(bad_output.exists())

    def test_wave3_duplicate_frames_pose_split_and_invalid_holdout_fraction(self) -> None:
        board, _ = create_v2_charuco_board()
        sq_px, margin_px = 90, 40
        w_b = CHARUCO_SQUARES_X * sq_px + 2 * margin_px
        h_b = CHARUCO_SQUARES_Y * sq_px + 2 * margin_px
        board_img = board.generateImage((w_b, h_b), marginSize=margin_px, borderBits=1)
        canvas = np.full((MIRA220_HEIGHT, MIRA220_WIDTH), 200, dtype=np.uint8)
        y0 = (MIRA220_HEIGHT - h_b) // 2
        x0 = (MIRA220_WIDTH - w_b) // 2
        canvas[y0 : y0 + h_b, x0 : x0 + w_b] = board_img

        witness = {"i2c_bus": 10, "module_id": "mira220-0", "lens_id": "6mm", "focus_mark": "F3"}

        # 15 identical copies of the same pose MUST be rejected (even with fake distinct pose_ids)!
        dup_frames = [canvas.copy() for _ in range(15)]
        with self.assertRaisesRegex(ValueError, "Insufficient distinct physical poses"):
            calibrate_with_pose_disjoint_holdout(dup_frames, camera_role="CAM0", physical_witness=witness)

        fake_ids = [f"P{i:02d}" for i in range(15)]
        with self.assertRaisesRegex(ValueError, "Insufficient distinct physical poses"):
            calibrate_with_pose_disjoint_holdout(
                dup_frames, camera_role="CAM0", physical_witness=witness, pose_ids=fake_ids
            )

        # Distinct subpixel translations of a frontoparallel target produced 0.15 px
        # holdout RMS but ~70,000 px focal length: they constrain no metric intrinsics.
        flat = [cv2.warpAffine(board_img, np.array([[0.78, 0, 235 + 16.71*(i % 5)],
                                                     [0, 0.78, 330 + 16.23*(i // 5)]]),
                               (MIRA220_WIDTH, MIRA220_HEIGHT), borderValue=200) for i in range(15)]
        with self.assertRaisesRegex(ValueError, "Degenerate calibration poses"):
            calibrate_with_pose_disjoint_holdout(flat, camera_role="CAM0", physical_witness=witness)

        from raw12_charuco_calibrator import _split_pose_groups
        self.assertEqual(_split_pose_groups([[0, 3], [1], [2]], ["V01", "T02", "T01", "V01"], 0.2, 2, 1), {0})
        with self.assertRaisesRegex(ValueError, "both fit and holdout"):
            _split_pose_groups([[0, 3], [1], [2]], ["V01", "T02", "T01", "T03"], 0.2, 2, 1)

        # Invalid holdout_fraction values MUST raise ValueError immediately (never infinite loop!)
        for bad_frac in (0.0, -0.2, 1.0, 1.5, float("nan"), float("inf")):
            with self.assertRaisesRegex(ValueError, "holdout_fraction"):
                calibrate_with_pose_disjoint_holdout(
                    dup_frames,
                    camera_role="CAM0",
                    physical_witness=witness,
                    holdout_fraction=bad_frac,
                )

    def test_wave3_signed_homogeneous_w_and_cheirality(self) -> None:
        R_10 = np.eye(3, dtype=np.float64)
        t_10 = np.array([-0.20, 0.0, 0.0], dtype=np.float64)

        # Negative W representing valid point (+0.10, -0.05, +0.80) in front of both cameras!
        pts4_neg_w = np.array([[-0.10], [0.05], [-0.80], [-1.0]], dtype=np.float64)
        pts_c0 = _dehomogenize_triangulated_points(pts4_neg_w, R_10, t_10)
        np.testing.assert_allclose(pts_c0, np.array([[0.10, -0.05, 0.80]]), atol=1e-12)

        # Near-zero |W| < 1e-12 MUST be rejected!
        pts4_zero_w = np.array([[0.10], [0.05], [0.80], [1e-15]], dtype=np.float64)
        with self.assertRaisesRegex(ValueError, "W"):
            _dehomogenize_triangulated_points(pts4_zero_w, R_10, t_10)

        pts4_neg_tiny_w = np.array([[0.10], [0.05], [0.80], [-5e-13]], dtype=np.float64)
        with self.assertRaisesRegex(ValueError, "W"):
            _dehomogenize_triangulated_points(pts4_neg_tiny_w, R_10, t_10)

        # Point behind CAM0 (Z < 0 after signed W division) MUST fail cheirality!
        pts4_behind_cam0 = np.array([[0.10], [0.05], [-0.80], [1.0]], dtype=np.float64)
        with self.assertRaisesRegex(ValueError, "non-positive depth"):
            _dehomogenize_triangulated_points(pts4_behind_cam0, R_10, t_10)

        # Point in front of CAM0 (Z=+0.10) but behind CAM1 (t_10.z = -0.50 -> Z_cam1 = -0.40) MUST fail!
        pts4_behind_cam1 = np.array([[0.0], [0.0], [0.10], [1.0]], dtype=np.float64)
        with self.assertRaisesRegex(ValueError, "non-positive depth"):
            _dehomogenize_triangulated_points(pts4_behind_cam1, R_10, np.array([-0.20, 0.0, -0.50]))

    def test_world_only_yaw_and_single_row_rejection(self) -> None:
        K = np.array([[2000., 0., 800.], [0., 2000., 700.], [0., 0., 1.]])
        cams = [
            dict(status="validated", camera_role=role, camera_matrix=K.tolist(), dist_coeffs=[0.] * 5,
                 calibration_revision=role + "-rev",
                 physical_witness=dict(i2c_bus=10 + i, module_id=role, lens_id="6mm", focus_mark="F3"))
            for i, role in enumerate(("CAM0", "CAM1"))
        ]
        existing = dict(status="validated", R_10=np.eye(3).tolist(), t_10=[-0.22, 0., 0.],
                        pose_disjoint=True, holdout_rms_px=0.19, sampson_rms_px=0.14,
                        R_world_from_cam0=BOARD_TO_WORLD_ROTATIONS["vertical_facing_lm"].tolist(),
                        cam0_calibration_revision="CAM0-rev", cam1_calibration_revision="CAM1-rev",
                        cam0_intrinsics_sha256=_mono_intrinsics_input_digest("CAM0", cams[0]),
                        cam1_intrinsics_sha256=_mono_intrinsics_input_digest("CAM1", cams[1]))
        board, _ = create_v2_charuco_board()
        obj = board.getChessboardCorners()
        yaw = np.deg2rad(12.)
        rvec = np.array([0., yaw, 0.])
        tvec = np.array([0., -0.08, 0.8])
        uv = [cv2.projectPoints(obj, rvec, t, K, None)[0] for t in (tvec, tvec + existing["t_10"])]
        pair = (np.zeros((8, 8), np.uint8), np.zeros((8, 8), np.uint8))

        for n in (len(obj), 10):
            detections = [(np.arange(n), obj[:n], points[:n]) for points in uv]
            with patch("raw12_charuco_calibrator.detect_charuco_corners_with_ids", side_effect=detections):
                updated = recalibrate_world_only(existing, pair, cams[0], cams[1])
            if n == 10:
                self.assertEqual(updated["status"], "fitted")
                self.assertTrue(updated["world_provisional"])
                self.assertIsNone(updated["world_3d_rms_mm"])
                self.assertEqual(updated["world_registration"]["num_board_rows"], 1)
                self.assertFalse(updated["world_registration"]["passed"])
            else:
                self.assertEqual(updated["status"], "validated")
                expected = np.asarray(existing["R_world_from_cam0"]) @ cv2.Rodrigues(rvec)[0].T
                np.testing.assert_allclose(updated["R_world_from_cam0"], expected, atol=1e-5)
                for key in ("R_10", "t_10", "holdout_rms_px", "cam0_calibration_revision", "cam1_calibration_revision"):
                    self.assertEqual(updated[key], existing[key])

        for stale in (dict(cams[0], calibration_revision="refocused"), dict(cams[0], dist_coeffs=[0.1] * 5)):
            with self.assertRaisesRegex(ValueError, "CAM0"):
                recalibrate_world_only(existing, pair, stale, cams[1])
        with self.assertRaisesRegex(ValueError, "validated"):
            recalibrate_world_only(dict(existing, status="fitted"), pair, cams[0], cams[1])

    def test_wave3_monocular_provisional_world_pose_and_stereo_metric_gate(self) -> None:
        board, _ = create_v2_charuco_board()
        sq_px, margin_px = 90, 40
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
        D0 = np.zeros(5, dtype=np.float64)

        rvec = np.array([0.05, -0.04, 0.0], dtype=np.float64)
        tvec = np.array([-0.11, -0.08, 0.72], dtype=np.float64)
        proj, _ = cv2.projectPoints(obj_corners, rvec, tvec, K0, D0)
        H = cv2.getPerspectiveTransform(src_pts, proj.reshape(4, 2).astype(np.float32))
        world_cam0 = cv2.warpPerspective(board_img, H, (MIRA220_WIDTH, MIRA220_HEIGHT), borderValue=200)

        cam0_intr = {
            "status": "validated",
            "camera_role": "CAM0",
            "image_size": [MIRA220_WIDTH, MIRA220_HEIGHT],
            "camera_matrix": K0.tolist(),
            "dist_coeffs": D0.tolist(),
            "holdout_validation": {"pose_disjoint": True, "rms_px": 0.12},
            "physical_witness": {"i2c_bus": 10, "module_id": "m0", "lens_id": "6mm", "focus_mark": "F3"},
        }
        world_mono = solve_world_registration(
            world_cam0,
            None,
            cam0_intr,
            None,
            np.eye(3, dtype=np.float64),
            np.array([-0.22, 0.0, 0.0], dtype=np.float64),
        )
        self.assertEqual(world_mono["method"], "cam0_pnp")
        self.assertTrue(world_mono["provisional"])
        self.assertFalse(world_mono["passed"])
        self.assertIsNone(world_mono["world_3d_rms_mm"])
        self.assertIsNone(world_mono["world_3d_max_mm"])
        self.assertIsInstance(world_mono["pnp_reproj_rms_px"], float)

    def test_wave3_padded_y12p_stride_bytes_and_schema_v1_adapter(self) -> None:
        import json
        import tempfile

        # 4x2 synthetic 12-bit image packed into stride_bytes=16 (6 payload bytes + 10 padding bytes/row)
        p = np.array([[0xABC, 0x123, 0xFFF, 0x001], [0x456, 0x789, 0x0F0, 0xF0F]], dtype=np.uint16)
        stride_bytes = 16
        padded = bytearray()
        for row in p:
            row_buf = bytearray()
            for c in range(0, 4, 2):
                a, b = int(row[c]), int(row[c + 1])
                row_buf.append((a >> 4) & 0xFF)
                row_buf.append((b >> 4) & 0xFF)
                row_buf.append((a & 0x0F) | ((b & 0x0F) << 4))
            row_buf.extend(b"\xEE" * (stride_bytes - len(row_buf)))
            padded.extend(row_buf)

        # Unannotated padded buffer MUST raise ValueError instead of silently shearing rows!
        with self.assertRaisesRegex(ValueError, "stride_bytes"):
            unpack_y12p_to_u16(bytes(padded), width=4, height=2)

        # Explicit stride_bytes MUST unpack exact pixels cleanly!
        unpacked = unpack_y12p_to_u16(bytes(padded), width=4, height=2, stride_bytes=stride_bytes)
        np.testing.assert_array_equal(unpacked, p)

        # Persisted sidecar metadata MUST be honored by _load_frame_gray_u8!
        with tempfile.TemporaryDirectory() as td:
            raw_path = pathlib.Path(td) / "padded_frame.raw12"
            sidecar = write_y12p_with_sidecar(raw_path, bytes(padded), width=4, height=2, stride_bytes=stride_bytes)
            self.assertTrue(sidecar.is_file())
            loaded_u8 = _load_frame_gray_u8(raw_path)
            self.assertIsNotNone(loaded_u8)
            np.testing.assert_array_equal(loaded_u8, (p >> 4).astype(np.uint8))

        # Verify result.schema.json adapter structure against the real schema required keys!
        schema_path = IMGPROC_DIR.parents[4] / "Hardware" / "Calibration" / "schemas" / "result.schema.json"
        schema = json.loads(schema_path.read_text(encoding="utf-8"))
        sample_mono = {
            "camera_role": "CAM0",
            "status": "validated",
            "image_size": [MIRA220_WIDTH, MIRA220_HEIGHT],
            "camera_matrix": [[2350.0, 0.0, 800.0], [0.0, 2350.0, 700.0], [0.0, 0.0, 1.0]],
            "dist_coeffs": [-0.06, 0.02, 0.0, 0.0, 0.0],
            "train_fit": {"num_frames": 12, "num_poses": 12, "rms_px": 0.14},
            "holdout_validation": {"pose_disjoint": True, "num_frames": 3, "num_poses": 3, "rms_px": 0.19, "max_frame_rms_px": 0.22},
            "physical_witness": {"i2c_bus": 10, "module_id": "m0", "lens_id": "6mm", "focus_mark": "F3"},
            "generated_at": "2026-12-05T12:00:00+00:00",
        }
        from jsonschema import Draft202012Validator, FormatChecker, ValidationError

        with self.assertRaisesRegex(ValueError, "evidence"):
            export_distortion_result_v1(sample_mono)
        # A synthetic *complete* 30-pose, 90-capture fit, not a production attestation.
        evidence = json.loads((schema_path.parents[1] / "templates/calibration-result.json").read_text())
        evidence.update(calibration_id="CAM0_fixture", session_id="CAM0_fixture")
        evidence["camera"].update(module_id="m0", lens_id="6mm", holder_id="fixture", filter_stack_id="fixture")
        evidence["target"].update(definition_sha256="a" * 64, measured_square_x_mm=20, measured_square_y_mm=20,
                                  print_scale_x_100_mm=100, print_scale_y_100_mm=100,
                                  flatness_verified=True, ir_contrast_verified=True)
        poses = [f"T{i:02d}" for i in range(1, 31)]
        evidence["fit"].update(pose_ids=poses, source_image_count=90, accepted_image_count=90,
                               detected_corner_count=900, max_native_px=0.2,
                               per_pose_residuals=[dict(pose_id=t, accepted_image_count=3, corner_count=30,
                                                       rms_native_px=0.14, max_native_px=0.2) for t in poses])
        evidence["validation"].update(pose_ids=["V01", "V02", "V03"], accepted_image_count=3)
        evidence["method"].update(opencv_version=cv2.__version__, opencv_build_sha256="b" * 64, solver="fixture",
                                  initial_camera_matrix=sample_mono["camera_matrix"], refinement_intensity_space="uint8-derivative",
                                  detector_settings_description="fixture", object_geometry_description="fixture", acceptance_criteria="fixture")
        evidence["evidence"]["fit_report_file"] = "fit.json"
        evidence["provenance"].update(session_manifest_file="session.json", session_manifest_sha256="c" * 64,
                                     source_images=[dict(pose_id=t, repeat=k, split="fit", archive=f"{t}_{k}.zip",
                                                         archive_sha256="d" * 64, frame_id=k, capture_id=f"{t}_{k}",
                                                         selected_utc=sample_mono["generated_at"])
                                                    for t in poses for k in (1, 2, 3)])
        sample_mono["train_fit"].update(num_frames=90, num_poses=30, pose_ids=poses)
        sample_mono["holdout_validation"]["pose_ids"] = ["V01", "V02", "V03"]
        sample_mono["holdout_validation"]["max_error_px"] = 0.35
        adapted = export_distortion_result_v1(sample_mono, evidence=evidence)
        Draft202012Validator(schema, format_checker=FormatChecker()).validate(adapted)
        self.assertEqual(adapted["status"], "fitted")
        self.assertEqual(adapted["validation"]["heldout_max_native_px"], 0.35)
        evidence["provenance"]["source_images"].pop()
        with self.assertRaises(ValidationError):
            export_distortion_result_v1(sample_mono, evidence=evidence)

    def test_solve_all_mono_stereo_world_cli_keep_intrinsics_and_fail_closed(self) -> None:
        import json
        import tempfile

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

        K0_true = np.array([[2350.0, 0.0, 800.0], [0.0, 2350.0, 700.0], [0.0, 0.0, 1.0]], dtype=np.float64)
        D0_true = np.array([-0.05, 0.02, 0.0, 0.0, 0.0], dtype=np.float64)
        K1_true = np.array([[2340.0, 0.0, 795.0], [0.0, 2340.0, 705.0], [0.0, 0.0, 1.0]], dtype=np.float64)
        D1_true = np.array([-0.04, 0.01, 0.0, 0.0, 0.0], dtype=np.float64)

        # Realistic rigid vertical-baseline Board v4 stereo rig (~185 mm baseline, converging inward).
        ang = np.deg2rad(14.0)
        R_10_true = np.array(
            [[1.0, 0.0, 0.0], [0.0, np.cos(ang), -np.sin(ang)], [0.0, np.sin(ang), np.cos(ang)]],
            dtype=np.float64,
        )
        t_10_true = np.array([0.005, 0.185, 0.010], dtype=np.float64)

        def make_remap(K: np.ndarray, D: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
            gx, gy = np.meshgrid(
                np.arange(MIRA220_WIDTH, dtype=np.float32),
                np.arange(MIRA220_HEIGHT, dtype=np.float32),
            )
            pts_d = np.stack([gx.ravel(), gy.ravel()], axis=-1).reshape(-1, 1, 2)
            pts_u = cv2.undistortPoints(pts_d, K, D, P=K).reshape(MIRA220_HEIGHT, MIRA220_WIDTH, 2)
            return pts_u[:, :, 0].astype(np.float32), pts_u[:, :, 1].astype(np.float32)

        mx0, my0 = make_remap(K0_true, D0_true)
        mx1, my1 = make_remap(K1_true, D1_true)

        def render_view(rvec: np.ndarray, tvec: np.ndarray, K: np.ndarray, mx: np.ndarray, my: np.ndarray) -> np.ndarray:
            proj, _ = cv2.projectPoints(obj_corners, rvec, tvec, K, np.zeros(5))
            H = cv2.getPerspectiveTransform(src_pts, proj.reshape(4, 2).astype(np.float32))
            ideal = cv2.warpPerspective(
                board_img,
                H,
                (MIRA220_WIDTH, MIRA220_HEIGHT),
                flags=cv2.INTER_LINEAR,
                borderMode=cv2.BORDER_CONSTANT,
                borderValue=200,
            )
            return cv2.remap(ideal, mx, my, interpolation=cv2.INTER_LINEAR, borderValue=200)

        def pack_u8_to_y12p(gray8: np.ndarray) -> bytes:
            u16 = (gray8.astype(np.uint16) << 4)
            p0 = u16[:, 0::2]
            p1 = u16[:, 1::2]
            packed = np.empty((gray8.shape[0], gray8.shape[1] // 2, 3), dtype=np.uint8)
            packed[:, :, 0] = (p0 >> 4) & 0xFF
            packed[:, :, 1] = (p1 >> 4) & 0xFF
            packed[:, :, 2] = (p0 & 0x0F) | ((p1 & 0x0F) << 4)
            return packed.tobytes()

        poses = [
            (0.00, 0.00, 0.00, -0.11, -0.09, 0.62),
            (0.24, 0.16, 0.05, -0.15, -0.11, 0.66),
            (-0.24, 0.18, -0.04, -0.07, -0.07, 0.64),
            (0.20, -0.22, 0.08, -0.12, -0.12, 0.72),
            (-0.22, -0.20, -0.07, -0.09, -0.06, 0.68),
            (0.30, 0.05, 0.11, -0.14, -0.10, 0.60),
            (-0.28, 0.08, -0.10, -0.08, -0.10, 0.69),
            (0.05, 0.28, 0.06, -0.11, -0.13, 0.71),
            (0.08, -0.26, -0.06, -0.13, -0.07, 0.75),
            (0.22, 0.24, 0.14, -0.16, -0.08, 0.63),
            (-0.24, 0.22, -0.13, -0.06, -0.11, 0.67),
            (0.18, -0.25, 0.10, -0.10, -0.05, 0.74),
            (-0.18, -0.24, -0.12, -0.14, -0.12, 0.65),
            (0.26, -0.12, -0.05, -0.07, -0.08, 0.70),
            (-0.12, 0.25, 0.09, -0.13, -0.09, 0.61),
            (0.15, 0.10, -0.08, -0.11, -0.08, 0.57),
        ]

        with tempfile.TemporaryDirectory(prefix="pitrac_solve_all_test_") as td:
            root = pathlib.Path(td)
            c0_dir = root / "cam0"
            c1_dir = root / "cam1"
            w_dir = root / "world"
            c0_dir.mkdir()
            c1_dir.mkdir()
            w_dir.mkdir()

            for idx, (rx, ry, rz, tx, ty, tz) in enumerate(poses, start=1):
                r0 = np.array([rx, ry, rz], dtype=np.float64)
                t0 = np.array([tx, ty, tz], dtype=np.float64)
                R0, _ = cv2.Rodrigues(r0)
                R1 = R_10_true @ R0
                t1 = R_10_true @ t0 + t_10_true
                r1, _ = cv2.Rodrigues(R1)
                im0 = render_view(r0, t0, K0_true, mx0, my0)
                im1 = render_view(r1.reshape(3), t1, K1_true, mx1, my1)
                (c0_dir / f"frame_{idx:04d}.raw12").write_bytes(pack_u8_to_y12p(im0))
                (c1_dir / f"frame_{idx:04d}.raw12").write_bytes(pack_u8_to_y12p(im1))

            # Add one single-camera mono-edge frame in CAM0 only (helps CAM0 mono, excluded from stereo pairs).
            r_mono = np.array([0.10, -0.18, 0.04], dtype=np.float64)
            t_mono = np.array([-0.18, -0.13, 0.66], dtype=np.float64)
            (c0_dir / "frame_0099.raw12").write_bytes(pack_u8_to_y12p(render_view(r_mono, t_mono, K0_true, mx0, my0)))

            # World pose (synchronized CAM0 + CAM1).
            rw0 = np.array([0.02, -0.02, 0.01], dtype=np.float64)
            tw0 = np.array([-0.11, -0.09, 0.66], dtype=np.float64)
            Rw0, _ = cv2.Rodrigues(rw0)
            Rw1 = R_10_true @ Rw0
            tw1 = R_10_true @ tw0 + t_10_true
            rw1, _ = cv2.Rodrigues(Rw1)
            w0_path = w_dir / "world_cam0.raw12"
            w1_path = w_dir / "world_cam1.raw12"
            w0_path.write_bytes(pack_u8_to_y12p(render_view(rw0, tw0, K0_true, mx0, my0)))
            w1_path.write_bytes(pack_u8_to_y12p(render_view(rw1.reshape(3), tw1, K1_true, mx1, my1)))

            # 1) Full CLI --mode solve-all round-trip (Mono CAM0 + Mono CAM1 + Stereo + World).
            out_all = root / "solve_all.json"
            out_c0 = root / "c0.json"
            out_c1 = root / "c1.json"
            out_st = root / "st.json"
            rc = calibrator_main([
                "--mode", "solve-all",
                "--cam0-dir", str(c0_dir),
                "--cam1-dir", str(c1_dir),
                "--world-cam0", str(w0_path),
                "--world-cam1", str(w1_path),
                "--cam0-i2c-bus", "10",
                "--cam0-module-id", "mira220-0",
                "--cam1-i2c-bus", "11",
                "--cam1-module-id", "mira220-1",
                "--lens-id", "6mm-f14",
                "--focus-mark", "0.66m",
                "--board-placement", "vertical_facing_lm",
                "--origin-offset-world-m", "0.05,-0.02,0.01",
                "--cam0-output", str(out_c0),
                "--cam1-output", str(out_c1),
                "--stereo-output", str(out_st),
                "--output", str(out_all),
            ])
            self.assertEqual(rc, 0)
            res = json.loads(out_all.read_text(encoding="utf-8"))
            self.assertTrue(res["ok"])
            self.assertTrue(res["all_validated"])
            self.assertEqual(res["status"], "validated")
            self.assertIsNone(res["failed_stage"])
            self.assertEqual(res["summary"]["cam0_frames"], 17)
            self.assertEqual(res["summary"]["cam1_frames"], 16)
            self.assertEqual(res["summary"]["stereo_pairs"], 16)
            self.assertLessEqual(res["summary"]["cam0_holdout_rms_px"], 0.50)
            self.assertLessEqual(res["summary"]["cam1_holdout_rms_px"], 0.50)
            self.assertLessEqual(res["summary"]["stereo_holdout_rms_px"], 0.50)
            self.assertLessEqual(res["summary"]["world_3d_rms_mm"], 3.0)
            self.assertAlmostEqual(res["summary"]["baseline_mm"], float(np.linalg.norm(t_10_true)) * 1000.0, delta=4.0)
            self.assertTrue(out_c0.is_file() and out_c1.is_file() and out_st.is_file())

            # Every solved artifact must clear strict v2_calibration_importer validation.
            v_c0 = validate_v2_intrinsics_payload(res["cam0_mono"], expected_camera_role="CAM0")
            v_c1 = validate_v2_intrinsics_payload(res["cam1_mono"], expected_camera_role="CAM1")
            v_st = validate_v2_stereo_payload(res["stereo_world"])
            self.assertEqual(v_c0["status"], "validated")
            self.assertEqual(v_c1["status"], "validated")
            self.assertEqual(v_st["status"], "validated")

            # 2) --keep-intrinsics path reuses locked intrinsics and validates stereo + world.
            out_keep = root / "solve_keep.json"
            rc_keep = calibrator_main([
                "--mode", "solve-all",
                "--keep-intrinsics",
                "--cam0-intrinsics", str(out_c0),
                "--cam1-intrinsics", str(out_c1),
                "--cam0-dir", str(c0_dir),
                "--cam1-dir", str(c1_dir),
                "--world-cam0", str(w0_path),
                "--world-cam1", str(w1_path),
                "--board-placement", "mat_flat",
                "--output", str(out_keep),
            ])
            self.assertEqual(rc_keep, 0)
            res_keep = json.loads(out_keep.read_text(encoding="utf-8"))
            self.assertTrue(res_keep["all_validated"])
            self.assertTrue(res_keep["keep_intrinsics"])
            self.assertEqual(res_keep["stereo_world"]["board_placement"], "mat_flat")

            # 3) Corrupted world pose (blank image) fails closed with exit code 2, no stage outputs written.
            bad_w0 = w_dir / "bad_world.raw12"
            bad_w0.write_bytes(pack_u8_to_y12p(np.full((MIRA220_HEIGHT, MIRA220_WIDTH), 30, dtype=np.uint8)))
            out_bad = root / "solve_bad.json"
            bad_st_out = root / "bad_st.json"
            rc_bad = calibrator_main([
                "--mode", "solve-all",
                "--keep-intrinsics",
                "--cam0-intrinsics", str(out_c0),
                "--cam1-intrinsics", str(out_c1),
                "--cam0-dir", str(c0_dir),
                "--cam1-dir", str(c1_dir),
                "--world-cam0", str(bad_w0),
                "--world-cam1", str(w1_path),
                "--stereo-output", str(bad_st_out),
                "--output", str(out_bad),
            ])
            self.assertEqual(rc_bad, 2)
            res_bad = json.loads(out_bad.read_text(encoding="utf-8"))
            self.assertFalse(res_bad["all_validated"])
            self.assertEqual(res_bad["status"], "fitted")
            self.assertEqual(res_bad["failed_stage"], "world_registration")
            self.assertIn("World Pose", res_bad["weak_regions"][0])
            self.assertFalse(bad_st_out.exists())

            # 4) Unvalidated locked intrinsics fail closed cleanly.
            bad_intr = dict(res["cam0_mono"])
            bad_intr["status"] = "fitted"
            res_bad_lock = calibrate_all_mono_stereo_world(
                cam0_dir=c0_dir,
                cam1_dir=c1_dir,
                world_cam0=w0_path,
                world_cam1=w1_path,
                keep_intrinsics=True,
                cam0_intrinsics=bad_intr,
                cam1_intrinsics=res["cam1_mono"],
            )
            self.assertFalse(res_bad_lock["all_validated"])
            self.assertEqual(res_bad_lock["failed_stage"], "locked_intrinsics")

            # Locked intrinsics from the DB carry a top-level pose_disjoint
            # witness; a "validated" label alone cannot override bad RMS.
            args = dict(cam0_dir=c0_dir, cam1_dir=c1_dir, world_cam0=w0_path,
                        world_cam1=w1_path, keep_intrinsics=True,
                        cam0_intrinsics=v_c0, cam1_intrinsics=v_c1)
            for limit in ({"holdout_rms_limit_px": 0.51}, {"max_world_3d_rms_mm": 3.01}):
                rejected = calibrate_all_mono_stereo_world(**args, **limit)
                self.assertFalse(rejected["all_validated"])
                self.assertEqual(rejected["failed_stage"], "validation")
            invalid_lock = dict(v_c0, holdout_rms_px=0.51)
            rejected = calibrate_all_mono_stereo_world(**dict(args, cam0_intrinsics=invalid_lock))
            self.assertEqual(rejected["failed_stage"], "locked_intrinsics")
            self.assertTrue(rejected["weak_regions"])

            bad_w0.write_bytes(b"truncated")
            truncated = calibrate_all_mono_stereo_world(**dict(args, world_cam0=bad_w0))
            self.assertFalse(truncated["all_validated"])
            self.assertEqual(truncated["failed_stage"], "world_registration")
            self.assertIn("World Pose", truncated["weak_regions"][0])

    def test_dim_raw12_affine_normalization_calibrates_and_ignores_dark_noise(self) -> None:
        import tempfile
        from raw12_charuco_calibrator import detect_charuco_corners_with_ids, u16_to_linear_u8

        board, detector = create_v2_charuco_board()
        sq_px, margin_px = 90, 40
        w_b = CHARUCO_SQUARES_X * sq_px + 2 * margin_px
        h_b = CHARUCO_SQUARES_Y * sq_px + 2 * margin_px
        board_img = board.generateImage((w_b, h_b), marginSize=margin_px, borderBits=1)
        K_true = np.array([[2350.0, 0.0, 800.0], [0.0, 2350.0, 700.0], [0.0, 0.0, 1.0]], dtype=np.float64)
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

        def pack_u16_y12p(u16: np.ndarray) -> bytes:
            u16c = np.clip(u16, 0, 4095).astype(np.uint16)
            p0 = u16c[:, 0::2]
            p1 = u16c[:, 1::2]
            packed = np.empty((u16c.shape[0], u16c.shape[1] // 2, 3), dtype=np.uint8)
            packed[:, :, 0] = (p0 >> 4) & 0xFF
            packed[:, :, 1] = (p1 >> 4) & 0xFF
            packed[:, :, 2] = (p0 & 0x0F) | ((p1 & 0x0F) << 4)
            return packed.tobytes()

        poses = [
            (0.00, 0.00, 0.00, -0.11, -0.08, 0.56),
            (0.24, 0.14, 0.05, -0.15, -0.10, 0.60),
            (-0.24, 0.16, -0.04, -0.07, -0.06, 0.58),
            (0.20, -0.20, 0.08, -0.12, -0.11, 0.64),
            (-0.22, -0.18, -0.07, -0.09, -0.05, 0.62),
            (0.30, 0.05, 0.11, -0.14, -0.09, 0.57),
            (-0.28, 0.08, -0.10, -0.08, -0.09, 0.61),
            (0.05, 0.28, 0.06, -0.11, -0.12, 0.63),
            (0.08, -0.26, -0.06, -0.13, -0.06, 0.66),
            (0.22, 0.22, 0.14, -0.16, -0.07, 0.57),
            (-0.24, 0.20, -0.13, -0.06, -0.10, 0.60),
            (0.18, -0.24, 0.10, -0.10, -0.04, 0.65),
            (-0.18, -0.22, -0.11, -0.14, -0.11, 0.59),
            (0.26, -0.12, -0.05, -0.07, -0.07, 0.62),
            (-0.12, 0.24, 0.09, -0.13, -0.08, 0.58),
        ]

        with tempfile.TemporaryDirectory(prefix="pitrac_dim_raw12_") as td:
            td_p = pathlib.Path(td)
            loaded_frames = []
            for i, (rx, ry, rz, tx, ty, tz) in enumerate(poses):
                rvec = np.array([rx, ry, rz], dtype=np.float64)
                tvec = np.array([tx, ty, tz], dtype=np.float64)
                proj, _ = cv2.projectPoints(obj_corners, rvec, tvec, K_true, np.zeros(5))
                H = cv2.getPerspectiveTransform(src_pts, proj.reshape(4, 2).astype(np.float32))
                ideal = cv2.warpPerspective(
                    board_img, H, (MIRA220_WIDTH, MIRA220_HEIGHT), flags=cv2.INTER_LINEAR, borderValue=15
                )
                # Dim 12-bit strobe-lit frame: black squares ~180 DN, white squares ~450 DN (raw >>4 is ~11..28!).
                u16_dim = (180.0 + (ideal.astype(np.float32) / 255.0) * 270.0).astype(np.uint16)
                raw_path = td_p / f"dim_{i:04d}.raw12"
                raw_path.write_bytes(pack_u16_y12p(u16_dim))

                # u16_to_linear_u8 remains pure backward-compatible >>4 shift.
                if i == 0:
                    np.testing.assert_array_equal(u16_to_linear_u8(u16_dim), (u16_dim >> 4).astype(np.uint8))

                loaded = _load_frame_gray_u8(raw_path)
                self.assertIsNotNone(loaded)
                found = detect_charuco_corners_with_ids(loaded, board, detector, min_corners=12)
                self.assertIsNotNone(found, f"Dim .raw12 frame {i} failed corner detection")
                self.assertGreaterEqual(len(found[0]), 40, f"Expected >=40 corners on dim frame {i}, got {len(found[0])}")
                loaded_frames.append(loaded)

            # Full pose-disjoint mono calibration over dim .raw12 frames must validate cleanly!
            res = calibrate_with_pose_disjoint_holdout(
                loaded_frames,
                camera_role="CAM0",
                physical_witness={"i2c_bus": 10, "module_id": "m0", "lens_id": "6mm", "focus_mark": "F3"},
            )
            self.assertEqual(res["status"], "validated")
            self.assertLessEqual(res["holdout_validation"]["rms_px"], 0.50)

            # Empty/dark noise frame (~150 +- 10 DN, span < 80 DN) must NOT be stretched into noise or false corners!
            rng = np.random.default_rng(42)
            noise_u16 = np.clip(rng.normal(150.0, 10.0, size=(MIRA220_HEIGHT, MIRA220_WIDTH)), 120, 180).astype(np.uint16)
            noise_path = td_p / "dark_noise.raw12"
            noise_path.write_bytes(pack_u16_y12p(noise_u16))
            noise_u8 = _load_frame_gray_u8(noise_path)
            self.assertIsNotNone(noise_u8)
            self.assertLessEqual(int(noise_u8.max()), 15)
            self.assertIsNone(detect_charuco_corners_with_ids(noise_u8, board, detector, min_corners=4))


if __name__ == "__main__":
    unittest.main()
