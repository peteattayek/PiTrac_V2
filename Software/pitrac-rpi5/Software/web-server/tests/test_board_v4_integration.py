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
import time
import unittest
from typing import Any, Dict, List, Tuple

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
    import_v2_stereo_through_config,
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

    def test_shared_camera_roi_hardware_profile(self) -> None:
        profile = self.root / "hardware-profile.conf"
        marker = self.root / "v4-provisioned"
        base = "HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n"
        for h, y0, y1 in [(900, 260, 240), (1000, 0, 400), (64, 1336, 2), (1400, 0, 0)]:
            profile.write_text(base + f'PITRAC_V4_ROI_HEIGHT="{h}"\nPITRAC_V4_CAM0_ROI_Y={y0}\n'
                               f'PITRAC_V4_CAM1_ROI_Y={y1}\n', encoding="utf-8")
            self.assertTrue(resolve_runtime_hardware_profile(
                profile_path=profile, v4_marker_path=marker).is_board_v4)
        for text in (
            base + "PITRAC_V4_ROI_HEIGHT=902",
            base + "PITRAC_V4_ROI_HEIGHT=900\nPITRAC_V4_CAM1_ROI_Y=502",
            base + "PITRAC_V4_ROI_HEIGHT=900\nPITRAC_V4_CAM0_ROI_Y=1",
            base + "PITRAC_V4_ROI_HEIGHT=900.0",
            base + "PITRAC_V4_CAM0_ROI_Y=",
            base + "PITRAC_V4_CAM1_ROI_Y=-2",
            base + "PITRAC_V4_CAM1_ROI_Y=0\nPITRAC_V4_CAM1_ROI_Y=0",
            "HARDWARE_PROFILE=legacy\nPITRAC_V4_ROI_HEIGHT=900",
        ):
            profile.write_text(text, encoding="utf-8")
            with self.assertRaises(HardwareProfileError, msg=text):
                resolve_runtime_hardware_profile(profile_path=profile, v4_marker_path=marker)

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

        # Guarded flash MUST reject unsafe dataset_dir (outside shots root, traversal, or charuco_v4) BEFORE touching boardd
        for bad_path in (
            "/etc/pitrac/evil",
            "/var/lib/pitrac/shots/../etc/pitrac",
            "/var/lib/pitrac/shots/charuco_v4",
        ):
            bad_ds = cam_mgr.capture_guarded_flash_snapshot(
                None,
                confirm_live_flash=True,
                raw12=True,
                dataset_dir=bad_path,
            )
            self.assertFalse(bad_ds["ok"])
            self.assertEqual(bad_ds["error"], "INVALID_DATASET_DIR")

        # Guarded flash into dataset_dir MUST refuse missing OR shallow/incomplete rig snapshots
        for bad_rig in (
            None,
            {"schema_version": 1, "cam0": {"status": "validated"}, "cam1": {"status": "validated"}, "stereo": {"status": "validated"}},
        ):
            no_rig = cam_mgr.capture_guarded_flash_snapshot(
                None,
                confirm_live_flash=True,
                raw12=True,
                dataset_dir="/var/lib/pitrac/shots/dataset_v1",
                rig_snapshot=bad_rig,
            )
            self.assertFalse(no_rig["ok"])
            self.assertEqual(no_rig["error"], "RIG_SNAPSHOT_INVALID")

        # Build a REAL validated cam0/cam1/stereo rig through v2_calibration_importer
        # (with camera matrices, R_10, R_world_from_cam0, stereo-to-mono revisions, and physical witnesses)
        from v2_calibration_importer import validate_v2_intrinsics_payload, validate_v2_stereo_payload
        import json as _json
        import time as _time

        tmp_shots_root = pathlib.Path(self.tmp.name) / "shots_root"
        ds_dir = tmp_shots_root / "dataset_v1"
        ds_dir.mkdir(parents=True, exist_ok=True)
        w0 = {"i2c_bus": 10, "module_id": "mira220 10-0054", "lens_id": "6mm", "focus_mark": "360mm"}
        w1 = {"i2c_bus": 11, "module_id": "mira220 11-0054", "lens_id": "6mm", "focus_mark": "360mm"}
        val_c0 = validate_v2_intrinsics_payload(
            {
                "status": "validated",
                "camera_role": "CAM0",
                "image_size": [1600, 1400],
                "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
                "dist_coeffs": [-0.07, 0.02, 0.0, 0.0, 0.0],
                "holdout_validation": {"pose_disjoint": True, "rms_px": 0.274},
                "physical_witness": w0,
            },
            expected_camera_role="CAM0",
        )
        val_c1 = validate_v2_intrinsics_payload(
            {
                "status": "validated",
                "camera_role": "CAM1",
                "image_size": [1600, 1400],
                "camera_matrix": [[2382.0, 0.0, 798.0], [0.0, 2382.0, 702.0], [0.0, 0.0, 1.0]],
                "dist_coeffs": [-0.08, 0.02, 0.0, 0.0, 0.0],
                "holdout_validation": {"pose_disjoint": True, "rms_px": 0.298},
                "physical_witness": w1,
            },
            expected_camera_role="CAM1",
        )
        raw_st = {
            "status": "validated",
            "pose_disjoint": True,
            "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
            "t_10": [-0.2341, 0.0, 0.0],
            "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
            "t_world_cam0": [0.0, -0.68, 0.18],
            "holdout_rms_px": 0.146,
            "world_3d_rms_mm": 0.120,
            "world_method": "stereo_kabsch",
            "board_placement": "vertical_facing_lm",
            "cam0_calibration_revision": val_c0["calibration_revision"],
            "cam1_calibration_revision": val_c1["calibration_revision"],
            "cam0_physical_witness": w0,
            "cam1_physical_witness": w1,
        }
        val_st = validate_v2_stereo_payload(raw_st)
        val_st.update(
            {
                "cam0_calibration_revision": val_c0["calibration_revision"],
                "cam1_calibration_revision": val_c1["calibration_revision"],
                "cam0_physical_witness": w0,
                "cam1_physical_witness": w1,
            }
        )
        valid_rig = {"schema_version": 1, "cam0": val_c0, "cam1": val_c1, "stereo": val_st}

        class _StubBoardMgr:
            def __init__(self, fail_final_pulse: bool = False):
                self.cmds = []
                self.fail_final_pulse = fail_final_pulse

            def _open_session_socket(self):
                class _S:
                    def close(self):
                        pass

                return _S()

            def _call_on_socket(self, _sock, op, params=None):
                if op == "acquire_lease":
                    return {"ok": True, "data": {"lease_id": "cal-1"}}
                if op == "release_lease":
                    return {"ok": True, "data": {}}
                if op == "run_supervised_cli":
                    cmd = (params or {}).get("command", "")
                    intent = (params or {}).get("intent", "")
                    self.cmds.append(cmd)
                    if cmd == "strobe live off":
                        return {
                            "ok": True,
                            "data": {
                                "status": 0,
                                "outcome": "done",
                                "complete": True,
                                "disarmed": True,
                                "output": "strobe live: OFF (DRY)",
                                "elapsed_ms": 5,
                            },
                        }
                    if cmd.startswith("strobe pulse"):
                        if self.fail_final_pulse and intent == "web_guarded_flash_pulse":
                            return {
                                "ok": True,
                                "data": {
                                    "status": 1,
                                    "outcome": "done",
                                    "complete": True,
                                    "output": "ERR: no current pulse",
                                    "elapsed_ms": 12,
                                },
                            }
                        return {
                            "ok": True,
                            "data": {
                                "status": 0,
                                "outcome": "done",
                                "complete": True,
                                "output": "3.500 A plateau, peak 3.700 A, measured charge 0.120 mC",
                                "elapsed_ms": 12,
                            },
                        }
                    return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "output": "OK", "elapsed_ms": 5}}
                return {"ok": True, "data": {}}

        captured_flash_reqs = []

        def _make_flash_fn(
            subdir_name: str,
            *,
            evidence_ok: bool = True,
            cam0_offset_ms: float = -40.0,
            cam1_offset_ms: float = -35.0,
            cam0_bus: int = 10,
            cam1_bus: int = 11,
            cam0_mod: str = "mira220 10-0054",
            cam1_mod: str = "mira220 11-0054",
            create_stage: bool = True,
        ):
            def _fn(fire_pulse_fn, req):
                captured_flash_reqs.append(dict(req))
                t_before = _time.monotonic_ns()
                fire_pulse_fn()
                t_after = _time.monotonic_ns()
                # Offsets < 0 are measured from before the RPC; offsets >= 0 from after the RPC
                # so post-RPC counterexamples (e.g., +20 ms after RPC returned) are exact!
                ts0 = (t_before if cam0_offset_ms < 0 else t_after) + int(cam0_offset_ms * 1e6)
                ts1 = (t_before if cam1_offset_ms < 0 else t_after) + int(cam1_offset_ms * 1e6)
                stg = None
                if req.get("dataset_dir"):
                    stg = pathlib.Path(req["dataset_dir"]) / "_staging" / subdir_name
                    if create_stage:
                        stg.mkdir(parents=True, exist_ok=True)
                        (stg / "cam0.raw12").write_bytes(b"\x00" * 16)
                        (stg / "cam1.raw12").write_bytes(b"\x00" * 16)
                        (stg / "meta.json").write_text('{"schema_version":1}\n', encoding="utf-8")
                data = {
                    "raw12": True,
                    "cam0": {"i2c_bus": cam0_bus, "module": cam0_mod, "timestamp_ns": ts0},
                    "cam1": {"i2c_bus": cam1_bus, "module": cam1_mod, "timestamp_ns": ts1},
                    "flash_evidence": {
                        "ok": evidence_ok,
                        "cam0_lit": evidence_ok,
                        "cam1_lit": True,
                        "cam0_timestamp_ns": ts0,
                        "cam1_timestamp_ns": ts1,
                        "pair_skew_ms": abs(ts0 - ts1) / 1e6,
                    },
                }
                if stg is not None:
                    data["staging_dir"] = str(stg)
                    data["shot_subdir"] = subdir_name
                return {"ok": True, "data": data}

            return _fn

        soe_cal = {
            "verified": True,
            "driver_id": "test-soe-driver",
            "anchor": "exposure_start",
            "latency_min_ms": 0.0,
            "latency_max_ms": 5.0,
        }
        eoe_cal = {
            "verified": True,
            "driver_id": "rp1-cfe+mira220-y12p",
            "anchor": "exposure_end",
            "latency_min_ms": 0.0,
            "latency_max_ms": 10.0,
        }

        # (0a) Diagnostic Step B0 call (no dataset_dir, no server timing cal yet) MUST expose
        #      pulse_window_start_ns & pulse_window_end_ns alongside cam0/cam1 timestamp_ns!
        diag_mgr = V2CameraManager(
            charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=lambda _req: {"ok": True},
            flash_capture_fn=_make_flash_fn("unused_diag", cam0_offset_ms=55.0, cam1_offset_ms=60.0, create_stage=False),
            shots_root=str(tmp_shots_root),
            flash_timing_calibration_fn=lambda: None,
        )
        diag_res = diag_mgr.capture_guarded_flash_snapshot(
            _StubBoardMgr(),
            confirm_live_flash=True,
            exposure_us=120000,
            step_pause_sec=0.0,
            raw12=True,
        )
        self.assertTrue(diag_res["ok"], f"Diagnostic flash failed: {diag_res}")
        self.assertGreater(diag_res["data"]["flash"]["pulse_window_start_ns"], 0)
        self.assertGreaterEqual(
            diag_res["data"]["flash"]["pulse_window_end_ns"],
            diag_res["data"]["flash"]["pulse_window_start_ns"],
        )

        # (0b) Unverified/missing server flash_timing_calibration MUST fail closed BEFORE board lease!
        unver_res = diag_mgr.capture_guarded_flash_snapshot(
            None,
            confirm_live_flash=True,
            raw12=True,
            dataset_dir=str(ds_dir),
            dataset_tag="unverified_cal",
            rig_snapshot=valid_rig,
        )
        self.assertFalse(unver_res["ok"])
        self.assertEqual(unver_res["error"], "FLASH_TIMING_UNVERIFIED")

        # (1a) Happy path (server "exposure_start", latency [0, 5] ms): both 120 ms exposures opened
        #      40/35 ms BEFORE RPC -> guaranteed-open inner interval strictly contains RPC bracket!
        stub_board = _StubBoardMgr()
        cam_mgr_flash = V2CameraManager(
            charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=lambda _req: {"ok": True},
            flash_capture_fn=_make_flash_fn("20261210T200000Z_static_grid", cam0_offset_ms=-40.0, cam1_offset_ms=-35.0),
            shots_root=str(tmp_shots_root),
            flash_timing_calibration_fn=lambda: soe_cal,
        )
        ok_flash = cam_mgr_flash.capture_guarded_flash_snapshot(
            stub_board,
            confirm_live_flash=True,
            target_amps=3.5,
            pulse_us=50,
            exposure_us=120000,
            yolo=True,
            step_pause_sec=0.0,
            raw12=True,
            digital_gain=6,
            dataset_dir=str(ds_dir),
            dataset_tag="static_grid",
            rig_snapshot=valid_rig,
        )
        self.assertTrue(ok_flash["ok"], f"Expected ok_flash success, got: {ok_flash}")
        self.assertTrue(ok_flash["disarmed"])
        self.assertTrue(ok_flash["data"]["admitted"])
        admitted_dir = pathlib.Path(ok_flash["data"]["archive_dir"])
        self.assertTrue(admitted_dir.is_dir())
        adm_doc = _json.loads((admitted_dir / "admission.json").read_text(encoding="utf-8"))
        self.assertTrue(adm_doc["admitted"] and adm_doc["flash_evidence"]["commanded_pulse_bound"])
        self.assertEqual(adm_doc["flash_evidence"]["timing_calibration"]["anchor"], "exposure_start")
        self.assertLessEqual(adm_doc["flash_evidence"]["common_exposure_start_ns"], adm_doc["flash_evidence"]["pulse_window_start_ns"])
        self.assertGreaterEqual(adm_doc["flash_evidence"]["common_exposure_end_ns"], adm_doc["flash_evidence"]["pulse_window_end_ns"])
        self.assertFalse((ds_dir / "_staging" / "20261210T200000Z_static_grid").exists())
        rig_file_path = ds_dir / "rigs" / f"rig_{ok_flash['data']['rig_sha256'][:16]}.json"
        self.assertTrue(rig_file_path.is_file())
        self.assertEqual(captured_flash_reqs[-1]["digital_gain"], 6)
        self.assertIn("strobe live off", stub_board.cmds)

        # (1b) Happy path (server "exposure_end", latency [0, 10] ms): both 120 ms exposures ended
        #      55/60 ms AFTER RPC -> guaranteed-open inner interval [ts - 120ms, ts - 10ms] strictly contains RPC!
        cam_mgr_eoe = V2CameraManager(
            charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=lambda _req: {"ok": True},
            flash_capture_fn=_make_flash_fn("20261210T200000Z_static_eoe", cam0_offset_ms=55.0, cam1_offset_ms=60.0),
            shots_root=str(tmp_shots_root),
            flash_timing_calibration_fn=lambda: eoe_cal,
        )
        ok_eoe = cam_mgr_eoe.capture_guarded_flash_snapshot(
            _StubBoardMgr(),
            confirm_live_flash=True,
            exposure_us=120000,
            step_pause_sec=0.0,
            raw12=True,
            dataset_dir=str(ds_dir),
            dataset_tag="static_eoe",
            rig_snapshot=valid_rig,
        )
        self.assertTrue(ok_eoe["ok"], f"Expected ok_eoe success, got: {ok_eoe}")
        self.assertEqual(ok_eoe["data"]["rig_sha256"], ok_flash["data"]["rig_sha256"])

        # (2) Timing negative regressions (server-configured bounds — caller cannot override anchor!):
        #   2a) Reviewer's exact counterexample: 120 ms SOE frames starting +20/+22 ms AFTER RPC returned -> REJECT!
        #   2b) SOE where CAM1 opened +1 ms AFTER RPC returned -> REJECT!
        #   2c) EOE where exposures ended 20/22 ms BEFORE RPC started -> REJECT!
        #   2d) EOE where exposures ended 140/142 ms AFTER RPC (started 20 ms AFTER RPC!) -> REJECT!
        #   2e) EOE conservative latency-band edge: ts = pulse_end + 5 ms with latency_max = 10 ms -> inner EOE = pulse_end - 5 ms -> REJECT!
        #   2f) Non-overlapping exposures (skew 150 ms >= 120 ms) -> REJECT!
        timing_neg_cases = [
            ("post_rpc_soe", soe_cal, 20.0, 22.0),
            ("cam1_after_rpc_soe", soe_cal, -40.0, 1.0),
            ("pre_rpc_eoe", eoe_cal, -20.0, -22.0),
            ("post_rpc_eoe", eoe_cal, 140.0, 142.0),
            ("eoe_inside_latency_margin", eoe_cal, 5.0, 6.0),
            ("non_overlap_soe", soe_cal, -40.0, 110.0),
        ]
        for label, tcal, off0, off1 in timing_neg_cases:
            subdir = f"20261210T200001Z_{label}"
            mgr_neg = V2CameraManager(
                charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
                images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
                rpc_fn=lambda _req: {"ok": True},
                flash_capture_fn=_make_flash_fn(subdir, cam0_offset_ms=off0, cam1_offset_ms=off1),
                shots_root=str(tmp_shots_root),
                flash_timing_calibration_fn=lambda _c=tcal: _c,
            )
            res_neg = mgr_neg.capture_guarded_flash_snapshot(
                _StubBoardMgr(),
                confirm_live_flash=True,
                exposure_us=120000,
                step_pause_sec=0.0,
                raw12=True,
                dataset_dir=str(ds_dir),
                dataset_tag=label,
                rig_snapshot=valid_rig,
            )
            self.assertFalse(res_neg["ok"], f"Case {label} MUST be rejected, got {res_neg}")
            self.assertEqual(res_neg["error"], "FLASH_TIMING_UNVERIFIED", f"Case {label}: {res_neg}")
            self.assertFalse((ds_dir / subdir).exists(), f"Case {label} must not promote")
            self.assertFalse((ds_dir / "_staging" / subdir).exists(), f"Case {label} must delete staging")

        # (3) Provisioning failure on staged dir MUST fail BEFORE os.replace (leaving ZERO published sample!)
        import v2_camera_manager as _v2cm

        orig_ensure = _v2cm._ensure_shared_posix_mode
        prov_subdir = "20261210T200002Z_prov_fail"

        def _fail_on_staged(p, mode, *, is_dir=False):
            if p.name == prov_subdir:
                raise PermissionError("simulated group mismatch on staged dir before rename")
            return orig_ensure(p, mode, is_dir=is_dir)

        _v2cm._ensure_shared_posix_mode = _fail_on_staged
        try:
            cam_mgr_prov = V2CameraManager(
                charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
                images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
                rpc_fn=lambda _req: {"ok": True},
                flash_capture_fn=_make_flash_fn(prov_subdir),
                shots_root=str(tmp_shots_root),
                flash_timing_calibration_fn=lambda: soe_cal,
            )
            prov_res = cam_mgr_prov.capture_guarded_flash_snapshot(
                _StubBoardMgr(),
                confirm_live_flash=True,
                exposure_us=120000,
                step_pause_sec=0.0,
                raw12=True,
                dataset_dir=str(ds_dir),
                dataset_tag="prov_fail",
                rig_snapshot=valid_rig,
            )
        finally:
            _v2cm._ensure_shared_posix_mode = orig_ensure
        self.assertFalse(prov_res["ok"])
        self.assertEqual(prov_res["error"], "ARCHIVE_PROVISIONING_ERROR")
        self.assertFalse((ds_dir / prov_subdir).exists(), "Failed provisioning MUST NOT leave published dir")
        self.assertFalse((ds_dir / "_staging" / prov_subdir).exists(), "Failed provisioning must delete staging")

        # (4) Swapped physical camera witnesses (cam0 reports bus 11 instead of 10) -> MUST reject & delete staging!
        cam_mgr_swap_w = V2CameraManager(
            charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=lambda _req: {"ok": True},
            flash_capture_fn=_make_flash_fn(
                "20261210T200003Z_swapped",
                cam0_bus=11,
                cam1_bus=10,
                cam0_mod="mira220 11-0054",
                cam1_mod="mira220 10-0054",
            ),
            shots_root=str(tmp_shots_root),
            flash_timing_calibration_fn=lambda: soe_cal,
        )
        bad_witness = cam_mgr_swap_w.capture_guarded_flash_snapshot(
            _StubBoardMgr(),
            confirm_live_flash=True,
            step_pause_sec=0.0,
            raw12=True,
            dataset_dir=str(ds_dir),
            dataset_tag="swapped",
            rig_snapshot=valid_rig,
        )
        self.assertFalse(bad_witness["ok"])
        self.assertEqual(bad_witness["error"], "RIG_WITNESS_MISMATCH")
        self.assertFalse((ds_dir / "20261210T200003Z_swapped").exists())
        self.assertFalse((ds_dir / "_staging" / "20261210T200003Z_swapped").exists())

        # (5) Missing staged directory before promotion -> explicit ARCHIVE_PROMOTION_FAILED (never silent ok=True!)
        cam_mgr_missing_stg = V2CameraManager(
            charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=lambda _req: {"ok": True},
            flash_capture_fn=_make_flash_fn("20261210T200004Z_missing_stg", create_stage=False),
            shots_root=str(tmp_shots_root),
            flash_timing_calibration_fn=lambda: soe_cal,
        )
        miss_stg = cam_mgr_missing_stg.capture_guarded_flash_snapshot(
            _StubBoardMgr(),
            confirm_live_flash=True,
            step_pause_sec=0.0,
            raw12=True,
            dataset_dir=str(ds_dir),
            dataset_tag="missing_stg",
            rig_snapshot=valid_rig,
        )
        self.assertFalse(miss_stg["ok"])
        self.assertEqual(miss_stg["error"], "ARCHIVE_PROMOTION_FAILED")
        self.assertTrue(miss_stg["disarmed"])

        # (6) Failed board flash pulse -> rejected AND staged sample deleted (zero accepted sample!)
        cam_mgr_bad_pulse = V2CameraManager(
            charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=lambda _req: {"ok": True},
            flash_capture_fn=_make_flash_fn("20261210T200005Z_bad_pulse"),
            shots_root=str(tmp_shots_root),
            flash_timing_calibration_fn=lambda: soe_cal,
        )
        bad_pulse = cam_mgr_bad_pulse.capture_guarded_flash_snapshot(
            _StubBoardMgr(fail_final_pulse=True),
            confirm_live_flash=True,
            step_pause_sec=0.0,
            raw12=True,
            dataset_dir=str(ds_dir),
            dataset_tag="bad_pulse",
            rig_snapshot=valid_rig,
        )
        self.assertFalse(bad_pulse["ok"])
        self.assertEqual(bad_pulse["error"], "FLASH_PULSE_FAILED")
        self.assertFalse((ds_dir / "20261210T200005Z_bad_pulse").exists())
        self.assertFalse((ds_dir / "_staging" / "20261210T200005Z_bad_pulse").exists())

        # (7) Corrupted existing immutable rig snapshot -> fails closed AND deletes staged sample!
        rig_file_path.write_text('{"tampered":true}\n', encoding="utf-8")
        cam_mgr_tamper = V2CameraManager(
            charuco_dir=str(pathlib.Path(self.tmp.name) / "charuco_raw12_flash"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=lambda _req: {"ok": True},
            flash_capture_fn=_make_flash_fn("20261210T200006Z_tamper"),
            shots_root=str(tmp_shots_root),
            flash_timing_calibration_fn=lambda: soe_cal,
        )
        tamper_res = cam_mgr_tamper.capture_guarded_flash_snapshot(
            _StubBoardMgr(),
            confirm_live_flash=True,
            step_pause_sec=0.0,
            raw12=True,
            dataset_dir=str(ds_dir),
            dataset_tag="tamper",
            rig_snapshot=valid_rig,
        )
        self.assertFalse(tamper_res["ok"])
        self.assertEqual(tamper_res["error"], "RIG_SNAPSHOT_FAILED")
        self.assertFalse((ds_dir / "20261210T200006Z_tamper").exists())
        self.assertFalse((ds_dir / "_staging" / "20261210T200006Z_tamper").exists())

        # (8) Separate dark/ambient RAW12 capture: rejects charuco_v4, writes to dedicated destination
        dark_reqs = []

        def _dark_rpc(req):
            dark_reqs.append(dict(req))
            sdir = pathlib.Path(req["session_dir"])
            (sdir / "cam0").mkdir(parents=True, exist_ok=True)
            (sdir / "cam1").mkdir(parents=True, exist_ok=True)
            (sdir / "cam0" / "frame_0000.raw12").write_bytes(b"\x00" * 16)
            (sdir / "cam1" / "frame_0000.raw12").write_bytes(b"\x00" * 16)
            return {"ok": True, "data": {"frame_index": 0}}

        cam_mgr_dark = V2CameraManager(
            charuco_dir=str(tmp_shots_root / "charuco_v4"),
            images_dir=str(pathlib.Path(self.tmp.name) / "images_flash"),
            rpc_fn=_dark_rpc,
            shots_root=str(tmp_shots_root),
        )
        denied_charuco = cam_mgr_dark.capture_ambient_raw12_pair(
            dataset_dir=str(tmp_shots_root / "charuco_v4"),
            dataset_tag="dark",
        )
        self.assertFalse(denied_charuco["ok"])
        self.assertEqual(denied_charuco["error"], "INVALID_DATASET_DIR")

        dark_ok = cam_mgr_dark.capture_ambient_raw12_pair(
            dataset_dir=str(tmp_shots_root / "dataset_dark"),
            dataset_tag="ambient_closed",
            exposure_us=25000,
        )
        self.assertTrue(dark_ok["ok"])
        self.assertTrue((pathlib.Path(dark_ok["data"]["archive_dir"]) / "meta.json").is_file())
        self.assertFalse((tmp_shots_root / "charuco_v4").exists())

        # RAW12 ChArUco capture + world pose + status + reset
        cap = cam_mgr.capture_charuco_raw12_pair(exposure_us=25000)
        self.assertTrue(cap["ok"])
        self.assertEqual(cap["data"]["session"]["cam0_frames"], 1)
        self.assertEqual(cap["data"]["session"]["cam1_frames"], 1)
        self.assertEqual(cap["data"]["session"]["paired_frames"], 1)
        self.assertFalse(cap["data"]["session"]["has_world_pose"])
        self.assertFalse(cap["data"]["session"]["ready_to_solve"])

        wcap = cam_mgr.capture_world_pose_raw12_pair(exposure_us=25000)
        self.assertTrue(wcap["ok"])
        self.assertTrue(wcap["data"]["session"]["has_world_pose"])

        rst = cam_mgr.reset_charuco_session()
        self.assertEqual(rst["session"]["cam0_frames"], 0)
        self.assertFalse(rst["session"]["has_world_pose"])

        # CalibrationManager on Board v4 MUST NOT use legacy rpicam-still or legacy trigger tools
        cfg = StubConfigManager()
        cfg.register_callback = lambda *a, **k: None
        cal_mgr = CalibrationManager(cfg, board_v4_mode=True)
        self.assertEqual(cal_mgr._capture_backend, "v4l2-mira220-camd")
        self.assertFalse(cal_mgr._set_trigger_mode(0))

    def test_strobe_lit_raw12_charuco_capture_and_safety_gates(self) -> None:
        from v2_camera_manager import V2CameraManager

        shots_root = pathlib.Path(self.tmp.name) / "shots_charuco_strobe"
        charuco_dir = shots_root / "charuco_v4"
        images_dir = pathlib.Path(self.tmp.name) / "images_charuco_strobe"
        images_dir.mkdir(parents=True, exist_ok=True)
        board_cmds: List[str] = []
        cam_reqs: List[Dict[str, Any]] = []
        fail_disarm = {"on": False}
        miss_flash = {"on": False}

        def fake_board_rpc(req: Dict[str, Any]) -> Dict[str, Any]:
            op = req["op"]
            if op == "acquire_lease":
                return {"ok": True, "data": {"lease_id": "cal-lease-1"}}
            if op == "release_lease":
                return {"ok": True}
            if op == "run_supervised_cli":
                cmd = req["params"]["command"]
                board_cmds.append(cmd)
                if cmd == "strobe live on confirm":
                    return {"ok": True, "data": {"complete": True, "outcome": "done", "status": 0, "output": "strobe LIVE ON\n"}}
                if cmd.startswith("strobe gate "):
                    return {"ok": True, "data": {"complete": True, "outcome": "done", "status": 0, "output": f"{cmd} ok\n"}}
                if cmd.startswith("strobe pulse "):
                    # Simulate reaching 4.1 A around 30% gate
                    amps = 4.12 if any(c == "strobe gate 30" for c in board_cmds[-4:]) else 1.2
                    return {
                        "ok": True,
                        "data": {
                            "complete": True,
                            "outcome": "done",
                            "status": 0,
                            "output": f"pulse ok plateau={amps:.3f} A peak={amps + 0.05:.3f} A\n",
                        },
                    }
                if cmd == "strobe live off":
                    if fail_disarm["on"]:
                        return {"ok": False, "error": "TIMEOUT", "message": "disarm ack lost"}
                    return {"ok": True, "data": {"complete": True, "outcome": "done", "status": 0, "disarmed": True, "output": "strobe live OFF\n"}}
            return {"ok": True, "data": {}}

        def fake_flash_capture(fire_cb, req: Dict[str, Any]) -> Dict[str, Any]:
            cam_reqs.append(dict(req))
            fire_cb()
            st_dir = pathlib.Path(req["dataset_dir"]) / "_staging" / "20261211T190000Z_charuco"
            st_dir.mkdir(parents=True, exist_ok=True)
            # Tight Y12P sample: 2 pixels = 3 bytes -> p0 = (0xA0<<4)|0x5 = 2565, p1 = (0x80<<4)|0x3 = 2051
            sample_y12p = bytes([0xA0, 0x80, 0x35]) * 128
            (st_dir / "cam0.raw12").write_bytes(sample_y12p)
            (st_dir / "cam1.raw12").write_bytes(sample_y12p)
            p0 = images_dir / "v4_cal_cam0.jpg"
            p1 = images_dir / "v4_cal_cam1.jpg"
            p0.write_bytes(b"fake-jpg")
            p1.write_bytes(b"fake-jpg")
            if miss_flash["on"]:
                fe = {
                    "ok": False,
                    "cam0_lit": True,
                    "cam1_lit": False,
                    "cam0_delta_mean": 45.0,
                    "cam1_delta_mean": 0.1,
                    "pair_skew_ms": 12.0,
                    "max_pair_skew_ms": 102.0,
                }
            else:
                fe = {
                    "ok": True,
                    "cam0_lit": True,
                    "cam1_lit": True,
                    "cam0_delta_mean": 62.0,
                    "cam1_delta_mean": 58.0,
                    "pair_skew_ms": 14.0,
                    "max_pair_skew_ms": 102.0,
                }
            return {
                "ok": True,
                "data": {
                    "staging_dir": str(st_dir),
                    "flash_evidence": fe,
                    "cam0": {"path": str(p0), "width": 1600, "height": 1400},
                    "cam1": {"path": str(p1), "width": 1600, "height": 1400},
                },
            }

        board_mgr = V2BoardManager(rpc_fn=fake_board_rpc)
        cam_mgr = V2CameraManager(
            charuco_dir=str(charuco_dir),
            images_dir=str(images_dir),
            flash_capture_fn=fake_flash_capture,
            shots_root=str(shots_root),
        )

        # (1) Must refuse without literal confirm_live_flash=True (zero boardd/camd calls)
        r_no = cam_mgr.capture_charuco_raw12_pair(
            use_strobe=True, board_manager=board_mgr, confirm_live_flash=False, target_amps=4.0, pulse_us=70
        )
        self.assertFalse(r_no["ok"])
        self.assertEqual(r_no["error"], "CONFIRMATION_REQUIRED")
        self.assertEqual(board_cmds, [])
        self.assertEqual(cam_reqs, [])

        # (2) Missed flash on CAM1 MUST NOT publish into charuco_v4 and MUST disarm
        miss_flash["on"] = True
        r_miss = cam_mgr.capture_charuco_raw12_pair(
            use_strobe=True, board_manager=board_mgr, confirm_live_flash=True, target_amps=4.0, pulse_us=70
        )
        self.assertFalse(r_miss["ok"])
        self.assertEqual(r_miss["error"], "FLASH_EVIDENCE_FAILED")
        self.assertTrue(r_miss["disarmed"])
        self.assertEqual(board_cmds[-1], "strobe live off")
        self.assertEqual(cam_mgr.get_charuco_session_status()["paired_frames"], 0)
        self.assertEqual(list(charuco_dir.glob("_flash_stage_*")), [])
        miss_flash["on"] = False

        # (3) Unverified disarm MUST withhold publication into charuco_v4
        fail_disarm["on"] = True
        r_unv = cam_mgr.capture_charuco_raw12_pair(
            use_strobe=True, board_manager=board_mgr, confirm_live_flash=True, target_amps=4.0, pulse_us=70
        )
        self.assertFalse(r_unv["ok"])
        self.assertEqual(r_unv["error"], "DISARM_UNVERIFIED")
        self.assertFalse(r_unv["disarmed"])
        self.assertEqual(cam_mgr.get_charuco_session_status()["paired_frames"], 0)
        fail_disarm["on"] = False

        # (4) Happy path: stereo pair + world pose published atomically, verified DRY, exact max12, clean temp dirs
        board_cmds.clear()
        cam_reqs.clear()
        r_ok = cam_mgr.capture_charuco_raw12_pair(
            use_strobe=True, board_manager=board_mgr, confirm_live_flash=True, target_amps=4.0, pulse_us=70
        )
        self.assertTrue(r_ok["ok"])
        self.assertTrue(r_ok["disarmed"])
        self.assertIn("strobe pulse 70", board_cmds)
        self.assertEqual(board_cmds[-1], "strobe live off")
        self.assertTrue(cam_reqs[0]["raw12"])
        self.assertIs(cam_reqs[0]["full_frame"], True)
        self.assertEqual(r_ok["data"]["cam0"]["max12"], 2565)
        self.assertEqual(r_ok["data"]["cam1"]["max12"], 2565)
        self.assertTrue((charuco_dir / "cam0" / "frame_0001.raw12").is_file())
        self.assertTrue((charuco_dir / "cam1" / "frame_0001.raw12").is_file())
        self.assertEqual(list(charuco_dir.glob("_flash_stage_*")), [])

        r_w = cam_mgr.capture_world_pose_raw12_pair(
            use_strobe=True, board_manager=board_mgr, confirm_live_flash=True, target_amps=4.0, pulse_us=70
        )
        self.assertTrue(r_w["ok"])
        self.assertTrue(r_w["disarmed"])
        self.assertTrue((charuco_dir / "world" / "cam0" / "frame_0000.raw12").is_file())
        self.assertTrue((charuco_dir / "world" / "cam1" / "frame_0000.raw12").is_file())
        self.assertEqual(list(charuco_dir.glob("_flash_stage_*")), [])

    def test_guided_strobe_cal_open_load_guard_and_happy_path(self) -> None:
        # 1) Refuses without explicit confirm_live_cal=True
        calls: List[Dict[str, Any]] = []
        mgr_refuse = V2BoardManager(rpc_fn=lambda req: (calls.append(req), {"ok": True})[1])
        r0 = mgr_refuse.run_guided_strobe_calibration(confirm_live_cal=False)
        self.assertFalse(r0["ok"])
        self.assertEqual(r0["error"], "CONFIRMATION_REQUIRED")
        self.assertEqual(calls, [])

        # 2) Open-load stop at 30% MUST abort AND still run `strobe live off` + `release_lease`
        open_cmds: List[str] = []
        open_ops: List[str] = []

        def fake_open_load_rpc(req: Dict[str, Any]) -> Dict[str, Any]:
            op = req["op"]
            open_ops.append(op)
            if op == "acquire_lease":
                return {"ok": True, "data": {"lease_id": "lease-open-1"}}
            if op == "release_lease":
                return {"ok": True}
            if op == "run_supervised_cli":
                cmd = req["params"]["command"]
                open_cmds.append(cmd)
                if cmd == "beam off":
                    return {"ok": True, "data": {"flags": 0, "complete": True, "outcome": "done", "status": 0, "output": "beam off\n"}}
                if cmd == "adc 0 4096":
                    return {"ok": True, "data": {"flags": 0, "complete": True, "outcome": "done", "status": 0, "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}}
                if cmd == "strobe pulse 20":
                    return {"ok": True, "data": {"status": 0, "output": "strobe: no current pulse detected\n"}}
                return {"ok": True, "data": {"status": 0, "output": "ok\n"}}
            return {"ok": False, "error": "UNEXPECTED"}

        mgr_open = V2BoardManager(rpc_fn=fake_open_load_rpc)
        r_open = mgr_open.run_guided_strobe_calibration(confirm_live_cal=True, target_amps=9.0, step_pause_sec=0.0)
        self.assertFalse(r_open["ok"])
        self.assertEqual(r_open["error"], "OPEN_LOAD_STOP")
        self.assertIn("strobe live off", open_cmds)
        self.assertIn("release_lease", open_ops)
        self.assertEqual(r_open["staircase"][-1]["gate_percent"], 30)

        # 3) Happy path: climbs staircase, solves `strobe cal 9.0`, and ALWAYS disarms
        happy_cmds: List[str] = []
        happy_ops: List[str] = []
        gate_state = {"pct": 0}
        iv_map = {
            0: 0.0, 3: 0.0, 6: 0.0, 9: 0.0, 12: 0.0, 15: 0.0,
            18: 0.0, 21: 0.25, 24: 1.15, 27: 2.40, 30: 3.70, 33: 5.10, 36: 6.45,
        }

        def fake_happy_rpc(req: Dict[str, Any]) -> Dict[str, Any]:
            op = req["op"]
            happy_ops.append(op)
            if op == "acquire_lease":
                return {"ok": True, "data": {"lease_id": "lease-happy-1"}}
            if op == "release_lease":
                return {"ok": True}
            if op == "run_supervised_cli":
                cmd = req["params"]["command"]
                happy_cmds.append(cmd)
                if cmd == "strobe live off":
                    return {"ok": True, "data": {"disarmed": True}}
                if cmd == "beam off":
                    return {"ok": True, "data": {"flags": 0, "complete": True, "outcome": "done", "status": 0, "output": "beam off\n"}}
                if cmd == "adc 0 4096":
                    return {"ok": True, "data": {"flags": 0, "complete": True, "outcome": "done", "status": 0, "output": "ch0 = 14  (0.0113 V at pin, n=4096)\n"}}
                if cmd.startswith("strobe gate "):
                    gate_state["pct"] = int(cmd.split()[2])
                    return {"ok": True, "data": {"complete": True, "outcome": "done", "status": 0, "output": f"gate set {gate_state['pct']}%\n"}}
                if cmd == "strobe pulse 20":
                    amps = iv_map.get(gate_state["pct"], 0.0)
                    if amps == 0.0:
                        return {"ok": True, "data": {"complete": True, "outcome": "done", "status": 0, "output": "no current pulse\n"}}
                    return {
                        "ok": True,
                        "data": {
                            "complete": True, "outcome": "done", "status": 0,
                            "output": f"  {amps:.3f} A plateau, peak {amps + 0.05:.3f} A, measured charge 0.120 mC, within limits\n",
                        },
                    }
                if cmd == "strobe cal 9.0":
                    return {
                        "ok": True,
                        "data": {
                            "complete": True, "outcome": "done", "status": 0,
                            "output": (
                                "SOLVED: level 437 (42.68 %, TP3 nominal 5.29 V) for 9.00 A.\n"
                                "  confirmation mean 8.999 A (-0.0 %) over 3 pulses: every pulse within 5 % -- PASS\n"
                                "  Gate left at level 437. RAM only -- nothing is saved.\n"
                                "  Session cap: level 462 (45.12 %, TP3 nominal 5.60 V).\n"
                            ),
                        },
                    }
                return {"ok": True, "data": {"complete": True, "outcome": "done", "status": 0, "output": "ok\n"}}
            return {"ok": False, "error": "UNEXPECTED"}

        mgr_happy = V2BoardManager(rpc_fn=fake_happy_rpc)
        r_ok = mgr_happy.run_guided_strobe_calibration(confirm_live_cal=True, target_amps=9.0, step_pause_sec=0.0)
        self.assertTrue(r_ok["ok"])
        self.assertTrue(r_ok["data"]["disarmed"])
        self.assertTrue(r_ok["data"]["cal"]["solved"])
        self.assertEqual(r_ok["data"]["cal"]["level"], 437)
        self.assertAlmostEqual(r_ok["data"]["cal"]["gate_percent"], 42.68, places=2)
        self.assertAlmostEqual(r_ok["data"]["cal"]["confirm_mean_amps"], 8.999, places=3)
        self.assertEqual(r_ok["data"]["cal"]["session_cap_level"], 462)
        self.assertIn("strobe live off", happy_cmds)
        self.assertIn("release_lease", happy_ops)

        r_rounded = mgr_happy.run_guided_strobe_calibration(confirm_live_cal=True, target_amps=8.96, step_pause_sec=0.0)
        self.assertTrue(r_rounded["ok"], r_rounded)
        self.assertEqual(r_rounded["data"]["cal"]["target_amps"], 9.0)
        self.assertEqual(happy_cmds.count("strobe cal 9.0"), 2)

    def test_strobe_prof_preview_and_ota_image_management(self) -> None:
        import hashlib

        def fake_board_rpc(req: Dict[str, Any]) -> Dict[str, Any]:
            op = req["op"]
            if op == "acquire_lease":
                return {"ok": True, "data": {"lease_id": "lease-prof-1"}}
            if op == "release_lease":
                return {"ok": True}
            if op == "run_supervised_cli":
                return {
                    "ok": True,
                    "data": {
                        "status": 0,
                        "output": "pattern: pulses=5 span=7609 us charge=0.281 mC (LUT hit)\n",
                    },
                }
            if op == "get_info":
                return {
                    "ok": True,
                    "data": {
                        "version": (1 << 16) | 64,
                        "boot_partition": 0,
                        "bought": True,
                        "trial": False,
                        "stamp": "Dec  3 2026 12:40:30",
                        "capacity": 319488,
                    },
                }
            return {"ok": False, "error": "UNEXPECTED"}

        mgr = V2BoardManager(rpc_fn=fake_board_rpc)
        bad_mode = mgr.preview_strobe_profile(mode="bogus")
        self.assertFalse(bad_mode["ok"])
        self.assertEqual(bad_mode["error"], "INVALID_MODE")

        prof = mgr.preview_strobe_profile(mode="lut", speed_mps=25.0, hand="rh")
        self.assertTrue(prof["ok"])
        self.assertEqual(prof["data"]["command"], "strobe prof lut 25.0 rh")
        self.assertEqual(prof["data"]["pulses"], 5)
        self.assertEqual(prof["data"]["span_us"], 7609)
        self.assertAlmostEqual(prof["data"]["charge_mc"], 0.281, places=3)
        self.assertIs(prof["data"]["lut_hit"], True)

        # OTA image upload validation & listing (1,016 KiB streaming-OTA cap)
        ota_dir = self.root / "ota_images"
        self.assertFalse(mgr.save_uploaded_ota_image("bad.txt", b"123", dest_dir=str(ota_dir))["ok"])
        self.assertFalse(mgr.save_uploaded_ota_image("empty.bin", b"", dest_dir=str(ota_dir))["ok"])
        self.assertTrue(mgr.save_uploaded_ota_image("streaming_600k.bin", b"x" * (600 * 1024), dest_dir=str(ota_dir))["ok"])
        self.assertTrue(mgr.save_uploaded_ota_image("exact_1016k.bin", b"x" * (1016 * 1024), dest_dir=str(ota_dir))["ok"])
        self.assertFalse(mgr.save_uploaded_ota_image("huge.bin", b"x" * (1016 * 1024 + 1), dest_dir=str(ota_dir))["ok"])

        payload = b"PITRAC_TEST_BIN" * 200
        saved = mgr.save_uploaded_ota_image("pitrac_v1.64.bin", payload, dest_dir=str(ota_dir))
        self.assertTrue(saved["ok"])
        self.assertEqual(saved["data"]["sha256"], hashlib.sha256(payload).hexdigest().upper())

        big_payload = b"\xff" * 350000
        mgr.save_uploaded_ota_image("too_big.bin", big_payload, dest_dir=str(ota_dir))

        listed = mgr.list_ota_images(search_dirs=[str(ota_dir)])
        self.assertTrue(listed["ok"])
        self.assertEqual(listed["data"]["capacity"], 319488)
        by_name = {item["name"]: item for item in listed["data"]["images"]}
        self.assertTrue(by_name["pitrac_v1.64.bin"]["fits_capacity"])
        self.assertFalse(by_name["too_big.bin"]["fits_capacity"])

    def test_ambient_nir_health_classification(self) -> None:
        from v2_camera_manager import V2CameraManager

        # Dark garage with isolated Mira220 hot pixel (135 DN) stays EXCELLENT
        c_exc = V2CameraManager.classify_ambient_nir({"mean": 14.94, "max": 41.0}, {"mean": 16.56, "max": 135.0})
        self.assertEqual(c_exc["grade"], "EXCELLENT")
        self.assertTrue(c_exc["healthy"])

        # Localized saturated reflection on otherwise dark frame -> OK (not glare alarm)
        c_spot = V2CameraManager.classify_ambient_nir({"mean": 16.0, "max": 255.0}, {"mean": 15.0, "max": 40.0})
        self.assertEqual(c_spot["grade"], "OK")
        self.assertTrue(c_spot["healthy"])

        c_ok = V2CameraManager.classify_ambient_nir({"mean": 30.0, "max": 80.0}, {"mean": 28.0, "max": 75.0})
        self.assertEqual(c_ok["grade"], "OK")
        self.assertTrue(c_ok["healthy"])

        c_elev = V2CameraManager.classify_ambient_nir({"mean": 60.0, "max": 140.0}, {"mean": 20.0, "max": 50.0})
        self.assertEqual(c_elev["grade"], "ELEVATED_GLARE")
        self.assertFalse(c_elev["healthy"])

        c_high = V2CameraManager.classify_ambient_nir({"mean": 120.0, "max": 255.0}, {"mean": 15.0, "max": 40.0})
        self.assertEqual(c_high["grade"], "HIGH_SUNLIGHT_GLARE")
        self.assertFalse(c_high["healthy"])

        def fake_camd_rpc(req: Dict[str, Any]) -> Dict[str, Any]:
            self.assertEqual(req["op"], "snapshot")
            self.assertFalse(req["yolo"])
            return {
                "ok": True,
                "data": {
                    "exposure_us": req["exposure_us"],
                    "cam0": {"path": "/var/lib/pitrac/images/v4_preview_cam0.jpg", "mean": 14.5, "max": 31.0, "sharpness": 3.2},
                    "cam1": {"path": "/var/lib/pitrac/images/v4_preview_cam1.jpg", "mean": 15.0, "max": 34.0, "sharpness": 3.5},
                },
            }

        cam_mgr = V2CameraManager(
            charuco_dir=str(self.root / "charuco"),
            images_dir=str(self.root / "images"),
            rpc_fn=fake_camd_rpc,
        )
        res = cam_mgr.check_ambient_nir_health(exposure_us=25000)
        self.assertTrue(res["ok"])
        self.assertEqual(res["data"]["grade"], "EXCELLENT")
        self.assertTrue(res["data"]["healthy"])
        self.assertEqual(res["data"]["worst_mean"], 15.0)
        self.assertEqual(res["data"]["worst_max"], 34.0)
        self.assertTrue(res["data"]["cam0"]["image_url"].startswith("/images/v4_preview_cam0.jpg?t="))

    def test_config_manager_exports_board_v4_calibration_and_session_to_internal_config(self) -> None:
        from config_manager import ConfigurationManager

        cfg = ConfigurationManager(self.db)
        valid_cam0 = {
            "status": "validated",
            "camera_role": "CAM0",
            "image_size": [1600, 1400],
            "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
            "dist_coeffs": [-0.08, 0.02, 0.0, 0.0, 0.0],
            "holdout_validation": {"pose_disjoint": True, "rms_px": 0.29},
            "physical_witness": {"i2c_bus": 10, "module_id": "mira220-sn01", "lens_id": "6mm-a", "focus_mark": "F2"},
        }
        import_v2_intrinsics_through_config(cfg, "CAM0", valid_cam0)
        ok_m, msg_m, _ = cfg.set_config("gs_config.board_v4.session.mode", "dry")
        self.assertTrue(ok_m, msg_m)
        ok_g, msg_g, _ = cfg.set_config("gs_config.board_v4.session.shot_analogue_gain", 1)
        self.assertTrue(ok_g, msg_g)
        ok_r, msg_r, _ = cfg.set_config("gs_config.board_v4.session.require_ready_ball", False)
        self.assertTrue(ok_r, msg_r)

        generated = cfg.build_generated_config()
        bv4 = generated.get("gs_config", {}).get("board_v4", {})
        self.assertEqual(bv4["session"]["mode"], "dry")
        self.assertEqual(bv4["session"]["shot_analogue_gain"], 1)
        self.assertIs(bv4["session"]["require_ready_ball"], False)
        self.assertEqual(bv4["calibration"]["cam0"]["intrinsics"]["status"], "validated")
        self.assertAlmostEqual(bv4["calibration"]["cam0"]["intrinsics"]["holdout_rms_px"], 0.29, places=3)

    def test_v2_stereo_importer_fail_closed_and_invalidation_cascade(self) -> None:
        from config_manager import ConfigurationManager

        cfg = ConfigurationManager(self.db)
        valid_cam0 = {
            "status": "validated",
            "camera_role": "CAM0",
            "image_size": [1600, 1400],
            "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
            "dist_coeffs": [-0.08, 0.02, 0.0, 0.0, 0.0],
            "holdout_validation": {"pose_disjoint": True, "rms_px": 0.29},
            "physical_witness": {"i2c_bus": 10, "module_id": "m0", "lens_id": "6mm", "focus_mark": "F2"},
        }
        valid_cam1 = dict(valid_cam0, camera_role="CAM1", physical_witness={"i2c_bus": 11, "module_id": "m1", "lens_id": "6mm", "focus_mark": "F2"})
        valid_stereo = {
            "status": "validated",
            "pose_disjoint": True,
            "holdout_rms_px": 0.27,
            "world_3d_rms_mm": 0.45,
            "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
            "t_10": [-0.24, 0.0, 0.0],
            "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
            "t_world_cam0": [0.0, -0.70, 0.20],
            "board_placement": "vertical_facing_lm",
        }

        # 1) Refuses stereo import before BOTH CAM0 and CAM1 intrinsics are validated
        c0_imp = import_v2_intrinsics_through_config(cfg, "CAM0", valid_cam0)
        with self.assertRaises(CalibrationValidationError):
            import_v2_stereo_through_config(cfg, valid_stereo)
        c1_imp = import_v2_intrinsics_through_config(cfg, "CAM1", valid_cam1)

        valid_stereo["cam0_calibration_revision"] = c0_imp["calibration_revision"]
        valid_stereo["cam1_calibration_revision"] = c1_imp["calibration_revision"]
        valid_stereo["cam0_witness"] = dict(c0_imp["physical_witness"])
        valid_stereo["cam1_witness"] = dict(c1_imp["physical_witness"])

        # 2) Refuses invalid status, high holdout RMS, high world 3D RMS, tiny baseline, improper rotation (det=-1)
        for bad_patch in (
            {"status": "fitted"},
            {"holdout_rms_px": 0.65},
            {"world_3d_rms_mm": 4.2},
            {"t_10": [0.005, 0.0, 0.0]},
            {"R_10": [[-1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]]},
            {"R_10": [[1.0, 0.045, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]]},
            {"R_world_from_cam0": [[1.0, 0.045, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]]},
        ):
            bad = dict(valid_stereo)
            bad.update(bad_patch)
            with self.assertRaises(CalibrationValidationError):
                import_v2_stereo_through_config(cfg, bad)

        # 3) Valid import succeeds, exports into build_generated_config, and stores rollback on re-import
        imp1 = import_v2_stereo_through_config(cfg, valid_stereo)
        self.assertEqual(imp1["status"], "validated")
        self.assertAlmostEqual(imp1["baseline_m"], 0.24, places=3)
        gen = cfg.build_generated_config()
        self.assertEqual(gen["gs_config"]["board_v4"]["calibration"]["stereo"]["status"], "validated")

        import_v2_stereo_through_config(cfg, dict(valid_stereo, holdout_rms_px=0.22))
        self.assertIsNotNone(cfg.get_config("gs_config.board_v4.calibration.stereo_previous"))

        # 4) Refocusing CAM0 cascades invalidation to stereo extrinsics too!
        changed = invalidate_v2_intrinsics_on_change(
            cfg, "CAM0", {"i2c_bus": 10, "module_id": "m0", "lens_id": "6mm", "focus_mark": "F5"}
        )
        self.assertTrue(changed)
        self.assertEqual(cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics")["status"], "invalidated")
        self.assertEqual(cfg.get_config("gs_config.board_v4.calibration.stereo")["status"], "invalidated")

    def test_world_only_preserves_active_stereo_and_rolls_back_on_invalid_result(self) -> None:
        import json
        from unittest.mock import patch
        from config_manager import ConfigurationManager
        from v2_camera_manager import V2CameraManager

        cfg = ConfigurationManager(self.db)
        mgr = V2CameraManager(charuco_dir=str(self.root / "charuco"))
        self.assertEqual(mgr.solve_and_import_world_only(cfg)["error"], "STEREO_REQUIRED")
        stereo = dict(status="validated", pose_disjoint=True, holdout_rms_px=0.23, world_3d_rms_mm=0.4,
                      R_10=[[1, 0, 0], [0, 1, 0], [0, 0, 1]], t_10=[-0.22, 0, 0],
                      R_world_from_cam0=[[1, 0, 0], [0, 0, 1], [0, -1, 0]], t_world_cam0=[0, -0.7, 0.2])
        for i, role in enumerate(("CAM0", "CAM1")):
            mono = import_v2_intrinsics_through_config(cfg, role, {
                "status": "validated", "camera_role": role, "image_size": [1600, 1400],
                "camera_matrix": [[2380, 0, 800], [0, 2380, 700], [0, 0, 1]], "dist_coeffs": [0] * 5,
                "holdout_validation": {"pose_disjoint": True, "rms_px": 0.2},
                "physical_witness": {"i2c_bus": 10 + i, "module_id": role, "lens_id": "6mm", "focus_mark": "F3"},
            })
            stereo[f"cam{i}_calibration_revision"] = mono["calibration_revision"]
            stereo[f"cam{i}_witness"] = mono["physical_witness"]
        old = import_v2_stereo_through_config(cfg, stereo)
        self.assertEqual(mgr.solve_and_import_world_only(cfg)["error"], "WORLD_STEREO_POSE_REQUIRED")
        for role in ("cam0", "cam1"):
            path = mgr.charuco_dir / "world" / role / "frame_0000.raw12"
            path.parent.mkdir(parents=True)
            path.write_bytes(role.encode())

        def worker(script, args, *, output_path):
            self.assertIn("--world-only", args)
            self.assertNotIn("--stereo", args)
            def staged(flag):
                return pathlib.Path(args[args.index(flag) + 1])
            self.assertEqual(json.loads(staged("--existing-stereo").read_text()), old)
            for role in ("cam0", "cam1"):
                self.assertEqual(staged("--world-" + role).read_bytes(), role.encode())
            return dict(old, world_only_recalibrated=True, t_world_cam0=[0.1, -0.8, 0.2]), None

        key = "gs_config.board_v4.calibration.stereo"
        with patch.object(mgr, "_run_calibrator_subprocess", side_effect=worker):
            result = mgr.solve_and_import_world_only(cfg)
        self.assertTrue(result["ok"], result)
        active = cfg.get_config(key)
        self.assertEqual(active["t_world_cam0"], [0.1, -0.8, 0.2])
        self.assertEqual(cfg.get_config(key + "_previous"), old)
        for field in ("R_10", "t_10", "holdout_rms_px", "cam0_calibration_revision", "cam1_calibration_revision"):
            self.assertEqual(active[field], old[field])
        for bad in (dict(active, status="fitted"), dict(active, t_10=[0.22, 0, 0])):
            with patch.object(mgr, "_run_calibrator_subprocess", return_value=(bad, None)):
                self.assertEqual(mgr.solve_and_import_world_only(cfg)["error"], "VALIDATION_REJECTED")
            self.assertEqual(cfg.get_config(key), active)
            self.assertEqual(cfg.get_config(key + "_previous"), old)

    def test_swap_cameras_forwarding_and_calibration_invalidation(self) -> None:
        from config_manager import ConfigurationManager
        from v2_calibration_importer import invalidate_all_v2_calibrations
        from v2_camera_manager import V2CameraManager

        cfg = ConfigurationManager(self.db)
        seen_reqs = []

        def fake_camd(req):
            seen_reqs.append(dict(req))
            swapped = bool(req.get("swap_cameras", False))
            c0_bus, c1_bus = (11, 10) if swapped else (10, 11)
            if req.get("op") == "status":
                return {
                    "ok": True,
                    "data": {
                        "discovered": True,
                        "lock_busy": False,
                        "yolo_ready": True,
                        "swap_cameras": swapped,
                        "cam0": {"module": f"mira220 {c0_bus}-0054", "video": "/dev/video0" if swapped else "/dev/video8", "i2c_bus": c0_bus},
                        "cam1": {"module": f"mira220 {c1_bus}-0054", "video": "/dev/video8" if swapped else "/dev/video0", "i2c_bus": c1_bus},
                    },
                }
            return {"ok": True, "data": {"cam0": {"mean": 10.0}, "cam1": {"mean": 12.0}}}

        tmp_root = pathlib.Path(self.tmp.name)
        cam_mgr = V2CameraManager(
            charuco_dir=str(tmp_root / "charuco_swap"),
            images_dir=str(tmp_root / "imgs_swap"),
            rpc_fn=fake_camd,
            swap_cameras_fn=lambda: bool(cfg.get_config("gs_config.board_v4.session.swap_cameras") or False),
        )

        # Default unswapped: bus 10 -> CAM0, bus 11 -> CAM1
        st0 = cam_mgr.get_status()
        self.assertFalse(st0["swap_cameras"])
        self.assertEqual(st0["cam0"]["i2c_bus"], 10)
        self.assertEqual(st0["cam1"]["i2c_bus"], 11)
        self.assertFalse(seen_reqs[-1]["swap_cameras"])

        # Seed valid mono + stereo calibrations under unswapped buses
        valid_cam0 = {
            "status": "validated",
            "camera_role": "CAM0",
            "image_size": [1600, 1400],
            "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
            "dist_coeffs": [-0.08, 0.02, 0.0, 0.0, 0.0],
            "holdout_validation": {"pose_disjoint": True, "rms_px": 0.29},
            "physical_witness": {"i2c_bus": 10, "module_id": "mira220 10-0054", "lens_id": "6mm", "focus_mark": "F2"},
        }
        valid_cam1 = dict(
            valid_cam0,
            camera_role="CAM1",
            physical_witness={"i2c_bus": 11, "module_id": "mira220 11-0054", "lens_id": "6mm", "focus_mark": "F2"},
        )
        c0_imp = import_v2_intrinsics_through_config(cfg, "CAM0", valid_cam0)
        c1_imp = import_v2_intrinsics_through_config(cfg, "CAM1", valid_cam1)
        import_v2_stereo_through_config(
            cfg,
            {
                "status": "validated",
                "pose_disjoint": True,
                "holdout_rms_px": 0.25,
                "world_3d_rms_mm": 0.40,
                "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
                "t_10": [-0.24, 0.0, 0.0],
                "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
                "t_world_cam0": [0.0, -0.70, 0.20],
                "board_placement": "vertical_facing_lm",
                "cam0_calibration_revision": c0_imp["calibration_revision"],
                "cam1_calibration_revision": c1_imp["calibration_revision"],
                "cam0_witness": dict(c0_imp["physical_witness"]),
                "cam1_witness": dict(c1_imp["physical_witness"]),
            },
        )

        # Enable swap_cameras -> forwarded to camd and invalidates all active calibrations atomically
        ok_s, msg_s, _ = cfg.set_config("gs_config.board_v4.session.swap_cameras", True)
        self.assertTrue(ok_s, msg_s)
        self.assertTrue(invalidate_all_v2_calibrations(cfg, "CAM0/CAM1 role swap changed"))
        self.assertEqual(cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics")["status"], "invalidated")
        self.assertEqual(cfg.get_config("gs_config.board_v4.calibration.cam1.intrinsics")["status"], "invalidated")
        self.assertEqual(cfg.get_config("gs_config.board_v4.calibration.stereo")["status"], "invalidated")

        st1 = cam_mgr.get_status()
        self.assertTrue(st1["swap_cameras"])
        self.assertEqual(st1["cam0"]["i2c_bus"], 11)
        self.assertEqual(st1["cam1"]["i2c_bus"], 10)
        self.assertTrue(seen_reqs[-1]["swap_cameras"])

        cam_mgr.capture_snapshot(camera="both", exposure_us=25000, yolo=False)
        self.assertTrue(seen_reqs[-1]["swap_cameras"])

    def test_continuous_live_timing_reuse_and_cancel_on_fake_uart(self):
        from unittest.mock import patch

        boardd = WEB_DIR.parent / "boardd"
        with patch.object(sys, "path", [str(boardd), str(boardd / "tests"), *sys.path]):
            from pitrac_boardd import daemon, leases, pitrac_link as pl
            from test_pitrac_boardd import V174FakeBoardPort

        board = V174FakeBoardPort(version=(1 << 16) | 84, cap_flags=0x7F)
        core = daemon.BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), self.root / "live",
                                      roi_height=1000)
        core.connect_and_reconcile()
        web = leases.PeerIdentity(102, 102, 202, leases.PeerRole.WEB, conn_id=9)
        mgr = V2BoardManager(rpc_fn=lambda req: core.handle_request(web, req))
        self.assertTrue(mgr.set_beam_duty(15)["ok"])
        timing = mgr.sync_optical_timing(piv_period_us=None, beam_path_mm=39.91, roi_height=1000)
        self.assertEqual(timing["data"]["piv_sync"]["piv_period_us"], 8350)
        sweep = dict(confirm_live_cal=True, target_amps=9.0, step_pause_sec=0, hold_for_live_session=True)
        cancelled = mgr.run_guided_strobe_calibration(**sweep, stop_requested=lambda: board.live_armed)
        self.assertFalse(cancelled["ok"])
        self.assertFalse(board.live_armed)
        self.assertNotIn("strobe pulse 20", board.executed_commands)
        self.assertTrue(mgr.run_guided_strobe_calibration(**sweep)["ok"])
        try:
            reused = mgr.try_reuse_live_session(confirm_continuous_live=True, target_amps=8.95,
                                               beam_path_mm=39.91, piv_period_us=8400, roi_height=1000)
            self.assertTrue(reused["data"]["reused"], reused)
            self.assertEqual((board.piv_period_us, board.detect_path_mm, board.beam_duty_pct), (8400, 39.91, 15))
            self.assertEqual(board.executed_commands.count("strobe cal 9.0"), 1)
        finally:
            self.assertTrue(mgr.disarm_live_session()["data"]["disarmed"])
        self.assertFalse(board.live_armed)

        # Shared FW-3 Stop LM -> Start LM warm_rearm fast path:
        # After disarm_live_session (Stop LM), warm_rearm=True skips Python's duplicate 3% staircase!
        board.executed_commands.clear()
        warm = mgr.run_guided_strobe_calibration(**sweep, warm_rearm=True)
        self.assertTrue(warm["ok"], warm)
        self.assertTrue(warm["data"]["warm_rearm"])
        self.assertEqual(warm["data"]["staircase"], [])
        self.assertFalse(any(c.startswith("strobe gate ") for c in board.executed_commands))
        self.assertNotIn("strobe pulse 20", board.executed_commands)
        self.assertIn("strobe cal 9.0", board.executed_commands)
        self.assertTrue(mgr.disarm_live_session()["data"]["disarmed"])

        # Dropping the acknowledgement AFTER handover means the old SUPERVISED_CAL
        # socket no longer owns the lease. Do not leave LIVE for the 60 s watchdog.
        def lose_handover(req):
            reply = core.handle_request(web, req)
            if req["op"] == "handover_live_session" and reply["ok"]:
                raise TimeoutError("lost LIVE handover reply")
            return reply

        board.executed_commands.clear()
        lost = V2BoardManager(rpc_fn=lose_handover).run_guided_strobe_calibration(**sweep, warm_rearm=True)
        self.assertFalse(lost["ok"])
        self.assertTrue(lost["disarmed"], lost)
        self.assertFalse(board.live_armed)
        self.assertEqual(board.executed_commands[-3:], ["strobe live off", "strobe live", "shot disarm"])

        # force_recalibrate (warm_rearm=False) STILL runs the full 3% staircase + strobe cal!
        board.executed_commands.clear()
        forced = mgr.run_guided_strobe_calibration(**sweep, warm_rearm=False)
        self.assertTrue(forced["ok"], forced)
        self.assertFalse(forced["data"]["warm_rearm"])
        self.assertGreater(len(forced["data"]["staircase"]), 0)
        self.assertIn("strobe gate 0", board.executed_commands)
        self.assertIn("strobe pulse 20", board.executed_commands)
        self.assertIn("strobe cal 9.0", board.executed_commands)
        self.assertTrue(mgr.disarm_live_session()["data"]["disarmed"])

        # Mismatched target_amps (7.0 vs 9.0) with warm_rearm=True safely falls back to full 3% staircase!
        board.executed_commands.clear()
        mismatch_warm = mgr.run_guided_strobe_calibration(
            confirm_live_cal=True, target_amps=7.0, step_pause_sec=0,
            hold_for_live_session=True, warm_rearm=True,
        )
        self.assertTrue(mismatch_warm["ok"], mismatch_warm)
        self.assertFalse(mismatch_warm["data"]["warm_rearm"])
        self.assertIn("strobe gate 0", board.executed_commands)
        self.assertIn("strobe pulse 20", board.executed_commands)
        self.assertTrue(mgr.disarm_live_session()["data"]["disarmed"])

    def test_live_once_full_calibration_to_original_camera_and_verified_off(self):
        boardd = WEB_DIR.parent / "boardd"
        sys.path[:0] = [str(boardd), str(boardd / "tests")]
        from pitrac_boardd import daemon, leases, pitrac_link as pl
        from test_pitrac_boardd import SingleShotPort

        board = SingleShotPort()
        now = [1000]
        core = daemon.BoardDaemonCore(lambda: pl.Link(board, timeout=0.02, tries=2), self.root / "once",
                                      beam_duty_pct=15, clock_ms=lambda: now[0])
        core.connect_and_reconcile()
        cam = leases.PeerIdentity(101, 101, 201, leases.PeerRole.CAM, conn_id=8)
        web = leases.PeerIdentity(102, 102, 202, leases.PeerRole.WEB, conn_id=9)
        other = leases.PeerIdentity(101, 101, 201, leases.PeerRole.CAM, conn_id=10)
        mgr = V2BoardManager(rpc_fn=lambda req: core.handle_request(web, req))

        def call(who, op, **params):
            return core.handle_request(who, {"op": op, "params": params})

        def start():
            lid = call(cam, "acquire_lease", kind="SHOT_SESSION")["data"]["lease_id"]
            self.assertTrue(call(cam, "set_cameras_ready", ready=True)["ok"])
            self.assertTrue(call(cam, "register_live_once", beam_duty_pct=15, require_ready_ball=False)["ok"])
            return lid, mgr.get_status()["live_once"]["request_id"]

        def calibrate(token):
            return mgr.run_guided_strobe_calibration(confirm_live_cal=True, live_once_id=token, step_pause_sec=0)

        lid, token = start()
        self.assertFalse(calibrate("a" * 32)["ok"])
        self.assertNotIn("strobe live on confirm", board.executed_commands)
        result = calibrate(token)
        self.assertTrue(result["ok"], result)
        self.assertTrue(result["data"]["awaiting_confirmation"])
        self.assertFalse(result["disarmed"])
        core.on_client_disconnect(web)
        self.assertEqual(core.leases.exclusive_lease.lease_id, lid)
        self.assertTrue(core.leases.exclusive_lease.owner.same_connection(cam))
        self.assertNotIn("strobe live off", board.executed_commands)
        self.assertTrue(core._reconcile_latch_path.exists())
        self.assertFalse(call(cam, "verify_live_readiness")["ok"])
        self.assertFalse(mgr.confirm_live_once(token)["ok"])
        request = mgr.get_status()["live_once"]["request_id"]
        self.assertTrue(mgr.confirm_live_once(request)["ok"])
        self.assertFalse(mgr.confirm_live_once(request)["ok"])
        self.assertFalse(call(other, "verify_live_readiness")["ok"])
        self.assertTrue(call(cam, "verify_live_readiness")["data"]["attested"])
        self.assertFalse(call(cam, "arm_shot", strobe_live=True, beam_duty_pct=10)["ok"])
        first = call(cam, "arm_shot", strobe_live=True, beam_duty_pct=15)
        self.assertTrue(first["ok"], first)
        self.assertTrue(first["data"]["beam_duty_verified"])
        self.assertFalse(call(cam, "arm_shot", strobe_live=True, beam_duty_pct=15)["ok"])
        self.assertTrue(call(cam, "disarm_live_for_sleep")["data"]["verified"])
        self.assertFalse(call(cam, "arm_shot", strobe_live=True, beam_duty_pct=15)["ok"])
        self.assertFalse(core._reconcile_latch_path.exists())
        self.assertTrue(call(cam, "release_lease", lease_id=lid)["ok"])

        for failure in ("expired", "timer", "lost_camera", "lost_during_cal", "bad_evidence",
                        "wrong_gate", "reset_before_arm", "unverified_off"):
            with self.subTest(failure=failure):
                lid, token = start()
                if failure == "lost_during_cal":
                    self.assertTrue(call(web, "acquire_lease", kind="SUPERVISED_CAL", live_once_id=token)["ok"])
                    self.assertTrue(call(web, "run_supervised_cli", command="strobe live on confirm")["ok"])
                    core.on_client_disconnect(cam)
                    self.assertIn("strobe live off", board.executed_commands[-3:])
                    self.assertFalse(call(web, "run_supervised_cli", command="strobe gate 0")["ok"])
                    core.on_client_disconnect(web)
                    continue
                if failure == "wrong_gate":
                    original = board.cli_overrides["strobe"]
                    board.cli_overrides["strobe"] = original.replace("compare 437", "compare 438")
                    failed = calibrate(token)
                    self.assertFalse(failed["ok"])
                    self.assertTrue(failed["disarmed"], failed)
                    board.cli_overrides["strobe"] = original
                    core.on_client_disconnect(cam)
                    continue
                self.assertTrue(calibrate(token)["ok"])
                if failure == "expired":
                    now[0] += 30001
                    self.assertEqual(mgr.get_status()["live_once"]["phase"], "ended")
                elif failure == "timer":
                    # Fire the scheduled callback with no further client traffic.
                    timer = core._live_once.timer
                    timer.function()
                    self.assertIn("strobe live off", board.executed_commands[-3:])
                    self.assertFalse(core._reconcile_latch_path.exists())
                elif failure == "lost_camera":
                    core.on_client_disconnect(cam)
                elif failure == "reset_before_arm":
                    self.assertTrue(mgr.confirm_live_once(mgr.get_status()["live_once"]["request_id"])["ok"])
                    self.assertTrue(call(cam, "verify_live_readiness")["data"]["attested"])
                    board.session += 1
                    self.assertFalse(call(cam, "arm_shot", strobe_live=True, beam_duty_pct=15)["ok"])
                elif failure == "bad_evidence":
                    self.assertTrue(mgr.confirm_live_once(mgr.get_status()["live_once"]["request_id"])["ok"])
                    board.cli_overrides["strobe live"] = board.cli_overrides["strobe live"].replace("level 462", "level 463")
                    self.assertFalse(call(cam, "verify_live_readiness")["data"]["attested"])
                else:
                    board.cli_overrides["strobe live off"] = "REFUSED: unknown\n"
                core.on_client_disconnect(cam)
                self.assertFalse(core.leases.shot_armed)
                must_reconcile = failure in ("reset_before_arm", "unverified_off")
                self.assertEqual(core.leases.reconcile_required, must_reconcile)
                self.assertEqual(core._reconcile_latch_path.exists(), must_reconcile)
                self.assertEqual(board.executed_commands.count("shot arm live"), 1)
                self.assertIn("strobe live off", board.executed_commands[-5:])
                if failure == "reset_before_arm":
                    self.assertFalse(call(cam, "acquire_lease", kind="SHOT_SESSION")["ok"])
                    self.assertTrue(call(web, "reconcile")["ok"])

    def test_phase_b_board_manager_beam_duty_and_poweroff_rpcs(self):
        """Phase B + Finding 05: V2BoardManager -> real BoardDaemonCore wire-contract integration test."""
        from v2_board_manager import V2BoardManager
        boardd_dir = pathlib.Path(__file__).resolve().parents[2] / "boardd"
        boardd_tests = boardd_dir / "tests"
        for p in (str(boardd_dir), str(boardd_tests)):
            if p not in sys.path:
                sys.path.insert(0, p)
        from pitrac_boardd import daemon as board_daemon
        from pitrac_boardd import leases as board_leases
        from pitrac_boardd import pitrac_link as pl
        from test_pitrac_boardd import FakeBoardPort

        board = FakeBoardPort(proto=5, version=(1 << 16) | 73, partitioned=True)
        web_peer = board_leases.PeerIdentity(uid=1001, gid=1001, pid=500, role=board_leases.PeerRole.WEB, conn_id=1)
        core = board_daemon.BoardDaemonCore(
            lambda: pl.Link(board, timeout=0.02, tries=2),
            pathlib.Path(self.tmp.name) / "real_core",
            dry_beam_settle_s=0.0,
            stop_lm_fn=lambda: True,
            poweroff_fn=lambda: "requested (`systemctl poweroff`)",
        )
        core.connect_and_reconcile()

        # Wire REAL V2BoardManager serializer directly into REAL BoardDaemonCore!
        mgr = V2BoardManager()
        mgr._call = lambda op, params=None: core.handle_request(web_peer, {"op": op, "params": params or {}})

        for bad in (0, 1, 26, 50, True, "15"):
            res = mgr.set_beam_duty(bad)
            self.assertFalse(res["ok"])
            self.assertEqual(res["error"], "INVALID_PARAMS")
        self.assertEqual(mgr.get_status()["beam_duty_pct"], 25)

        for target in (25, 15, 10, 5):
            r = mgr.set_beam_duty(target)
            self.assertTrue(r["ok"], r)
            self.assertEqual(r["data"]["beam_duty_pct"], target)
            self.assertEqual(mgr.get_status()["beam_duty_pct"], target)

        ok_pw = mgr.request_idle_poweroff(confirm_poweroff=True)
        self.assertTrue(ok_pw["ok"], ok_pw)
        self.assertEqual(ok_pw["data"]["poweroff_status"], "requested")
        self.assertTrue(ok_pw["data"]["poweroff_requested"])

    def test_phase2_hit_fields_stereo_range_ledger_and_staleness_firewall(self) -> None:
        from sims.gspro_sim import GSProSim

        sim_mgr = SimManager(self.sim_repo)
        gspro = GSProSim(host="127.0.0.1", port=921)
        gspro._status = STATUS_CONNECTED
        sim_mgr._sims = {"sim-gspro": gspro}

        # 1) Findings 10+F8 + 21 + 14 fields round-trip & Finding 12 STEREO range withhold -> WITHHELD ledger.
        payload = {
            "shot_id": 1700000101000,
            "event_key": "sess-p2:seq1",
            "session_id": "sess-live",
            "captured_unix_ms": 1700000101000,
            "captured_utc": "2026-12-13T12:00:00Z",
            "stale_for_sim": False,
            "result_type": 7,
            "speed_mps": 100.0,  # ~223.7 mph -> STEREO out of GSPro [0, 200] range
            "launch_angle": 12.0,
            "side_angle": 1.5,
            "back_spin": 2800,
            "side_spin": -250,
            "rifle_spin": 420.0,
            "total_spin": 2842.0,
            "effective_2d_spin": 2811.0,
            "omega_world_rad_s": [12.0, 290.0, -26.0],
            "spin_projection_basis": "MEASURED_HORIZONTAL_VELOCITY",
            "spin_source": "STEREO",
            "velocity_reference": "FIRST_OBSERVED_PULSE_MIDPOINT",
            "first_observed_pulse_slot": 1,
            "first_observed_midpoint_us": 250.0,
            "observed_span_us": 4500.0,
            "p0_world_m": [0.01, 0.02, 0.03],
            "trigger_kind": "DETECTED",
            "strobe_mode": "LIVE",
            "reconstruction_mode": "STEREO",
            "trajectory_model": "AIRBORNE_BALLISTIC",
            "publish_eligible": True,
            "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
        }
        shot, _, _ = parse_hit_payload(payload, "Hit")
        self.assertEqual(shot.rifle_spin, 420.0)
        self.assertEqual(shot.total_spin, 2842.0)
        self.assertEqual(shot.effective_2d_spin, 2811.0)
        self.assertEqual(shot.omega_world_rad_s, [12.0, 290.0, -26.0])
        self.assertEqual(shot.spin_projection_basis, "MEASURED_HORIZONTAL_VELOCITY")
        self.assertEqual(shot.velocity_reference, "FIRST_OBSERVED_PULSE_MIDPOINT")
        self.assertEqual(shot.first_observed_pulse_slot, 1)
        self.assertEqual(shot.first_observed_midpoint_us, 250.0)
        self.assertEqual(shot.observed_span_us, 4500.0)
        self.assertEqual(shot.p0_world_m, [0.01, 0.02, 0.03])
        self.assertEqual(shot.session_id, "sess-live")

        res_oor = asyncio.run(
            admit_and_dispatch_hit(
                body=payload,
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=True,
                strict_board_v4=True,
                active_session_id="sess-live",
                now_unix_ms=1700000102000,
            )
        )
        self.assertTrue(res_oor["admitted"])
        self.assertEqual(res_oor["pending_sim_ids"], [])
        ledger_oor = {r["simulator_id"]: r for r in self.ledger_repo.list_for_event("sess-p2:seq1")}
        self.assertEqual(ledger_oor["sim-gspro"]["state"], "WITHHELD")

        # 2) Finding 14: > 15s stale shot AND cross-session shot persist to DB/ledger with WITHHELD & 0 dispatches.
        stale_payload = dict(payload, speed_mps=50.0, event_key="sess-p2:stale", shot_id=1700000101001)
        res_stale = asyncio.run(
            admit_and_dispatch_hit(
                body=stale_payload,
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=True,
                strict_board_v4=True,
                active_session_id="sess-live",
                now_unix_ms=1700000125000,  # +24s > 15s max_sim_age_ms
            )
        )
        self.assertTrue(res_stale["admitted"])
        self.assertTrue(res_stale["shot_data"].stale_for_sim)
        self.assertFalse(res_stale["shot_data"].publish_eligible)
        self.assertIsNotNone(self.shot_repo.get_event("sess-p2:stale"))
        self.assertEqual(
            {r["simulator_id"]: r for r in self.ledger_repo.list_for_event("sess-p2:stale")}["sim-gspro"]["state"],
            "WITHHELD",
        )

        x_payload = dict(payload, speed_mps=50.0, event_key="sess-p2:xsess", session_id="sess-prior", shot_id=1700000101002)
        res_x = asyncio.run(
            admit_and_dispatch_hit(
                body=x_payload,
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=True,
                strict_board_v4=True,
                active_session_id="sess-live",
                now_unix_ms=1700000102000,
            )
        )
        self.assertTrue(res_x["admitted"])
        self.assertTrue(res_x["shot_data"].stale_for_sim)
        self.assertFalse(res_x["shot_data"].publish_eligible)
        self.assertEqual(
            {r["simulator_id"]: r for r in self.ledger_repo.list_for_event("sess-p2:xsess")}["sim-gspro"]["state"],
            "WITHHELD",
        )

    def test_phase2_http_shot_result_strict_validation_400_vs_422_and_withhold(self) -> None:
        import os
        from unittest.mock import patch
        from fastapi.testclient import TestClient
        import server as server_module
        from db.database import Database as DbCls
        from config_manager import ConfigurationManager

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            prof = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db_path = root / "v4_http.db"
            prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
            marker.write_text("1\n", encoding="utf-8")

            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()

            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof),
                "PITRAC_V4_MARKER_FILE": str(marker),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                fake_sim = FakeSimConnector("sim-gspro")
                srv.sim_manager._sims = {"sim-gspro": fake_sim}
                client = TestClient(srv.app)

                # Missing event_key stays HTTP 422.
                self.assertEqual(client.post("/api/internal/shot-result", json={"result_type": 7}).status_code, 422)

                # Malformed / non-finite Board v4 JSON payloads -> HTTP 400 and zero DB rows!
                for bad in (
                    {"result_type": 7, "event_key": "k1", "speed_mps": "not-a-number"},
                    {"result_type": 7, "event_key": "k2", "side_spin": True},
                    {"result_type": 7, "event_key": "k3", "reconstruction_mode": "BOGUS"},
                    {"result_type": 7, "event_key": "k4", "p0_world_m": [1.0, 2.0]},
                    {"result_type": 7, "event_key": "k-shotid", "shot_id": True},
                    {"result_type": 7, "event_key": "k-shotid-f", "shot_id": "2.0"},
                    {"result_type": 7, "event_key": "k-nomode", "speed_mps": 45.0},
                    {"result_type": 7, "event_key": "k-imgs", "images": 123},
                ):
                    r_bad = client.post("/api/internal/shot-result", json=bad)
                    self.assertEqual(r_bad.status_code, 400, (bad, r_bad.text))

                r_nan = client.post(
                    "/api/internal/shot-result",
                    content='{"result_type":7,"event_key":"k5","speed_mps":NaN}',
                    headers={"Content-Type": "application/json"},
                )
                self.assertEqual(r_nan.status_code, 400)
                self.assertEqual(srv.session_repo.list(), [])

                # MONO_ESTIMATE, unverified MAT_ROLLING (publish_eligible=False or vla=False),
                # AMBIGUOUS_ROLL_VS_FLIGHT, and BOUNCE_OR_IMPULSE return HTTP 200, persist in DB,
                # and strictly withhold from sims.
                for key, extras in (
                    ("k-mono", {"reconstruction_mode": "MONO_ESTIMATE", "trajectory_model": "AIRBORNE_BALLISTIC"}),
                    ("k-roll-withheld", {
                        "reconstruction_mode": "STEREO",
                        "trajectory_model": "MAT_ROLLING",
                        "publish_eligible": False,
                        "launch_angle": None,
                        "metric_validity": {"speed": True, "vla": False, "hla": True, "spin": True},
                    }),
                    ("k-roll-novla", {
                        "reconstruction_mode": "STEREO",
                        "trajectory_model": "MAT_ROLLING",
                        "publish_eligible": True,
                        "launch_angle": None,
                        "metric_validity": {"speed": True, "vla": False, "hla": True, "spin": True},
                    }),
                    ("k-ambig", {"reconstruction_mode": "STEREO", "trajectory_model": "AMBIGUOUS_ROLL_VS_FLIGHT"}),
                    ("k-bounce", {"reconstruction_mode": "STEREO", "trajectory_model": "BOUNCE_OR_IMPULSE"}),
                ):
                    ok_body = {
                        "result_type": 7,
                        "event_key": key,
                        "session_id": "sess-A",
                        "captured_unix_ms": int(time.time() * 1000),
                        "speed_mps": 40.0,
                        "launch_angle": 12.0,
                        "side_angle": 0.0,
                        "back_spin": 2000,
                        "side_spin": 0,
                        "trigger_kind": "DETECTED",
                        "strobe_mode": "LIVE",
                        "publish_eligible": True,
                        "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
                        **extras,
                    }
                    r_ok = client.post("/api/internal/shot-result", json=ok_body)
                    self.assertEqual(r_ok.status_code, 200, r_ok.text)
                    self.assertIsNotNone(srv.shot_repo.get_event(key))
                    ledger = {row["simulator_id"]: row for row in srv.sim_delivery_ledger.list_for_event(key)}
                    self.assertEqual(ledger["sim-gspro"]["state"], "WITHHELD", key)

                self.assertEqual(fake_sim.sent_shots, [])

                # Option 1A: Verified live stereo MAT_ROLLING putt (launch_angle=0.0, vla=True,
                # publish_eligible=True) persists with genuine 0.0 launch_angle AND delivers to sims!
                roll_pub_body = {
                    "result_type": 7,
                    "event_key": "k-roll",
                    "session_id": "sess-A",
                    "captured_unix_ms": int(time.time() * 1000),
                    "speed_mps": 2.42,
                    "launch_angle": 0.0,
                    "side_angle": 1.5,
                    "back_spin": -1083,
                    "side_spin": 25,
                    "trigger_kind": "DETECTED",
                    "strobe_mode": "LIVE",
                    "reconstruction_mode": "STEREO",
                    "trajectory_model": "MAT_ROLLING",
                    "publish_eligible": True,
                    "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
                }
                # Vary one field at a time on a fresh, otherwise deliverable putt. Legacy
                # defaults must not turn missing producer attestations into permission.
                for field in ("publish_eligible", "metric_validity", "trigger_kind", "strobe_mode"):
                    key = f"k-roll-missing-{field}"
                    incomplete = dict(roll_pub_body, event_key=key)
                    del incomplete[field]
                    response = client.post("/api/internal/shot-result", json=incomplete)
                    self.assertEqual(response.status_code, 200, response.text)
                    rows = srv.sim_delivery_ledger.list_for_event(key)
                    self.assertEqual([row["state"] for row in rows], ["WITHHELD"], field)
                self.assertEqual(fake_sim.sent_shots, [])

                r_roll = client.post("/api/internal/shot-result", json=roll_pub_body)
                self.assertEqual(r_roll.status_code, 200, r_roll.text)
                roll_ev = srv.shot_repo.get_event("k-roll")
                self.assertIsNotNone(roll_ev)
                self.assertEqual(roll_ev["vla_valid"], 1)
                self.assertEqual(roll_ev["launch_angle_val"], 0.0)
                roll_ledger = {row["simulator_id"]: row for row in srv.sim_delivery_ledger.list_for_event("k-roll")}
                self.assertEqual(roll_ledger["sim-gspro"]["state"], "SENT")
                self.assertEqual(len(fake_sim.sent_shots), 1)
                self.assertEqual(fake_sim.sent_shots[0].launch_angle, 0.0)
                self.assertEqual(fake_sim.sent_shots[0].trajectory_model, "MAT_ROLLING")

                # Valid live shot under session_id="sess-A" delivers once; after LM stop/restart
                # retires sess-A, a delayed retry with session_id="sess-A" persists as WITHHELD.
                valid_a = {
                    "result_type": 7,
                    "event_key": "k-sess-a-1",
                    "session_id": "sess-A",
                    "captured_unix_ms": int(time.time() * 1000),
                    "speed_mps": 50.0,
                    "launch_angle": 12.0,
                    "side_angle": 0.5,
                    "back_spin": 2600,
                    "side_spin": -100,
                    "trigger_kind": "DETECTED",
                    "strobe_mode": "LIVE",
                    "reconstruction_mode": "STEREO",
                    "trajectory_model": "AIRBORNE_BALLISTIC",
                    "publish_eligible": True,
                    "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
                }
                r_a1 = client.post("/api/internal/shot-result", json=valid_a)
                self.assertEqual(r_a1.status_code, 200, r_a1.text)
                self.assertEqual(len(fake_sim.sent_shots), 2)
                srv._retire_active_lm_session()
                r_a2 = client.post("/api/internal/shot-result", json=dict(valid_a, event_key="k-sess-a-delayed"))
                self.assertEqual(r_a2.status_code, 200, r_a2.text)
                self.assertIsNotNone(srv.shot_repo.get_event("k-sess-a-delayed"))
                ledger_a2 = {row["simulator_id"]: row for row in srv.sim_delivery_ledger.list_for_event("k-sess-a-delayed")}
                self.assertEqual(ledger_a2["sim-gspro"]["state"], "WITHHELD")
                self.assertEqual(len(fake_sim.sent_shots), 2)

                client.close()
                srv.db.close()

    def test_phase2_r2_f4_f5_dispatch_recheck_authoritative_session_and_required_mode(self) -> None:
        import os
        from unittest.mock import patch
        from fastapi.testclient import TestClient
        import server as server_module
        from db.database import Database as DbCls
        from config_manager import ConfigurationManager
        from shot_admission import InvalidShotPayloadError
        from sims.gspro_sim import GSProSim

        # 1) P2-F5: Missing reconstruction_mode in strict_board_v4 NEVER falls back to LEGACY clamping.
        sim_mgr = SimManager(self.sim_repo)
        gspro = GSProSim(host="127.0.0.1", port=921)
        gspro._status = STATUS_CONNECTED
        sim_mgr._sims = {"sim-gspro": gspro}
        no_mode_body = {
            "event_key": "p2f5:no-mode",
            "speed_mps": 95.0,
            "launch_angle": 12.0,
            "side_angle": 0.0,
            "back_spin": 2500,
            "side_spin": 0,
            "trigger_kind": "DETECTED",
            "strobe_mode": "LIVE",
            "publish_eligible": True,
            "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
        }
        with self.assertRaises(InvalidShotPayloadError):
            asyncio.run(
                admit_and_dispatch_hit(
                    body=no_mode_body,
                    result_type_str="Hit",
                    session_repo=self.session_repo,
                    shot_repo=self.shot_repo,
                    ledger_repo=self.ledger_repo,
                    sim_manager=sim_mgr,
                    strict_board_v4=True,
                )
            )
        ok_unspec, _ = SimManager.evaluate_shot_eligibility(
            ShotData(
                speed=95.0, launch_angle=12.0, side_angle=0.0, back_spin=2500, side_spin=0,
                reconstruction_mode="UNSPECIFIED",
            )
        )
        self.assertFalse(ok_unspec)

        # 2) P2-F4 (Case 1 & Case 2): Admitted at age 14,900 ms then delayed +201 ms OR session retired BEFORE dispatch -> WITHHELD!
        fake = FakeSimConnector("sim-gspro")
        sim_mgr._sims = {"sim-gspro": fake}
        clock = [1_700_000_014_900]
        base_ok = dict(no_mode_body, speed_mps=50.0, reconstruction_mode="STEREO", session_id="sess-X", captured_unix_ms=1_700_000_000_000)

        scheduled_coros: List[Any] = []
        r_age = asyncio.run(
            admit_and_dispatch_hit(
                body=dict(base_ok, event_key="p2f4:age-slip"),
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=False,
                background_scheduler=scheduled_coros.append,
                strict_board_v4=True,
                active_session_id="sess-X",
                now_unix_ms_fn=lambda: clock[0],
            )
        )
        self.assertEqual(r_age["pending_sim_ids"], ["sim-gspro"])
        clock[0] += 201  # Now 15,101 ms old when background dispatch actually executes!
        asyncio.run(scheduled_coros.pop(0))
        self.assertEqual(len(fake.sent_shots), 0)
        self.assertEqual(
            {r["simulator_id"]: r for r in self.ledger_repo.list_for_event("p2f4:age-slip")}["sim-gspro"]["state"],
            "WITHHELD",
        )

        # Case 2: Admit fresh, retire session via session_validator BEFORE queued dispatch runs -> WITHHELD!
        clock[0] = 1_700_000_001_000
        sess_alive = [True]
        r_ret = asyncio.run(
            admit_and_dispatch_hit(
                body=dict(base_ok, event_key="p2f4:retire-before-send"),
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=False,
                background_scheduler=scheduled_coros.append,
                strict_board_v4=True,
                active_session_id="sess-X",
                now_unix_ms_fn=lambda: clock[0],
                session_validator=lambda _s: (sess_alive[0], "" if sess_alive[0] else "CROSS_SESSION_WITHHELD"),
            )
        )
        self.assertEqual(r_ret["pending_sim_ids"], ["sim-gspro"])
        sess_alive[0] = False
        asyncio.run(scheduled_coros.pop(0))
        self.assertEqual(len(fake.sent_shots), 0)
        self.assertEqual(
            {r["simulator_id"]: r for r in self.ledger_repo.list_for_event("p2f4:retire-before-send")}["sim-gspro"]["state"],
            "WITHHELD",
        )

        # 3) P2-F4 (Case 3 & 4): Authoritative session_B cannot be displaced by unseen delayed shot from older session_A!
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            prof = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db_path = root / "v4_p2f4.db"
            prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
            marker.write_text("1\n", encoding="utf-8")
            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()
            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof),
                "PITRAC_V4_MARKER_FILE": str(marker),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                fake_http_sim = FakeSimConnector("sim-gspro")
                srv.sim_manager._sims = {"sim-gspro": fake_http_sim}
                client = TestClient(srv.app)
                try:
                    self.assertEqual(
                        client.post("/api/internal/power-heartbeat", json={"event": "session_start", "detail": "sess-B"}).status_code,
                        200,
                    )
                    now_unix = int(time.time() * 1000)
                    shot_b1 = dict(base_ok, result_type=7, event_key="k-b1", session_id="sess-B", captured_unix_ms=now_unix)
                    shot_a_late = dict(base_ok, result_type=7, event_key="k-a-late", session_id="sess-A", captured_unix_ms=now_unix)
                    shot_b2 = dict(base_ok, result_type=7, event_key="k-b2", session_id="sess-B", captured_unix_ms=now_unix)

                    self.assertEqual(client.post("/api/internal/shot-result", json=shot_b1).status_code, 200)
                    self.assertEqual(len(fake_http_sim.sent_shots), 1)

                    # Delayed unseen shot from sess-A MUST be WITHHELD and MUST NOT displace sess-B!
                    self.assertEqual(client.post("/api/internal/shot-result", json=shot_a_late).status_code, 200)
                    self.assertEqual(len(fake_http_sim.sent_shots), 1)
                    self.assertEqual(srv._active_lm_session_id, "sess-B")
                    self.assertEqual(
                        {r["simulator_id"]: r for r in srv.sim_delivery_ledger.list_for_event("k-a-late")}["sim-gspro"]["state"],
                        "WITHHELD",
                    )

                    # Genuine subsequent shot from sess-B MUST still deliver!
                    self.assertEqual(client.post("/api/internal/shot-result", json=shot_b2).status_code, 200)
                    self.assertEqual(len(fake_http_sim.sent_shots), 2)
                finally:
                    client.close()
                    srv.db.close()

        # 4) Direct SimManager.dispatch_admitted_shot time.time() fallback when pre_send_check=None
        expired_shot = ShotData(
            speed=110.0, launch_angle=12.0, side_angle=0.0, back_spin=2500, side_spin=0,
            reconstruction_mode="STEREO", captured_unix_ms=1_000_000,
        )
        withheld_calls: List[Any] = []
        class _LedgerSpy:
            def claim_for_dispatch(self, _ek: str, _sid: str) -> bool:
                raise AssertionError("claim_for_dispatch must NOT run on expired shot")
            def mark_withheld(self, ek: str, sid: str, reason: str) -> None:
                withheld_calls.append((ek, sid, reason))

        asyncio.run(sim_mgr.dispatch_admitted_shot("p2f4:direct-time", expired_shot, ["sim-gspro"], _LedgerSpy()))
        self.assertEqual(len(withheld_calls), 1)
        self.assertEqual(withheld_calls[0][0], "p2f4:direct-time")
        self.assertEqual(len(fake.sent_shots), 0)

    def test_phase2_r3_post_claim_connector_sleeps_and_missing_provenance_withheld(self) -> None:
        from sims.ogs_sim import OGSSim
        from sims.e6_sim import E6Sim
        from sims.gspro_sim import GSProSim

        class _MemWriter:
            def __init__(self) -> None:
                self.chunks: List[bytes] = []
                self.closed = False

            def write(self, data: bytes) -> None:
                self.chunks.append(bytes(data))

            async def drain(self) -> None:
                return None

            def close(self) -> None:
                self.closed = True

            def payload_text(self) -> str:
                return b"".join(self.chunks).decode("utf-8", errors="replace")

        base_body = {
            "speed_mps": 50.0,
            "launch_angle": 12.0,
            "side_angle": 0.5,
            "back_spin": 2600,
            "side_spin": -100,
            "trigger_kind": "DETECTED",
            "strobe_mode": "LIVE",
            "reconstruction_mode": "STEREO",
            "trajectory_model": "AIRBORNE_BALLISTIC",
            "publish_eligible": True,
            "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
            "session_id": "sess-live-r3",
        }

        # 1) OGS post-claim 100 ms gap expiry + session retire -> 0 bytes written, ledger WITHHELD.
        async def _run_ogs_case() -> Tuple[str, str]:
            ogs = OGSSim(host="127.0.0.1", port=3111, keepalive_sec=999)
            writer = _MemWriter()
            ogs._writer = writer
            ogs._status = STATUS_CONNECTED
            loop = asyncio.get_running_loop()
            ogs._last_send = loop.time()  # Force full ~100 ms _MIN_SEND_GAP_SEC sleep

            sim_mgr = SimManager(self.sim_repo)
            sim_mgr._sims = {"sim-ogs": ogs}
            clock = [1_700_000_014_950]  # Age = 14,950 ms at claim
            active_sess = ["sess-live-r3"]
            scheduled: List[Any] = []

            admitted = await admit_and_dispatch_hit(
                body=dict(base_body, event_key="r2f3:ogs-gap", captured_unix_ms=1_700_000_000_000),
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=False,
                background_scheduler=scheduled.append,
                strict_board_v4=True,
                active_session_id="sess-live-r3",
                now_unix_ms_fn=lambda: clock[0],
                session_validator=lambda s: (s.session_id == active_sess[0], "CROSS_SESSION_WITHHELD"),
            )
            self.assertEqual(admitted["pending_sim_ids"], ["sim-ogs"])

            async def _retire_during_gap():
                await asyncio.sleep(0.02)
                clock[0] += 100  # Now 15,050 ms (> 15,000 ms)
                active_sess[0] = "sess-next-r3"

            await asyncio.gather(scheduled.pop(0), _retire_during_gap())
            row = {r["simulator_id"]: r for r in self.ledger_repo.list_for_event("r2f3:ogs-gap")}["sim-ogs"]
            return writer.payload_text(), row["state"]

        ogs_wire, ogs_state = asyncio.run(_run_ogs_case())
        self.assertEqual(ogs_wire, "")
        self.assertEqual(ogs_state, "WITHHELD")

        # 2) E6 post-claim 50 ms delay stop -> SendShot never written, ledger WITHHELD.
        async def _run_e6_case() -> Tuple[str, str]:
            e6 = E6Sim(host="127.0.0.1", port=2483, inter_message_delay_ms=50)
            writer = _MemWriter()
            e6._writer = writer
            e6._status = STATUS_CONNECTED
            e6.armed = True

            sim_mgr = SimManager(self.sim_repo)
            sim_mgr._sims = {"sim-e6": e6}
            session_active = [True]
            scheduled: List[Any] = []

            admitted = await admit_and_dispatch_hit(
                body=dict(base_body, event_key="r2f3:e6-gap", captured_unix_ms=1_700_000_001_000),
                result_type_str="Hit",
                session_repo=self.session_repo,
                shot_repo=self.shot_repo,
                ledger_repo=self.ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=False,
                background_scheduler=scheduled.append,
                strict_board_v4=True,
                active_session_id="sess-live-r3",
                now_unix_ms_fn=lambda: 1_700_000_002_000,
                session_validator=lambda _s: (session_active[0], "CROSS_SESSION_WITHHELD"),
            )
            self.assertEqual(admitted["pending_sim_ids"], ["sim-e6"])

            async def _stop_after_setballdata():
                while "SetBallData" not in writer.payload_text():
                    await asyncio.sleep(0.002)
                session_active[0] = False

            await asyncio.gather(scheduled.pop(0), _stop_after_setballdata())
            row = {r["simulator_id"]: r for r in self.ledger_repo.list_for_event("r2f3:e6-gap")}["sim-e6"]
            return writer.payload_text(), row["state"]

        e6_wire, e6_state = asyncio.run(_run_e6_case())
        self.assertIn("SetBallData", e6_wire)
        self.assertNotIn("SetClubData", e6_wire)
        self.assertNotIn("SendShot", e6_wire)
        self.assertEqual(e6_state, "WITHHELD")

        # 3) Board v4 missing session_id OR missing captured_unix_ms fails closed to WITHHELD with 0 GSPro bytes.
        gspro = GSProSim(host="127.0.0.1", port=921)
        gwriter = _MemWriter()
        gspro._writer = gwriter
        gspro._status = STATUS_CONNECTED
        gspro_mgr = SimManager(self.sim_repo)
        gspro_mgr._sims = {"sim-gspro": gspro}

        no_sess = dict(base_body, event_key="r2f3:no-session", captured_unix_ms=1_700_000_001_000)
        del no_sess["session_id"]
        no_ts = dict(base_body, event_key="r2f3:no-capture-ts")

        for ev_key, payload in (("r2f3:no-session", no_sess), ("r2f3:no-capture-ts", no_ts)):
            res = asyncio.run(
                admit_and_dispatch_hit(
                    body=payload,
                    result_type_str="Hit",
                    session_repo=self.session_repo,
                    shot_repo=self.shot_repo,
                    ledger_repo=self.ledger_repo,
                    sim_manager=gspro_mgr,
                    dispatch_inline=True,
                    strict_board_v4=True,
                    active_session_id="sess-live-r3",
                    now_unix_ms=1_700_000_002_000,
                )
            )
            self.assertTrue(res["admitted"])
            self.assertFalse(res["shot_data"].publish_eligible)
            self.assertTrue(res["shot_data"].stale_for_sim)
            self.assertIsNotNone(self.shot_repo.get_event(ev_key))
            row = {r["simulator_id"]: r for r in self.ledger_repo.list_for_event(ev_key)}["sim-gspro"]
            self.assertEqual(row["state"], "WITHHELD")

        self.assertEqual(gwriter.payload_text(), "")

    def test_v174_supervised_status_shot_ext_and_cancel_routes(self) -> None:
        import os
        from unittest.mock import patch
        from fastapi.testclient import TestClient
        from config_manager import ConfigurationManager
        from db.database import Database as DbCls
        from v2_board_manager import BoardDaemonUnavailableError
        import server as server_module

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            prof = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db_path = root / "v4_http_174.db"
            prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
            marker.write_text("1\n", encoding="utf-8")

            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()

            mode = ["v173"]

            def rpc_fn(req):
                op = req.get("op")
                if mode[0] == "down":
                    raise BoardDaemonUnavailableError("daemon offline")
                if mode[0] == "v173":
                    return {"ok": False, "error": "CAPABILITY_UNAVAILABLE", "message": "Requires Firmware 1.74+"}
                if op == "get_sup_status":
                    return {"ok": True, "data": {"sup_state_name": "TERMINAL", "safe_off_proven": True, "uptime_ms": 1000}}
                if op == "get_shot_ext":
                    return {"ok": True, "data": {"shot_seq": 3, "sat_samples_truthful": None, "profile_executed": 6}}
                if op == "sup_cancel":
                    return {"ok": True, "data": {"safe_off_verified": True, "sup_state_name": "TERMINAL"}}
                return {"ok": False, "error": "UNKNOWN_OP"}

            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof),
                "PITRAC_V4_MARKER_FILE": str(marker),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                try:
                    srv.v2_board_manager = V2BoardManager(rpc_fn=rpc_fn)
                    client = TestClient(srv.app)

                    # 1) 1.73 fail-closed passthrough
                    r_st_73 = client.get("/api/v2/board/supervised/status")
                    self.assertEqual(r_st_73.status_code, 200)
                    self.assertEqual(r_st_73.json()["error"], "CAPABILITY_UNAVAILABLE")
                    r_ext_73 = client.get("/api/v2/board/shot-ext")
                    self.assertEqual(r_ext_73.json()["error"], "CAPABILITY_UNAVAILABLE")
                    r_can_73 = client.post("/api/v2/board/supervised/cancel", json={})
                    self.assertEqual(r_can_73.json()["error"], "CAPABILITY_UNAVAILABLE")

                    # 2) 1.74 happy path + INVALID_BODY on bool/negative params
                    mode[0] = "v174"
                    self.assertTrue(client.get("/api/v2/board/supervised/status").json()["data"]["safe_off_proven"])
                    ext_j = client.get("/api/v2/board/shot-ext").json()
                    self.assertIsNone(ext_j["data"]["sat_samples_truthful"])
                    self.assertEqual(ext_j["data"]["profile_executed"], 6)
                    self.assertTrue(client.post("/api/v2/board/supervised/cancel", json={"boot_session_id": 1}).json()["ok"])

                    for bad_body in ({"boot_session_id": True}, {"sup_session_id": -1}, [1, 2]):
                        r_bad = client.post("/api/v2/board/supervised/cancel", json=bad_body)
                        self.assertEqual(r_bad.status_code, 400)
                        self.assertEqual(r_bad.json()["error"], "INVALID_BODY")

                    # 3) Daemon unavailable returns clean 503
                    mode[0] = "down"
                    self.assertEqual(client.get("/api/v2/board/supervised/status").status_code, 503)
                    self.assertEqual(client.get("/api/v2/board/shot-ext").status_code, 503)
                    self.assertEqual(client.post("/api/v2/board/supervised/cancel", json={}).status_code, 503)
                finally:
                    srv.db.close()

    def test_v174_trigger_mode_ab_and_idle_readback_routes(self) -> None:
        import os
        from unittest.mock import patch
        from fastapi.testclient import TestClient
        from config_manager import ConfigurationManager
        from db.database import Database as DbCls
        from v2_board_manager import BoardDaemonUnavailableError
        import server as server_module

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            prof = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db_path = root / "v4_http_trig_ab.db"
            prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
            marker.write_text("1\n", encoding="utf-8")

            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()

            calls = []
            mode = ["ok"]

            def rpc_fn(req):
                op = req.get("op")
                params = req.get("params") or {}
                calls.append((op, params))
                if mode[0] == "down":
                    raise BoardDaemonUnavailableError("daemon offline")
                if op == "acquire_lease":
                    return {"ok": True, "data": {"lease_id": "sup-1"}}
                if op == "release_lease":
                    return {"ok": True, "data": {"released": True}}
                if op == "configure_optical_pilot":
                    return {
                        "ok": True,
                        "data": {
                            "output": "shot cfg : mode=short clip=hybrid mic=log path=38.00 mm",
                            "received_params": dict(params),
                        },
                    }
                if op == "configure_mic_only":
                    return {
                        "ok": True,
                        "data": {
                            "preset": params.get("preset"),
                            "beam_off": True,
                            "output": "shot cfg : mic=only(custom,beam=off)",
                            "custom_output": "custom : count=13 span=34870 us",
                        },
                    }
                if op == "read_idle_diagnostic":
                    return {"ok": True, "data": {"ident": 1, "status": 0, "output": f"diag:{params.get('diagnostic')}"}}
                return {"ok": False, "error": "UNKNOWN_OP"}

            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof),
                "PITRAC_V4_MARKER_FILE": str(marker),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                try:
                    srv.v2_board_manager = V2BoardManager(rpc_fn=rpc_fn)
                    client = TestClient(srv.app)

                    # Validation rejects missing confirm / bools / bad presets
                    self.assertEqual(
                        client.post("/api/v2/board/configure-optical-pilot", json={"path_hundredths_mm": 4079}).status_code,
                        400,
                    )
                    self.assertEqual(
                        client.post(
                            "/api/v2/board/configure-optical-pilot",
                            json={"confirm_optical_pilot": True, "path_hundredths_mm": True},
                        ).status_code,
                        400,
                    )
                    self.assertEqual(
                        client.post(
                            "/api/v2/board/configure-mic-only",
                            json={"confirm_mic_only": False, "preset": "t1_a"},
                        ).status_code,
                        400,
                    )
                    self.assertEqual(
                        client.post(
                            "/api/v2/board/configure-mic-only",
                            json={"confirm_mic_only": True, "preset": "bad"},
                        ).status_code,
                        400,
                    )
                    self.assertEqual(
                        client.post(
                            "/api/v2/board/configure-mic-only",
                            json={"confirm_mic_only": True, "preset": "t1_a", "mic_snr_mult": 6},
                        ).status_code,
                        400,
                    )

                    # Happy path: optical pilot (default 3800, SHORT wide_halfball, LUT default, t1_opt), mic_only, and idle diagnostics
                    r_opt_def = client.post(
                        "/api/v2/board/configure-optical-pilot",
                        json={"confirm_optical_pilot": True},
                    )
                    self.assertEqual(r_opt_def.status_code, 200)
                    self.assertEqual(
                        r_opt_def.json()["data"]["received_params"],
                        {"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "auto_piv_roi_height": 1400},
                    )

                    r_opt_short = client.post(
                        "/api/v2/board/configure-optical-pilot",
                        json={
                            "confirm_optical_pilot": True,
                            "path_hundredths_mm": 3800,
                            "gaps_preset": "wide_halfball",
                            "pattern_mode": "short",
                            "short_width_us": 20,
                            "short_count": 5,
                        },
                    )
                    self.assertEqual(r_opt_short.status_code, 200)
                    self.assertEqual(
                        r_opt_short.json()["data"]["received_params"],
                        {
                            "auto_piv_roi_height": 1400,
                            "confirm_optical_pilot": True,
                            "path_hundredths_mm": 3800,
                            "gaps_preset": "wide_halfball",
                            "pattern_mode": "short",
                            "short_width_us": 20,
                            "short_count": 5,
                        },
                    )

                    r_opt_lut = client.post(
                        "/api/v2/board/configure-optical-pilot",
                        json={
                            "confirm_optical_pilot": True,
                            "path_hundredths_mm": 3800,
                            "gaps_preset": "default",
                            "pattern_mode": "lut",
                        },
                    )
                    self.assertEqual(r_opt_lut.status_code, 200)
                    self.assertEqual(
                        r_opt_lut.json()["data"]["received_params"],
                        {
                            "auto_piv_roi_height": 1400,
                            "confirm_optical_pilot": True,
                            "path_hundredths_mm": 3800,
                            "gaps_preset": "default",
                            "pattern_mode": "lut",
                        },
                    )

                    for bad_opt in (
                        {"confirm_optical_pilot": True, "gaps_preset": "unknown"},
                        {"confirm_optical_pilot": True, "pattern_mode": "mixed"},
                        {"confirm_optical_pilot": True, "short_width_us": 20},
                        {"confirm_optical_pilot": True, "pattern_mode": "lut", "short_count": 5},
                        {"confirm_optical_pilot": True, "pattern_mode": "short", "short_width_us": 4},
                        {"confirm_optical_pilot": True, "pattern_mode": "short", "short_width_us": 101},
                        {"confirm_optical_pilot": True, "pattern_mode": "short", "short_width_us": True},
                        {"confirm_optical_pilot": True, "pattern_mode": "short", "short_count": 1},
                        {"confirm_optical_pilot": True, "pattern_mode": "short", "short_count": 11},
                        {"confirm_optical_pilot": True, "pattern_mode": "short", "short_count": True},
                        {"confirm_optical_pilot": True, "piv_period_us": 4499},
                        {"confirm_optical_pilot": True, "piv_period_us": None},
                        {"confirm_optical_pilot": True, "piv_period_us": 25001},
                        {"confirm_optical_pilot": True, "piv_period_us": True},
                        {"confirm_optical_pilot": True, "piv_period_us": 7550.0},
                    ):
                        self.assertEqual(
                            client.post("/api/v2/board/configure-optical-pilot", json=bad_opt).status_code,
                            400,
                            bad_opt,
                        )

                    r_piv = client.post(
                        "/api/v2/board/configure-optical-pilot",
                        json={"confirm_optical_pilot": True, "path_hundredths_mm": 3800, "piv_period_us": 7550},
                    )
                    self.assertEqual(r_piv.status_code, 200)
                    self.assertEqual(r_piv.json()["data"]["received_params"]["piv_period_us"], 7550)

                    r_opt = client.post(
                        "/api/v2/board/configure-optical-pilot",
                        json={"confirm_optical_pilot": True, "path_hundredths_mm": 4079, "gaps_preset": "t1_opt"},
                    )
                    self.assertEqual(r_opt.status_code, 200)
                    self.assertTrue(r_opt.json()["ok"])
                    self.assertEqual(r_opt.json()["data"]["received_params"]["piv_period_us"], 7550)
                    r_auto = client.post("/api/v2/board/configure-optical-pilot",
                                         json={"confirm_optical_pilot": True, "auto_piv": True})
                    self.assertEqual(r_auto.json()["data"]["received_params"], {
                        "confirm_optical_pilot": True, "path_hundredths_mm": 4079, "auto_piv_roi_height": 1400,
                    })
                    self.assertIsNone(srv.config_manager.get_config("gs_config.board_v4.session.piv_period_us"))

                    for alt_preset in ("alt_56", "alt_53"):
                        r_alt = client.post(
                            "/api/v2/board/configure-optical-pilot",
                            json={
                                "confirm_optical_pilot": True,
                                "path_hundredths_mm": 3800,
                                "gaps_preset": alt_preset,
                                "pattern_mode": "short",
                                "short_width_us": 20,
                                "short_count": 5,
                            },
                        )
                        self.assertEqual(r_alt.status_code, 200, alt_preset)
                        self.assertEqual(
                            r_alt.json()["data"]["received_params"]["gaps_preset"],
                            alt_preset,
                        )

                    r_mic = client.post(
                        "/api/v2/board/configure-mic-only",
                        json={"confirm_mic_only": True, "preset": "t1_a"},
                    )
                    self.assertEqual(r_mic.status_code, 200)
                    self.assertTrue(r_mic.json()["data"]["beam_off"])

                    r_mic20 = client.post(
                        "/api/v2/board/configure-mic-only",
                        json={"confirm_mic_only": True, "preset": "t1_a_20us"},
                    )
                    self.assertEqual(r_mic20.status_code, 200)
                    self.assertEqual(r_mic20.json()["data"]["preset"], "t1_a_20us")
                    self.assertIn(
                        ("configure_mic_only", {"confirm_mic_only": True, "preset": "t1_a_20us"}),
                        calls,
                    )

                    for diag_name in ("shot_mic", "shot_pat_custom"):
                        r_d = client.post("/api/v2/board/diagnostic", json={"diagnostic": diag_name})
                        self.assertEqual(r_d.status_code, 200)
                        self.assertEqual(r_d.json()["data"]["output"], f"diag:{diag_name}")

                    # Daemon down -> 503
                    mode[0] = "down"
                    self.assertEqual(
                        client.post(
                            "/api/v2/board/configure-mic-only",
                            json={"confirm_mic_only": True, "preset": "t1_a"},
                        ).status_code,
                        503,
                    )
                    self.assertEqual(
                        client.post(
                            "/api/v2/board/configure-optical-pilot",
                            json={"confirm_optical_pilot": True, "path_hundredths_mm": 4079},
                        ).status_code,
                        503,
                    )
                finally:
                    srv.db.close()

    @staticmethod
    def _timing_receipt(params):
        effective = params["piv_period_us"] or {1400: 11500, 1000: 8350}[params["roi_height"]]
        exp_mode = params.get("exposure_mode") or "indoor"
        exp_sync = {"synced": True, "exposure_mode": exp_mode, "skipped": exp_mode == "indoor"}
        if "outdoor_hold_us" in params:
            exp_sync["outdoor_hold_us"] = params["outdoor_hold_us"]
        if "outdoor_max_hold0_us" in params:
            exp_sync["outdoor_max_hold0_us"] = params["outdoor_max_hold0_us"]
        return {"ok": True, "data": {
            "piv_sync": {"synced": True, "piv_period_us": effective},
            "pattern_mode_sync": {"synced": True, "pattern_mode": "short"},
            "exposure_sync": exp_sync,
            "beam_path_sync": {"synced": True, "beam_path_mm": params["beam_path_mm"]},
        }}

    def test_v174_continuous_live_session_arm_and_stop_rollback(self) -> None:
        import os
        from unittest.mock import AsyncMock, patch
        from fastapi.testclient import TestClient
        from config_manager import ConfigurationManager
        from db.database import Database as DbCls
        import server as server_module

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            prof = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db_path = root / "v4_http_live_sess.db"
            prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
            marker.write_text("1\n", encoding="utf-8")

            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()

            calls = []
            handover_called = [0]
            disarm_called = [0]

            def rpc_fn(req):
                op = req.get("op")
                params = req.get("params") or {}
                calls.append((op, params))
                if op == "get_status":
                    return {
                        "ok": True,
                        "data": {
                            "reachable": True,
                            "stale": False,
                            "power_state": "RUNNING",
                            "fault_code": 0,
                            "live_once": None,
                            "gates": {"reconcile_required": False, "can_arm_live": True},
                        },
                    }
                if op == "set_beam_duty":
                    return {"ok": True, "data": {"beam_duty_pct": params.get("beam_duty_pct")}}
                if op == "reuse_live_session":
                    return {"ok": True, "data": {"reused": False, "live_armed": False}}
                if op == "sync_optical_timing":
                    return self._timing_receipt(params)
                if op == "acquire_lease":
                    return {"ok": True, "data": {"lease_id": "sup-live"}}
                if op == "release_lease":
                    return {"ok": True, "data": {"released": True}}
                if op == "run_supervised_cli":
                    cmd = params.get("command", "")
                    if cmd == "beam off":
                        out = "beam off"
                    elif cmd == "adc 0 4096":
                        out = "ch0 = 14  (0.0113 V at pin, n=4096)"
                    elif cmd.startswith("strobe pulse"):
                        out = "  pulse  1: 9.00 A plateau   peak 9.10 A"
                    elif cmd.startswith("strobe cal"):
                        out = (
                            "SOLVED: level 437 (42.68 %) for 9.0 A.\n"
                            "  confirmation mean 9.000 A over 3 pulses: every pulse within 5 % -- PASS\n"
                            "  Gate left at level 437.\n"
                            "  Session cap: level 462 (45.12 %).\n"
                        )
                    else:
                        out = "OK"
                    return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "flags": 0, "output": out}}
                if op == "handover_live_session":
                    handover_called[0] += 1
                    return {
                        "ok": True,
                        "data": {
                            "live_session_armed": True,
                            "beam_duty_pct": 15,
                            "proven_level": 437,
                            "session_cap_level": 462,
                        },
                    }
                if op == "disarm_live_session":
                    disarm_called[0] += 1
                    return {"ok": True, "data": {"disarmed": True}}
                return {"ok": False, "error": "UNKNOWN_OP"}

            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof),
                "PITRAC_V4_MARKER_FILE": str(marker),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                try:
                    srv.v2_board_manager = V2BoardManager(rpc_fn=rpc_fn)
                    srv.strobe_calibration_manager.is_strobe_safe = lambda: {"safe": True, "reason": "ok"}
                    srv.pitrac_manager.stop = AsyncMock(return_value={"status": "stopped"})
                    srv.pitrac_manager.start = AsyncMock(return_value={"status": "started"})
                    client = TestClient(srv.app)

                    self.assertEqual(
                        client.post("/api/v2/board/live-session/arm", json={"confirm_live_cal": True}).status_code,
                        400,
                    )
                    for key in ("confirm_live_cal", "confirm_continuous_live"):
                        for invalid in (1, "true", False, None):
                            body = {"confirm_live_cal": True, "confirm_continuous_live": True, key: invalid}
                            refusal = client.post("/api/v2/board/live-session/arm", json=body)
                            self.assertEqual(refusal.status_code, 400)
                            self.assertEqual(refusal.json()["error"], "CONFIRMATION_REQUIRED")
                    srv.pitrac_manager.stop.assert_not_awaited()

                    r_ok = client.post(
                        "/api/v2/board/live-session/arm",
                        json={
                            "confirm_live_cal": True,
                            "confirm_continuous_live": True,
                            "target_amps": 9.0,
                            "beam_duty_pct": 15,
                            "require_ready_ball": False,
                            "shot_analogue_gain": 8,
                        },
                    )
                    self.assertEqual(r_ok.status_code, 200)
                    j = r_ok.json()
                    self.assertTrue(j["ok"], j)
                    self.assertTrue(j["data"]["lm_started"])
                    self.assertTrue(j["data"]["live_session_armed"])
                    self.assertEqual(j["data"]["beam_duty_pct"], 15)
                    self.assertEqual(handover_called[0], 1)
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.mode"), "live")

                    # If LM fails to start, rolls back to standby and disarms LIVE
                    srv.pitrac_manager.start = AsyncMock(return_value={"status": "error", "message": "boom"})
                    r_fail = client.post(
                        "/api/v2/board/live-session/arm",
                        json={
                            "confirm_live_cal": True,
                            "confirm_continuous_live": True,
                            "target_amps": 9.0,
                            "beam_duty_pct": 15,
                        },
                    )
                    self.assertEqual(r_fail.status_code, 500)
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.mode"), "standby")
                    self.assertGreaterEqual(disarm_called[0], 1)

                    # Stop LM also invokes disarm_live_session
                    client.post("/api/internal/power-heartbeat", json={"event": "wake_live_resumed"})
                    self.assertEqual(client.get("/api/v2/board/status").json()["last_power_event"], "wake_live_resumed")
                    before_stop = disarm_called[0]
                    self.assertEqual(client.post("/api/pitrac/stop").status_code, 200)
                    self.assertEqual(disarm_called[0], before_stop + 1)
                    self.assertNotEqual(client.get("/api/v2/board/status").json()["last_power_event"], "wake_live_resumed")
                    self.assertNotEqual(client.get("/api/v2/power/policy").json()["data"]["last_event"], "wake_live_resumed")
                    arm = {"confirm_live_cal": True, "confirm_continuous_live": True, "force_recalibrate": True}
                    with patch.object(srv.v2_board_manager, "disarm_live_session", return_value={"ok": False}):
                        self.assertEqual(client.post("/api/pitrac/stop").json()["status"], "error")
                        self.assertEqual(client.post("/api/v2/board/live-session/arm", json=arm).json()["error"],
                                         "DISARM_UNVERIFIED")
                    for receipt in ({"ok": False, "error": "UNKNOWN_OP"},
                                    {"ok": True, "data": {"piv_sync": {"synced": False, "skipped": True}}},
                                    {"ok": True, "data": {"piv_sync": {"synced": True, "piv_period_us": 11500},
                                                          "beam_path_sync": {"synced": True, "beam_path_mm": 39.90}}}):
                        with patch.object(srv.v2_board_manager, "sync_optical_timing", return_value=receipt):
                            self.assertEqual(client.post("/api/v2/board/live-session/arm", json=arm).json()["error"],
                                             "OPTICAL_TIMING_SYNC_FAILED")
                    self.assertEqual(handover_called[0], 2)
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.mode"), "standby")
                    for key in ("pattern_mode_sync", "exposure_sync"):
                        def incomplete_timing(**params):
                            response = self._timing_receipt(params)
                            response["data"][key] = {"synced": False, "skipped": True}
                            return response

                        with patch.object(srv.v2_board_manager, "sync_optical_timing", side_effect=incomplete_timing):
                            self.assertEqual(client.post("/api/v2/board/live-session/arm", json=arm).json()["error"],
                                             "OPTICAL_TIMING_SYNC_FAILED")
                    self.assertEqual(handover_called[0], 2)
                    srv.pitrac_manager.start = AsyncMock(side_effect=RuntimeError("systemd failure"))
                    fail = client.post("/api/v2/board/live-session/arm", json=arm)
                    self.assertTrue(fail.json()["disarmed"])
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.mode"), "standby")

                    # A Stop during the worker sweep must win over a late positive handover.
                    async def interrupt_arm():
                        import httpx
                        import threading

                        entered = threading.Event()

                        def pending_sweep(*, stop_requested, **kwargs):
                            entered.set()
                            deadline = time.monotonic() + 3.0
                            while not stop_requested() and time.monotonic() < deadline:
                                time.sleep(0.005)
                            return {"ok": True, "data": {"live_session_armed": True, "beam_duty_pct": 15}}

                        srv.pitrac_manager.start.reset_mock()
                        with patch.object(srv.v2_board_manager, "run_guided_strobe_calibration", pending_sweep):
                            async with httpx.AsyncClient(transport=httpx.ASGITransport(app=srv.app),
                                                         base_url="http://testserver") as ac:
                                pending = asyncio.create_task(ac.post("/api/v2/board/live-session/arm", json=arm))
                                self.assertTrue(await asyncio.to_thread(entered.wait, 3))
                                stopped = await ac.post("/api/pitrac/stop")
                                self.assertEqual(stopped.json()["status"], "stopped")
                                self.assertFalse((await pending).json()["ok"])
                                srv.pitrac_manager.start.assert_not_awaited()
                    asyncio.run(interrupt_arm())
                finally:
                    srv.db.close()

    def test_v4_2ball_null_speed_angle_only_admission(self) -> None:
        """2-ball stereo angle-only shot (speed=None, VLA+HLA valid, publish_eligible=False)
        persists cleanly with exact NULL speed & valid angles and triggers 0 simulator swings."""
        now_ms = int(time.time() * 1000)
        body = {
            "event_key": "v4:2ball-shank:q14:1",
            "shot_id": 14,
            "result_type": 7,
            "trigger_kind": "DETECTED",
            "strobe_mode": "LIVE",
            "reconstruction_mode": "STEREO",
            "trajectory_model": "AIRBORNE_BALLISTIC",
            "publish_eligible": False,
            "speed_mps": None,
            "launch_angle": 7.9,
            "side_angle": 29.3,
            "back_spin": None,
            "side_spin": None,
            "metric_validity": {"speed": False, "vla": True, "hla": True, "spin": False},
            "session_id": "sess-2ball",
            "captured_unix_ms": now_ms,
            "message": "STEREO_2BALL_ANGLES_ONLY (timing ambiguous; speed & spin withheld)",
            "images": [],
        }
        with tempfile.TemporaryDirectory() as td:
            db = Database(pathlib.Path(td) / "v4_2ball.db")
            try:
                sess_repo = SessionRepository(db)
                shot_repo = ShotRepository(db)
                ledger_repo = SimDeliveryLedgerRepository(db)
                sim_repo = SimulatorRepository(db)
                gspro = FakeSimConnector("gspro")
                ogs = FakeSimConnector("ogs")
                sim_mgr = SimManager(sim_repo)
                sim_mgr._sims = {"gspro": gspro, "ogs": ogs}

                res = asyncio.run(
                    admit_and_dispatch_hit(
                        body=body,
                        result_type_str="Hit",
                        session_repo=sess_repo,
                        shot_repo=shot_repo,
                        ledger_repo=ledger_repo,
                        sim_manager=sim_mgr,
                        dispatch_inline=True,
                        strict_board_v4=True,
                        active_session_id="sess-2ball",
                        now_unix_ms=now_ms,
                    )
                )
                self.assertTrue(res["admitted"])
                self.assertFalse(res["duplicate"])
                self.assertEqual(res["pending_sim_ids"], [])
                self.assertEqual(len(gspro.sent_shots), 0)
                self.assertEqual(len(ogs.sent_shots), 0)

                sd = res["shot_data"]
                self.assertIsNone(sd.speed)
                self.assertAlmostEqual(sd.launch_angle, 7.9, places=1)
                self.assertAlmostEqual(sd.side_angle, 29.3, places=1)
                self.assertIsNone(sd.back_spin)
                self.assertIsNone(sd.side_spin)
                self.assertFalse(sd.publish_eligible)
                self.assertEqual(
                    sd.metric_validity,
                    {"speed": False, "carry": False, "vla": True, "hla": True, "spin": False},
                )

                # Verify SQLite round-trip preserves speed=None (never 0.0) and exact VLA/HLA
                persisted = shot_repo.get(sd.shot_id)
                self.assertIsNotNone(persisted)
                self.assertIsNone(persisted["speed"])
                self.assertAlmostEqual(persisted["launch_angle"], 7.9, places=1)
                self.assertAlmostEqual(persisted["side_angle"], 29.3, places=1)
                self.assertIsNone(persisted["back_spin"])
                self.assertIsNone(persisted["side_spin"])
                self.assertFalse(persisted["publish_eligible"])
                self.assertFalse(persisted["metric_validity"]["speed"])
                self.assertTrue(persisted["metric_validity"]["vla"])
                self.assertTrue(persisted["metric_validity"]["hla"])

                # Verify session shot list also preserves speed=None
                listed = shot_repo.list_for_session(persisted["session_id"])
                self.assertEqual(len(listed), 1)
                self.assertIsNone(listed[0]["speed"])
                self.assertAlmostEqual(listed[0]["launch_angle"], 7.9, places=1)
                self.assertAlmostEqual(listed[0]["side_angle"], 29.3, places=1)

                # Connected simulators are recorded as WITHHELD (0 dispatches)
                ledger = ledger_repo.list_for_event("v4:2ball-shank:q14:1")
                self.assertEqual(
                    {r["simulator_id"]: r["state"] for r in ledger},
                    {"gspro": "WITHHELD", "ogs": "WITHHELD"},
                )
                self.assertTrue(all(not eligible for _, eligible, _ in sim_mgr.connected_targets_for_shot(sd)))

                # Defense-in-depth: even if publish_eligible were forged True, null/invalid speed STILL withholds sims!
                forged = dict(body, event_key="v4:2ball-shank:forged:1", shot_id=15, publish_eligible=True)
                res_forged = asyncio.run(
                    admit_and_dispatch_hit(
                        body=forged,
                        result_type_str="Hit",
                        session_repo=sess_repo,
                        shot_repo=shot_repo,
                        ledger_repo=ledger_repo,
                        sim_manager=sim_mgr,
                        dispatch_inline=True,
                        strict_board_v4=True,
                        active_session_id="sess-2ball",
                        now_unix_ms=now_ms,
                    )
                )
                self.assertTrue(res_forged["admitted"])
                self.assertEqual(res_forged["pending_sim_ids"], [])
                self.assertEqual(len(gspro.sent_shots), 0)
                self.assertEqual(len(ogs.sent_shots), 0)
            finally:
                db.close()

    def test_v4_ready_gate_config_live_session_and_live_once(self) -> None:
        """ready_gate defaults fail-closed to p6_required, supports mat_mark_bypass with synced
        require_ready_ball across /api/v2/session/config, /live-session/arm, and /live-once/{action},
        and rejects unknown or contradictory ready_gate payloads with HTTP 400."""
        import os
        from unittest.mock import AsyncMock, patch
        from fastapi.testclient import TestClient
        import server as server_module
        from config_manager import ConfigurationManager
        from db.database import Database as DbCls
        from v2_board_manager import V2BoardManager

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            db_path = root / "v4_rg.db"
            prof_file = root / "hardware-profile.conf"
            marker_file = root / "v4-provisioned"
            prof_file.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
            marker_file.write_text("1\n", encoding="utf-8")

            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()

            reservation = None
            approvals = []

            def rpc_fn(req: dict) -> dict:
                op = req.get("op")
                params = req.get("params") or {}
                if op == "get_status":
                    return {
                        "ok": True,
                        "data": {
                            "reachable": True,
                            "stale": False,
                            "power_state": "RUNNING",
                            "fault_code": 0,
                            "live_once": reservation,
                            "gates": {"reconcile_required": False, "can_arm_live": True},
                        },
                    }
                if op == "set_beam_duty":
                    return {"ok": True, "data": {"beam_duty_pct": params.get("beam_duty_pct", 25)}}
                if op == "reuse_live_session":
                    return {"ok": True, "data": {"reused": False, "live_armed": False}}
                if op == "sync_optical_timing":
                    return self._timing_receipt(params)
                if op == "acquire_lease":
                    return {"ok": True, "data": {"lease_id": "L-rg"}}
                if op == "release_lease":
                    return {"ok": True, "data": {"released": True}}
                if op == "run_supervised_cli":
                    cmd = params.get("command", "")
                    if cmd == "beam off":
                        out = "beam off"
                    elif cmd == "adc 0 4096":
                        out = "ch0 = 14  (0.0113 V at pin, n=4096)"
                    elif cmd.startswith("strobe pulse"):
                        out = "  pulse  1: 9.00 A plateau   peak 9.10 A"
                    elif cmd.startswith("strobe cal"):
                        out = (
                            "SOLVED: level 437 (42.68 %) for 9.0 A.\n"
                            "  confirmation mean 9.000 A over 3 pulses: every pulse within 5 % -- PASS\n"
                            "  Gate left at level 437.\n"
                            "  Session cap: level 462 (45.12 %).\n"
                        )
                    else:
                        out = "OK"
                    return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "flags": 0, "output": out}}
                if op == "handover_live_session":
                    return {
                        "ok": True,
                        "data": {
                            "live_session_armed": True,
                            "beam_duty_pct": 20,
                            "proven_level": 437,
                            "session_cap_level": 462,
                        },
                    }
                if op == "disarm_live_session":
                    return {"ok": True, "data": {"disarmed": True}}
                if op == "confirm_live_once":
                    approvals.append(params)
                    return {"ok": True, "data": {"approved": True}}
                return {"ok": False, "error": "UNKNOWN_OP"}

            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof_file),
                "PITRAC_V4_MARKER_FILE": str(marker_file),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                try:
                    srv.v2_board_manager = V2BoardManager(rpc_fn=rpc_fn)
                    srv.strobe_calibration_manager.is_strobe_safe = lambda: {"safe": True, "reason": "ok"}
                    srv.pitrac_manager.get_status = lambda: {"is_running": False}
                    srv.pitrac_manager.stop = AsyncMock(return_value={"status": "stopped"})
                    srv.pitrac_manager.start = AsyncMock(return_value={"status": "started"})
                    client = TestClient(srv.app)

                    # 1. Fail-closed default on GET /api/v2/session/config
                    g0 = client.get("/api/v2/session/config")
                    self.assertEqual(g0.status_code, 200)
                    d0 = g0.json()["data"]
                    self.assertEqual(d0["ready_gate"], "p6_required")
                    self.assertIs(d0["require_ready_ball"], True)
                    self.assertAlmostEqual(d0["min_behind_sheet_m"], 0.042, places=4)

                    # Existing LM fixture uses "0"; don't show P6 ON when it will run OFF.
                    srv.config_manager.set_config("gs_config.board_v4.session.require_ready_ball", "0")
                    legacy = client.get("/api/v2/session/config").json()["data"]
                    self.assertEqual(legacy["ready_gate"], "mat_mark_bypass")
                    self.assertIs(legacy["require_ready_ball"], False)
                    for name, required in (("typo", False), ("mat_mark_bypass", True), (False, False)):
                        srv.config_manager.set_config("gs_config.board_v4.session.ready_gate", name)
                        srv.config_manager.set_config("gs_config.board_v4.session.require_ready_ball", required)
                        saved = client.get("/api/v2/session/config").json()["data"]
                        self.assertEqual(saved["ready_gate"], "p6_required")
                        self.assertIs(saved["require_ready_ball"], True)
                        invalid_arm = client.post(
                            "/api/v2/board/live-session/arm",
                            json={"confirm_live_cal": True, "confirm_continuous_live": True},
                        )
                        self.assertEqual(invalid_arm.status_code, 400)
                    srv.pitrac_manager.stop.assert_not_called()

                    # 2. Opt-in mat_mark_bypass + bounded min_behind_sheet_m syncs require_ready_ball=False
                    p1 = client.post(
                        "/api/v2/session/config",
                        json={"mode": "dry", "ready_gate": "mat_mark_bypass", "min_behind_sheet_m": 0.025},
                    )
                    self.assertEqual(p1.status_code, 200, p1.text)
                    d1 = p1.json()["data"]
                    self.assertEqual(d1["ready_gate"], "mat_mark_bypass")
                    self.assertIs(d1["require_ready_ball"], False)
                    self.assertAlmostEqual(d1["min_behind_sheet_m"], 0.025, places=4)
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.ready_gate"), "mat_mark_bypass")
                    self.assertIs(srv.config_manager.get_config("gs_config.board_v4.session.require_ready_ball"), False)

                    # 3. Invalid or contradictory ready_gate MUST return HTTP 400 and leave saved state intact
                    for bad_payload in (
                        {"mode": "dry", "ready_gate": "bypass"},
                        {"mode": "dry", "ready_gate": ""},
                        {"mode": "dry", "ready_gate": True},
                        {"mode": "dry", "ready_gate": "p6_required", "require_ready_ball": False},
                        {"mode": "dry", "ready_gate": "mat_mark_bypass", "require_ready_ball": True},
                        {"mode": "dry", "require_ready_ball": "false"},
                    ):
                        r_bad = client.post("/api/v2/session/config", json=bad_payload)
                        self.assertEqual(r_bad.status_code, 400, f"Expected 400 for {bad_payload}, got {r_bad.status_code}")
                        self.assertEqual(r_bad.json()["error"], "INVALID_READY_GATE")
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.ready_gate"), "mat_mark_bypass")

                    # Out-of-bounds min_behind_sheet_m rejected with 400
                    for bad_mb in (0.005, 0.25, True):
                        self.assertEqual(
                            client.post("/api/v2/session/config", json={"mode": "dry", "min_behind_sheet_m": bad_mb}).status_code,
                            400,
                        )

                    # 4. Legacy require_ready_ball=True syncs ready_gate="p6_required"
                    p2 = client.post("/api/v2/session/config", json={"mode": "standby", "require_ready_ball": True})
                    self.assertEqual(p2.status_code, 200)
                    self.assertEqual(p2.json()["data"]["ready_gate"], "p6_required")
                    self.assertIs(p2.json()["data"]["require_ready_ball"], True)

                    # 5. POST /api/v2/board/live-session/arm rejects invalid ready_gate (400) and syncs valid mat_mark_bypass
                    r_arm_bad = client.post(
                        "/api/v2/board/live-session/arm",
                        json={
                            "confirm_live_cal": True,
                            "confirm_continuous_live": True,
                            "ready_gate": "invalid_mode",
                        },
                    )
                    self.assertEqual(r_arm_bad.status_code, 400)
                    r_arm_ok = client.post(
                        "/api/v2/board/live-session/arm",
                        json={
                            "confirm_live_cal": True,
                            "confirm_continuous_live": True,
                            "target_amps": 9.0,
                            "beam_duty_pct": 20,
                            "ready_gate": "mat_mark_bypass",
                        },
                    )
                    self.assertEqual(r_arm_ok.status_code, 200, r_arm_ok.text)
                    da = r_arm_ok.json()["data"]
                    self.assertEqual(da["ready_gate"], "mat_mark_bypass")
                    self.assertIs(da["require_ready_ball"], False)
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.ready_gate"), "mat_mark_bypass")

                    # 6. POST /api/v2/board/live-once/{action} validates ready_gate strictly (400) & syncs response
                    r_once_bad = client.post(
                        "/api/v2/board/live-once/confirm",
                        json={"confirm_one_shot": True, "request_id": "req-1", "ready_gate": "nope"},
                    )
                    self.assertEqual(r_once_bad.status_code, 400)
                    self.assertEqual(r_once_bad.json()["error"], "INVALID_READY_GATE")
                    # A valid request cannot change the policy registered by LM.
                    token = "a" * 32
                    reservation = {"phase": "confirm", "request_id": token, "require_ready_ball": False}
                    denied = client.post(
                        "/api/v2/board/live-once/confirm",
                        json={"confirm_one_shot": True, "request_id": token, "ready_gate": "p6_required"},
                    )
                    self.assertEqual(denied.status_code, 409)
                    self.assertEqual(denied.json()["error"], "READY_GATE_MISMATCH")
                    self.assertEqual(approvals, [])
                    r_once_ok = client.post(
                        "/api/v2/board/live-once/confirm",
                        json={"confirm_one_shot": True, "request_id": token, "ready_gate": "mat_mark_bypass"},
                    )
                    self.assertEqual(r_once_ok.status_code, 200, r_once_ok.text)
                    self.assertEqual(approvals, [{"confirm_one_shot": True, "request_id": token}])
                    do = r_once_ok.json()["data"]
                    self.assertTrue(do["approved"])
                    self.assertEqual(do["ready_gate"], "mat_mark_bypass")
                    self.assertIs(do["require_ready_ball"], False)
                finally:
                    srv.db.close()

    def test_sw3_camera_manager_roi_y_and_full_frame_propagation(self) -> None:
        """V2CameraManager propagates per-camera roi_y from pitrac-camd status/snapshot and forwards full_frame."""
        from v2_camera_manager import V2CameraManager

        seen_reqs = []

        def fake_camd(req):
            seen_reqs.append(dict(req))
            if req["op"] == "status":
                return {
                    "ok": True,
                    "data": {
                        "discovered": True,
                        "lock_busy": False,
                        "yolo_ready": True,
                        "cam0": {"module": "mira220 11-0054", "video": "/dev/video8", "width": 1600, "height": 900, "roi_y": 260},
                        "cam1": {"module": "mira220 10-0054", "video": "/dev/video0", "width": 1600, "height": 900, "roi_y": 240},
                    },
                }
            if req["op"] == "snapshot":
                full = bool(req.get("full_frame", False))
                return {
                    "ok": True,
                    "data": {
                        "cam0": {"path": "/var/lib/pitrac/images/v4_preview_cam0.jpg", "width": 1600, "height": 1400 if full else 900, "roi_y": 0 if full else 260},
                        "cam1": {"path": "/var/lib/pitrac/images/v4_preview_cam1.jpg", "width": 1600, "height": 1400 if full else 900, "roi_y": 0 if full else 240},
                    },
                }
            return {"ok": False, "error": "UNKNOWN"}

        with tempfile.TemporaryDirectory() as td:
            mgr = V2CameraManager(images_dir=td, rpc_fn=fake_camd)
            st = mgr.get_status()
            self.assertTrue(st["reachable"])
            self.assertEqual(st["cam0"]["roi_y"], 260)
            self.assertEqual(st["cam1"]["roi_y"], 240)
            self.assertEqual(st["cam0_roi_y"], 260)
            self.assertEqual(st["cam1_roi_y"], 240)

            snap = mgr.capture_snapshot(camera="both", exposure_us=25000, yolo=False)
            self.assertTrue(snap["ok"])
            self.assertNotIn("full_frame", seen_reqs[-1])
            self.assertEqual(snap["data"]["cam0"]["roi_y"], 260)
            self.assertEqual(snap["data"]["cam1"]["roi_y"], 240)
            self.assertEqual(snap["data"]["cam0_roi_y"], 260)
            self.assertEqual(snap["data"]["cam1_roi_y"], 240)

            snap_full = mgr.capture_snapshot(camera="both", exposure_us=25000, yolo=False, full_frame=True)
            self.assertTrue(snap_full["ok"])
            self.assertIs(seen_reqs[-1].get("full_frame"), True)
            self.assertEqual(snap_full["data"]["cam0"]["roi_y"], 0)
            self.assertEqual(snap_full["data"]["cam1"]["roi_y"], 0)

            def flat_only(_req):
                return {"ok": True, "data": {
                    "cam0": {"height": 900}, "cam1": {"height": 900, "roi_y": None},
                    "cam0_roi_y": 260, "cam1_roi_y": 240,
                }}

            ambient = V2CameraManager(images_dir=td, rpc_fn=flat_only).check_ambient_nir_health()["data"]
            self.assertEqual(ambient["cam0"]["roi_y"], 260)
            self.assertEqual(ambient["cam1"]["roi_y"], 240)
            self.assertEqual(ambient["cam1"]["height"], 900)

    def test_session_piv_beam_path_target_a_persistence_and_live_cal_reuse(self) -> None:
        """Persist piv_period_us (ROI default + explicit override), beam_path_mm & target_a,
        propagate to live-session/arm, and reuse valid in-RAM strobe cal unless force_recalibrate or target_a changed."""
        import os
        from unittest.mock import AsyncMock, patch
        from fastapi.testclient import TestClient
        from config_manager import ConfigurationManager
        from db.database import Database as DbCls
        import server as server_module

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            prof = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db_path = root / "v4_piv_reuse.db"
            prof.write_text(
                "HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n"
                "PITRAC_V4_ROI_HEIGHT=1000\nPITRAC_V4_CAM0_ROI_Y=200\nPITRAC_V4_CAM1_ROI_Y=200\n",
                encoding="utf-8",
            )
            marker.write_text("1\n", encoding="utf-8")
            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()

            state = {
                "cal_target_a": 9.0,
                "cal_confirm_ok": True,
                "cal_live_armed": True,
                "sweep_calls": 0,
                "reuse_calls": 0,
                "timing_syncs": [],
                "disarm_calls": 0,
            }

            def rpc_fn(req):
                op = req.get("op")
                params = req.get("params") or {}
                if op == "get_status":
                    return {
                        "ok": True,
                        "data": {
                            "reachable": True,
                            "stale": False,
                            "power_state": "RUNNING",
                            "fault_code": 0,
                            "live_once": None,
                            "strobe_cal": {
                                "valid": True,
                                "confirm_ok": state["cal_confirm_ok"],
                                "target_a": state["cal_target_a"],
                                "live_armed": state["cal_live_armed"],
                                "ready_for_live_shot": state["cal_live_armed"] and state["cal_confirm_ok"],
                            },
                            "gates": {"reconcile_required": False, "can_arm_live": True},
                        },
                    }
                if op == "set_beam_duty":
                    return {"ok": True, "data": {"beam_duty_pct": params.get("beam_duty_pct"), "live_rearm_required": False}}
                if op == "sync_optical_timing":
                    state["timing_syncs"].append(dict(params))
                    return self._timing_receipt(params)
                if op == "reuse_live_session":
                    state["reuse_calls"] += 1
                    state["reuse_params"] = dict(params)
                    req_a = float(params.get("target_amps", 9.0))
                    tol = float(params.get("tolerance_amps", 0.05))
                    if (
                        state["cal_live_armed"]
                        and state["cal_confirm_ok"]
                        and abs(state["cal_target_a"] - req_a) <= tol + 1e-9
                    ):
                        return {
                            "ok": True,
                            "data": {
                                "reused": True,
                                "live_session_armed": True,
                                "exposure_sync": self._timing_receipt(params)["data"]["exposure_sync"],
                                "beam_duty_pct": 25,
                                "proven_level": 437,
                                "session_cap_level": 462,
                                "cal": {
                                    "solved": True,
                                    "confirm_ok": True,
                                    "target_amps": state["cal_target_a"],
                                    "level": 437,
                                    "confirm_mean_amps": state["cal_target_a"],
                                    "session_cap_level": 462,
                                },
                                "staircase": [],
                            },
                        }
                    return {"ok": True, "data": {"reused": False, "live_armed": state["cal_live_armed"], "reason": "target_amps_mismatch"}}
                if op == "disarm_live_session":
                    state["disarm_calls"] += 1
                    state["cal_live_armed"] = False
                    return {"ok": True, "data": {"disarmed": True}}
                if op == "acquire_lease":
                    return {"ok": True, "data": {"lease_id": "sup-1"}}
                if op == "release_lease":
                    return {"ok": True, "data": {"released": True}}
                if op == "run_supervised_cli":
                    cmd = params.get("command", "")
                    if cmd == "beam off":
                        out = "beam off"
                    elif cmd == "adc 0 4096":
                        out = "ch0 = 14  (0.0113 V at pin, n=4096)"
                    elif cmd.startswith("strobe pulse"):
                        out = "  pulse  1: 9.00 A plateau   peak 9.10 A"
                    elif cmd.startswith("strobe cal"):
                        state["sweep_calls"] += 1
                        solved_a = float(cmd.split()[-1])
                        state["cal_target_a"] = solved_a
                        state["cal_live_armed"] = True
                        out = (
                            f"SOLVED: level 420 (41.02 %) for {solved_a:.1f} A.\n"
                            f"  confirmation mean {solved_a:.3f} A over 3 pulses: every pulse within 5 % -- PASS\n"
                            "  Gate left at level 420.\n"
                            "  Session cap: level 445 (43.46 %).\n"
                        )
                    else:
                        out = "OK"
                    return {"ok": True, "data": {"status": 0, "outcome": "done", "complete": True, "flags": 0, "output": out}}
                if op == "handover_live_session":
                    return {"ok": True, "data": {"live_session_armed": True, "beam_duty_pct": 25, "proven_level": 420, "session_cap_level": 445}}
                return {"ok": False, "error": "UNKNOWN_OP"}

            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof),
                "PITRAC_V4_MARKER_FILE": str(marker),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                try:
                    srv.v2_board_manager = V2BoardManager(rpc_fn=rpc_fn)
                    srv.strobe_calibration_manager.is_strobe_safe = lambda: {"safe": True, "reason": "ok"}
                    srv.pitrac_manager.get_status = lambda: {"is_running": False}
                    srv.pitrac_manager.stop = AsyncMock(return_value={"status": "stopped"})
                    srv.pitrac_manager.start = AsyncMock(return_value={"status": "started"})
                    client = TestClient(srv.app)

                    # 1) ROI_HEIGHT=1000 default -> recommended & effective piv_period_us = 8350 (~119.8 fps)
                    g0 = client.get("/api/v2/session/config").json()["data"]
                    self.assertEqual(g0["roi_height"], 1000)
                    self.assertIsNone(g0["piv_period_us"])
                    self.assertEqual(g0["recommended_piv_period_us"], 8350)
                    self.assertEqual(g0["effective_piv_period_us"], 8350)
                    self.assertAlmostEqual(g0["effective_fps"], 119.8, places=1)
                    self.assertAlmostEqual(g0["beam_path_mm"], 38.0, places=2)
                    self.assertAlmostEqual(g0["target_a"], 9.0, places=1)

                    # 2) Explicit override persistence & bounds validation
                    for bad in (
                        {"mode": "dry", "piv_period_us": 4499},
                        {"mode": "dry", "piv_period_us": 25001},
                        {"mode": "dry", "piv_period_us": True},
                        {"mode": "dry", "beam_path_mm": 0.0},
                        {"mode": "dry", "beam_path_mm": 1000.5},
                        {"mode": "dry", "target_a": 1.9},
                        {"mode": "dry", "target_a": 9.1},
                    ):
                        self.assertEqual(client.post("/api/v2/session/config", json=bad).status_code, 400, bad)

                    p1 = client.post(
                        "/api/v2/session/config",
                        json={"mode": "dry", "piv_period_us": 7550, "beam_path_mm": 40.5, "target_a": 9.0},
                    )
                    self.assertEqual(p1.status_code, 200, p1.text)
                    d1 = p1.json()["data"]
                    self.assertEqual(d1["piv_period_us"], 7550)
                    self.assertEqual(d1["effective_piv_period_us"], 7550)
                    self.assertAlmostEqual(d1["beam_path_mm"], 40.5, places=2)
                    self.assertEqual(state["timing_syncs"][-1]["piv_period_us"], 7550)
                    self.assertAlmostEqual(state["timing_syncs"][-1]["beam_path_mm"], 40.5, places=2)

                    # Clearing piv_period_us to null restores ROI default (8350)
                    p2 = client.post("/api/v2/session/config", json={"mode": "dry", "piv_period_us": None})
                    self.assertEqual(p2.status_code, 200)
                    self.assertIsNone(p2.json()["data"]["piv_period_us"])
                    self.assertEqual(p2.json()["data"]["effective_piv_period_us"], 8350)

                    # 3) live-session/arm reuses valid in-RAM strobe cal when matching target_a & force_recalibrate=False
                    shutter = {"exposure_mode": "outdoor", "outdoor_hold_us": 170, "outdoor_max_hold0_us": 1350}
                    for key, value in shutter.items():
                        self.assertTrue(srv.config_manager.set_config(f"gs_config.board_v4.session.{key}", value)[0])
                    r_reuse = client.post(
                        "/api/v2/board/live-session/arm",
                        json={
                            "confirm_live_cal": True,
                            "confirm_continuous_live": True,
                            "target_amps": 9.0,
                            "beam_duty_pct": 25,
                            "beam_path_mm": 40.5,
                        },
                    )
                    self.assertEqual(r_reuse.status_code, 200, r_reuse.text)
                    dr = r_reuse.json()["data"]
                    self.assertTrue(dr["cal_reused"])
                    self.assertEqual({k: state["reuse_params"][k] for k in shutter}, shutter)
                    self.assertEqual(dr["effective_piv_period_us"], 8350)
                    self.assertAlmostEqual(dr["beam_path_mm"], 40.5, places=2)
                    self.assertEqual(state["sweep_calls"], 0)
                    self.assertEqual(state["reuse_calls"], 1)

                    # 4) force_recalibrate=True skips reuse and runs full calibration sweep
                    r_force = client.post(
                        "/api/v2/board/live-session/arm",
                        json={
                            "confirm_live_cal": True,
                            "confirm_continuous_live": True,
                            "force_recalibrate": True,
                            "target_amps": 9.0,
                            "beam_duty_pct": 25,
                        },
                    )
                    self.assertEqual(r_force.status_code, 200, r_force.text)
                    self.assertFalse(r_force.json()["data"]["cal_reused"])
                    self.assertEqual({k: state["timing_syncs"][-1][k] for k in shutter}, shutter)
                    self.assertEqual(state["sweep_calls"], 1)
                    self.assertEqual(state["reuse_calls"], 1)

                    # 5) Changed target_a (8.0 vs 9.0) triggers fresh calibration sweep & persists target_a=8.0
                    r_chg = client.post(
                        "/api/v2/board/live-session/arm",
                        json={
                            "confirm_live_cal": True,
                            "confirm_continuous_live": True,
                            "target_amps": 8.0,
                            "beam_duty_pct": 25,
                        },
                    )
                    self.assertEqual(r_chg.status_code, 200, r_chg.text)
                    self.assertFalse(r_chg.json()["data"]["cal_reused"])
                    self.assertEqual(state["sweep_calls"], 2)
                    self.assertAlmostEqual(srv.config_manager.get_config("gs_config.board_v4.session.target_a"), 8.0, places=1)

                    # 6) Backend continues requiring literal confirm_live_cal=true & confirm_continuous_live=true
                    for bad_conf in (
                        {"confirm_live_cal": False, "confirm_continuous_live": True},
                        {"confirm_live_cal": True, "confirm_continuous_live": False},
                        {"confirm_live_cal": "true", "confirm_continuous_live": True},
                    ):
                        r_bad = client.post("/api/v2/board/live-session/arm", json=bad_conf)
                        self.assertEqual(r_bad.status_code, 400, bad_conf)
                        self.assertEqual(r_bad.json()["error"], "CONFIRMATION_REQUIRED")
                    # A stale daemon might return a valid solve and no shutter receipt,
                    # or report a different hold. Neither may start LM.
                    for receipt in (None, {**shutter, "synced": True, "skipped": False, "outdoor_hold_us": 120}):
                        stale_reuse = {"ok": True, "data": {
                            "reused": True, "live_session_armed": True, "beam_duty_pct": 25,
                            "exposure_sync": receipt,
                        }}
                        with patch.object(srv.v2_board_manager, "try_reuse_live_session", return_value=stale_reuse):
                            before = srv.pitrac_manager.start.await_count
                            failed = client.post("/api/v2/board/live-session/arm", json={
                                "confirm_live_cal": True, "confirm_continuous_live": True,
                            })
                            self.assertEqual(failed.json()["error"], "OPTICAL_TIMING_SYNC_FAILED")
                            self.assertTrue(failed.json()["disarmed"])
                            self.assertEqual(srv.pitrac_manager.start.await_count, before)
                finally:
                    srv.db.close()

    def test_v186_play_mode_internal_session_mode_and_exposure_mode_routes(self) -> None:
        """SW v1.86: /api/internal/session-mode, /api/v2/board/play-mode, /api/v2/board/exposure-mode (1.86 + 1.85)."""
        import os
        from unittest.mock import patch
        from fastapi.testclient import TestClient
        import server as server_module
        from db.database import Database as DbCls
        from config_manager import ConfigurationManager

        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            prof = root / "hardware-profile.conf"
            marker = root / "v4-provisioned"
            db_path = root / "v4_v186.db"
            prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
            marker.write_text("1\n", encoding="utf-8")
            db_init = DbCls(db_path)
            ConfigurationManager(db_init).set_config("gs_config.strobing.kConnectionBoardVersion", "4")
            db_init.close()
            env = {
                "PITRAC_HARDWARE_PROFILE_FILE": str(prof),
                "PITRAC_V4_MARKER_FILE": str(marker),
                "TESTING": "true",
                "PITRAC_OPERATOR_TOKEN_FILE": str(root / "missing_op.token"),
                "PITRAC_INTERNAL_TOKEN_FILE": str(root / "missing_int.token"),
            }
            with (
                patch.dict(os.environ, env, clear=False),
                patch.object(server_module, "DB_PATH", db_path),
                patch.object(server_module, "IMAGES_DIR", root / "images"),
            ):
                srv = server_module.PiTracServer()
                fake_board_state = {
                    "supports_outdoor_shutter": True,
                    "exposure_mode": "indoor",
                    "outdoor_hold_us": 120,
                    "outdoor_max_hold0_us": 1500,
                    "shot_gain": 8,
                    "lm_running": False,
                }

                def fake_set_exposure_mode(
                    *,
                    exposure_mode="indoor",
                    outdoor_hold_us=None,
                    outdoor_max_hold0_us=None,
                    shot_gain=None,
                ):
                    if not fake_board_state["supports_outdoor_shutter"] and exposure_mode == "outdoor":
                        return {
                            "ok": False,
                            "error": "CAPABILITY_UNAVAILABLE",
                            "message": "Outdoor shutter mode requires FW 1.86+",
                        }
                    fake_board_state["exposure_mode"] = exposure_mode
                    if outdoor_hold_us is not None:
                        fake_board_state["outdoor_hold_us"] = outdoor_hold_us
                    if outdoor_max_hold0_us is not None:
                        fake_board_state["outdoor_max_hold0_us"] = outdoor_max_hold0_us
                    if shot_gain is not None:
                        fake_board_state["shot_gain"] = shot_gain
                    return {
                        "ok": True,
                        "data": {
                            "exposure_mode": fake_board_state["exposure_mode"],
                            "outdoor_hold_us": fake_board_state["outdoor_hold_us"],
                            "outdoor_max_hold0_us": fake_board_state["outdoor_max_hold0_us"],
                            "shot_gain": fake_board_state["shot_gain"],
                            "supports_outdoor_shutter": fake_board_state["supports_outdoor_shutter"],
                            "skipped": not fake_board_state["supports_outdoor_shutter"],
                            "changed": fake_board_state["supports_outdoor_shutter"],
                        },
                    }

                def fake_get_status():
                    return {
                        "reachable": True,
                        "stale": False,
                        "power_state": "RUNNING",
                        "fault": "none",
                        "fault_code": 0,
                        "exposure_mode": fake_board_state["exposure_mode"],
                        "outdoor_hold_us": fake_board_state["outdoor_hold_us"],
                        "outdoor_max_hold0_us": fake_board_state["outdoor_max_hold0_us"],
                        "supports_outdoor_shutter": fake_board_state["supports_outdoor_shutter"],
                        "shot_gain": fake_board_state["shot_gain"],
                        "gates": {"can_arm_dry": True, "can_arm_live": True, "reconcile_required": False},
                    }

                srv.v2_board_manager.set_exposure_mode = fake_set_exposure_mode
                srv.v2_board_manager.get_status = fake_get_status
                srv.pitrac_manager.get_status = lambda: {"is_running": fake_board_state["lm_running"]}

                client = TestClient(srv.app)
                try:
                    # 1) Default play_mode=auto maps sim_club=None -> full_swing, "putter" -> putt, "driver" -> full_swing
                    r0 = client.get("/api/internal/session-mode")
                    self.assertEqual(r0.status_code, 200)
                    self.assertEqual(r0.json(), {"play_mode": "auto", "sim_club": None, "effective_mode": "full_swing"})

                    srv.sim_manager.set_club("sim-gspro", "putter")
                    r_pt = client.get("/api/internal/session-mode")
                    self.assertEqual(r_pt.json(), {"play_mode": "auto", "sim_club": "putter", "effective_mode": "putt"})
                    # Reflected live in /api/v2/board/status too
                    st_pt = client.get("/api/v2/board/status").json()
                    self.assertEqual(st_pt["effective_mode"], "putt")
                    self.assertEqual(st_pt["sim_club"], "putter")

                    # Explicit full_swing overrides GSPro putter
                    r_fs = client.post("/api/v2/board/play-mode", json={"play_mode": "full_swing"})
                    self.assertEqual(r_fs.status_code, 200)
                    self.assertEqual(r_fs.json()["data"]["effective_mode"], "full_swing")
                    self.assertEqual(client.get("/api/internal/session-mode").json()["effective_mode"], "full_swing")

                    # Explicit putt overrides driver
                    srv.sim_manager.set_club("sim-gspro", "driver")
                    r_pm = client.post("/api/v2/board/play-mode", json={"play_mode": "putt"})
                    self.assertEqual(r_pm.status_code, 200)
                    self.assertEqual(r_pm.json()["data"]["effective_mode"], "putt")
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.play_mode"), "putt")
                    # Invalid play_mode rejected 400
                    self.assertEqual(client.post("/api/v2/board/play-mode", json={"play_mode": "chip"}).status_code, 400)

                    # 2) Exposure Mode & Shot Gain on FW 1.86 -> persists into gs_config for pitrac-lm (/api/internal/config)
                    fake_board_state["lm_running"] = True
                    r_exp = client.post(
                        "/api/v2/board/exposure-mode",
                        json={"exposure_mode": "outdoor", "outdoor_hold_us": 160, "shot_gain": 4},
                    )
                    self.assertEqual(r_exp.status_code, 200, r_exp.text)
                    ed = r_exp.json()["data"]
                    self.assertEqual(ed["exposure_mode"], "outdoor")
                    self.assertEqual(ed["outdoor_hold_us"], 160)
                    self.assertEqual(ed["shot_gain"], 4)
                    self.assertTrue(ed["lm_restart_required"])
                    icfg = client.get("/api/internal/config").json()
                    self.assertEqual(icfg["gs_config"]["board_v4"]["session"]["shot_analogue_gain"], 4)
                    self.assertEqual(icfg["gs_config"]["board_v4"]["session"]["exposure_mode"], "outdoor")

                    # Default 8x gain in Outdoor mode
                    r_g8 = client.post("/api/v2/board/exposure-mode", json={"exposure_mode": "outdoor", "shot_gain": 8})
                    self.assertEqual(r_g8.status_code, 200)
                    self.assertEqual(r_g8.json()["data"]["shot_gain"], 8)

                    # Validation errors return 400
                    self.assertEqual(client.post("/api/v2/board/exposure-mode", json={"exposure_mode": "sunny"}).status_code, 400)
                    self.assertEqual(client.post("/api/v2/board/exposure-mode", json={"exposure_mode": "outdoor", "outdoor_hold_us": 90}).status_code, 400)
                    self.assertEqual(client.post("/api/v2/board/exposure-mode", json={"exposure_mode": "indoor", "shot_gain": 6}).status_code, 400)

                    # 3) Graceful FW 1.85 compatibility: Indoor succeeds skipped=True; Outdoor returns CAPABILITY_UNAVAILABLE
                    fake_board_state["supports_outdoor_shutter"] = False
                    r_in85 = client.post("/api/v2/board/exposure-mode", json={"exposure_mode": "indoor", "shot_gain": 8})
                    self.assertEqual(r_in85.status_code, 200)
                    self.assertTrue(r_in85.json()["data"]["skipped"])
                    r_out85 = client.post("/api/v2/board/exposure-mode", json={"exposure_mode": "outdoor", "outdoor_hold_us": 120})
                    self.assertEqual(r_out85.status_code, 200)
                    self.assertFalse(r_out85.json()["ok"])
                    self.assertEqual(r_out85.json()["error"], "CAPABILITY_UNAVAILABLE")
                    # Persisted indoor mode NOT overwritten on refusal!
                    self.assertEqual(srv.config_manager.get_config("gs_config.board_v4.session.exposure_mode"), "indoor")

                    # 4) shot_admission validates new optional putt metrology fields (v_first_image_mps, v_impact_mps, putt_roll_spin_ratio)
                    from shot_admission import validate_board_v4_hit_body, InvalidShotPayloadError
                    valid_putt = {
                        "event_key": "putt:1",
                        "trigger_kind": "DETECTED",
                        "strobe_mode": "LIVE",
                        "reconstruction_mode": "STEREO",
                        "trajectory_model": "MAT_ROLLING",
                        "speed_mps": 2.10,
                        "v_first_image_mps": 2.02,
                        "v_impact_mps": 2.10,
                        "putt_roll_spin_ratio": 0.96,
                        "launch_angle": 0.0,
                        "side_angle": 0.4,
                    }
                    validate_board_v4_hit_body(valid_putt)
                    with self.assertRaises(InvalidShotPayloadError):
                        validate_board_v4_hit_body(dict(valid_putt, v_impact_mps=float("nan")))
                finally:
                    client.close()
                    srv.db.close()


if __name__ == "__main__":
    unittest.main()
