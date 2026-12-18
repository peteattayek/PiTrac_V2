# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Offline unit tests for Guided 6-8 fps ChArUco Calibration, 5x4 Heatmap & Atomic Solve All.

Covers:
1. GPL-2.0-only / GPL-3.0-or-later boundary + exact ChArUco board geometry parity.
2. GuidedStereoCoverageTracker: 5x4 heatmap updates, duplicate rejection, translation/scale/tilt
   novelty, clipped/dark/blurry/no-strobe rejection, mono-edge acceptance & cap, tilt+depth
   diversity gating, coaching suggestions, and resume-from-disk.
3. GuidedRaw12CalSession + V2CameraManager: single staircase across multi-frame sweep, rolling
   10s mC guard stopping < 30 mC, guaranteed finally teardown (strobe live off + release_lease +
   camd close) on stop / exception / timeout / WS disconnect / startup failure, world tagging,
   and atomic all-or-nothing solve_and_import_all_raw12.
4. server.py REST + WebSocket endpoints for guided calibration and solve-all.
"""

from __future__ import annotations

import ast
import asyncio
import base64
import json
import pathlib
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
from typing import Any, Dict, List, Optional, Tuple

import cv2
import numpy as np

WEB_DIR = pathlib.Path(__file__).resolve().parents[1]
IMGPROC_DIR = WEB_DIR.parent / "LMSourceCode" / "ImageProcessing"
if str(WEB_DIR) not in sys.path:
    sys.path.insert(0, str(WEB_DIR))

from guided_cal_coverage import (
    CHARUCO_DICTIONARY_NAME,
    CHARUCO_LEGACY_PATTERN,
    CHARUCO_MARKER_LEN_M,
    CHARUCO_SQUARE_LEN_M,
    CHARUCO_SQUARES_X,
    CHARUCO_SQUARES_Y,
    MIRA220_HEIGHT,
    MIRA220_WIDTH,
    GuidedStereoCoverageTracker,
)
from v2_camera_manager import (
    GUIDED_MAX_FRAMES_CAP,
    GUIDED_ROLLING_CHARGE_HARD_CAP_MC,
    GUIDED_ROLLING_CHARGE_SOFT_CAP_MC,
    GuidedRaw12CalSession,
    V2CameraManager,
)


# ---------------------------------------------------------------------------
# Synthetic Mira220 ChArUco Rendering Helpers (offline, zero hardware)
# ---------------------------------------------------------------------------

def _make_board_texture() -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    dictionary = cv2.aruco.getPredefinedDictionary(cv2.aruco.DICT_5X5_250)
    board = cv2.aruco.CharucoBoard(
        (CHARUCO_SQUARES_X, CHARUCO_SQUARES_Y),
        CHARUCO_SQUARE_LEN_M,
        CHARUCO_MARKER_LEN_M,
        dictionary,
    )
    board.setLegacyPattern(CHARUCO_LEGACY_PATTERN)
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
    return board_img, obj_corners, src_pts


_BOARD_IMG, _OBJ_CORNERS, _SRC_PTS = _make_board_texture()
_K_NOM = np.array([[2350.0, 0.0, 800.0], [0.0, 2350.0, 700.0], [0.0, 0.0, 1.0]], dtype=np.float64)


def _render_charuco_pose(
    rx: float,
    ry: float,
    rz: float,
    tx: float,
    ty: float,
    tz: float,
    *,
    width: int = 800,
    height: int = 700,
    bg: int = 30,
) -> np.ndarray:
    rvec = np.array([rx, ry, rz], dtype=np.float64)
    tvec = np.array([tx, ty, tz], dtype=np.float64)
    proj, _ = cv2.projectPoints(_OBJ_CORNERS, rvec, tvec, _K_NOM, np.zeros(5))
    pts = proj.reshape(4, 2).astype(np.float32)
    pts[:, 0] *= float(width) / float(MIRA220_WIDTH)
    pts[:, 1] *= float(height) / float(MIRA220_HEIGHT)
    H = cv2.getPerspectiveTransform(_SRC_PTS, pts)
    return cv2.warpPerspective(
        _BOARD_IMG,
        H,
        (width, height),
        flags=cv2.INTER_LINEAR,
        borderMode=cv2.BORDER_CONSTANT,
        borderValue=bg,
    )


def _pack_u16_to_y12p(u16: np.ndarray) -> bytes:
    u16c = np.clip(u16, 0, 4095).astype(np.uint16)
    p0 = u16c[:, 0::2]
    p1 = u16c[:, 1::2]
    packed = np.empty((u16c.shape[0], u16c.shape[1] // 2, 3), dtype=np.uint8)
    packed[:, :, 0] = (p0 >> 4) & 0xFF
    packed[:, :, 1] = (p1 >> 4) & 0xFF
    packed[:, :, 2] = (p0 & 0x0F) | ((p1 & 0x0F) << 4)
    return packed.tobytes()


def _pack_u8_to_y12p(gray8: np.ndarray) -> bytes:
    return _pack_u16_to_y12p(gray8.astype(np.uint16) << 4)


def _encode_jpeg_b64(gray: np.ndarray) -> str:
    ok, buf = cv2.imencode(".jpg", gray, [cv2.IMWRITE_JPEG_QUALITY, 85])
    assert ok
    return base64.b64encode(buf.tobytes()).decode("ascii")


# ---------------------------------------------------------------------------
# Mock Board Manager + Mock Persistent v4_camd Stream + Stub Config Manager
# ---------------------------------------------------------------------------

class FakeBoardSocket:
    def __init__(self) -> None:
        self.closed = False

    def close(self) -> None:
        self.closed = True


class FakeBoardManager:
    def __init__(
        self,
        *,
        target_gate_pct: int = 12,
        pulse_charge_mc: Optional[float] = None,
        open_load: bool = False,
        fail_pulse_on_n: Optional[int] = None,
    ) -> None:
        self.target_gate_pct = target_gate_pct
        self.pulse_charge_mc = pulse_charge_mc
        self.open_load = open_load
        self.fail_pulse_on_n = fail_pulse_on_n
        self.calls: List[Tuple[str, Dict[str, Any]]] = []
        self.sockets: List[FakeBoardSocket] = []
        self.arm_count = 0
        self.gate_commands: List[int] = []
        self.video_pulse_count = 0
        self.disarm_count = 0
        self.release_count = 0
        self._current_gate = 0

    def _open_session_socket(self, *, timeout_sec: Optional[float] = None) -> FakeBoardSocket:
        s = FakeBoardSocket()
        self.sockets.append(s)
        return s

    def _call_on_socket(self, sock: Any, op: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        p = dict(params or {})
        self.calls.append((op, p))
        if op == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "cal-lease-1"}}
        if op == "release_lease":
            self.release_count += 1
            return {"ok": True}
        if op == "run_supervised_cli":
            cmd = str(p.get("command", ""))
            intent = str(p.get("intent", ""))
            if cmd == "strobe live on confirm":
                self.arm_count += 1
                return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "output": "LIVE ARMED"}}
            if cmd == "strobe live off":
                self.disarm_count += 1
                return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "disarmed": True, "output": "strobe live: OFF (DRY)"}}
            if cmd.startswith("strobe gate "):
                self._current_gate = int(cmd.split()[-1])
                self.gate_commands.append(self._current_gate)
                return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "output": f"gate={self._current_gate}%"}}
            if cmd.startswith("strobe pulse "):
                if intent == "web_guided_cal_pulse":
                    self.video_pulse_count += 1
                    if self.fail_pulse_on_n is not None and self.video_pulse_count >= self.fail_pulse_on_n:
                        return {
                            "ok": True,
                            "data": {"status": 0, "outcome": "done", "complete": True, "output": "REFUSED: charge cap"},
                        }
                if self.open_load:
                    amps = 0.0
                elif self._current_gate >= self.target_gate_pct:
                    amps = 5.5
                else:
                    amps = round(0.45 * self._current_gate, 2)
                if self.pulse_charge_mc is not None and intent == "web_guided_cal_pulse":
                    mc_str = f", measured charge {self.pulse_charge_mc:.3f} mC"
                else:
                    mc_str = f", measured charge {amps * 20.0 / 1000.0:.3f} mC"
                out = f"{amps:.3f} A plateau, peak {amps + 0.2:.3f} A{mc_str}"
                return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "output": out}}
        return {"ok": False, "error": "UNKNOWN_OP"}


class FakeGuidedCamdStream:
    def __init__(
        self,
        frames: List[Tuple[str, str]],
        *,
        raise_on_grab: Optional[int] = None,
        strobe_detected: bool = True,
        raw12_payload: bytes = b"\x11\x22\x33" * (1600 * 1400 // 2),
    ) -> None:
        self.frames = frames
        self.raise_on_grab = raise_on_grab
        self.strobe_detected = strobe_detected
        self.raw12_payload = raw12_payload
        self.ready_event = {"event": "stream_ready", "base_mean0": 230.0, "base_mean1": 230.0}
        self.grab_calls = 0
        self.commit_calls = 0
        self.prepares = 0
        self.closed = False

    def send_cmd(self, cmd: Dict[str, Any]) -> Dict[str, Any]:
        c = cmd.get("cmd")
        if c == "prepare_strobe":
            self.prepares += 1
            return {"ok": True, "ready": True}
        if c == "grab":
            if cmd.get("after_strobe") and self.prepares != self.grab_calls + 1:
                raise AssertionError("strobe grab without pre-flash queue drain")
            self.grab_calls += 1
            if self.raise_on_grab is not None and self.grab_calls >= self.raise_on_grab:
                raise RuntimeError("Simulated v4_camd stream crash")
            idx = (self.grab_calls - 1) % len(self.frames)
            b0, b1 = self.frames[idx]
            return {
                "ok": True,
                "id": cmd.get("id", self.grab_calls),
                "strobe_detected": self.strobe_detected if cmd.get("after_strobe") else False,
                "cam0": {"mean12": 650.0, "max12": 2800.0, "dmean12": 420.0, "dmax12": 2500.0, "sat_frac": 0.0, "preview_b64": b0},
                "cam1": {"mean12": 640.0, "max12": 2750.0, "dmean12": 410.0, "dmax12": 2450.0, "sat_frac": 0.0, "preview_b64": b1},
            }
        if c == "commit_last":
            self.commit_calls += 1
            for k in ("cam0_raw12", "cam1_raw12"):
                p = cmd.get(k)
                if p:
                    fp = pathlib.Path(p)
                    fp.parent.mkdir(parents=True, exist_ok=True)
                    fp.write_bytes(self.raw12_payload)
            for k in ("cam0_grey8", "cam1_grey8"):
                p = cmd.get(k)
                if p:
                    fp = pathlib.Path(p)
                    fp.parent.mkdir(parents=True, exist_ok=True)
                    fp.write_bytes(b"P5\n2 2\n255\n\x01\x02\x03\x04")
            return {"ok": True, "committed": True}
        if c == "stop":
            return {"ok": True, "event": "stream_closed"}
        return {"ok": False, "error": "UNKNOWN_CMD"}

    def close(self) -> None:
        self.closed = True


class AtomicStubConfigManager:
    def __init__(self, initial: Optional[Dict[str, Any]] = None) -> None:
        self._lock = threading.RLock()
        self.values: Dict[str, Any] = dict(initial or {})
        self.batch_calls: List[Dict[str, Any]] = []

    def get_config(self, key: Optional[str] = None) -> Any:
        if key is None:
            return dict(self.values)
        return self.values.get(key)

    def set_config(self, key: str, value: Any) -> None:
        self.values[key] = value

    def set_calibration_batch(self, updates: Dict[str, Any]) -> Tuple[bool, str]:
        with self._lock:
            self.batch_calls.append(dict(updates))
            self.values.update(updates)
        return True, "ok"


# ---------------------------------------------------------------------------
# 1. License Boundary & Board Geometry Parity Tests
# ---------------------------------------------------------------------------

class TestBoundaryAndGeometryParity(unittest.TestCase):
    def test_web_server_files_never_import_gpl3_calibrator_or_boardd(self) -> None:
        for fname in ("guided_cal_coverage.py", "v2_camera_manager.py", "server.py"):
            tree = ast.parse((WEB_DIR / fname).read_text(encoding="utf-8"))
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    for alias in node.names:
                        self.assertNotIn("raw12_charuco_calibrator", alias.name)
                        self.assertNotIn("pitrac_boardd", alias.name)
                elif isinstance(node, ast.ImportFrom):
                    mod = node.module or ""
                    self.assertNotIn("raw12_charuco_calibrator", mod)
                    self.assertNotIn("pitrac_boardd", mod)

    def test_charuco_constants_match_standalone_calibrator_source(self) -> None:
        cal_src = (IMGPROC_DIR / "CameraTools" / "raw12_charuco_calibrator.py").read_text(encoding="utf-8")
        tree = ast.parse(cal_src)
        cal_consts: Dict[str, Any] = {}
        for node in tree.body:
            if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
                name = node.targets[0].id
                if name in (
                    "MIRA220_WIDTH",
                    "MIRA220_HEIGHT",
                    "CHARUCO_SQUARES_X",
                    "CHARUCO_SQUARES_Y",
                    "CHARUCO_SQUARE_LEN_M",
                    "CHARUCO_MARKER_LEN_M",
                ):
                    cal_consts[name] = ast.literal_eval(node.value)
        self.assertEqual(MIRA220_WIDTH, cal_consts["MIRA220_WIDTH"])
        self.assertEqual(MIRA220_HEIGHT, cal_consts["MIRA220_HEIGHT"])
        self.assertEqual(CHARUCO_SQUARES_X, cal_consts["CHARUCO_SQUARES_X"])
        self.assertEqual(CHARUCO_SQUARES_Y, cal_consts["CHARUCO_SQUARES_Y"])
        self.assertAlmostEqual(CHARUCO_SQUARE_LEN_M, cal_consts["CHARUCO_SQUARE_LEN_M"])
        self.assertAlmostEqual(CHARUCO_MARKER_LEN_M, cal_consts["CHARUCO_MARKER_LEN_M"])
        self.assertEqual(CHARUCO_DICTIONARY_NAME, "DICT_5X5_250")
        self.assertIn("DICT_5X5_250", cal_src)


# ---------------------------------------------------------------------------
# 2. GuidedStereoCoverageTracker Unit Tests
# ---------------------------------------------------------------------------

class TestGuidedStereoCoverageTracker(unittest.TestCase):
    def test_heatmap_novelty_duplicate_and_quality_rejections(self) -> None:
        tracker = GuidedStereoCoverageTracker()
        base_img = _render_charuco_pose(0.0, 0.0, 0.0, -0.11, -0.08, 0.62)

        # First pose accepted -> populates 5x4 heatmaps.
        ev1 = tracker.evaluate_pair(base_img, base_img)
        self.assertTrue(ev1["accepted"])
        self.assertEqual(ev1["accept_kind"], "stereo")
        self.assertEqual(ev1["reason"], "ACCEPTED")
        self.assertEqual(ev1["state"]["readiness"]["stereo_pairs"], 1)
        self.assertGreater(sum(sum(r) for r in ev1["state"]["heatmaps"]["cam0"]), 0)

        # Exact duplicate rejected as DUPLICATE_POSE, yet still valid as world_candidate_ok!
        ev_dup = tracker.evaluate_pair(base_img, base_img)
        self.assertFalse(ev_dup["accepted"])
        self.assertEqual(ev_dup["reason"], "DUPLICATE_POSE")
        self.assertTrue(ev_dup["world_candidate_ok"])
        self.assertEqual(tracker.accepted_stereo, 1)

        # Translation >= 110 px accepted.
        shifted = _render_charuco_pose(0.0, 0.0, 0.0, -0.17, -0.08, 0.62)
        ev_shift = tracker.evaluate_pair(shifted, shifted)
        self.assertTrue(ev_shift["accepted"], f"Expected shifted pose accepted, got {ev_shift['reason']}")

        # Scale change >= 12% accepted (move closer).
        closer = _render_charuco_pose(0.0, 0.0, 0.0, -0.11, -0.08, 0.50)
        ev_scale = tracker.evaluate_pair(closer, closer)
        self.assertTrue(ev_scale["accepted"], f"Expected closer pose accepted, got {ev_scale['reason']}")

        # Tilt shift >= 10 deg accepted.
        tilted = _render_charuco_pose(0.0, 0.35, 0.0, -0.11, -0.08, 0.62)
        ev_tilt = tracker.evaluate_pair(tilted, tilted)
        self.assertTrue(ev_tilt["accepted"], f"Expected tilted pose accepted, got {ev_tilt['reason']}")

        # Clipped 12-bit frame rejected (sat_frac >= 0.005 or max12 >= 3950).
        novel = _render_charuco_pose(0.32, -0.20, 0.0, -0.05, -0.11, 0.65)
        ev_clip1 = tracker.evaluate_pair(novel, novel, {"sat_frac": 0.01, "max12": 3200}, {"sat_frac": 0.0, "max12": 2400})
        self.assertFalse(ev_clip1["accepted"])
        self.assertEqual(ev_clip1["reason"], "CLIPPED")
        ev_clip2 = tracker.evaluate_pair(novel, novel, {"sat_frac": 0.0, "max12": 4020}, {"sat_frac": 0.0, "max12": 2400})
        self.assertFalse(ev_clip2["accepted"])
        self.assertEqual(ev_clip2["reason"], "CLIPPED")

        # Blurry frame rejected.
        blurry = cv2.GaussianBlur(novel, (21, 21), 8.0)
        ev_blur = tracker.evaluate_pair(blurry, blurry)
        self.assertFalse(ev_blur["accepted"])
        self.assertIn(ev_blur["reason"], ("BLURRY", "TOO_FEW_CORNERS", "NO_BOARD"))

        # Low-contrast / too dark frame rejected.
        dark = (novel.astype(np.float32) * 0.06 + 10.0).astype(np.uint8)
        ev_dark = tracker.evaluate_pair(dark, dark)
        self.assertFalse(ev_dark["accepted"])
        self.assertIn(ev_dark["reason"], ("TOO_DARK", "TOO_FEW_CORNERS", "NO_BOARD"))

        # No-board and strobe-miss rejections.
        blank = np.full((700, 800), 20, dtype=np.uint8)
        self.assertEqual(tracker.evaluate_pair(blank, blank)["reason"], "NO_BOARD")
        self.assertEqual(
            tracker.evaluate_pair(novel, novel, strobe_expected=True, strobe_detected=False)["reason"],
            "NO_STROBE",
        )

    def test_mono_edge_acceptance_and_cap(self) -> None:
        tracker = GuidedStereoCoverageTracker(max_mono_edge_frames=4)
        blank = np.full((700, 800), 20, dtype=np.uint8)
        # Put board on CAM0 outer-edge cells while CAM1 sees blank.
        edge_poses = [
            _render_charuco_pose(0.15, 0.15, 0.0, -0.22, -0.17, 0.62),
            _render_charuco_pose(-0.15, 0.15, 0.0, 0.01, -0.17, 0.62),
            _render_charuco_pose(0.15, -0.15, 0.0, -0.22, 0.01, 0.62),
        ]
        ev_a = tracker.evaluate_pair(edge_poses[0], blank)
        self.assertTrue(ev_a["accepted"])
        self.assertEqual(ev_a["accept_kind"], "mono_edge_cam0")
        ev_b = tracker.evaluate_pair(edge_poses[1], blank)
        self.assertTrue(ev_b["accepted"])
        self.assertEqual(ev_b["accept_kind"], "mono_edge_cam0")
        # 3rd CAM0 mono-edge must be capped (per-cam cap = max_mono_edge_frames // 2 = 2).
        ev_c = tracker.evaluate_pair(edge_poses[2], blank)
        self.assertFalse(ev_c["accepted"])
        self.assertEqual(ev_c["reason"], "TOO_FEW_CORNERS")

    def test_mono_rim_green_is_not_full_and_replay_bypasses_full(self) -> None:
        tracker = GuidedStereoCoverageTracker(max_cell_hits=4)
        for rx in (0.0, 0.32, -0.32):
            im = _render_charuco_pose(rx, 0.0, 0.0, 0.06, -0.20, 0.90)
            self.assertTrue(tracker.evaluate_pair(im, im)["accepted"])

        edge = _render_charuco_pose(0.0, -0.34, 0.0, 0.06, -0.20, 0.90)
        for cam in (0, 1):
            pair = (edge, None) if cam == 0 else (None, edge)
            ev = tracker.evaluate_pair(*pair, auto_commit=False)
            self.assertEqual(ev["accept_kind"], f"mono_edge_cam{cam}", ev["reason"])

        fourth = _render_charuco_pose(0.0, 0.34, 0.0, 0.06, -0.20, 0.90)
        self.assertTrue(tracker.evaluate_pair(fourth, fourth)["accepted"])
        for cam in (0, 1):
            pair = (edge, None) if cam == 0 else (None, edge)
            self.assertEqual(tracker.evaluate_pair(*pair)["reason"], "REGION_FULL")
            clipped = {"max12": 4095}
            self.assertEqual(tracker.evaluate_pair(*pair, clipped, clipped)["reason"], "CLIPPED")
            replay = tracker.evaluate_pair(*pair, enforce_cell_cap=False)
            self.assertEqual(replay["accept_kind"], f"mono_edge_cam{cam}", replay["reason"])
            self.assertEqual(tracker.evaluate_pair(*pair, enforce_cell_cap=False)["reason"], "DUPLICATE_POSE")

    def test_full_region_can_complete_depth_even_at_rounded_boundary(self) -> None:
        im = _render_charuco_pose(0.0, 0.0, 0.0, 0.06, -0.20, 0.90)
        for ratio in (1.24, 1.2498):
            tracker = GuidedStereoCoverageTracker(max_cell_hits=2)
            tracker._heatmap_cam0.fill(2)
            tracker._heatmap_cam1.fill(2)
            tracker._tilt_left_count = tracker._tilt_right_count = 1
            tracker._tilt_up_count = tracker._tilt_down_count = 1
            low = tracker._analyze_camera(im).scale / 1.26
            tracker._scales = [low, low, low * ratio, low * ratio]
            self.assertFalse(tracker.get_state()["readiness"]["diversity_ok"])
            ev = tracker.evaluate_pair(im, im)
            self.assertTrue(ev["accepted"], ev["reason"])
            self.assertTrue(ev["state"]["readiness"]["diversity_ok"])
            self.assertIsNone(ev["state"]["coaching"]["camera"])
            # At Max/cell=2 a two-hit amber rim is already full. Coach the
            # one open interior cell rather than another blocked rim pose.
            tracker._heatmap_cam1[1, 2] = 1
            coach = tracker.get_coaching_target()
            self.assertEqual((coach["camera"], coach["row"], coach["col"]), ("cam1", 1, 2))

    def test_dim_resume_prefers_usable_detection_over_blurry_full_board(self) -> None:
        # A bright strip compresses the affine board contrast. Gain 1 can
        # detect all 70 corners yet fail the ROI sharpness gate.
        im = _render_charuco_pose(0.08, 0.12, 0.02, -0.11, -0.08, 0.52,
                                  width=MIRA220_WIDTH, height=MIRA220_HEIGHT)
        im = cv2.GaussianBlur(im, (0, 0), 2.5)
        dim = (180 + im.astype(np.float32) * 600 / 255).astype(np.uint16)
        dim[:68, :] = 1950
        tracker = GuidedStereoCoverageTracker()
        raw_gain = tracker._analyze_camera((dim >> 4).astype(np.uint8))
        self.assertGreaterEqual(raw_gain.corner_count, 50)
        self.assertTrue(raw_gain.blurry)
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            for role in ("cam0", "cam1"):
                (root / role).mkdir()
                (root / role / "frame_0001.raw12").write_bytes(_pack_u16_to_y12p(dim))
            picked = tracker._analyze_camera(tracker._load_disk_frame(root / "cam0" / "frame_0001.raw12"))
            self.assertFalse(picked.blurry)
            self.assertEqual(picked.corner_count, (CHARUCO_SQUARES_X - 1) * (CHARUCO_SQUARES_Y - 1))
            self.assertEqual(tracker.load_existing_session(root)["loaded_stereo"], 1)

    def test_diversity_coaching_and_resume_from_disk(self) -> None:
        tracker = GuidedStereoCoverageTracker(target_stereo_pairs=8)
        # Sweep across outer corners, left/right/up/down tilts, and near/far depths.
        sweep = [
            (0.00, 0.00, 0.00, -0.24, -0.18, 0.56),   # top-left, near
            (0.00, 0.00, 0.00, 0.02, -0.18, 0.56),    # top-right, near
            (0.00, 0.00, 0.00, -0.24, 0.03, 0.56),    # bottom-left, near
            (0.00, 0.00, 0.00, 0.02, 0.03, 0.56),     # bottom-right, near
            (0.00, 0.42, 0.00, -0.11, -0.08, 0.64),   # tilt right
            (0.00, -0.42, 0.00, -0.11, -0.08, 0.64),  # tilt left
            (0.42, 0.00, 0.00, -0.11, -0.08, 0.64),   # tilt down
            (-0.42, 0.00, 0.00, -0.11, -0.08, 0.78),  # tilt up + far (scale ratio > 1.25)
        ]
        # Before world pose & sweep, coaching directs to an outer cell.
        c0 = tracker.get_coaching_target()
        self.assertIn("Move board to", c0["message"])

        with tempfile.TemporaryDirectory(prefix="pitrac_resume_test_") as td:
            root = pathlib.Path(td)
            (root / "cam0").mkdir()
            (root / "cam1").mkdir()
            (root / "world" / "cam0").mkdir(parents=True)
            (root / "world" / "cam1").mkdir(parents=True)

            for i, p in enumerate(sweep, start=1):
                im = _render_charuco_pose(*p, width=MIRA220_WIDTH, height=MIRA220_HEIGHT)
                ev = tracker.evaluate_pair(im, im)
                self.assertTrue(ev["accepted"], f"Pose #{i} rejected: {ev['reason']}")
                raw = _pack_u8_to_y12p(im)
                (root / "cam0" / f"frame_{i:04d}.raw12").write_bytes(raw)
                (root / "cam1" / f"frame_{i:04d}.raw12").write_bytes(raw)

            w_im = _render_charuco_pose(0.0, 0.0, 0.0, -0.11, -0.08, 0.64, width=MIRA220_WIDTH, height=MIRA220_HEIGHT)
            w_raw = _pack_u8_to_y12p(w_im)
            (root / "world" / "cam0" / "frame_0000.raw12").write_bytes(w_raw)
            (root / "world" / "cam1" / "frame_0000.raw12").write_bytes(w_raw)

            tracker.set_world_pose_captured(True)
            st = tracker.get_state()
            self.assertTrue(st["readiness"]["cam0_fov_ok"])
            self.assertTrue(st["readiness"]["cam1_fov_ok"])
            self.assertTrue(st["readiness"]["diversity_ok"])
            self.assertTrue(st["readiness"]["all_ready"])
            self.assertIn("Solve All", st["coaching"]["message"])

            # Fresh tracker resumes seamlessly from disk!
            resumed = GuidedStereoCoverageTracker(target_stereo_pairs=8)
            for role in ("cam0", "cam1"):
                (root / role / "frame_0009.raw12").write_bytes(raw)
            info = resumed.load_existing_session(root)
            self.assertEqual(info["skipped_files"], 1)
            self.assertEqual(info["loaded_stereo"], len(sweep))
            self.assertTrue(info["world_pose_captured"])
            self.assertEqual(info["state"]["heatmaps"], st["heatmaps"])
            self.assertTrue(info["state"]["readiness"]["all_ready"])

    def test_region_full_cell_cap_sliding_zero_cell_diversity_override_and_dim_resume(self) -> None:
        # Clamping (2..10), bool rejection, and state exposure.
        with self.assertRaises(ValueError):
            GuidedStereoCoverageTracker(max_cell_hits=True)  # type: ignore[arg-type]
        self.assertEqual(GuidedStereoCoverageTracker(max_cell_hits=1).max_cell_hits, 2)
        self.assertEqual(GuidedStereoCoverageTracker(max_cell_hits=99).max_cell_hits, 10)
        t_default = GuidedStereoCoverageTracker()
        self.assertEqual(t_default.get_state()["max_cell_hits"], 4)
        self.assertEqual(t_default.min_centroid_shift_px, 110.0)
        self.assertEqual(t_default.min_scale_delta_frac, 0.12)
        self.assertEqual(t_default.min_tilt_delta_deg, 10.0)

        # Tighter pose spacing rejects a ~70 px shift inside already-hit non-full cells.
        t_space = GuidedStereoCoverageTracker(max_cell_hits=4)
        p_center = _render_charuco_pose(0.0, 0.0, 0.0, -0.11, -0.08, 0.62)
        self.assertTrue(t_space.evaluate_pair(p_center, p_center)["accepted"])
        # ~68 px shift (~0.018 m at tz=0.62, f=2350) keeping identical cell footprint -> DUPLICATE_POSE.
        p_small = _render_charuco_pose(0.0, 0.0, 0.0, -0.128, -0.08, 0.62)
        ev_small = t_space.evaluate_pair(p_small, p_small)
        self.assertFalse(t_space._has_zero_hit_cell(ev_small["_pending"]["d0"].cells_hit, t_space._heatmap_cam0))
        self.assertFalse(ev_small["accepted"])
        self.assertEqual(ev_small["reason"], "DUPLICATE_POSE")

        # 1) Satisfy diversity on the left, then saturate a right-side region at max_cell_hits=3.
        tracker = GuidedStereoCoverageTracker(max_cell_hits=3)
        diversity_seed = [
            (0.00, 0.42, 0.00, -0.22, -0.14, 0.56),   # tilt right + near
            (0.00, -0.42, 0.00, -0.22, -0.14, 0.78),  # tilt left + far (scale ratio > 1.25)
            (0.42, 0.00, 0.00, -0.22, 0.02, 0.64),    # tilt down
            (-0.42, 0.00, 0.00, -0.22, 0.02, 0.64),   # tilt up
        ]
        for p in diversity_seed:
            im = _render_charuco_pose(*p)
            ev = tracker.evaluate_pair(im, im)
            self.assertTrue(ev["accepted"], f"Seed pose {p} rejected: {ev['reason']}")
        self.assertTrue(tracker.get_state()["readiness"]["diversity_ok"])

        # Right-side poses strictly inside the same saturated subset of right-side cells.
        # Use a compact far board (tz=0.92) in the top-right so all 4 poses touch the exact same cells.
        right_poses = [
            (0.00, 0.00, 0.00, 0.06, -0.20, 0.92),
            (0.00, 0.00, 0.35, 0.06, -0.20, 0.92),    # roll/novel via tilt? Check exact novelty below
            (0.25, 0.00, 0.00, 0.06, -0.20, 0.92),
            (-0.25, 0.00, 0.00, 0.06, -0.20, 0.92),
            (0.00, 0.28, 0.00, 0.06, -0.20, 0.92),
            (0.00, -0.28, 0.00, 0.06, -0.20, 0.92),
        ]
        accepted_right = 0
        got_region_full = False
        full_cells: set[Tuple[int, int]] = set()
        for p in right_poses:
            im = _render_charuco_pose(*p)
            ev = tracker.evaluate_pair(im, im)
            if ev["accepted"]:
                accepted_right += 1
                if accepted_right == 1:
                    full_cells = set(ev["_pending"]["d0"].cells_hit)
            elif ev["reason"] == "REGION_FULL":
                got_region_full = True
                self.assertTrue(ev["world_candidate_ok"])
                # Verify every cell touched by this blocked pose was indeed >= max_cell_hits.
                for r, c in ev["_pending"]["d0"].cells_hit:
                    self.assertGreaterEqual(int(tracker._heatmap_cam0[r, c]), 3)
                break
        self.assertGreaterEqual(accepted_right, 3)
        self.assertTrue(got_region_full, "Expected REGION_FULL once all touched right-side cells hit max_cell_hits=3")
        before_stereo = tracker.accepted_stereo

        # Sliding downward into a brand-new 0-hit cell while STILL overlapping an already-full cell MUST be ACCEPTED!
        slide_im = _render_charuco_pose(0.0, 0.0, 0.0, 0.06, -0.10, 0.85)
        ev_slide = tracker.evaluate_pair(slide_im, slide_im, auto_commit=False)
        slide_cells = set(ev_slide["_pending"]["d0"].cells_hit)
        self.assertTrue(
            any(int(tracker._heatmap_cam0[r, c]) >= 3 for (r, c) in slide_cells)
            and any(int(tracker._heatmap_cam0[r, c]) == 0 for (r, c) in slide_cells),
            f"Test pose should overlap a full cell and a 0-hit cell; cells={slide_cells}",
        )
        self.assertTrue(ev_slide["accepted"], f"Sliding into 0-hit cell should be ACCEPTED, got {ev_slide['reason']}")
        self.assertEqual(ev_slide["reason"], "ACCEPTED")
        tracker.commit_evaluation(ev_slide)
        self.assertEqual(tracker.accepted_stereo, before_stereo + 1)

        # 2) Missing tilt & depth diversity bins override REGION_FULL while not diversity_ok!
        t_div = GuidedStereoCoverageTracker(max_cell_hits=2)
        # Fill top-right cells with 2 poses that lack tilt_left, tilt_right, tilt_up, and depth spread.
        fill_a = _render_charuco_pose(0.28, 0.00, 0.00, 0.06, -0.20, 0.90)   # tilt_down
        fill_b = _render_charuco_pose(0.00, 0.00, 0.00, 0.06, -0.20, 0.90)   # flat (novel: tilt_delta ~16 deg)
        self.assertTrue(t_div.evaluate_pair(fill_a, fill_a)["accepted"])
        self.assertTrue(t_div.evaluate_pair(fill_b, fill_b)["accepted"])
        # Confirm flat cells are now full (== 2) and diversity is still missing.
        flat_cells = t_div.evaluate_pair(fill_b, fill_b, auto_commit=False)["_pending"]["d0"].cells_hit
        for r, c in flat_cells:
            self.assertGreaterEqual(int(t_div._heatmap_cam0[r, c]), 2)
        self.assertFalse(t_div.get_state()["readiness"]["diversity_ok"])

        # Missing tilt_left in the SAME full cells MUST override REGION_FULL and be ACCEPTED!
        tilt_left_im = _render_charuco_pose(0.00, -0.35, 0.00, 0.06, -0.20, 0.90)
        ev_tl = t_div.evaluate_pair(tilt_left_im, tilt_left_im)
        self.assertTrue(ev_tl["accepted"], f"Missing tilt_left should override REGION_FULL, got {ev_tl['reason']}")

        # Missing tilt_right & tilt_up in the SAME full cells also override REGION_FULL!
        tilt_right_im = _render_charuco_pose(0.00, 0.35, 0.00, 0.06, -0.20, 0.90)
        self.assertTrue(t_div.evaluate_pair(tilt_right_im, tilt_right_im)["accepted"])
        tilt_up_im = _render_charuco_pose(-0.35, 0.00, 0.00, 0.06, -0.20, 0.90)
        self.assertTrue(t_div.evaluate_pair(tilt_up_im, tilt_up_im)["accepted"])
        self.assertTrue(t_div.get_state()["readiness"]["diversity"]["tilt_ok"])
        self.assertFalse(t_div.get_state()["readiness"]["diversity"]["scale_ok"])

        # Depth/scale expansion in the SAME full cells overrides REGION_FULL until scale_ok!
        far_im = _render_charuco_pose(0.00, 0.00, 0.00, 0.08, -0.22, 1.18)
        ev_far = t_div.evaluate_pair(far_im, far_im)
        self.assertTrue(ev_far["accepted"], f"Scale expansion should override REGION_FULL, got {ev_far['reason']}")
        self.assertTrue(t_div.get_state()["readiness"]["diversity_ok"])

        # Now that diversity_ok is True, another novel pose in those full cells MUST return REGION_FULL!
        blocked_im = _render_charuco_pose(0.24, 0.24, 0.00, 0.06, -0.20, 0.90)
        ev_blk = t_div.evaluate_pair(blocked_im, blocked_im)
        self.assertFalse(ev_blk["accepted"])
        self.assertEqual(ev_blk["reason"], "REGION_FULL")

        # 3) load_existing_session() replays oversampled dim .raw12 frames (enforce_cell_cap=False + dim affine/g4 load).
        with tempfile.TemporaryDirectory(prefix="pitrac_dim_resume_") as td:
            root = pathlib.Path(td)
            (root / "cam0").mkdir()
            (root / "cam1").mkdir()
            disk_poses = [
                (0.00, 0.00, 0.00, 0.06, -0.20, 0.90),
                (0.32, 0.00, 0.00, 0.06, -0.20, 0.90),
                (-0.32, 0.00, 0.00, 0.06, -0.20, 0.90),
                (0.00, 0.34, 0.00, 0.06, -0.20, 0.90),
            ]
            for idx, p in enumerate(disk_poses, start=1):
                im8 = _render_charuco_pose(*p, width=MIRA220_WIDTH, height=MIRA220_HEIGHT, bg=30)
                # Map 0..255 -> dim 12-bit 180..450 DN (after >> 4: 11..28 u8, contrast ~17 < 25!).
                u16_dim = (180.0 + (im8.astype(np.float32) / 255.0) * 270.0).astype(np.uint16)
                raw = _pack_u16_to_y12p(u16_dim)
                (root / "cam0" / f"frame_{idx:04d}.raw12").write_bytes(raw)
                (root / "cam1" / f"frame_{idx:04d}.raw12").write_bytes(raw)
            reloaded = GuidedStereoCoverageTracker(max_cell_hits=2)
            info = reloaded.load_existing_session(root)
            self.assertEqual(info["loaded_stereo"], 4, f"Dim oversampled disk frames should replay cleanly: {info}")
            self.assertGreaterEqual(max(max(row) for row in info["state"]["heatmaps"]["cam0"]), 4)


# ---------------------------------------------------------------------------
# 3. GuidedRaw12CalSession + V2CameraManager Orchestration & Atomic Import
# ---------------------------------------------------------------------------

class TestGuidedSessionAndAtomicSolveAll(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="pitrac_guided_mgr_")
        self.root = pathlib.Path(self.tmp.name)
        self.charuco_dir = self.root / "charuco_v4"
        self.images_dir = self.root / "images"
        self.images_dir.mkdir()
        # Pre-render 12 distinct sharp ChArUco poses for fast streaming tests.
        poses = [
            (0.00, 0.00, 0.00, -0.22, -0.16, 0.56),
            (0.00, 0.00, 0.00, 0.00, -0.16, 0.56),
            (0.00, 0.00, 0.00, -0.22, 0.02, 0.56),
            (0.00, 0.00, 0.00, 0.00, 0.02, 0.56),
            (0.00, 0.35, 0.00, -0.11, -0.08, 0.62),
            (0.00, -0.35, 0.00, -0.11, -0.08, 0.62),
            (0.35, 0.00, 0.00, -0.11, -0.08, 0.62),
            (-0.35, 0.00, 0.00, -0.11, -0.08, 0.62),
            (0.20, 0.20, 0.12, -0.15, -0.10, 0.52),
            (-0.20, 0.20, -0.12, -0.06, -0.10, 0.72),
            (0.20, -0.20, -0.10, -0.14, -0.04, 0.68),
            (-0.20, -0.20, 0.10, -0.07, -0.12, 0.58),
        ]
        self.frames_b64 = [
            (_encode_jpeg_b64(_render_charuco_pose(*p)), _encode_jpeg_b64(_render_charuco_pose(*p)))
            for p in poses
        ]

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_strobe_sweep_walks_staircase_once_for_10_frames_and_disarms(self) -> None:
        bm = FakeBoardManager(target_gate_pct=12)
        stream = FakeGuidedCamdStream(self.frames_b64)
        mgr = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: stream,
        )

        # Must reject missing / non-literal confirm_live_flash!
        r_no = mgr.start_guided_cal_session(bm, use_strobe=True, confirm_live_flash="true")  # type: ignore[arg-type]
        self.assertFalse(r_no["ok"])
        self.assertEqual(r_no["error"], "CONFIRMATION_REQUIRED")
        self.assertEqual(bm.arm_count, 0)

        # Start 10-frame strobe sweep (staircase runs ONCE, then 10+ pulses on same lease!).
        r = mgr.start_guided_cal_session(
            bm,
            use_strobe=True,
            confirm_live_flash=True,
            target_amps=5.5,
            pulse_us=20,
            fps=8.0,
            max_frames=10,
            max_duration_s=45.0,
            step_pause_sec=0.0,
        )
        self.assertTrue(r["ok"], str(r))

        # Wait for auto-completion at max_frames=10.
        deadline = time.monotonic() + 8.0
        while mgr.is_guided_session_active() and time.monotonic() < deadline:
            time.sleep(0.05)

        st = mgr.get_guided_cal_status()
        self.assertFalse(st["active"])
        self.assertEqual(st["stop_reason"], "TARGET_FRAMES_REACHED")
        self.assertEqual(st["state"]["readiness"]["stereo_pairs"], 10)
        self.assertFalse(st["state"]["readiness"]["stereo_pairs_ok"])
        self.assertEqual(st["state"]["readiness"]["target_stereo_pairs"], 20)
        self.assertAlmostEqual(st["rolling_charge_mc"], (7 + 10) * 9 * 20 / 1000)
        # Key proof: ONE arm, ONE coarse(+3%)/fine(+1%) staircase (0,3,6,9,10,11,12%), 10 video pulses, ONE verified disarm!
        self.assertEqual(bm.arm_count, 1)
        self.assertEqual(bm.gate_commands, [0, 3, 6, 9, 10, 11, 12])
        self.assertEqual(bm.video_pulse_count, 10)
        self.assertEqual(bm.disarm_count, 1)
        self.assertEqual(bm.release_count, 1)
        self.assertTrue(bm.sockets[0].closed)
        self.assertTrue(stream.closed)
        self.assertTrue(st["disarmed"])
        self.assertEqual(len(list((self.charuco_dir / "cam0").glob("*.raw12"))), 10)
        self.assertEqual(len(list((self.charuco_dir / "cam1").glob("*.raw12"))), 10)

    def test_rolling_charge_budget_guard_stops_below_30_mc(self) -> None:
        # Three 0.18 mC probe bookings + 3 x 6 mC: a fourth would exceed 24.
        bm = FakeBoardManager(target_gate_pct=6, pulse_charge_mc=6.0)
        stream = FakeGuidedCamdStream(self.frames_b64)
        mgr = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: stream,
        )
        r = mgr.start_guided_cal_session(
            bm,
            use_strobe=True,
            confirm_live_flash=True,
            target_amps=5.5,
            pulse_us=20,
            fps=8.0,
            max_frames=30,
            step_pause_sec=0.0,
        )
        self.assertTrue(r["ok"])
        deadline = time.monotonic() + 8.0
        while mgr.is_guided_session_active() and time.monotonic() < deadline:
            time.sleep(0.05)

        st = mgr.get_guided_cal_status()
        self.assertFalse(st["active"])
        self.assertEqual(st["stop_reason"], "CHARGE_BUDGET_GUARD")
        self.assertEqual(bm.video_pulse_count, 3)
        self.assertAlmostEqual(st["rolling_charge_mc"], 18.54)
        self.assertLessEqual(st["rolling_charge_mc"], GUIDED_ROLLING_CHARGE_SOFT_CAP_MC)
        self.assertLess(st["rolling_charge_mc"], GUIDED_ROLLING_CHARGE_HARD_CAP_MC)
        self.assertEqual(bm.disarm_count, 1)
        self.assertEqual(bm.release_count, 1)
        self.assertTrue(stream.closed)
        self.assertTrue(st["disarmed"])

    def test_guaranteed_cleanup_on_stop_exception_timeout_ws_disconnect_and_startup_failure(self) -> None:
        # (1) Normal user stop
        bm1 = FakeBoardManager(target_gate_pct=6)
        s1 = FakeGuidedCamdStream([self.frames_b64[0]])  # identical frames -> won't hit max_frames
        mgr1 = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: s1,
        )
        self.assertTrue(mgr1.start_guided_cal_session(bm1, use_strobe=True, confirm_live_flash=True, fps=8.0, step_pause_sec=0.0)["ok"])
        # Concurrent start must be refused cleanly while active!
        r_dup = mgr1.start_guided_cal_session(bm1, use_strobe=False)
        self.assertFalse(r_dup["ok"])
        self.assertEqual(r_dup["error"], "SESSION_ALREADY_ACTIVE")
        deadline = time.monotonic() + 3
        while s1.commit_calls < 1 and time.monotonic() < deadline:
            time.sleep(0.01)
        stop_res = mgr1.stop_guided_cal_session(reason="USER_STOP")
        self.assertTrue(stop_res["ok"] and stop_res["disarmed"])
        self.assertEqual(bm1.disarm_count, 1)
        self.assertEqual(bm1.release_count, 1)
        self.assertTrue(bm1.sockets[0].closed and s1.closed)
        # Only 1 frame committed (subsequent duplicates caused zero extra disk writes!).
        self.assertEqual(s1.commit_calls, 1)

        # (2) Worker exception mid-stream
        bm2 = FakeBoardManager(target_gate_pct=6)
        s2 = FakeGuidedCamdStream(self.frames_b64, raise_on_grab=2)
        mgr2 = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: s2,
        )
        self.assertTrue(mgr2.start_guided_cal_session(bm2, use_strobe=True, confirm_live_flash=True, fps=8.0, step_pause_sec=0.0)["ok"])
        deadline = time.monotonic() + 5.0
        while mgr2.is_guided_session_active() and time.monotonic() < deadline:
            time.sleep(0.03)
        st2 = mgr2.get_guided_cal_status()
        self.assertEqual(st2["stop_reason"], "WORKER_EXCEPTION")
        self.assertTrue(st2["disarmed"])
        self.assertEqual(bm2.disarm_count, 1)
        self.assertEqual(bm2.release_count, 1)
        self.assertTrue(bm2.sockets[0].closed and s2.closed)

        # (3) Max duration timeout (via deterministic mock clock)
        bm3 = FakeBoardManager(target_gate_pct=6)
        s3 = FakeGuidedCamdStream([self.frames_b64[0]])
        fake_t = [100.0]

        def expired_open(_req):
            fake_t[0] += 5.0
            return s3

        mgr3 = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=expired_open,
        )
        self.assertFalse(
            mgr3.start_guided_cal_session(
                bm3, use_strobe=True, confirm_live_flash=True, fps=8.0, max_duration_s=5.0, step_pause_sec=0.0, clock_fn=lambda: fake_t[0]
            )["ok"]
        )
        deadline = time.monotonic() + 5.0
        while mgr3.is_guided_session_active() and time.monotonic() < deadline:
            time.sleep(0.03)
        st3 = mgr3.get_guided_cal_status()
        self.assertEqual(st3["stop_reason"], "MAX_DURATION_REACHED")
        self.assertEqual(bm3.video_pulse_count, 0)
        self.assertTrue(st3["disarmed"])
        self.assertEqual(bm3.disarm_count, 1)
        self.assertEqual(bm3.release_count, 1)
        self.assertTrue(bm3.sockets[0].closed and s3.closed)

        # (4) WebSocket disconnect triggers strobe stop + disarm after grace period
        bm4 = FakeBoardManager(target_gate_pct=6)
        s4 = FakeGuidedCamdStream([self.frames_b64[0]])
        mgr4 = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: s4,
        )
        loop = asyncio.new_event_loop()
        try:
            q: asyncio.Queue = asyncio.Queue(maxsize=4)
            sub_id = mgr4.register_guided_ws_subscriber(loop, q)
            self.assertTrue(
                mgr4.start_guided_cal_session(
                    bm4,
                    use_strobe=True,
                    confirm_live_flash=True,
                    fps=8.0,
                    step_pause_sec=0.0,
                    ws_disconnect_grace_s=0.15,
                )["ok"]
            )
            time.sleep(0.08)
            mgr4.unregister_guided_ws_subscriber(sub_id)
            deadline = time.monotonic() + 5.0
            while mgr4.is_guided_session_active() and time.monotonic() < deadline:
                time.sleep(0.03)
        finally:
            loop.close()
        st4 = mgr4.get_guided_cal_status()
        self.assertEqual(st4["stop_reason"], "WS_DISCONNECTED")
        self.assertTrue(st4["disarmed"])
        self.assertEqual(bm4.disarm_count, 1)
        self.assertEqual(bm4.release_count, 1)
        self.assertTrue(bm4.sockets[0].closed and s4.closed)

        # (5) Startup failure AFTER arming (camd busy) MUST still disarm & release lease!
        bm5 = FakeBoardManager(target_gate_pct=6)

        def fail_open(_req: Dict[str, Any]) -> Any:
            raise RuntimeError("CAMERA_BUSY: held by pitrac-lm")

        mgr5 = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=fail_open,
        )
        r5 = mgr5.start_guided_cal_session(bm5, use_strobe=True, confirm_live_flash=True, step_pause_sec=0.0)
        self.assertFalse(r5["ok"])
        self.assertTrue(r5["disarmed"])
        self.assertEqual(bm5.disarm_count, 1)
        self.assertEqual(bm5.release_count, 1)
        self.assertTrue(bm5.sockets[0].closed)

    def test_stop_during_startup_reserves_single_owner_and_never_arms_after_stop(self) -> None:
        bm = FakeBoardManager(target_gate_pct=6)
        mgr = V2CameraManager(charuco_dir=str(self.charuco_dir))
        result = {}
        with mgr._capture_lock:
            starter = threading.Thread(target=lambda: result.update(mgr.start_guided_cal_session(
                bm, use_strobe=True, confirm_live_flash=True, step_pause_sec=0.0)))
            starter.start()
            deadline = time.monotonic() + 2
            while not mgr.is_guided_session_active() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertTrue(mgr.is_guided_session_active())
            self.assertEqual(mgr.start_guided_cal_session()["error"], "SESSION_ALREADY_ACTIVE")
            self.assertEqual(mgr.reset_charuco_session()["error"], "GUIDED_SESSION_ACTIVE")
            pending = mgr.stop_guided_cal_session(wait_timeout_s=0)
            self.assertFalse(pending["ok"] or pending["disarmed"])
        starter.join(3)
        self.assertFalse(starter.is_alive())
        self.assertFalse(result["ok"])
        self.assertEqual(bm.calls, [])
        self.assertTrue(mgr.stop_guided_cal_session()["disarmed"])

    def test_worker_launch_failure_and_stop_inside_staircase(self) -> None:
        for scenario in ("worker", "staircase", "open_load"):
            with self.subTest(scenario=scenario):
                stream = FakeGuidedCamdStream(self.frames_b64)
                bm = FakeBoardManager(target_gate_pct=6, open_load=scenario == "open_load")
                mgr = V2CameraManager(charuco_dir=str(self.charuco_dir), guided_stream_factory=lambda _: stream)
                original_call = bm._call_on_socket
                def call(sock, op, params):
                    reply = original_call(sock, op, params)
                    if scenario == "staircase" and params.get("command") == "strobe gate 0":
                        mgr.stop_guided_cal_session(wait_timeout_s=0)
                    return reply
                bm._call_on_socket = call
                original_start = threading.Thread.start
                def start(thread):
                    if thread.name.startswith("pitrac-guided-cal-"):
                        raise RuntimeError("no worker")
                    original_start(thread)
                with patch.object(threading.Thread, "start", start):
                    result = mgr.start_guided_cal_session(
                        bm, use_strobe=True, confirm_live_flash=True, step_pause_sec=0)
                self.assertFalse(result["ok"])
                self.assertTrue(result["disarmed"])
                self.assertEqual((bm.arm_count, bm.disarm_count, bm.release_count), (1, 1, 1))
                self.assertTrue(bm.sockets[0].closed)
                if scenario == "worker":
                    self.assertTrue(stream.closed)
                elif scenario == "open_load":
                    self.assertEqual(bm.gate_commands[-1], 30)
                    self.assertEqual(result["error"], "OPEN_LOAD_STOP")
                else:
                    self.assertFalse(any(p.get("command", "").startswith("strobe pulse") for _, p in bm.calls))

    def test_charge_guard_across_restart_reset_and_window_expiry(self) -> None:
        now = [100.0]
        mgr = V2CameraManager(charuco_dir=str(self.charuco_dir),
                              guided_stream_factory=lambda _: FakeGuidedCamdStream(self.frames_b64, raise_on_grab=1))
        def run(bm):
            return mgr.start_guided_cal_session(bm, use_strobe=True, confirm_live_flash=True,
                                                pulse_us=40, step_pause_sec=0, clock_fn=lambda: now[0])
        # 64 x 40 us prior bookings, 3 probes and a 40 us pulse: 23.94 mC.
        mgr._guided_charge_window.extend([(now[0], 0.36)] * 64)
        b1 = FakeBoardManager(target_gate_pct=6)
        self.assertTrue(run(b1)["ok"])
        self.assertTrue(mgr._guided_session._done_event.wait(2))
        self.assertEqual(b1.video_pulse_count, 1)
        self.assertAlmostEqual(mgr.get_guided_cal_status()["rolling_charge_mc"], 23.94)
        mgr.reset_charuco_session()
        # Reset clears _guided_session, yet status must still report active 10 s charge truthfully.
        self.assertAlmostEqual(mgr.get_guided_cal_status()["rolling_charge_mc"], 23.94)
        b2 = FakeBoardManager(target_gate_pct=6)
        self.assertEqual(run(b2)["error"], "CHARGE_BUDGET_GUARD")
        self.assertFalse(any(p.get("command", "").startswith("strobe pulse") for _, p in b2.calls))
        self.assertEqual((b2.disarm_count, b2.release_count), (1, 1))
        now[0] += 10.01
        self.assertTrue(run(b2)["ok"])
        self.assertTrue(mgr._guided_session._done_event.wait(2))
        self.assertAlmostEqual(mgr.get_guided_cal_status()["rolling_charge_mc"], 0.90)

    def test_mono_and_stereo_share_cap_and_truncated_commit_does_not_count(self) -> None:
        blank = _encode_jpeg_b64(np.full((700, 800), 20, dtype=np.uint8))
        edge = _encode_jpeg_b64(_render_charuco_pose(0.15, 0.15, 0.0, -0.22, -0.17, 0.62))
        stream = FakeGuidedCamdStream([(edge, blank)] + self.frames_b64)
        mgr = V2CameraManager(charuco_dir=str(self.charuco_dir), guided_stream_factory=lambda _: stream)
        self.assertTrue(mgr.start_guided_cal_session(max_frames=10, fps=10)["ok"])
        self.assertTrue(mgr._guided_session._done_event.wait(5))
        status = mgr.get_guided_cal_status()
        self.assertEqual(status["committed_frames"], 10)
        self.assertEqual(status["session"]["paired_frames"], 9)
        self.assertEqual(status["state"]["readiness"]["mono_edge_cam0"], 1)
        self.assertEqual(stream.commit_calls, 10)
        stream = FakeGuidedCamdStream(self.frames_b64, raw12_payload=b"truncated")
        self.assertTrue(mgr.start_guided_cal_session()["ok"])
        self.assertTrue(mgr._guided_session._done_event.wait(3))
        failed = mgr.get_guided_cal_status()
        self.assertEqual(failed["stop_reason"], "COMMIT_FAILED")
        self.assertEqual(failed["state"]["readiness"]["stereo_pairs"], 0)
        self.assertEqual(failed["session"]["paired_frames"], 0)

        import os
        stream = FakeGuidedCamdStream(self.frames_b64)
        replace = os.replace
        def fail_second_pgm(src, dst):
            if dst.parent.name == "cam1" and dst.suffix == ".pgm":
                raise OSError("publication failed")
            replace(src, dst)
        with patch("v2_camera_manager.os.replace", fail_second_pgm):
            self.assertTrue(mgr.start_guided_cal_session()["ok"])
            self.assertTrue(mgr._guided_session._done_event.wait(3))
        self.assertEqual(mgr.get_guided_cal_status()["stop_reason"], "COMMIT_FAILED")
        self.assertEqual(list(self.charuco_dir.rglob("*.raw12")), [])
        self.assertEqual(list(self.charuco_dir.rglob("*.pgm")), [])

    def test_observer_cannot_mask_owner_disconnect_or_unverified_disarm(self) -> None:
        stream = FakeGuidedCamdStream(self.frames_b64)
        bm = FakeBoardManager(target_gate_pct=6)
        mgr = V2CameraManager(charuco_dir=str(self.charuco_dir), guided_stream_factory=lambda _: stream)
        original = bm._call_on_socket
        def call(sock, op, params):
            reply = original(sock, op, params)
            if params.get("command") == "strobe live off":
                return {"ok": True, "data": {"disarmed": False}}
            return reply
        bm._call_on_socket = call
        loop = asyncio.new_event_loop()
        try:
            owner = mgr.register_guided_ws_subscriber(loop, asyncio.Queue())
            watcher = mgr.register_guided_ws_subscriber(loop, asyncio.Queue())
            self.assertTrue(mgr.start_guided_cal_session(
                bm, use_strobe=True, confirm_live_flash=True, step_pause_sec=0, ws_id=owner)["ok"])
            mgr.unregister_guided_ws_subscriber(owner)
            self.assertTrue(mgr._guided_session._done_event.wait(3))
            stopped = mgr.stop_guided_cal_session()
            self.assertFalse(stopped["ok"] or stopped["disarmed"])
            self.assertEqual(stopped["error"], "DISARM_UNVERIFIED")
            self.assertEqual(stopped["data"]["stop_reason"], "WS_DISCONNECTED")
            self.assertEqual((bm.disarm_count, bm.release_count), (1, 1))
            self.assertTrue(stream.closed and bm.sockets[0].closed)
            mgr.unregister_guided_ws_subscriber(watcher)
        finally:
            loop.close()

    def test_ambient_mode_and_tag_current_frame_as_world(self) -> None:
        # Hold board steady (same frame repeated): 1st accepted as stereo, then tag_world accepts steady duplicate!
        stream = FakeGuidedCamdStream([self.frames_b64[0]])
        mgr = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: stream,
        )
        r = mgr.start_guided_cal_session(use_strobe=False, fps=10.0, max_frames=20)
        self.assertTrue(r["ok"])
        time.sleep(0.20)
        tag = mgr.tag_current_frame_as_world(timeout_s=3.0)
        self.assertTrue(tag["ok"], str(tag))
        self.assertTrue(tag["state"]["readiness"]["world_pose_captured"])
        self.assertTrue((self.charuco_dir / "world" / "cam0" / "frame_0000.raw12").is_file())
        self.assertTrue((self.charuco_dir / "world" / "cam1" / "frame_0000.raw12").is_file())
        mgr.stop_guided_cal_session()
        self.assertTrue(stream.closed)

    def test_solve_and_import_all_raw12_atomic_and_fail_closed(self) -> None:
        # Seed minimal RAW12 files (10 pairs + world pair) and use a tiny fake calibrator script
        # to verify atomic all-or-nothing import, keep_intrinsics, and zero partial writes on failure.
        for sub in ("cam0", "cam1", "world/cam0", "world/cam1"):
            (self.charuco_dir / sub).mkdir(parents=True, exist_ok=True)
        for i in range(1, 11):
            (self.charuco_dir / "cam0" / f"frame_{i:04d}.raw12").write_bytes(b"\x00\x00\x00" * 16)
            (self.charuco_dir / "cam1" / f"frame_{i:04d}.raw12").write_bytes(b"\x00\x00\x00" * 16)
        (self.charuco_dir / "world" / "cam0" / "frame_0000.raw12").write_bytes(b"\x00\x00\x00" * 16)
        (self.charuco_dir / "world" / "cam1" / "frame_0000.raw12").write_bytes(b"\x00\x00\x00" * 16)

        import hashlib

        def _mono_payload(role: str, bus: int, mod: str, status: str = "validated") -> Dict[str, Any]:
            d = {
                "schema_version": "1.0",
                "status": status,
                "camera_role": role,
                "image_size": [1600, 1400],
                "camera_matrix": [[2350.0, 0.0, 800.0], [0.0, 2350.0, 700.0], [0.0, 0.0, 1.0]],
                "dist_coeffs": [-0.05, 0.02, 0.0, 0.0, 0.0],
                "holdout_validation": {"pose_disjoint": True, "rms_px": 0.18, "passed": status == "validated"},
                "physical_witness": {"i2c_bus": bus, "module_id": mod, "lens_id": "mira220-stock", "focus_mark": "0.7m"},
                "source_sha256": "a" * 64,
            }
            return d

        def _digest(role: str, mono: Dict[str, Any]) -> str:
            p = {
                "camera_role": role,
                "camera_matrix": mono["camera_matrix"],
                "dist_coeffs": mono["dist_coeffs"],
                "physical_witness": mono["physical_witness"],
            }
            return hashlib.sha256(json.dumps(p, sort_keys=True, separators=(",", ":")).encode()).hexdigest()

        c0_good = _mono_payload("CAM0", 10, "mira220-0")
        c1_good = _mono_payload("CAM1", 11, "mira220-1")
        st_good = {
            "schema_version": "1.0",
            "status": "validated",
            "baseline_m": 0.185,
            "holdout_rms_px": 0.14,
            "sampson_rms_px": 0.19,
            "world_3d_rms_mm": 0.42,
            "world_3d_max_mm": 0.85,
            "world_provisional": False,
            "board_placement": "vertical_facing_lm",
            "world_method": "stereo_kabsch",
            "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
            "t_10": [0.0, 0.185, 0.0],
            "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
            "t_world_cam0": [0.0, -0.5, 0.2],
            "stereo_holdout_validation": {"pose_disjoint": True, "rms_px": 0.14, "sampson_rms_px": 0.19, "metric_3d_rms_mm": 0.35, "passed": True},
            "world_registration": {"method": "stereo_kabsch", "provisional": False, "world_3d_rms_mm": 0.42, "passed": True},
            "cam0_witness": c0_good["physical_witness"],
            "cam1_witness": c1_good["physical_witness"],
            "cam0_intrinsics_sha256": _digest("CAM0", c0_good),
            "cam1_intrinsics_sha256": _digest("CAM1", c1_good),
            "source_sha256": "b" * 64,
        }

        payload_box = {"payload": None, "rc": 0}
        fake_worker = self.root / "fake_calibrator.py"
        data_file = self.root / "worker_response.json"
        fake_worker.write_text(
            "import json, pathlib, sys\n"
            "args = sys.argv[1:]\n"
            "out = pathlib.Path(args[args.index('--output') + 1])\n"
            f"spec = json.loads(pathlib.Path({str(data_file)!r}).read_text(encoding='utf-8'))\n"
            "out.write_text(json.dumps(spec['payload']), encoding='utf-8')\n"
            "raise SystemExit(spec['rc'])\n",
            encoding="utf-8",
        )

        def camd_status_rpc(req: Dict[str, Any]) -> Dict[str, Any]:
            if req.get("op") == "status":
                return {
                    "ok": True,
                    "data": {
                        "discovered": True,
                        "lock_busy": False,
                        "cam0": {"i2c_bus": 10, "module": "mira220-0"},
                        "cam1": {"i2c_bus": 11, "module": "mira220-1"},
                    },
                }
            return {"ok": False}

        mgr = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            rpc_fn=camd_status_rpc,
            calibrator_script=fake_worker,
        )
        cfg = AtomicStubConfigManager({
            "gs_config.board_v4.calibration.cam0.intrinsics": {"status": "validated", "sentinel": "old-c0"},
            "gs_config.board_v4.calibration.cam1.intrinsics": {"status": "validated", "sentinel": "old-c1"},
            "gs_config.board_v4.calibration.stereo": {"status": "validated", "sentinel": "old-st"},
        })

        # (A) Failed stage (stereo failed) -> ZERO writes to config_manager (old rig preserved!).
        payload_box["payload"] = {
            "ok": False,
            "all_validated": False,
            "status": "fitted",
            "failed_stage": "stereo_world",
            "error": "Stereo holdout RMS 0.85 > 0.50",
            "weak_regions": ["CAM0 top-right (0 hits)"],
            "cam0_mono": c0_good,
            "cam1_mono": c1_good,
            "stereo_world": {**st_good, "status": "fitted", "holdout_rms_px": 0.85},
        }
        payload_box["rc"] = 2
        data_file.write_text(json.dumps(payload_box), encoding="utf-8")
        res_fail = mgr.solve_and_import_all_raw12(cfg, lens_id="mira220-stock", focus_mark="0.7m")
        self.assertFalse(res_fail["ok"])
        self.assertEqual(res_fail["failed_stage"], "stereo_world")
        self.assertEqual(len(cfg.batch_calls), 0)
        self.assertEqual(cfg.values["gs_config.board_v4.calibration.cam0.intrinsics"]["sentinel"], "old-c0")
        self.assertEqual(cfg.values["gs_config.board_v4.calibration.stereo"]["sentinel"], "old-st")

        # (B) Tampered stereo digest (all_validated lied True) -> importer rejects BEFORE any write!
        st_tampered = dict(st_good)
        st_tampered["cam1_intrinsics_sha256"] = "0" * 64
        payload_box["payload"] = {
            "ok": True,
            "all_validated": True,
            "status": "validated",
            "cam0_mono": c0_good,
            "cam1_mono": c1_good,
            "stereo_world": st_tampered,
        }
        payload_box["rc"] = 0
        data_file.write_text(json.dumps(payload_box), encoding="utf-8")
        res_tamper = mgr.solve_and_import_all_raw12(cfg, lens_id="mira220-stock", focus_mark="0.7m")
        self.assertFalse(res_tamper["ok"])
        self.assertEqual(res_tamper["error"], "VALIDATION_REJECTED")
        self.assertEqual(len(cfg.batch_calls), 0)
        self.assertEqual(cfg.values["gs_config.board_v4.calibration.cam0.intrinsics"]["sentinel"], "old-c0")

        # (C) Valid all_validated -> ONE atomic batch write binding all three together!
        payload_box["payload"] = {
            "ok": True,
            "all_validated": True,
            "status": "validated",
            "summary": {"cam0_holdout_rms_px": 0.18, "cam1_holdout_rms_px": 0.18, "world_3d_rms_mm": 0.42},
            "cam0_mono": c0_good,
            "cam1_mono": c1_good,
            "stereo_world": st_good,
        }
        payload_box["rc"] = 0
        data_file.write_text(json.dumps(payload_box), encoding="utf-8")
        no_batch = AtomicStubConfigManager()
        no_batch.set_calibration_batch = None
        self.assertFalse(mgr.solve_and_import_all_raw12(no_batch, focus_mark="0.7m")["ok"])
        self.assertFalse(no_batch.values)
        wrong_witness = mgr.solve_and_import_all_raw12(cfg, focus_mark="different focus")
        self.assertFalse(wrong_witness["ok"])
        self.assertFalse(cfg.batch_calls)
        res_ok = mgr.solve_and_import_all_raw12(cfg, lens_id="mira220-stock", focus_mark="0.7m")
        self.assertTrue(res_ok["ok"] and res_ok["all_validated"])
        self.assertEqual(len(cfg.batch_calls), 1)
        c0_rev = cfg.values["gs_config.board_v4.calibration.cam0.intrinsics"]["calibration_revision"]
        c1_rev = cfg.values["gs_config.board_v4.calibration.cam1.intrinsics"]["calibration_revision"]
        st_stored = cfg.values["gs_config.board_v4.calibration.stereo"]
        self.assertEqual(st_stored["cam0_calibration_revision"], c0_rev)
        self.assertEqual(st_stored["cam1_calibration_revision"], c1_rev)
        self.assertEqual(cfg.values["gs_config.board_v4.calibration.cam0.intrinsics_previous"]["sentinel"], "old-c0")

        # (D) keep_intrinsics=True preserves c0_rev & c1_rev and updates ONLY stereo!
        res_keep = mgr.solve_and_import_all_raw12(cfg, keep_intrinsics=True)
        self.assertTrue(res_keep["ok"] and res_keep["keep_intrinsics"])
        self.assertEqual(cfg.values["gs_config.board_v4.calibration.cam0.intrinsics"]["calibration_revision"], c0_rev)
        self.assertEqual(cfg.values["gs_config.board_v4.calibration.cam1.intrinsics"]["calibration_revision"], c1_rev)

    def test_fine_staircase_board5_slope_and_max_frames_60_and_max_cell_hits(self) -> None:
        class Board5SlopeBoardManager(FakeBoardManager):
            def __init__(self, *, zero_intercept: float = 24.6, slope_a_per_pct: float = 0.50,
                         overshoot_at_gate: Optional[int] = None, open_load: bool = False,
                         dac_amps_at_35: Optional[float] = None) -> None:
                super().__init__(open_load=open_load)
                self.zero_intercept = zero_intercept
                self.slope_a_per_pct = slope_a_per_pct
                self.overshoot_at_gate = overshoot_at_gate
                self.dac_amps_at_35 = dac_amps_at_35

            def _call_on_socket(self, sock: Any, op: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
                p = dict(params or {})
                if op == "run_supervised_cli" and str(p.get("command", "")).startswith("strobe pulse "):
                    self.calls.append((op, p))
                    intent = str(p.get("intent", ""))
                    if intent == "web_guided_cal_pulse":
                        self.video_pulse_count += 1
                    if self.open_load:
                        amps = 0.0
                    elif self.overshoot_at_gate is not None and self._current_gate >= self.overshoot_at_gate:
                        amps = 6.15
                    elif self.dac_amps_at_35 is not None:
                        level = round(self._current_gate * 1024 / 100)
                        amps = max(0.0, self.dac_amps_at_35 + (level - 358) * self.slope_a_per_pct / 10.24)
                    else:
                        amps = max(0.0, round((self._current_gate - self.zero_intercept) * self.slope_a_per_pct, 3))
                    out = f"{amps:.3f} A plateau, peak {amps + 0.15:.3f} A, measured charge {amps * 20.0 / 1000.0:.3f} mC"
                    return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "output": out}}
                return super()._call_on_socket(sock, op, params)

        # (1) Board-5 slope (36% = 5.7 A, 37% = 6.2 A, 39% = 7.2 A) for target_amps = 5.5, 5.8, and 6.0 A.
        for tgt in (5.5, 5.8, 6.0):
            with self.subTest(target_amps=tgt):
                bm = Board5SlopeBoardManager(zero_intercept=24.6, slope_a_per_pct=0.50)
                stream = FakeGuidedCamdStream(self.frames_b64)
                mgr = V2CameraManager(
                    charuco_dir=str(self.charuco_dir),
                    images_dir=str(self.images_dir),
                    guided_stream_factory=lambda _req: stream,
                )
                res = mgr.start_guided_cal_session(
                    bm,
                    use_strobe=True,
                    confirm_live_flash=True,
                    target_amps=tgt,
                    pulse_us=20,
                    fps=8.0,
                    max_frames=10,
                    max_cell_hits=3,
                    step_pause_sec=0.0,
                )
                self.assertTrue(res["ok"], f"target={tgt} failed: {res}")
                self.assertEqual(res["data"]["reached_gate_percent"], 36)
                self.assertEqual(res["data"]["max_cell_hits"], 3)
                self.assertEqual(res["data"]["state"]["max_cell_hits"], 3)
                # Coarse +3% through 33% (4.2 A), then fine +1%: 34, 35, 36 — never 37% (6.2 A)!
                self.assertEqual(bm.gate_commands, [0, 3, 6, 9, 12, 15, 18, 21, 24, 27, 30, 33, 34, 35, 36])
                stopped = mgr.stop_guided_cal_session()
                self.assertTrue(stopped["ok"] and stopped["disarmed"])

        # (2) Worst-case shifted Board-5 slope (34%=5.05 A, 35%=5.55 A, 36%=6.05 A) with target_amps=6.0 stops at 35%.
        bm_shift = Board5SlopeBoardManager(zero_intercept=23.9, slope_a_per_pct=0.50)
        stream_shift = FakeGuidedCamdStream(self.frames_b64)
        mgr_shift = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: stream_shift,
        )
        r_shift = mgr_shift.start_guided_cal_session(
            bm_shift, use_strobe=True, confirm_live_flash=True, target_amps=6.0, step_pause_sec=0.0
        )
        self.assertTrue(r_shift["ok"], str(r_shift))
        self.assertEqual(r_shift["data"]["reached_gate_percent"], 35)
        self.assertEqual(bm_shift.gate_commands[-3:], [33, 34, 35])
        self.assertTrue(mgr_shift.stop_guided_cal_session()["disarmed"])

        # Firmware DAC steps 348 -> 358 -> 369. The last 10-level rise
        # underpredicts the next 11-level rise (6.027 A or 6.042 A at 36%).
        for target, amps35 in ((5.5, 5.49), (5.8, 5.49), (6.0, 5.505)):
            with self.subTest(target=target, amps35=amps35):
                bm = Board5SlopeBoardManager(dac_amps_at_35=amps35)
                mgr = V2CameraManager(
                    charuco_dir=str(self.charuco_dir),
                    images_dir=str(self.images_dir),
                    guided_stream_factory=lambda _: FakeGuidedCamdStream(self.frames_b64),
                )
                res = mgr.start_guided_cal_session(
                    bm, use_strobe=True, confirm_live_flash=True, target_amps=target, step_pause_sec=0.0
                )
                stopped = mgr.stop_guided_cal_session()
                self.assertTrue(res["ok"], res)
                self.assertEqual(bm.gate_commands[-3:], [33, 34, 35])
                self.assertEqual(res["data"]["reached_gate_percent"], 35)
                self.assertTrue(stopped["disarmed"])
                self.assertAlmostEqual(stopped["data"]["rolling_charge_mc"],
                                       (len(bm.gate_commands) + bm.video_pulse_count) * 9 * 20 / 1000)

        # (3) Real measured plateau > 6.0 A MUST STILL refuse with FLASH_CURRENT_CAP and disarm!
        bm_over = Board5SlopeBoardManager(zero_intercept=24.6, slope_a_per_pct=0.50, overshoot_at_gate=36)
        mgr_over = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: FakeGuidedCamdStream(self.frames_b64),
        )
        r_over = mgr_over.start_guided_cal_session(
            bm_over, use_strobe=True, confirm_live_flash=True, target_amps=5.5, step_pause_sec=0.0
        )
        self.assertFalse(r_over["ok"])
        self.assertEqual(r_over["error"], "FLASH_CURRENT_CAP")
        self.assertTrue(r_over["disarmed"])
        self.assertEqual(bm_over.disarm_count, 1)

        # (4) Open-load with low target_amps=1.0 stays +3% coarse and stops cleanly at 30%!
        bm_ol = Board5SlopeBoardManager(open_load=True)
        mgr_ol = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: FakeGuidedCamdStream(self.frames_b64),
        )
        r_ol = mgr_ol.start_guided_cal_session(
            bm_ol, use_strobe=True, confirm_live_flash=True, target_amps=1.0, step_pause_sec=0.0
        )
        self.assertFalse(r_ol["ok"])
        self.assertEqual(r_ol["error"], "OPEN_LOAD_STOP")
        self.assertEqual(bm_ol.gate_commands, list(range(0, 31, 3)))
        self.assertTrue(r_ol["disarmed"])

        # (5) Single-flash ChArUco staircase shares the exact same fine +1% stepping and 6.0 A hard cap.
        bm_sf = Board5SlopeBoardManager(zero_intercept=24.6, slope_a_per_pct=0.50)

        def fake_flash(fire_cb, req):
            fire_cb()
            st_dir = pathlib.Path(req["dataset_dir"]) / "_staging" / "20261218T000000Z_charuco"
            st_dir.mkdir(parents=True, exist_ok=True)
            sample_y12p = b"\x50\x50\x00" * (1600 * 1400 // 2)
            (st_dir / "cam0.raw12").write_bytes(sample_y12p)
            (st_dir / "cam1.raw12").write_bytes(sample_y12p)
            (self.images_dir / "v4_cal_cam0.jpg").write_bytes(b"jpg")
            (self.images_dir / "v4_cal_cam1.jpg").write_bytes(b"jpg")
            return {
                "ok": True,
                "data": {
                    "staging_dir": str(st_dir),
                    "flash_evidence": {"ok": True, "cam0_lit": True, "cam1_lit": True},
                    "cam0": {"preview_path": str(self.images_dir / "v4_cal_cam0.jpg")},
                    "cam1": {"preview_path": str(self.images_dir / "v4_cal_cam1.jpg")},
                },
            }

        mgr_sf = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            flash_capture_fn=fake_flash,
        )
        r_sf = mgr_sf._capture_raw12_flash_pair_atomic(
            bm_sf,
            dest_base=self.charuco_dir,
            frame_index=1,
            confirm_live_flash=True,
            target_amps=6.0,
            pulse_us=30,
            step_pause_sec=0.0,
        )
        self.assertTrue(r_sf["ok"], str(r_sf))
        self.assertEqual(bm_sf.gate_commands[-4:], [33, 34, 35, 36])
        self.assertTrue(r_sf["disarmed"])
        # Single-flash ChArUco staircase still refuses measured overshoot > 6.0 A!
        bm_sf_over = Board5SlopeBoardManager(zero_intercept=24.6, slope_a_per_pct=0.50, overshoot_at_gate=36)
        r_sf_over = mgr_sf._capture_raw12_flash_pair_atomic(
            bm_sf_over,
            dest_base=self.charuco_dir,
            frame_index=2,
            confirm_live_flash=True,
            target_amps=5.8,
            pulse_us=30,
            step_pause_sec=0.0,
        )
        self.assertFalse(r_sf_over["ok"])
        self.assertEqual(r_sf_over["error"], "FLASH_CURRENT_CAP")
        self.assertTrue(r_sf_over["disarmed"])

        # (6) max_frames cap raised to 60 (default 40); max_cell_hits clamped 2..8 and rejects bool / non-int float.
        self.assertEqual(GUIDED_MAX_FRAMES_CAP, 60)
        mgr_caps = V2CameraManager(
            charuco_dir=str(self.charuco_dir),
            images_dir=str(self.images_dir),
            guided_stream_factory=lambda _req: FakeGuidedCamdStream([self.frames_b64[0]]),
        )
        self.assertEqual(mgr_caps.start_guided_cal_session(max_cell_hits=True)["error"], "INVALID_PARAMETER")  # type: ignore[arg-type]
        self.assertEqual(mgr_caps.start_guided_cal_session(max_cell_hits=3.5)["error"], "INVALID_PARAMETER")  # type: ignore[arg-type]
        with self.assertRaises(ValueError):
            GuidedRaw12CalSession(mgr_caps, None, use_strobe=False, target_amps=5.5, pulse_us=20,
                                  fps=8, exposure_us=25000, digital_gain=4, max_frames=40,
                                  max_cell_hits=True, max_duration_s=45, resume=False)
        r_60 = mgr_caps.start_guided_cal_session(use_strobe=False, max_frames=60, max_cell_hits=99)
        self.assertTrue(r_60["ok"], str(r_60))
        self.assertEqual(r_60["data"]["max_frames"], 60)
        self.assertEqual(r_60["data"]["max_cell_hits"], 8)
        self.assertEqual(r_60["data"]["state"]["max_cell_hits"], 8)
        mgr_caps.stop_guided_cal_session()


# ---------------------------------------------------------------------------
# 4. FastAPI REST + WebSocket Endpoint Tests (server.py)
# ---------------------------------------------------------------------------

class TestGuidedCalibrationServerRoutes(unittest.TestCase):
    def test_rest_and_websocket_guided_flow_with_operator_auth(self) -> None:
        import os
        from fastapi.testclient import TestClient

        os.environ["TESTING"] = "true"
        from server import PiTracServer

        with tempfile.TemporaryDirectory(prefix="pitrac_srv_guided_") as td:
            root = pathlib.Path(td)
            charuco_dir = root / "charuco_v4"
            images_dir = root / "images"
            images_dir.mkdir()
            frames_b64 = [
                (_encode_jpeg_b64(_render_charuco_pose(0.0, 0.0, 0.0, -0.11, -0.08, 0.62)),
                 _encode_jpeg_b64(_render_charuco_pose(0.0, 0.0, 0.0, -0.11, -0.08, 0.62))),
            ]
            bm = FakeBoardManager(target_gate_pct=6)
            stream_holder: Dict[str, Any] = {}

            def make_stream(_req: Dict[str, Any]) -> FakeGuidedCamdStream:
                s = FakeGuidedCamdStream(frames_b64)
                stream_holder["stream"] = s
                return s

            srv = PiTracServer()
            srv.operator_token = "secret-test-pin"
            srv.require_operator_auth = True
            srv.v2_board_manager = bm
            srv.v2_camera_manager = V2CameraManager(
                charuco_dir=str(charuco_dir),
                images_dir=str(images_dir),
                guided_stream_factory=make_stream,
            )

            client = TestClient(srv.app)
            hdrs = {
                "X-PiTrac-Token": "secret-test-pin",
                "Origin": "http://testserver",
                "Content-Type": "application/json",
            }

            # Unauthenticated POST must fail with 401.
            r_unauth = client.post(
                "/api/v2/calibration/raw12/guided/start",
                json={"use_strobe": False},
                headers={"Origin": "http://testserver"},
            )
            self.assertEqual(r_unauth.status_code, 401)

            self.assertEqual(client.get("/api/v2/calibration/raw12/guided/status").status_code, 401)
            r_st = client.get("/api/v2/calibration/raw12/guided/status", headers=hdrs)
            self.assertEqual(r_st.status_code, 200)
            self.assertFalse(r_st.json()["active"])
            no_ws = client.post("/api/v2/calibration/raw12/guided/start",
                                json={"use_strobe": True, "confirm_live_flash": True}, headers=hdrs)
            self.assertEqual(no_ws.json()["error"], "GUIDED_WS_REQUIRED")
            self.assertEqual(bm.arm_count, 0)

            # Bad WS token rejected (1008).
            with self.assertRaises(Exception):
                with client.websocket_connect("/ws/v2/calibration/guided", headers={"origin": "http://testserver"}) as ws:
                    ws.send_json({"operator_token": "wrong"})
                    ws.receive_json()

            # Valid WS receives initial status, live frames, and stop event cleanly.
            with client.websocket_connect("/ws/v2/calibration/guided", headers={"origin": "http://testserver"}) as ws:
                ws.send_json({"operator_token": "secret-test-pin"})
                init_msg = ws.receive_json()
                self.assertEqual(init_msg["event"], "status")

                r_bad_mch = client.post(
                    "/api/v2/calibration/raw12/guided/start",
                    json={"use_strobe": False, "max_cell_hits": True, "ws_id": init_msg["ws_id"]},
                    headers=hdrs,
                )
                self.assertEqual(r_bad_mch.json()["error"], "INVALID_PARAMETER")

                r_start = client.post(
                    "/api/v2/calibration/raw12/guided/start",
                    json={"use_strobe": True, "confirm_live_flash": True, "fps": 8.0, "max_frames": 55,
                          "max_cell_hits": 3, "ws_id": init_msg["ws_id"]},
                    headers=hdrs,
                )
                self.assertEqual(r_start.status_code, 200)
                self.assertTrue(r_start.json()["ok"])
                self.assertEqual(r_start.json()["data"]["max_frames"], 55)
                self.assertEqual(r_start.json()["data"]["max_cell_hits"], 3)
                self.assertEqual(r_start.json()["data"]["state"]["max_cell_hits"], 3)
                swap = client.post("/api/v2/cameras/swap", json={"swap_cameras": True}, headers=hdrs)
                self.assertEqual(swap.status_code, 409)
                self.assertEqual(swap.json()["error"], "GUIDED_SESSION_ACTIVE")

                frame_msg = ws.receive_json()
                self.assertEqual(frame_msg["event"], "frame")
                self.assertIn("cam0_jpeg_b64", frame_msg)
                self.assertIn("heatmaps", frame_msg["state"])

                r_tag = client.post("/api/v2/calibration/raw12/guided/tag-world", json={"timeout_s": 3.0}, headers=hdrs)
                self.assertEqual(r_tag.status_code, 200)
                self.assertTrue(r_tag.json()["ok"])

                r_stop = client.post("/api/v2/calibration/raw12/guided/stop", json={"reason": "TEST_DONE"}, headers=hdrs)
                self.assertEqual(r_stop.status_code, 200)
                self.assertTrue(r_stop.json()["disarmed"])

            self.assertEqual(bm.disarm_count, 1)
            self.assertEqual(bm.release_count, 1)
            self.assertTrue(stream_holder["stream"].closed)

            # The next ambient frame updates the same safety gauge as the
            # preceding strobe sweep. No pulses are emitted or forgotten.
            charge = r_stop.json()["data"]["rolling_charge_mc"]
            self.assertGreater(charge, 0)
            with client.websocket_connect("/ws/v2/calibration/guided", headers={"origin": "http://testserver"}) as ws:
                ws.send_json({"operator_token": "secret-test-pin"})
                hello = ws.receive_json()
                self.assertEqual(hello["status"]["rolling_charge_mc"], charge)
                ambient = client.post("/api/v2/calibration/raw12/guided/start",
                                      json={"use_strobe": False, "ws_id": hello["ws_id"]}, headers=hdrs)
                self.assertTrue(ambient.json()["ok"])
                try:
                    frame = ws.receive_json()
                    self.assertEqual(frame["event"], "frame")
                    self.assertFalse(frame["use_strobe"])
                    self.assertEqual(frame["safety"]["strobe_pulses_fired"], 0)
                    self.assertEqual(frame["safety"]["rolling_charge_mc"], charge)
                    status = client.get("/api/v2/calibration/raw12/guided/status", headers=hdrs)
                    self.assertEqual(status.json()["rolling_charge_mc"], charge)
                finally:
                    client.post("/api/v2/calibration/raw12/guided/stop", json={}, headers=hdrs)
            self.assertEqual(bm.arm_count, 1)


if __name__ == "__main__":
    unittest.main()
