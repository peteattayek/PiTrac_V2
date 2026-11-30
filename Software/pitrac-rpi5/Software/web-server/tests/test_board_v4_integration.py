# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""M1/M3/M5a web-server tests: fail-closed profile, fake-IO strobe isolation,
persist-first at-most-once simulator delivery, MetricValidity, and validated calibration import.
"""

from __future__ import annotations

import asyncio
import pathlib
import subprocess
import sys
import tempfile
import unittest
from typing import Any, Dict, List

WEB_DIR = pathlib.Path(__file__).resolve().parents[1]
if str(WEB_DIR) not in sys.path:
    sys.path.insert(0, str(WEB_DIR))

from db.database import Database
from db.repositories import SessionRepository, ShotRepository, SimDeliveryLedgerRepository, SimulatorRepository
from hardware_profile import HardwareProfileError, resolve_runtime_hardware_profile
from models import ShotData
from pitrac_manager import PiTracProcessManager
from shot_admission import admit_and_dispatch_hit, parse_hit_payload
from sim_interface import STATUS_CONNECTED
from sim_manager import SimManager
from strobe_calibration_manager import StrobeCalibrationManager
from v2_board_manager import V2BoardManager
from v2_calibration_importer import (
    CalibrationValidationError,
    import_v2_intrinsics_through_config,
    invalidate_v2_intrinsics_on_change,
)


class StubConfigManager:
    def __init__(self, values: Dict[str, Any] | None = None) -> None:
        self.values: Dict[str, Any] = dict(values or {})

    def get_config(self, key: str | None = None) -> Any:
        if key is None:
            return dict(self.values)
        return self.values.get(key)

    def set_config(self, key: str, value: Any) -> None:
        self.values[key] = value

    def load_configurations_metadata(self) -> Dict[str, Any]:
        return {}


class FakeSimConnector:
    def __init__(self, sim_id: str, *, fail_on_send: bool = False, delay_sec: float = 0.0) -> None:
        self.sim_id = sim_id
        self.status = STATUS_CONNECTED
        self.supports_partial_shots = False
        self.fail_on_send = fail_on_send
        self.delay_sec = delay_sec
        self.sent_shots: List[ShotData] = []

    async def send_shot(self, shot: ShotData) -> None:
        if self.delay_sec > 0:
            await asyncio.sleep(self.delay_sec)
        if self.fail_on_send:
            raise ConnectionResetError("TCP dropped mid-send")
        self.sent_shots.append(shot)


class TestBoardV4WebIntegration(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.tmp.name)
        self.db = Database(self.root / "pitrac.db")
        self.session_repo = SessionRepository(self.db)
        self.shot_repo = ShotRepository(self.db)
        self.ledger_repo = SimDeliveryLedgerRepository(self.db)
        self.sim_repo = SimulatorRepository(self.db)

    def tearDown(self) -> None:
        self.db.close()
        self.tmp.cleanup()

    def test_hardware_profile_fail_closed_and_legacy_regression(self) -> None:
        prof_path = self.root / "hardware-profile.conf"
        marker_path = self.root / "v4-provisioned"

        # Legacy boards 1, 2, 3 resolve cleanly without profile file
        for ver in (1, 2, 3):
            cfg = StubConfigManager({"gs_config.strobing.kConnectionBoardVersion": str(ver)})
            p = resolve_runtime_hardware_profile(cfg, profile_path=prof_path, v4_marker_path=marker_path)
            self.assertFalse(p.is_board_v4)
            self.assertEqual(p.board_version, ver)

        # Missing profile file with Board v4 config -> MUST fail closed (no silent legacy fallback!)
        cfg_v4 = StubConfigManager({"gs_config.strobing.kConnectionBoardVersion": "4"})
        with self.assertRaises(HardwareProfileError):
            resolve_runtime_hardware_profile(cfg_v4, profile_path=prof_path, v4_marker_path=marker_path)

        # Missing profile file with v4 marker -> MUST fail closed
        marker_path.write_text("1\n", encoding="utf-8")
        with self.assertRaises(HardwareProfileError):
            resolve_runtime_hardware_profile(StubConfigManager(), profile_path=prof_path, v4_marker_path=marker_path)

        # Corrupt profile file -> MUST fail closed
        prof_path.write_text("CORRUPT_LINE_WITHOUT_EQUALS\n", encoding="utf-8")
        with self.assertRaises(HardwareProfileError):
            resolve_runtime_hardware_profile(cfg_v4, profile_path=prof_path, v4_marker_path=marker_path)

        # Profile/config mismatch (profile=board_v4, config=3) -> MUST fail closed
        prof_path.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
        cfg_v3 = StubConfigManager({"gs_config.strobing.kConnectionBoardVersion": "3"})
        with self.assertRaises(HardwareProfileError):
            resolve_runtime_hardware_profile(cfg_v3, profile_path=prof_path, v4_marker_path=marker_path)

        # Valid Board v4 profile + config=4 -> succeeds
        ok = resolve_runtime_hardware_profile(cfg_v4, profile_path=prof_path, v4_marker_path=marker_path)
        self.assertTrue(ok.is_board_v4)
        self.assertEqual(ok.board_version, 4)

    def test_strobe_manager_fake_io_isolation_and_strict_boolean_safe(self) -> None:
        cfg_v4 = StubConfigManager({"gs_config.strobing.kConnectionBoardVersion": "4"})

        # Without boardd client -> fails closed with strict boolean safe=False
        mgr_offline = StrobeCalibrationManager(cfg_v4, board_v4_mode=True, v2_board_manager=None)
        safety = mgr_offline.is_strobe_safe()
        self.assertIs(safety["safe"], False)
        self.assertEqual(safety["board_version"], 4)

        # apply_dac_setting MUST skip SPI1 / GPIO10 on Board v4, and _open_hardware MUST refuse!
        self.assertTrue(mgr_offline.apply_dac_setting())
        with self.assertRaises(RuntimeError):
            mgr_offline._open_hardware()

        # With reachable boardd (dry diagnostics OK, live still blocked) -> strict boolean safe=True + 4 gates!
        fake_v2 = V2BoardManager(
            rpc_fn=lambda req: {
                "ok": True,
                "data": {
                    "reachable": True,
                    "stale": False,
                    "age_ms": 12,
                    "power_state": "RUNNING",
                    "fault": "none",
                    "capabilities": {"protocol": 4, "live_strobe_attestation": False},
                    "gates": {
                        "can_start_diagnostics": True,
                        "can_arm_dry": False,
                        "can_arm_live": False,
                        "can_run_maintenance_or_ota": True,
                        "reconcile_required": False,
                        "busy_lease": None,
                    },
                },
            }
        )
        mgr_online = StrobeCalibrationManager(cfg_v4, board_v4_mode=True, v2_board_manager=fake_v2)
        s = mgr_online.is_strobe_safe()
        self.assertIs(s["safe"], True)
        self.assertTrue(s["gates"]["can_start_diagnostics"])
        self.assertFalse(s["gates"]["can_arm_live"])

        # Legacy uncalibrated Board 3 still blocked (regression check!)
        cfg_v3 = StubConfigManager({"gs_config.strobing.kConnectionBoardVersion": "3"})
        mgr_v3 = StrobeCalibrationManager(cfg_v3, board_v4_mode=False)
        s3 = mgr_v3.is_strobe_safe()
        self.assertIs(s3["safe"], False)
        self.assertEqual(s3["board_version"], 3)

        # Legacy Board 1 & Board 2 remain safe=True (regression check!)
        for v in ("1", "2"):
            mgr_v = StrobeCalibrationManager(StubConfigManager({"gs_config.strobing.kConnectionBoardVersion": v}))
            self.assertIs(mgr_v.is_strobe_safe()["safe"], True)

    def test_pitrac_manager_board_v4_uses_systemd_not_web_popen(self) -> None:
        calls: List[List[str]] = []

        def fake_systemctl(cmd: List[str], **_kwargs: Any) -> subprocess.CompletedProcess:
            calls.append(list(cmd))
            if cmd[1] == "is-active":
                return subprocess.CompletedProcess(cmd, 3, stdout="inactive\n", stderr="")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        pm = PiTracProcessManager(
            StubConfigManager(),
            board_v4_mode=True,
            systemctl_runner=fake_systemctl,
        )
        res = asyncio.run(pm.start())
        self.assertEqual(res["status"], "started")
        self.assertIn(["systemctl", "start", "pitrac-lm.service"], calls)
        self.assertIsNone(pm.process)

    def test_decisive_persist_first_sim_dedup_retry_crash_and_metric_validity(self) -> None:
        sim_mgr = SimManager(self.sim_repo)
        sim1 = FakeSimConnector("sim-gspro", delay_sec=0.02)
        sim2 = FakeSimConnector("sim-e6", fail_on_send=True)
        sim_mgr._sims = {"sim-gspro": sim1, "sim-e6": sim2}

        payload = {
            "shot_id": 1700000001000,
            "event_key": "sess5eed0001:seq42",
            "result_type": 7,
            "speed_mps": 60.0,
            "launch_angle": 12.5,
            "side_angle": 0.0,  # GENUINE measured 0.0 deg!
            "back_spin": 2500,
            "side_spin": 0,     # GENUINE measured 0 RPM!
            "trigger_kind": "DETECTED",
            "strobe_mode": "LIVE",
            "reconstruction_mode": "STEREO",
            "publish_eligible": True,
            "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
            "images": ["cam0_42.png", "cam1_42.png"],
        }

        async def run_concurrent_and_retry() -> None:
            # 1) Concurrent duplicate POSTs with identical event_key -> at most ONE swing per connector!
            r1, r2 = await asyncio.gather(
                admit_and_dispatch_hit(
                    body=payload,
                    result_type_str="Hit",
                    session_repo=self.session_repo,
                    shot_repo=self.shot_repo,
                    ledger_repo=self.ledger_repo,
                    sim_manager=sim_mgr,
                    dispatch_inline=True,
                ),
                admit_and_dispatch_hit(
                    body=payload,
                    result_type_str="Hit",
                    session_repo=self.session_repo,
                    shot_repo=self.shot_repo,
                    ledger_repo=self.ledger_repo,
                    sim_manager=sim_mgr,
                    dispatch_inline=True,
                ),
            )
            self.assertNotEqual(r1["admitted"], r2["admitted"])
            # 2) Lost HTTP reply + LM retry -> duplicate, zero extra swings!
            r3 = await admit_and_dispatch_hit(
                body=payload,
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=True,
            )
            self.assertTrue(r3["duplicate"])

        asyncio.run(run_concurrent_and_retry())

        # sim1 got EXACTLY ONE swing with genuine 0.0 deg side_angle; sim2 failed -> UNKNOWN (never auto-resent!)
        self.assertEqual(len(sim1.sent_shots), 1)
        self.assertEqual(sim1.sent_shots[0].side_angle, 0.0)
        self.assertEqual(sim1.sent_shots[0].side_spin, 0)

        ledger = {row["simulator_id"]: row for row in self.ledger_repo.list_for_event("sess5eed0001:seq42")}
        self.assertEqual(ledger["sim-gspro"]["state"], "SENT")
        self.assertEqual(ledger["sim-e6"]["state"], "UNKNOWN")
        # Attempting to re-dispatch UNKNOWN row MUST be blocked by claim_for_dispatch!
        self.assertFalse(self.ledger_repo.claim_for_dispatch("sess5eed0001:seq42", "sim-e6"))

        # 3) Crash/restart around DISPATCHING -> converted to UNKNOWN on startup, never resent!
        self.db.execute(
            "INSERT INTO shots (id, session_id, created_at, result_type) VALUES (2001, 1, '2026-11-27T00:00:00', 'Hit')"
        )
        self.db.execute(
            "INSERT INTO shot_events (event_key, shot_id, created_at) VALUES ('crash-evt', 2001, '2026-11-27T00:00:00')"
        )
        self.db.execute(
            """INSERT INTO sim_delivery_ledger (event_key, simulator_id, shot_id, state, attempts, last_error, updated_at)
               VALUES ('crash-evt', 'sim-gspro', 2001, 'DISPATCHING', 1, '', '2026-11-27T00:00:00')"""
        )
        changed = self.ledger_repo.mark_inflight_unknown_on_startup()
        self.assertEqual(changed, 1)
        self.assertFalse(self.ledger_repo.claim_for_dispatch("crash-evt", "sim-gspro"))

        # 4) MONO_ESTIMATE with UNAVAILABLE HLA (must NOT fabricate 0.0 and must NOT send to sim!)
        mono_payload = {
            "shot_id": 1700000002000,
            "event_key": "sess5eed0001:seq43",
            "result_type": 7,
            "speed_mps": 45.0,
            "launch_angle": 14.0,
            "side_angle": 0.0,  # stale/default wire number must be ignored when hla_valid=False!
            "back_spin": None,
            "side_spin": None,
            "trigger_kind": "DETECTED",
            "strobe_mode": "LIVE",
            "reconstruction_mode": "MONO_ESTIMATE",
            "publish_eligible": True,
            "metric_validity": {"speed": True, "vla": True, "hla": False, "spin": False},
        }
        res_mono = asyncio.run(
            admit_and_dispatch_hit(
                body=mono_payload,
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=True,
            )
        )
        self.assertTrue(res_mono["admitted"])
        self.assertIsNone(res_mono["shot_data"].side_angle)
        self.assertIsNone(res_mono["shot_data"].back_spin)
        ev_mono = self.shot_repo.get_event("sess5eed0001:seq43")
        self.assertIsNone(ev_mono["side_angle_val"])
        self.assertEqual(ev_mono["hla_valid"], 0)
        self.assertEqual(len(sim1.sent_shots), 1)  # Still 1 — MONO withheld!

        # 5) DRY / TEST / DARK / REPLAY / FAULT firewall -> NEVER sent to sim!
        for idx, (tk, sm) in enumerate(
            [("DETECTED", "DRY"), ("TEST", "LIVE"), ("DARK", "LIVE"), ("REPLAY", "LIVE"), ("FAULT", "LIVE")],
            start=44,
        ):
            p = dict(payload)
            p["shot_id"] = 1700000000000 + idx * 1000
            p["event_key"] = f"sess5eed0001:seq{idx}"
            p["trigger_kind"] = tk
            p["strobe_mode"] = sm
            asyncio.run(
                admit_and_dispatch_hit(
                    body=p,
                    result_type_str="Hit",
                    session_repo=self.session_repo,
                    shot_repo=self.shot_repo,
                    ledger_repo=self.ledger_repo,
                    sim_manager=sim_mgr,
                    dispatch_inline=True,
                )
            )
        self.assertEqual(len(sim1.sent_shots), 1)  # Still 1!

    def test_v2_calibration_importer_rejects_unvalidated_and_invalidates_on_swap(self) -> None:
        cfg = StubConfigManager()
        valid_payload = {
            "status": "validated",
            "camera_role": "CAM0",
            "image_size": [1600, 1400],
            "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
            "dist_coeffs": [-0.08, 0.02, 0.0, 0.0, 0.0],
            "holdout_validation": {"pose_disjoint": True, "rms_px": 0.31},
            "physical_witness": {"i2c_bus": 10, "module_id": "mira220-sn01", "lens_id": "6mm-f14-a", "focus_mark": "F3"},
        }
        # Reject fitted-only / unmeasured / bad RMS
        for bad_patch in (
            {"status": "fitted"},
            {"status": "unmeasured"},
            {"holdout_validation": {"pose_disjoint": True, "rms_px": 0.62}},
            {"holdout_validation": {"pose_disjoint": False, "rms_px": 0.25}},
        ):
            bad = dict(valid_payload)
            bad.update(bad_patch)
            with self.assertRaises(CalibrationValidationError):
                import_v2_intrinsics_through_config(cfg, "CAM0", bad)

        # Valid import succeeds and stores rollback on second import
        imported1 = import_v2_intrinsics_through_config(cfg, "CAM0", valid_payload)
        self.assertEqual(imported1["status"], "validated")
        valid_payload2 = dict(valid_payload, holdout_validation={"pose_disjoint": True, "rms_px": 0.28})
        import_v2_intrinsics_through_config(cfg, "CAM0", valid_payload2)
        self.assertIsNotNone(cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics_previous"))

        # Physical witness change (refocus/swap) invalidates active calibration
        changed = invalidate_v2_intrinsics_on_change(
            cfg,
            "CAM0",
            {"i2c_bus": 10, "module_id": "mira220-sn01", "lens_id": "6mm-f14-a", "focus_mark": "F4"},
        )
        self.assertTrue(changed)
        self.assertEqual(cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics")["status"], "invalidated")

    def test_v2_camera_manager_and_raw12_session(self) -> None:
        import shutil
        from v2_camera_manager import V2CameraManager
        from calibration_manager import CalibrationManager

        tmp_root = pathlib.Path(tempfile.mkdtemp(prefix="pitrac-cam-test-"))
        self.addCleanup(lambda: shutil.rmtree(tmp_root, ignore_errors=True))
        calls = []

        def fake_camd_rpc(req):
            calls.append(req)
            op = req["op"]
            if op == "status":
                return {
                    "ok": True,
                    "data": {
                        "discovered": True,
                        "lock_busy": False,
                        "yolo_ready": True,
                        "cam0": {"module": "mira220 10-0054", "video": "/dev/video8", "i2c_bus": 10},
                        "cam1": {"module": "mira220 11-0054", "video": "/dev/video0", "i2c_bus": 11},
                    },
                }
            if op == "snapshot":
                return {
                    "ok": True,
                    "data": {
                        "exposure_us": req["exposure_us"],
                        "cam0": {"path": "/var/lib/pitrac/images/v4_preview_cam0.jpg", "mean": 20.0, "max": 200.0},
                        "cam1": {"path": "/var/lib/pitrac/images/v4_preview_cam1.jpg", "mean": 22.0, "max": 210.0},
                    },
                }
            if op == "capture_raw12":
                sdir = pathlib.Path(req["session_dir"])
                (sdir / "cam0").mkdir(parents=True, exist_ok=True)
                (sdir / "cam1").mkdir(parents=True, exist_ok=True)
                p0 = sdir / "cam0" / f"frame_{req['frame_index']:04d}.raw12"
                p1 = sdir / "cam1" / f"frame_{req['frame_index']:04d}.raw12"
                p0.write_bytes(b"\x00" * 64)
                p1.write_bytes(b"\x00" * 64)
                return {
                    "ok": True,
                    "data": {
                        "frame_index": req["frame_index"],
                        "cam0": {"raw12_path": str(p0), "preview_path": str(tmp_root / "c0.jpg"), "bytes_per_line": 2400, "bytes_used": 3360000},
                        "cam1": {"raw12_path": str(p1), "preview_path": str(tmp_root / "c1.jpg"), "bytes_per_line": 2400, "bytes_used": 3360000},
                    },
                }
            return {"ok": False, "error": "UNKNOWN"}

        cam_mgr = V2CameraManager(
            charuco_dir=str(tmp_root / "charuco_v4"),
            images_dir=str(tmp_root / "images"),
            rpc_fn=fake_camd_rpc,
        )
        st = cam_mgr.get_status()
        self.assertTrue(st["reachable"] and st["discovered"] and st["yolo_ready"])

        snap = cam_mgr.capture_snapshot(camera="both", exposure_us=25000, yolo=True)
        self.assertTrue(snap["ok"])
        self.assertTrue(snap["data"]["cam0"]["image_url"].startswith("/images/v4_preview_cam0.jpg?t="))

        # Guarded flash MUST refuse without explicit confirmation
        flash_denied = cam_mgr.capture_guarded_flash_snapshot(None, confirm_live_flash=False)
        self.assertFalse(flash_denied["ok"])
        self.assertEqual(flash_denied["error"], "CONFIRMATION_REQUIRED")

        # RAW12 ChArUco capture + status + reset
        cap = cam_mgr.capture_charuco_raw12_pair(exposure_us=25000)
        self.assertTrue(cap["ok"])
        self.assertEqual(cap["data"]["session"]["cam0_frames"], 1)
        self.assertEqual(cap["data"]["session"]["cam1_frames"], 1)
        self.assertFalse(cap["data"]["session"]["ready_to_solve"])
        rst = cam_mgr.reset_charuco_session()
        self.assertEqual(rst["session"]["cam0_frames"], 0)

        # CalibrationManager on Board v4 MUST NOT use legacy rpicam-still or legacy trigger tools
        cfg = StubConfigManager()
        cfg.register_callback = lambda *a, **k: None
        cal_mgr = CalibrationManager(cfg, board_v4_mode=True)
        self.assertEqual(cal_mgr._capture_backend, "v4l2-mira220-camd")
        self.assertFalse(cal_mgr._set_trigger_mode(0))


if __name__ == "__main__":
    unittest.main()
