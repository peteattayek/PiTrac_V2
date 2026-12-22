# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Focused Wave 2 regression tests covering W2-1, W2-2, W2-4, W2-5, W2-6, and W2-7."""

from __future__ import annotations

import asyncio
import hashlib
import io
import json
from pathlib import Path
from unittest.mock import AsyncMock, MagicMock, Mock, patch

import pytest
from fastapi.testclient import TestClient

import server as server_module
from config_manager import ConfigurationManager
from db.database import Database
from db.repositories import (
    SessionRepository,
    ShotRepository,
    SimDeliveryLedgerRepository,
    SimulatorRepository,
)
from hardware_profile import HardwareProfileError, resolve_runtime_hardware_profile
from models import ShotData
from shot_admission import admit_and_dispatch_hit
from sim_interface import SEND_NOT_SENT, STATUS_CONNECTED, SendOutcome
from sim_manager import SimManager
from sims.e6_sim import E6Sim
from sims.gspro_sim import GSProSim
from sims.ogs_sim import OGSSim
from strobe_calibration_manager import StrobeCalibrationManager
from testing_tools_manager import TestingToolsManager as _ToolsManager
from v2_board_manager import V2BoardManager
from v2_calibration_importer import (
    CalibrationValidationError,
    import_v2_intrinsics_through_config,
    import_v2_stereo_through_config,
    is_v2_stereo_bound_to_active_mono,
)
from v2_camera_manager import V2CameraManager, _parse_peak_amps, _parse_plateau_amps


def _make_v4_server(monkeypatch, tmp_path, *, operator_token: str = "", internal_token: str = "", testing: str = "true"):
    tmp_path.mkdir(parents=True, exist_ok=True)
    prof = tmp_path / "hardware-profile.conf"
    marker = tmp_path / "v4-provisioned"
    prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
    marker.write_text("1\n", encoding="utf-8")

    monkeypatch.setenv("PITRAC_HARDWARE_PROFILE_FILE", str(prof))
    monkeypatch.setenv("PITRAC_V4_MARKER_FILE", str(marker))
    monkeypatch.setenv("TESTING", testing)
    if operator_token:
        monkeypatch.setenv("PITRAC_OPERATOR_TOKEN", operator_token)
    else:
        monkeypatch.delenv("PITRAC_OPERATOR_TOKEN", raising=False)
    if internal_token:
        monkeypatch.setenv("PITRAC_INTERNAL_TOKEN", internal_token)
    else:
        monkeypatch.delenv("PITRAC_INTERNAL_TOKEN", raising=False)
    monkeypatch.setenv("PITRAC_OPERATOR_TOKEN_FILE", str(tmp_path / "missing_op.token"))
    monkeypatch.setenv("PITRAC_INTERNAL_TOKEN_FILE", str(tmp_path / "missing_int.token"))
    monkeypatch.delenv("PITRAC_REQUIRE_OPERATOR_AUTH", raising=False)

    monkeypatch.setattr(server_module, "DB_PATH", tmp_path / "v4_test.db")
    monkeypatch.setattr(server_module, "IMAGES_DIR", tmp_path / "images")

    # Pre-seed board version 4 in DB so resolve_runtime_hardware_profile cross-checks cleanly
    db_init = Database(tmp_path / "v4_test.db")
    cfg_init = ConfigurationManager(db_init)
    cfg_init.set_config("gs_config.strobing.kConnectionBoardVersion", "4")
    db_init.close()

    return server_module.PiTracServer()


def _valid_mono(role: str, *, i2c_bus: int = 10, rms_px: float = 0.25):
    return {
        "status": "validated",
        "camera_role": role,
        "image_size": [1600, 1400],
        "camera_matrix": [[2380.0, 0.0, 800.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]],
        "dist_coeffs": [-0.08, 0.02, 0.0, 0.0, 0.0],
        "holdout_validation": {"pose_disjoint": True, "rms_px": rms_px},
        "physical_witness": {
            "i2c_bus": i2c_bus,
            "module_id": f"mira220-{role.lower()}",
            "lens_id": "6mm-f14",
            "focus_mark": "F2",
        },
    }


def _valid_stereo(c0=None, c1=None):
    out = {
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
    if isinstance(c0, dict):
        if c0.get("calibration_revision"):
            out["cam0_calibration_revision"] = c0["calibration_revision"]
        if isinstance(c0.get("physical_witness"), dict):
            out["cam0_witness"] = dict(c0["physical_witness"])
    if isinstance(c1, dict):
        if c1.get("calibration_revision"):
            out["cam1_calibration_revision"] = c1["calibration_revision"]
        if isinstance(c1.get("physical_witness"), dict):
            out["cam1_witness"] = dict(c1["physical_witness"])
    return out


# ---------------------------------------------------------------------------
# W2-1 & W2-5: Verified disarm, arm timeout disarm, plateau regex, guided cal & flash
# ---------------------------------------------------------------------------


def test_w2_1_and_w2_5_guided_cal_disarm_refused_and_arm_timeout():
    # 1) Refused `strobe live off` MUST downgrade ok -> False and set disarmed=False
    gate_state = {"pct": 0}

    def rpc_refuse_disarm(req):
        op = req["op"]
        if op == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "l-1"}}
        if op == "release_lease":
            return {"ok": True}
        if op == "run_supervised_cli":
            cmd = req["params"]["command"]
            if cmd == "beam off":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "beam off\n"}}
            if cmd == "adc 0 4096":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}}
            if cmd == "strobe live off":
                return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "REFUSED: stuck\n"}}
            if cmd.startswith("strobe gate "):
                gate_state["pct"] = int(cmd.split()[2])
                return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "ok\n"}}
            if cmd == "strobe pulse 20":
                amps = 0.0 if gate_state["pct"] < 30 else 3.5
                out = "no current pulse\n" if amps == 0.0 else f"  {amps:.3f} A plateau, peak {amps + 0.4:.3f} A\n"
                return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": out}}
            if cmd.startswith("strobe cal "):
                return {
                    "ok": True,
                    "data": {
                        "complete": True, "status": 0,
                        "outcome": "done",
                        "output": (
                            "SOLVED: level 437 (42.68 %, TP3 nominal 5.29 V) for 9.00 A.\n"
                            "  confirmation mean 8.99 A (-0.1 %) over 3 pulses: every pulse within 5 % -- PASS\n"
                        ),
                    },
                }
            return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "ok\n"}}
        return {"ok": False}

    mgr = V2BoardManager(rpc_fn=rpc_refuse_disarm)
    res = mgr.run_guided_strobe_calibration(confirm_live_cal=True, target_amps=9.0, step_pause_sec=0.0)
    assert res["ok"] is False
    assert res["error"] == "DISARM_UNVERIFIED"
    assert res["disarmed"] is False

    # 2) Timeout during `strobe live on confirm` MUST STILL attempt `strobe live off`!
    seen_cmds = []

    def rpc_timeout_on_arm(req):
        op = req["op"]
        if op == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "l-2"}}
        if op == "release_lease":
            return {"ok": True}
        if op == "run_supervised_cli":
            cmd = req["params"]["command"]
            seen_cmds.append(cmd)
            if cmd == "beam off":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "beam off\n"}}
            if cmd == "adc 0 4096":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}}
            if cmd == "strobe live off":
                return {"ok": True, "data": {"disarmed": True}}
            if cmd == "strobe live on confirm":
                raise TimeoutError("UART read timed out")
            return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "live mode OFF\n"}}
        return {"ok": False}

    mgr2 = V2BoardManager(rpc_fn=rpc_timeout_on_arm)
    r_to = mgr2.run_guided_strobe_calibration(confirm_live_cal=True, target_amps=9.0, step_pause_sec=0.0)
    assert r_to["ok"] is False
    assert "strobe live off" in seen_cmds
    assert r_to["disarmed"] is True


def test_w2_5_guided_cal_30pct_after_pulse_load_proof_target_min_and_unsolved():
    # 1) target_amps < 2.0 rejected; non-boolean confirm_live_cal rejected
    mgr_noop = V2BoardManager(rpc_fn=lambda _req: {"ok": True})
    assert mgr_noop.run_guided_strobe_calibration(confirm_live_cal="true")["error"] == "CONFIRMATION_REQUIRED"
    assert mgr_noop.run_guided_strobe_calibration(confirm_live_cal=True, target_amps=1.5)["error"] == "INVALID_TARGET_AMPS"

    # 2) LED turns on ONLY at 30% (0 A at 27%) -> 30% MUST be pulsed before open-load check!
    #    Also tests that unsolved `strobe cal` returns ok=False (CAL_NOT_SOLVED)!
    gate_state = {"pct": 0}
    gate_reqs = []

    def rpc_turn_on_at_30(req):
        op = req["op"]
        if op == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "l-30"}}
        if op == "release_lease":
            return {"ok": True}
        if op == "run_supervised_cli":
            cmd = req["params"]["command"]
            if cmd == "beam off":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "beam off\n"}}
            if cmd == "adc 0 4096":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}}
            if cmd == "strobe live off":
                return {"ok": True, "data": {"disarmed": True}}
            if cmd.startswith("strobe gate "):
                gate_reqs.append(dict(req["params"]))
                gate_state["pct"] = int(cmd.split()[2])
                return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "ok\n"}}
            if cmd == "strobe pulse 20":
                if gate_state["pct"] < 30:
                    return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "no current pulse\n"}}
                return {
                    "ok": True,
                    "data": {"complete": True, "status": 0, "outcome": "done", "output": "  2.400 A plateau, peak 2.800 A\n"},
                }
            if cmd.startswith("strobe cal "):
                return {
                    "ok": True,
                    "data": {"complete": True, "status": 0, "outcome": "done", "output": "CAL FAILED: did not converge\n"},
                }
            return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "ok\n"}}
        return {"ok": False}

    mgr30 = V2BoardManager(rpc_fn=rpc_turn_on_at_30)
    r30 = mgr30.run_guided_strobe_calibration(
        confirm_live_cal=True, target_amps=9.0, max_staircase_pct=33, step_pause_sec=0.0
    )
    # 30% gate request must NOT have passed pre-pulse gate_percent=30 / measured_peak_amps=0.0
    gate_30_req = next(g for g in gate_reqs if g["command"] == "strobe gate 30")
    assert "gate_percent" not in gate_30_req
    # 33% gate request passed post-30%-pulse amps=2.4
    gate_33_req = next(g for g in gate_reqs if g["command"] == "strobe gate 33")
    assert gate_33_req["gate_percent"] == 30.0
    assert gate_33_req["measured_peak_amps"] == 2.4
    # Unsolved strobe cal MUST NOT return ok=True!
    assert r30["ok"] is False
    assert r30["error"] == "CAL_NOT_SOLVED"
    assert r30["disarmed"] is True

    # 3) max_staircase_pct=24 with 0 A everywhere MUST fail NO_LOAD_PROOF before `strobe cal`
    cal_called = []

    def rpc_zero_under_30(req):
        op = req["op"]
        if op == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "l-nl"}}
        if op == "release_lease":
            return {"ok": True}
        if op == "run_supervised_cli":
            cmd = req["params"]["command"]
            if cmd == "beam off":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "beam off\n"}}
            if cmd == "adc 0 4096":
                return {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}}
            if cmd == "strobe live off":
                return {"ok": True, "data": {"disarmed": True}}
            if cmd.startswith("strobe cal "):
                cal_called.append(cmd)
            if cmd == "strobe pulse 20":
                return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "no current pulse\n"}}
            return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "ok\n"}}
        return {"ok": False}

    mgr_nl = V2BoardManager(rpc_fn=rpc_zero_under_30)
    r_nl = mgr_nl.run_guided_strobe_calibration(
        confirm_live_cal=True, target_amps=5.0, max_staircase_pct=24, step_pause_sec=0.0
    )
    assert r_nl["ok"] is False
    assert r_nl["error"] == "NO_LOAD_PROOF"
    assert cal_called == []


def test_w2_5_plateau_regex_and_guarded_flash_clean_pulse_requirement(tmp_path):
    # Plateau must be parsed distinctly from peak (never returning peak as plateau!)
    sample = "  3.450 A plateau, peak 5.910 A, measured charge 0.120 mC, within limits"
    assert _parse_plateau_amps(sample) == pytest.approx(3.450)
    assert _parse_peak_amps(sample) == pytest.approx(5.910)
    assert _parse_plateau_amps("peak 5.910 A only, no settled plateau") is None
    assert _parse_plateau_amps("strobe: no current pulse detected") == 0.0

    # Unclean/refused flash pulse ticket MUST NOT return ok=True ("Flash OK")!
    def rpc_bad_flash_pulse(req):
        op = req["op"]
        if op == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "l-fl"}}
        if op == "release_lease":
            return {"ok": True}
        if op == "run_supervised_cli":
            cmd = req["params"]["command"]
            if cmd == "strobe live off":
                return {"ok": True, "data": {"disarmed": True}}
            if cmd == "strobe pulse 20":
                return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "  3.800 A plateau, peak 4.100 A\n"}}
            if cmd == "strobe pulse 50":
                return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "FIRED -- ADC0 readback unusable\n"}}
            return {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "ok\n"}}
        return {"ok": False}

    board_mgr = V2BoardManager(rpc_fn=rpc_bad_flash_pulse)

    def fake_flash_capture(fire_pulse_fn, _req):
        fire_pulse_fn()
        return {
            "ok": True,
            "data": {
                "cam0": {"path": str(tmp_path / "c0.jpg"), "mean": 100.0},
                "cam1": {"path": str(tmp_path / "c1.jpg"), "mean": 100.0},
            },
        }

    cam_mgr = V2CameraManager(images_dir=str(tmp_path), flash_capture_fn=fake_flash_capture)
    # Non-boolean confirm rejected
    assert cam_mgr.capture_guarded_flash_snapshot(board_mgr, confirm_live_flash="false")["error"] == "CONFIRMATION_REQUIRED"

    res = cam_mgr.capture_guarded_flash_snapshot(
        board_mgr, confirm_live_flash=True, target_amps=3.5, pulse_us=50, step_pause_sec=0.0
    )
    assert res["ok"] is False
    assert res["error"] == "FLASH_PULSE_FAILED"
    assert res["disarmed"] is True


def test_w2_5_legacy_v3_refinement_hard_cap_and_decremented_dac_verification():
    # 1) HARD_CAP_CURRENT enforced during Phase 3 refinement
    mgr = StrobeCalibrationManager(Mock())
    mgr._spi_dac = MagicMock()
    mgr._spi_adc = MagicMock()
    mgr._spi_adc.xfer2.return_value = [0x00, 0x00, 0x00]
    mgr._diag_pin = MagicMock()
    mgr._find_dac_start = lambda: (50, 7.0)
    cur_dac = [50]
    mgr._set_dac = lambda v: cur_dac.__setitem__(0, v)
    mgr.get_ldo_voltage = lambda: 7.0
    phase3_hit = [False]

    def current_fn():
        if cur_dac[0] <= 25:
            return 10.5  # crosses 10A target -> final_dac = 26
        if cur_dac[0] == 26:
            if not phase3_hit[0]:
                phase3_hit[0] = True
                return 9.5  # Phase 2 sweep at 26
            return 13.5  # Phase 3 spike > HARD_CAP_CURRENT (12.0 A)!
        return 5.0

    mgr.get_led_current = current_fn
    with patch("strobe_calibration_manager.time.sleep"):
        ok, dac, _ = mgr._calibrate(10.0)
    assert ok is False and dac == -1

    # 2) Phase 3 LDO < LDO_MIN_V decrements DAC and MUST re-verify the decremented DAC instead of breaking!
    mgr2 = StrobeCalibrationManager(Mock())
    mgr2._spi_dac = MagicMock()
    mgr2._spi_adc = MagicMock()
    mgr2._spi_adc.xfer2.return_value = [0x00, 0x00, 0x00]
    mgr2._diag_pin = MagicMock()
    mgr2._find_dac_start = lambda: (30, 7.0)
    dac_history = []
    cur2 = [30]

    def set_dac2(v):
        cur2[0] = v
        dac_history.append(v)

    mgr2._set_dac = set_dac2
    # Sweep crosses target at 25 -> Phase 3 starts at 26 -> LDO dips at 26 -> decrements to 25 ->
    # At 25 current is 12.8 A (> HARD_CAP_CURRENT) -> MUST abort rather than saving unverified 25!
    ldo_calls_26 = [0]

    def ldo2():
        if cur2[0] == 26:
            ldo_calls_26[0] += 1
            return 7.0 if ldo_calls_26[0] == 1 else 4.0  # OK during sweep, dips in Phase 3
        return 7.0

    def cur_fn2():
        if cur2[0] == 25 and ldo_calls_26[0] >= 2:
            return 12.8  # Excessive current at decremented DAC 25!
        return 10.5 if cur2[0] <= 25 else 9.0

    mgr2.get_ldo_voltage = ldo2
    mgr2.get_led_current = cur_fn2
    with patch("strobe_calibration_manager.time.sleep"):
        ok2, dac2, _ = mgr2._calibrate(10.0)
    assert ok2 is False and dac2 == -1
    assert dac_history[-1] == 25  # Actually applied and measured 25 instead of blindly saving it!


# ---------------------------------------------------------------------------
# W2-2: Auth/CSRF, internal isolation, typed diag, OTA SHA binding & safe uploads
# ---------------------------------------------------------------------------


def test_w2_2_auth_csrf_internal_isolation_typed_diag_and_uploads(monkeypatch, tmp_path):
    srv = _make_v4_server(
        monkeypatch,
        tmp_path,
        operator_token="pin-987654",
        internal_token="int-secret-42",
        testing="true",
    )
    board_calls = []

    def fake_board_rpc(req):
        board_calls.append(req)
        op = req["op"]
        if op == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "lease-w2"}}
        if op == "release_lease":
            return {"ok": True}
        if op == "run_diagnostic":
            return {"ok": True, "data": {"status": 0, "outcome": "done", "ident": "1:1", "output": "id ok\n"}}
        if op == "read_idle_diagnostic":
            if req["params"]["diagnostic"] == "beam":
                return {"ok": False, "error": "LEASE_BUSY", "message": "LM owns the board"}
            return {"ok": True, "data": {"output": "shot cfg : hand=RH mode=lut mic=off path=40.79 mm\n"}}
        if op == "ota_preflight":
            return {"ok": True, "data": {"sha256": req["params"]["expected_sha256"].upper(), "resolved_path": req["params"]["image_path"]}}
        if op == "ota_apply":
            return {"ok": True, "data": {"status": "ACCEPTED"}}
        if op == "ota_abort":
            return {"ok": True, "data": {"aborted": True, "upd_state": "idle"}}
        return {"ok": True, "data": {"reachable": True}}

    srv.v2_board_manager = V2BoardManager(rpc_fn=fake_board_rpc)
    client = TestClient(srv.app)
    auth_hdr = {"X-PiTrac-Token": "pin-987654", "Origin": "http://testserver"}

    # 1) Operator token required on mutating routes; 401 without token
    assert client.get("/api/auth/status").json() == {"auth_required": True, "configured": True}
    assert client.post("/api/v2/board/reconcile").status_code == 401
    assert client.post("/api/v2/board/reconcile", headers={"X-PiTrac-Token": "wrong"}).status_code == 401
    assert client.post("/api/auth/verify", headers=auth_hdr).status_code == 415
    assert client.post("/api/auth/verify", json={}, headers={"X-PiTrac-Token": "pin-987654"}).status_code == 403
    assert client.post("/api/auth/verify", json={}, headers=auth_hdr).status_code == 200
    assert client.post("/api/auth/verify", json={}, headers={**auth_hdr, "Origin":"https://testserver"}).status_code == 403
    for path in ("/api/strobe-calibration/dac-start", "/api/strobe-calibration/diagnostics", "/api/pico/rms-stream"):
        assert client.get(path).status_code == 401

    # 2) CSRF Origin / Sec-Fetch-Site / Content-Type guards enforced
    assert client.post(
        "/api/v2/board/reconcile",
        headers={**auth_hdr, "Origin": "https://evil.example"},
    ).status_code == 403
    assert client.post(
        "/api/v2/board/reconcile",
        headers={**auth_hdr, "Sec-Fetch-Site": "cross-site"},
    ).status_code == 403
    assert client.post(
        "/api/v2/board/reconcile",
        headers={**auth_hdr, "Content-Type": "application/x-www-form-urlencoded"},
        content=b"a=1",
    ).status_code == 415

    # 3) Free-form /api/v2/board/supervised-cal CLI pass-through removed (403); typed diagnostic works
    r_free = client.post(
        "/api/v2/board/supervised-cal",
        headers=auth_hdr,
        json={"command": "strobe live on confirm"},
    )
    assert r_free.status_code == 403
    assert r_free.json()["error"] == "FREEFORM_CLI_REMOVED"

    r_diag = client.post("/api/v2/board/diagnostic", headers=auth_hdr, json={"diagnostic": "id"})
    assert r_diag.status_code == 200 and r_diag.json()["ok"] is True
    r_bad_diag = client.post("/api/v2/board/diagnostic", headers=auth_hdr, json={"diagnostic": "forceoff"})
    assert r_bad_diag.status_code == 400

    board_calls.clear()
    diag = "/api/v2/board/diagnostic"
    assert client.post(diag, json={"diagnostic": "shot_cfg"}).status_code == 401
    assert client.post(diag, headers=auth_hdr, json={"diagnostic": "shot cfg hand lh"}).status_code == 400
    cfg = client.post(diag, headers=auth_hdr, json={"diagnostic": "shot_cfg"}).json()
    assert cfg["ok"] and "path=40.79 mm" in cfg["data"]["output"]
    busy = client.post(diag, headers=auth_hdr, json={"diagnostic": "beam"}).json()
    assert not busy["ok"] and busy["error"] == "LEASE_BUSY"
    assert board_calls == [
        {"op": "read_idle_diagnostic", "params": {"diagnostic": "shot_cfg"}},
        {"op": "read_idle_diagnostic", "params": {"diagnostic": "beam"}},
    ]

    # 4) Strict literal JSON boolean enforcement on strobe-cal & ota/abort
    r_str_cal = client.post(
        "/api/v2/board/strobe-cal", headers=auth_hdr, json={"confirm_live_cal": "false", "target_amps": 9.0}
    )
    assert r_str_cal.json()["ok"] is False and r_str_cal.json()["error"] == "CONFIRMATION_REQUIRED"

    # 5) OTA apply bound to preflighted SHA-256 + literal confirm_ota_apply
    img_sha = "A" * 64
    r_no_pf = client.post(
        "/api/v2/board/ota/apply",
        headers=auth_hdr,
        json={"image_path": "/var/lib/pitrac/ota_images/fw.bin", "expected_sha256": img_sha, "confirm_sha256": img_sha, "confirm_ota_apply": True},
    )
    assert r_no_pf.json()["ok"] is False and r_no_pf.json()["error"] == "PREFLIGHT_APPROVAL_REQUIRED"

    r_pf = client.post(
        "/api/v2/board/ota/preflight",
        headers=auth_hdr,
        json={"image_path": "/var/lib/pitrac/ota_images/fw.bin", "expected_sha256": img_sha, "allow_non_newer": False},
    )
    assert r_pf.json()["ok"] is True and r_pf.json()["data"]["approval_sha256"] == img_sha

    r_wrong_sha = client.post(
        "/api/v2/board/ota/apply",
        headers=auth_hdr,
        json={"image_path": "/var/lib/pitrac/ota_images/fw.bin", "expected_sha256": img_sha, "confirm_sha256": "B" * 64, "confirm_ota_apply": True},
    )
    assert r_wrong_sha.json()["ok"] is False and r_wrong_sha.json()["error"] == "APPROVAL_SHA_MISMATCH"

    r_apply_ok = client.post(
        "/api/v2/board/ota/apply",
        headers=auth_hdr,
        json={"image_path": "/var/lib/pitrac/ota_images/fw.bin", "expected_sha256": img_sha, "confirm_sha256": img_sha, "confirm_ota_apply": True},
    )
    assert r_apply_ok.json()["ok"] is True

    # Guarded ota/abort
    assert client.post("/api/v2/board/ota/abort", headers=auth_hdr, json={"confirm_abort": "true"}).json()["ok"] is False
    assert client.post("/api/v2/board/ota/abort", headers=auth_hdr, json={"confirm_abort": True}).json()["ok"] is True

    # 6) Streamed OTA upload accepts > 512 KiB up to 1,016 KiB, rejects > 1,016 KiB with 413, and wrong Content-Type with 415
    assert client.post(
        "/api/v2/board/ota/upload",
        headers={**auth_hdr, "Content-Type": "text/plain"},
        content=b"abc",
    ).status_code == 415
    r_mid_up = client.post(
        "/api/v2/board/ota/upload",
        headers={**auth_hdr, "Content-Type": "application/octet-stream", "X-Firmware-Filename": "mid600k.bin"},
        content=b"\x00" * (600 * 1024),
    )
    assert r_mid_up.status_code == 200
    assert client.post(
        "/api/v2/board/ota/upload",
        headers={**auth_hdr, "Content-Type": "application/octet-stream", "X-Firmware-Filename": "big.bin"},
        content=b"\x00" * (1016 * 1024 + 10),
    ).status_code == 413

    # 7) upload_test_image: generates server-side filename (no traversal) & validates actual image bytes
    with patch("pathlib.Path.home", return_value=tmp_path):
        r_fake_img = client.post(
            "/api/testing/upload-image",
            headers=auth_hdr,
            files={"file": ("../../etc/passwd.png", b"not actually an image", "image/png")},
        )
        assert r_fake_img.status_code == 400

        # Real 2x2 PNG with traversal attempt in client filename
        from PIL import Image

        buf = io.BytesIO()
        Image.new("RGB", (4, 4), color=(128, 64, 32)).save(buf, format="PNG")
        r_real_img = client.post(
            "/api/testing/upload-image",
            headers=auth_hdr,
            files={"file": ("../../evil_traversal.png", buf.getvalue(), "image/png")},
        )
        assert r_real_img.status_code == 200
        j = r_real_img.json()
        assert j["status"] == "success"
        assert ".." not in j["filename"] and "/" not in j["filename"] and "\\" not in j["filename"]
        saved_p = Path(j["path"]).resolve()
        assert saved_p.is_relative_to((tmp_path / "LM_Shares/TestImages").resolve())
        assert saved_p.exists()

    # 8) /api/internal/* rejects missing/wrong internal token & X-Forwarded-For
    assert client.get("/api/internal/config").status_code == 403
    assert client.get("/api/internal/config", headers={"X-PiTrac-Internal-Token": "wrong"}).status_code == 403
    assert client.get(
        "/api/internal/config",
        headers={"X-PiTrac-Internal-Token": "int-secret-42", "X-Forwarded-For": "100.108.88.1"},
    ).status_code == 403
    assert client.get("/api/internal/config", headers={"X-PiTrac-Internal-Token": "int-secret-42"}).status_code == 200

    # Remote non-loopback client IP MUST be rejected on /api/internal/* even with valid internal token!
    import httpx

    async def _check_remote_ip():
        async with httpx.AsyncClient(
            transport=httpx.ASGITransport(app=srv.app, client=("100.108.88.50", 54321)),
            base_url="http://testserver",
        ) as remote_c:
            r_rem = await remote_c.get("/api/internal/config", headers={"X-PiTrac-Internal-Token": "int-secret-42"})
            assert r_rem.status_code == 403
            assert r_rem.json()["error"] == "INTERNAL_LOOPBACK_ONLY"
        async with httpx.AsyncClient(
            transport=httpx.ASGITransport(app=srv.app, client=("127.0.0.1", 54322)),
            base_url="http://testserver",
        ) as local_c:
            r_loc = await local_c.get("/api/internal/config", headers={"X-PiTrac-Internal-Token": "int-secret-42"})
            assert r_loc.status_code == 200

    asyncio.run(_check_remote_ip())

    # 9) Production fail-closed when TESTING != true and no operator token configured
    srv_prod = _make_v4_server(monkeypatch, tmp_path / "prod", operator_token="", testing="false")
    c_prod = TestClient(srv_prod.app)
    r_unconf = c_prod.post("/api/v2/board/reconcile")
    assert r_unconf.status_code == 503
    assert r_unconf.json()["error"] == "OPERATOR_AUTH_NOT_CONFIGURED"

    # 10) /board-v4 page actually renders board_v4.js script tag (extra_scripts block fix!)
    page = client.get("/board-v4")
    assert page.status_code == 200
    assert "/static/js/board_v4.js" in page.text


# ---------------------------------------------------------------------------
# W2-6: Calibration cascade, bulk-import validation, hardware-profile fail-closed,
#       reset_all() preservation, no fabricated witness, Board v4 legacy blocking
# ---------------------------------------------------------------------------


def test_w2_6_calibration_cascade_validation_bulk_import_and_witness(tmp_path):
    db = Database(tmp_path / "cal.db")
    cfg = ConfigurationManager(db)
    try:
        # 1) Reject negative RMS, non-boolean pose_disjoint, non-finite / out-of-bounds principal point
        for bad in (
            dict(_valid_mono("CAM0"), holdout_validation={"pose_disjoint": True, "rms_px": -0.01}),
            dict(_valid_mono("CAM0"), holdout_validation={"pose_disjoint": "true", "rms_px": 0.2}),
            dict(_valid_mono("CAM0"), holdout_validation={"pose_disjoint": 1, "rms_px": 0.2}),
            dict(_valid_mono("CAM0"), camera_matrix=[[2380.0, 0.0, float("nan")], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]]),
            dict(_valid_mono("CAM0"), camera_matrix=[[2380.0, 0.0, -5.0], [0.0, 2380.0, 700.0], [0.0, 0.0, 1.0]]),
        ):
            with pytest.raises(CalibrationValidationError):
                import_v2_intrinsics_through_config(cfg, "CAM0", bad)

        # 2) Valid mono + stereo binds stereo to BOTH mono revisions
        c0 = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", i2c_bus=10))
        c1 = import_v2_intrinsics_through_config(cfg, "CAM1", _valid_mono("CAM1", i2c_bus=11))
        st = import_v2_stereo_through_config(cfg, _valid_stereo(c0, c1))
        assert st["cam0_calibration_revision"] == c0["calibration_revision"]
        assert st["cam1_calibration_revision"] == c1["calibration_revision"]
        assert is_v2_stereo_bound_to_active_mono(c0, c1, st) is True

        # Exported revision IDs cannot authenticate different matrix contents.
        from v2_calibration_importer import validate_v2_calibration_tree_for_bulk_import
        tree = {"cam0": {"intrinsics": c0}, "cam1": {"intrinsics": c1}, "stereo": st}
        assert "stereo" in validate_v2_calibration_tree_for_bulk_import(tree, {})
        from copy import deepcopy
        edited = deepcopy(tree)
        edited["cam0"]["intrinsics"]["camera_matrix"][0][0] += 4.0
        assert "stereo" not in validate_v2_calibration_tree_for_bulk_import(edited, {})

        # 3) Updating CAM0 mono intrinsics ATOMICALLY invalidates dependent stereo calibration!
        c0_new = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", i2c_bus=10, rms_px=0.22))
        assert c0_new["calibration_revision"] != c0["calibration_revision"]
        st_after = cfg.get_config("gs_config.board_v4.calibration.stereo")
        assert st_after["status"] == "invalidated"
        assert is_v2_stereo_bound_to_active_mono(c0_new, c1, st_after) is False

        # 4) Bulk import_config rejects unvalidated/bad Board v4 calibration records AND user_settings smuggling
        bad_export = {
            "user_settings": {
                "gs_config": {
                    "board_v4": {
                        "calibration": {"cam0": {"intrinsics": _valid_mono("CAM0")}},
                    }
                }
            },
            "calibration_data": {
                "gs_config": {
                    "board_v4": {
                        "calibration": {
                            "cam0": {"intrinsics": dict(_valid_mono("CAM0"), status="fitted")},
                            "stereo": _valid_stereo(),
                        }
                    }
                }
            },
        }
        ok, _msg, skipped = cfg.import_config(bad_export)
        assert ok is True
        assert "gs_config.board_v4.calibration" in skipped
        assert "gs_config.board_v4.calibration.cam0.intrinsics" in skipped
        assert "gs_config.board_v4.calibration.stereo" in skipped
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics") is None

        # 5) solve_and_import_raw12 refuses to fabricate physical witness when camd discovery fails
        cam_mgr = V2CameraManager(
            charuco_dir=str(tmp_path / "charuco"),
            images_dir=str(tmp_path / "images"),
            rpc_fn=lambda _req: {"ok": False, "error": "DISCOVERY_FAILED", "message": "no sensors"},
        )
        res_solve = cam_mgr.solve_and_import_raw12(cfg)
        assert res_solve["ok"] is False
        assert res_solve["error"] == "PHYSICAL_WITNESS_UNAVAILABLE"
    finally:
        db.close()


def test_w2_6_same_timestamp_mono_reimport_produces_distinct_revisions_and_invalidates_stereo(monkeypatch, tmp_path):
    """Deterministic fixed-clock test (F2): imports in the same wall-clock second never collide."""
    from datetime import datetime, timezone
    import v2_calibration_importer as importer

    pinned = datetime(2026, 12, 5, 17, 0, 0, tzinfo=timezone.utc)

    class _PinnedDatetime:
        @classmethod
        def now(cls, tz=None):
            return pinned if tz is not None else pinned.replace(tzinfo=None)

    monkeypatch.setattr(importer, "datetime", _PinnedDatetime)

    db = Database(tmp_path / "same_ts.db")
    try:
        cfg = ConfigurationManager(db)
        c0 = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", i2c_bus=10, rms_px=0.25))
        c1 = import_v2_intrinsics_through_config(cfg, "CAM1", _valid_mono("CAM1", i2c_bus=11, rms_px=0.25))
        st = import_v2_stereo_through_config(cfg, _valid_stereo(c0, c1))
        assert c0["imported_at"] == "2026-12-05T17:00:00+00:00"
        assert is_v2_stereo_bound_to_active_mono(c0, c1, st) is True

        # Re-importing CAM0 with rms_px=0.22 at the EXACT same wall-clock timestamp MUST
        # mint a distinct revision and atomically invalidate dependent stereo!
        c0_rms22 = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", i2c_bus=10, rms_px=0.22))
        assert c0_rms22["imported_at"] == "2026-12-05T17:00:00+00:00"
        assert c0_rms22["calibration_revision"] != c0["calibration_revision"]
        st_after = cfg.get_config("gs_config.board_v4.calibration.stereo")
        assert st_after["status"] == "invalidated"
        assert is_v2_stereo_bound_to_active_mono(c0_rms22, c1, st_after) is False

        # Even repeating identical parameters at the exact same timestamp mints a fresh revision.
        c0_repeat = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", i2c_bus=10, rms_px=0.22))
        assert c0_repeat["calibration_revision"] != c0_rms22["calibration_revision"]

        # Export/restore with preserve_revision=True preserves binding AND catches RMS tampering!
        st2 = import_v2_stereo_through_config(cfg, _valid_stereo(c0_repeat, c1))
        tree = {"cam0": {"intrinsics": c0_repeat}, "cam1": {"intrinsics": c1}, "stereo": st2}
        restored = importer.validate_v2_calibration_tree_for_bulk_import(tree, {})
        assert restored is not None and "stereo" in restored
        assert restored["cam0"]["intrinsics"]["calibration_revision"] == c0_repeat["calibration_revision"]

        from copy import deepcopy
        tampered = deepcopy(tree)
        tampered["cam0"]["intrinsics"]["holdout_rms_px"] = 0.19
        tampered_res = importer.validate_v2_calibration_tree_for_bulk_import(tampered, {})
        assert tampered_res is not None and "stereo" not in tampered_res
    finally:
        db.close()


def test_pre_nonce_stereo_survives_upgrade_and_backup_restore(tmp_path):
    from copy import deepcopy
    from v2_calibration_importer import validate_v2_calibration_tree_for_bulk_import

    # Known on-disk revisions from before import_id (role, K, dist, witness, imported_at).
    tree = {}
    for role, bus, revision in (
        ("CAM0", 10, "380259b33f3911dda124b2c9"),
        ("CAM1", 11, "36ec24fbf5c543b8ca2b0c75"),
    ):
        record = _valid_mono(role, i2c_bus=bus)
        del record["holdout_validation"]
        record.update(pose_disjoint=True, holdout_rms_px=0.25, source_sha256="",
                      imported_at="2026-12-05T17:00:00+00:00", calibration_revision=revision)
        tree[role.lower()] = {"intrinsics": record}
    tree["stereo"] = _valid_stereo(tree["cam0"]["intrinsics"], tree["cam1"]["intrinsics"])

    # The effective view validates stored records on read, even without a bulk restore.
    db = Database(tmp_path / "pre_nonce.db")
    try:
        cfg = ConfigurationManager(db)
        prefix = "gs_config.board_v4.calibration."
        ok, detail = cfg.set_calibration_batch({
            prefix + "cam0.intrinsics": tree["cam0"]["intrinsics"],
            prefix + "cam1.intrinsics": tree["cam1"]["intrinsics"],
            prefix + "stereo": tree["stereo"],
        })
        assert ok, detail
        assert cfg.get_config(prefix + "stereo")["status"] == "validated"
    finally:
        db.close()

    for _ in range(2):  # the serialized result must remain restorable on the next pass
        skipped = {}
        tree = validate_v2_calibration_tree_for_bulk_import(tree, skipped)
        assert tree and not skipped
        c0, c1 = tree["cam0"]["intrinsics"], tree["cam1"]["intrinsics"]
        assert c0["calibration_revision"] == "380259b33f3911dda124b2c9"
        assert c1["calibration_revision"] == "36ec24fbf5c543b8ca2b0c75"
        assert is_v2_stereo_bound_to_active_mono(c0, c1, tree["stereo"])

    # Do not trust a stale legacy revision even when it is the only content binding.
    edited = deepcopy(tree)
    edited["cam0"]["intrinsics"]["camera_matrix"][0][0] += 4.0
    edited["stereo"].pop("cam0_intrinsics_sha256", None)
    assert "stereo" not in validate_v2_calibration_tree_for_bulk_import(edited, {})


def test_w2_6_hardware_profile_contradictions_reset_all_and_legacy_routes_blocked(monkeypatch, tmp_path):
    prof = tmp_path / "hardware-profile.conf"
    marker = tmp_path / "v4-provisioned"

    # 1) Marker exists + hardware-profile.conf says legacy -> FAIL CLOSED!
    prof.write_text("HARDWARE_PROFILE=legacy\nBOARD_VERSION=3\n", encoding="utf-8")
    marker.write_text("1\n", encoding="utf-8")
    with pytest.raises(HardwareProfileError):
        resolve_runtime_hardware_profile(None, profile_path=prof, v4_marker_path=marker)

    # 2) Contradictory config aliases (strobing=4 vs modes=3) -> FAIL CLOSED!
    class _Cfg:
        def __init__(self, d):
            self.d = d

        def get_config(self, k=None):
            return self.d.get(k)

    prof.write_text("HARDWARE_PROFILE=board_v4\nBOARD_VERSION=4\nV2_POWER_CONTRACT=1\n", encoding="utf-8")
    with pytest.raises(HardwareProfileError):
        resolve_runtime_hardware_profile(
            _Cfg(
                {
                    "gs_config.strobing.kConnectionBoardVersion": "4",
                    "gs_config.modes.kConnectionBoardVersion": "3",
                }
            ),
            profile_path=prof,
            v4_marker_path=marker,
        )

    # 3) reset_all() preserves provisioned Board v4 identity so next boot stays valid!
    srv = _make_v4_server(monkeypatch, tmp_path / "srv")
    srv.config_manager.set_config("gs_config.cameras.kCamera1Gain", "2.5")
    ok, _ = srv.config_manager.reset_all()
    assert ok is True
    assert str(srv.config_manager.get_config("gs_config.strobing.kConnectionBoardVersion")) == "4"
    # Mutating board version away from 4 on Board v4 is refused
    ok_mut, _msg, _ = srv.config_manager.set_config("gs_config.strobing.kConnectionBoardVersion", "3")
    assert ok_mut is False

    # 4) Board v4 blocks legacy distortion feeds, check_ball_location, and /api/pico/*
    client = TestClient(srv.app)
    assert client.post("/api/calibration/ball-location/camera1").status_code == 400
    assert client.post("/api/calibration/distortion/camera1", json={}).status_code == 400
    assert client.get("/api/pico/status").status_code == 400
    assert client.post("/api/pico/selftest").status_code == 400
    assert client.post("/api/pico/config", json={"armed": True}).status_code == 400
    assert client.get("/api/pico/rms-stream").status_code == 400
    assert client.post("/api/pico/flash-bundled").status_code == 400
    assert client.get("/api/strobe-calibration/diagnostics").status_code == 400

    with client.websocket_connect("/ws/distortion-feed") as ws:
        msg = ws.receive_json()
        assert "disabled on Board v4" in msg["error"]
    with client.websocket_connect("/ws/undistort-preview") as ws:
        msg = ws.receive_json()
        assert "disabled on Board v4" in msg["error"]


# ---------------------------------------------------------------------------
# W2-7: Simulators (null-spin withhold, unarmed E6), surrogate IDs, atomic session,
#       history null validity, PENDING recovery, tombstone preservation, RAW12 atomic
# ---------------------------------------------------------------------------


@pytest.mark.asyncio
async def test_w2_7_simulators_null_spin_withheld_and_unarmed_e6_never_sent(tmp_path):
    db = Database(tmp_path / "sim_w27.db")
    try:
        session_repo = SessionRepository(db)
        shot_repo = ShotRepository(db)
        ledger_repo = SimDeliveryLedgerRepository(db)
        sim_repo = SimulatorRepository(db)
        sim_mgr = SimManager(sim_repo)

        gspro = GSProSim("127.0.0.1", 921)
        gspro._status = STATUS_CONNECTED
        gspro.send_shot = AsyncMock(return_value=SendOutcome("sent"))

        ogs = OGSSim("127.0.0.1", 3111)
        ogs._status = STATUS_CONNECTED
        ogs.send_shot = AsyncMock(return_value=SendOutcome("sent"))

        e6 = E6Sim("127.0.0.1", 2483)
        e6._status = STATUS_CONNECTED
        e6.armed = False  # Unarmed E6!

        # 1) Direct E6Sim.send_shot while unarmed returns explicit SEND_NOT_SENT
        direct = await e6.send_shot(ShotData(speed=100.0, launch_angle=12.0, side_angle=0.0, back_spin=2500, side_spin=0))
        assert isinstance(direct, SendOutcome) and direct.status == SEND_NOT_SENT

        # 2) Null-spin shot is cleanly WITHHELD before dispatch (never TypeError -> UNKNOWN)
        sim_mgr._sims = {"gspro": gspro, "ogs": ogs, "e6": e6}
        null_spin_body = {
            "event_key": "evt-null-spin",
            "result_type": 7,
            "speed_mps": 55.0,
            "launch_angle": 13.0,
            "side_angle": -1.5,
            "back_spin": None,
            "side_spin": None,
            "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": False},
        }
        r_ns = await admit_and_dispatch_hit(
            body=null_spin_body,
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        assert r_ns["admitted"] is True
        gspro.send_shot.assert_not_called()
        ogs.send_shot.assert_not_called()
        rows_ns = {r["simulator_id"]: r for r in ledger_repo.list_for_event("evt-null-spin")}
        assert rows_ns["gspro"]["state"] == "WITHHELD"
        assert rows_ns["ogs"]["state"] == "WITHHELD"
        assert rows_ns["e6"]["state"] == "WITHHELD"

        # 3) Full-metric shot with unarmed E6 -> E6 is WITHHELD (never SENT!), even if armed flips right before dispatch
        full_body = {
            "event_key": "evt-unarmed-e6",
            "result_type": 7,
            "speed_mps": 60.0,
            "launch_angle": 12.0,
            "side_angle": 0.5,
            "back_spin": 2600,
            "side_spin": -100,
            "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
        }
        # Simulate E6 disarming between admission and dispatch
        e6.armed = True
        orig_send = e6.send_shot

        async def disarm_then_send(shot):
            e6.armed = False
            return await orig_send(shot)

        e6.send_shot = disarm_then_send
        await admit_and_dispatch_hit(
            body=full_body,
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        rows_e6 = {r["simulator_id"]: r for r in ledger_repo.list_for_event("evt-unarmed-e6")}
        assert rows_e6["gspro"]["state"] == "SENT"
        assert rows_e6["e6"]["state"] == "WITHHELD"
    finally:
        db.close()


@pytest.mark.asyncio
async def test_w2_7_surrogate_ids_history_nulls_tombstone_and_pending_recovery(tmp_path):
    db = Database(tmp_path / "adm_w27.db")
    try:
        session_repo = SessionRepository(db)
        shot_repo = ShotRepository(db)
        ledger_repo = SimDeliveryLedgerRepository(db)
        sim_mgr = SimManager(SimulatorRepository(db))

        # 1) Two shots WITHOUT shot_id / event_key in the same millisecond get distinct event_keys & surrogate IDs
        b_anon = {"result_type": 7, "speed_mps": 50.0, "launch_angle": 12.0, "side_angle": 0.0, "back_spin": 2500, "side_spin": 0}
        a1 = await admit_and_dispatch_hit(
            body=b_anon, result_type_str="Hit", session_repo=session_repo, shot_repo=shot_repo, ledger_repo=ledger_repo, sim_manager=sim_mgr
        )
        a2 = await admit_and_dispatch_hit(
            body=b_anon, result_type_str="Hit", session_repo=session_repo, shot_repo=shot_repo, ledger_repo=ledger_repo, sim_manager=sim_mgr
        )
        assert a1["admitted"] is True and a2["admitted"] is True
        assert a1["event_key"] != a2["event_key"]
        assert a1["shot_data"].shot_id != a2["shot_data"].shot_id

        # 2) Two distinct event_keys sharing a client shot_id=42 do NOT collide via INSERT OR IGNORE
        c1 = await admit_and_dispatch_hit(
            body={**b_anon, "shot_id": 42, "event_key": "sess1:seq1"},
            result_type_str="Hit", session_repo=session_repo, shot_repo=shot_repo, ledger_repo=ledger_repo, sim_manager=sim_mgr,
        )
        c2 = await admit_and_dispatch_hit(
            body={**b_anon, "shot_id": 42, "event_key": "sess2:seq1"},
            result_type_str="Hit", session_repo=session_repo, shot_repo=shot_repo, ledger_repo=ledger_repo, sim_manager=sim_mgr,
        )
        assert c1["admitted"] is True and c2["admitted"] is True
        assert c1["shot_data"].shot_id == 42
        assert c2["shot_data"].shot_id != 42

        # 3) History reads join shot_events so UNAVAILABLE metrics stay None (null), while genuine 0.0 stays 0.0!
        m_res = await admit_and_dispatch_hit(
            body={
                "event_key": "evt-null-history",
                "result_type": 7,
                "speed_mps": 45.0,
                "launch_angle": 0.0,  # genuine 0.0!
                "side_angle": 0.0,    # unavailable!
                "back_spin": None,
                "side_spin": None,
                "metric_validity": {"speed": True, "vla": True, "hla": False, "spin": False},
            },
            result_type_str="Hit", session_repo=session_repo, shot_repo=shot_repo, ledger_repo=ledger_repo, sim_manager=sim_mgr,
        )
        sid = m_res["shot_data"].shot_id
        loaded = shot_repo.get(sid)
        assert loaded["launch_angle"] == 0.0
        assert loaded["side_angle"] is None
        assert loaded["back_spin"] is None
        assert loaded["side_spin"] is None
        sess_id = loaded["session_id"]
        listed = {r["id"]: r for r in shot_repo.list_for_session(sess_id)}
        assert listed[sid]["side_angle"] is None and listed[sid]["back_spin"] is None

        # 4) Deleting the session preserves shot_events dedup tombstone -> retry is still rejected as duplicate!
        session_repo.delete(sess_id)
        retry = await admit_and_dispatch_hit(
            body={**b_anon, "event_key": "evt-null-history"},
            result_type_str="Hit", session_repo=session_repo, shot_repo=shot_repo, ledger_repo=ledger_repo, sim_manager=sim_mgr,
        )
        assert retry["admitted"] is False and retry["duplicate"] is True
        assert session_repo.list() == []  # Duplicate did NOT create a bogus empty session!

        # 5) Startup recovery handles BOTH DISPATCHING -> UNKNOWN and stranded PENDING -> WITHHELD
        s_new = session_repo.ensure_open("2026-12-04T12:00:00", 30)
        db.execute("INSERT INTO shots (id, session_id, created_at, result_type) VALUES (9001, ?, '2026-12-04T12:00:00', 'Hit')", (s_new,))
        db.execute("INSERT INTO shot_events (event_key, shot_id, created_at) VALUES ('strand-p', 9001, '2026-12-04T12:00:00')")
        db.execute(
            "INSERT INTO sim_delivery_ledger (event_key, simulator_id, shot_id, state, attempts, last_error, updated_at) "
            "VALUES ('strand-p', 'sim-1', 9001, 'PENDING', 0, '', '2026-12-04T12:00:00')"
        )
        db.execute(
            "INSERT INTO sim_delivery_ledger (event_key, simulator_id, shot_id, state, attempts, last_error, updated_at) "
            "VALUES ('strand-p', 'sim-2', 9001, 'DISPATCHING', 1, '', '2026-12-04T12:00:00')"
        )
        rec = ledger_repo.recover_stranded_on_startup()
        assert rec == {"dispatching_to_unknown": 1, "pending_to_withheld": 1}
        by_sim = {r["simulator_id"]: r["state"] for r in ledger_repo.list_for_event("strand-p")}
        assert by_sim == {"sim-1": "WITHHELD", "sim-2": "UNKNOWN"}
    finally:
        db.close()


def test_w2_7_raw12_atomic_indexing_and_world_overwrite_preservation(tmp_path):
    charuco_dir = tmp_path / "charuco_v4"
    # Pre-seed a gap (frame_0003.raw12 without 0001/0002) and an existing world pose
    (charuco_dir / "cam0").mkdir(parents=True)
    (charuco_dir / "cam1").mkdir(parents=True)
    (charuco_dir / "cam0" / "frame_0003.raw12").write_bytes(b"keep-3-c0")
    (charuco_dir / "cam1" / "frame_0003.raw12").write_bytes(b"keep-3-c1")
    (charuco_dir / "world" / "cam0").mkdir(parents=True)
    (charuco_dir / "world" / "cam1").mkdir(parents=True)
    (charuco_dir / "world" / "cam0" / "frame_0000.raw12").write_bytes(b"prior-world-c0")
    (charuco_dir / "world" / "cam1" / "frame_0000.raw12").write_bytes(b"prior-world-c1")

    mode = {"fail_half_world": False}

    def fake_camd(req):
        sdir = Path(req["session_dir"])
        idx = req["frame_index"]
        (sdir / "cam0").mkdir(parents=True, exist_ok=True)
        (sdir / "cam1").mkdir(parents=True, exist_ok=True)
        p0 = sdir / "cam0" / f"frame_{idx:04d}.raw12"
        p1 = sdir / "cam1" / f"frame_{idx:04d}.raw12"
        p0.write_bytes(b"new-c0")
        if not mode["fail_half_world"]:
            p1.write_bytes(b"new-c1")
        return {
            "ok": True,
            "data": {
                "frame_index": idx,
                "cam0": {"raw12_path": str(p0)},
                "cam1": {"raw12_path": str(p1)},
            },
        }

    cam = V2CameraManager(charuco_dir=str(charuco_dir), images_dir=str(tmp_path / "imgs"), rpc_fn=fake_camd)

    # 1) Next frame index MUST be 4 (max existing + 1), NEVER colliding with frame_0003!
    r = cam.capture_charuco_raw12_pair()
    assert r["ok"] is True
    assert r["data"]["frame_index"] == 4
    assert (charuco_dir / "cam0" / "frame_0003.raw12").read_bytes() == b"keep-3-c0"
    assert (charuco_dir / "cam0" / "frame_0004.raw12").read_bytes() == b"new-c0"

    import os
    if os.name == "posix":
        import stat
        def check_group_access(req):
            child = Path(req['session_dir']) / 'cam0'
            assert child.stat().st_mode & stat.S_IWGRP
            return fake_camd(req)
        cam._rpc_fn = check_group_access
    assert cam.capture_world_pose_raw12_pair()["ok"]
    assert (charuco_dir / "world/cam0/frame_0000.raw12").read_bytes() == b"new-c0"
    (charuco_dir / "world/cam0/frame_0000.raw12").write_bytes(b"prior-world-c0")
    (charuco_dir / "world/cam1/frame_0000.raw12").write_bytes(b"prior-world-c1")
    # 2) Half-failed world capture MUST preserve prior world pose untouched!
    mode["fail_half_world"] = True
    rw = cam.capture_world_pose_raw12_pair()
    assert rw["ok"] is False and rw["error"] == "INCOMPLETE_RAW12_PAIR"
    assert (charuco_dir / "world" / "cam0" / "frame_0000.raw12").read_bytes() == b"prior-world-c0"
    assert (charuco_dir / "world" / "cam1" / "frame_0000.raw12").read_bytes() == b"prior-world-c1"


@pytest.mark.asyncio
async def test_w2_7_testing_tools_bounded_post_terminate_wait_escalates_to_kill(tmp_path):
    cfg = MagicMock()
    cfg.get_config.return_value = {"gs_config": {"ipc_interface": {"kWebServerShareDirectory": "~/LM_Shares/Images/"}}}
    cfg.transient_overrides = {}
    with patch("testing_tools_manager.Path.home", return_value=tmp_path):
        mgr = _ToolsManager(cfg)

    mgr.tools["camera1_still"]["timeout"] = 0.01
    killed = asyncio.Event()
    proc = MagicMock(returncode=-9)
    proc.terminate = Mock()
    proc.kill = Mock(side_effect=killed.set)

    async def stubborn_communicate():
        # Ignores terminate, exits only after kill()
        await killed.wait()
        return b"", b"killed"

    proc.communicate = stubborn_communicate

    real_wait_for = asyncio.wait_for

    async def fast_wait_for(aw, timeout):
        return await real_wait_for(aw, min(timeout, 0.05))

    with patch("asyncio.create_subprocess_exec", return_value=proc), patch("asyncio.wait_for", side_effect=fast_wait_for):
        res = await mgr.run_tool("camera1_still")

    assert res["status"] == "timeout"
    proc.terminate.assert_called_once()
    proc.kill.assert_called_once()
    assert mgr.running_processes == {}


def test_review_disarm_and_flash_need_affirmative_evidence(tmp_path):
    from v2_board_manager import is_verified_disarm_response, _parse_strobe_cal_result
    assert not is_verified_disarm_response({"ok": True, "data": {"status": 0, "output": "ok"}})
    assert not V2BoardManager().run_guided_strobe_calibration()["disarmed"]
    assert not _parse_strobe_cal_result("SOLVED: level 3 (2.0 %)\nconfirmation mean 2.0 A")['solved']
    def rpc(req):
        if req['op'] == 'acquire_lease': return {'ok':True,'data':{'lease_id':'x'}}
        cmd = req['params'].get('command')
        if cmd == 'strobe live off': return {'ok':True,'data':{'disarmed':True}}
        return {'ok':True,'data':{'complete':cmd != 'strobe pulse 50','status':0,'outcome':'done','output':'3.8 A plateau, peak 4 A'}}
    def capture(fire, req):
        fire(); return {'ok':True,'data':{}}
    cam = V2CameraManager(images_dir=str(tmp_path),flash_capture_fn=capture)
    r = cam.capture_guarded_flash_snapshot(V2BoardManager(rpc_fn=rpc),confirm_live_flash=True,step_pause_sec=0)
    assert r['error'] == 'FLASH_PULSE_FAILED' and r['disarmed'] is True


def test_review_profile_refuses_fractional_or_mismatched_legacy(tmp_path):
    profile = tmp_path / 'hw'
    profile.write_text('HARDWARE_PROFILE=legacy\nBOARD_VERSION=3\n')
    for value in (3.5, 2):
        cfg = Mock(); cfg.get_config.side_effect = lambda k: value if k.endswith('strobing.kConnectionBoardVersion') else None
        with pytest.raises(HardwareProfileError):
            resolve_runtime_hardware_profile(cfg, profile_path=profile, v4_marker_path=tmp_path/'none')


def test_review_child_group_survives_leader_exit():
    import os
    from types import SimpleNamespace
    proc = SimpleNamespace(pid=76543)
    with patch.object(os, "name", "posix"), patch.object(os, "killpg", create=True) as signal_group:
        import signal
        with patch.object(signal, "SIGKILL", 9, create=True):
            _ToolsManager._signal_process_group(proc, kill=True)
    signal_group.assert_called_once_with(proc.pid, 9)


def test_review_low_ldo_must_not_decrement_under_excess_current():
    mgr = StrobeCalibrationManager(Mock())
    mgr._spi_dac = mgr._spi_adc = mgr._diag_pin = MagicMock()
    mgr._spi_adc.xfer2.return_value = [0, 0, 0]
    mgr._find_dac_start = lambda: (30, 7.0)
    mgr._set_dac = Mock()
    mgr.get_ldo_voltage = lambda: 4.0
    mgr.get_led_current = lambda: mgr.HARD_CAP_CURRENT + 0.5
    with patch("strobe_calibration_manager.time.sleep"):
        assert mgr._calibrate(10.0)[0] is False
    mgr._set_dac.assert_called_once_with(30)


def test_review_prehardware_policy_and_bounded_multipart(monkeypatch,tmp_path):
    srv = _make_v4_server(monkeypatch,tmp_path,operator_token="operator")
    client = TestClient(srv.app)
    assert client.post('/api/internal/shot-result',json={'result_type':7}).status_code == 422
    assert srv.session_repo.list() == []
    # Tighten the cap in the fixture instead of allocating a large upload.
    monkeypatch.setattr(server_module,'MAX_TEST_IMAGE_BYTES',8)
    resp = client.post('/api/testing/upload-image',headers={'X-PiTrac-Token':'operator','Origin':'http://testserver'},
                       files={'file':('image.bmp',bytes(65536+9),'image/bmp')})
    assert resp.status_code == 413


def test_flash_aborts_on_measured_overshoot_before_capture(tmp_path):
    def rpc(req):
        if req["op"] == "acquire_lease":
            return {"ok": True, "data": {"lease_id": "mock"}}
        if req["params"].get("command") == "strobe live off":
            return {"ok": True, "data": {"disarmed": True}}
        return {"ok": True, "data": {"complete": True, "outcome": "done", "status": 0,
                                     "output": "6.3 A plateau   peak 6.5 A"}}

    capture = Mock()
    camera = V2CameraManager(images_dir=str(tmp_path), flash_capture_fn=capture)
    result = camera.capture_guarded_flash_snapshot(V2BoardManager(rpc_fn=rpc), confirm_live_flash=True, step_pause_sec=0)
    assert result["error"] == "FLASH_CURRENT_CAP" and result["disarmed"] is True
    capture.assert_not_called()


def test_f4_guided_strobe_cal_aborts_before_arm_on_failed_prechecks():
    """F4: Failed, incomplete, or evidence-lacking beam off / ADC0 baseline MUST abort before any live arm."""
    cases = [
        (
            "beam_off_rpc_false",
            {"ok": False, "error": "BOARD_BUSY", "message": "beam off refused"},
            {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}},
            "beam_off",
        ),
        (
            "beam_off_incomplete_ticket",
            {"ok": True, "data": {"flags": 0, "complete": False, "status": 0, "outcome": "unknown", "output": "beam off\n"}},
            {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}},
            "beam_off",
        ),
        (
            "adc0_rpc_false",
            {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "beam off\n"}},
            {"ok": False, "error": "BOARD_REFUSED", "message": "adc refused"},
            "adc0_baseline",
        ),
        (
            "adc0_missing_measurement_evidence",
            {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "beam off\n"}},
            {"ok": True, "data": {"complete": True, "status": 0, "outcome": "done", "output": "ok\n"}},
            "adc0_baseline",
        ),
        (
            "adc0_incomplete_ticket",
            {"ok": True, "data": {"flags": 0, "complete": True, "status": 0, "outcome": "done", "output": "beam off\n"}},
            {"ok": True, "data": {"flags": 0, "complete": False, "status": 0, "outcome": "done", "output": "ch0 = 12  (0.0097 V at pin, n=4096)\n"}},
            "adc0_baseline",
        ),
    ]
    beam = {"flags": 0, "complete": True, "outcome": "done", "status": 0, "output": "beam off"}
    adc = dict(beam, output="ch0 = 12  (0.0097 V at pin, n=4096)")
    for field in ("outcome", "complete", "flags"):
        partial = dict(beam)
        partial.pop(field)
        cases.append(("missing_" + field, {"ok": True, "data": partial}, {"ok": True, "data": adc}, "beam_off"))
    for evidence in ("ok", "Use 'beam off' when finished"):
        cases.append((evidence, {"ok": True, "data": dict(beam, output=evidence)}, {"ok": True, "data": adc}, "beam_off"))
    for partial in (dict(adc, flags=4), dict(adc, flags=8), dict(adc, status=False),
                    dict(adc, output="ch0 = 12"), dict(adc, output="ch0 = 12  (0.0097 V at pin, n=1)")):
        cases.append(("unclean_adc", {"ok": True, "data": beam}, {"ok": True, "data": partial}, "adc0_baseline"))
    for name, beam_resp, adc_resp, expected_step in cases:
        seen_cmds = []
        seen_ops = []

        def rpc(req, _beam=beam_resp, _adc=adc_resp):
            op = req["op"]
            seen_ops.append(op)
            if op == "acquire_lease":
                return {"ok": True, "data": {"lease_id": f"lease-{name}"}}
            if op == "release_lease":
                return {"ok": True}
            if op == "run_supervised_cli":
                cmd = req["params"]["command"]
                seen_cmds.append(cmd)
                if cmd == "beam off":
                    return _beam
                if cmd == "adc 0 4096":
                    return _adc
                return {"ok": False, "error": "MUST_NOT_ARM"}
            return {"ok": False}

        mgr = V2BoardManager(rpc_fn=rpc)
        res = mgr.run_guided_strobe_calibration(confirm_live_cal=True, target_amps=9.0, step_pause_sec=0.0)
        assert res["ok"] is False, name
        assert res["error"] == "PRECHECK_FAILED", (name, res)
        assert res["step"] == expected_step, (name, res)
        assert res["disarmed"] is False, (name, res)
        assert "strobe live on confirm" not in seen_cmds, (name, seen_cmds)
        assert "release_lease" in seen_ops, (name, seen_ops)


def test_f5_bulk_import_rejects_flat_and_mixed_invalid_calibration_and_clears_stale_stereo(tmp_path):
    """F5: Flat key/value calibration import enforces identical validation to nested form and clears stale stereo."""
    from config_manager import _flatten

    db = Database(tmp_path / "f5_cal.db")
    try:
        cfg = ConfigurationManager(db=db)
        cfg.user_settings_path = tmp_path / "u.json"
        cfg.calibration_data_path = tmp_path / "c.json"

        # Seed valid CAM0, CAM1, and bound stereo first
        c0 = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", i2c_bus=10, rms_px=0.18))
        c1 = import_v2_intrinsics_through_config(cfg, "CAM1", _valid_mono("CAM1", i2c_bus=11, rms_px=0.20))
        st = import_v2_stereo_through_config(cfg, _valid_stereo(c0, c1))
        assert st["status"] == "validated"

        # Export valid calibration, flatten it, and tamper CAM0 holdout_rms_px to -0.25
        exported = cfg.export_config()
        cal_nested_bad = json.loads(json.dumps(exported["calibration_data"]))
        cal_nested_bad["gs_config"]["board_v4"]["calibration"]["cam0"]["intrinsics"]["holdout_rms_px"] = -0.25
        flat_bad_cal = _flatten(cal_nested_bad)
        assert "gs_config.board_v4.calibration.cam0.intrinsics.holdout_rms_px" in flat_bad_cal

        ok, _msg, skipped = cfg.import_config({"calibration_data": flat_bad_cal})
        assert ok is True
        assert "gs_config.board_v4.calibration.cam0.intrinsics" in skipped
        assert "gs_config.board_v4.calibration.stereo" in skipped
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics") is None
        assert cfg.get_config("gs_config.board_v4.calibration.stereo") is None
        assert cfg.get_config("gs_config.board_v4.calibration.cam1.intrinsics")["status"] == "validated"
        # Generated LM config must also not report validated CAM0 or stale stereo
        gen = cfg.build_generated_config()
        v4_gen = gen.get("gs_config", {}).get("board_v4", {}).get("calibration", {})
        assert "cam0" not in v4_gen
        assert "stereo" not in v4_gen

        # Flat v4 calibration keys smuggled inside user_settings MUST also be rejected
        ok_u, _msg_u, skipped_u = cfg.import_config({"user_settings": flat_bad_cal})
        assert ok_u is True
        assert "gs_config.board_v4.calibration" in skipped_u
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics") is None

        # Single-key set_config cannot bypass validated Board v4 calibration endpoints
        ok_set, msg_set, _ = cfg.set_config("gs_config.board_v4.calibration.cam0.intrinsics.status", "validated")
        assert ok_set is False
        assert "validated calibration" in msg_set.lower()

        # Replacing an ancestor is also a write to the reserved subtree.
        for key in ("gs_config.board_v4", "gs_config"):
            assert not cfg.set_config(key, {"calibration": {"cam0": {"intrinsics": c0}}})[0]
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics") is None

        # Valid flat-form calibration (valid CAM0 + CAM1 + bound stereo) still imports cleanly
        flat_good_cal = _flatten(exported["calibration_data"])
        ok_g, _msg_g, skipped_g = cfg.import_config({"calibration_data": flat_good_cal})
        assert ok_g is True
        assert skipped_g == {}
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics")["status"] == "validated"
        assert cfg.get_config("gs_config.board_v4.calibration.stereo")["status"] == "validated"
    finally:
        db.close()


@pytest.mark.asyncio
async def test_f6_missing_carry_stays_null_while_explicit_zero_stays_zero_and_schema6_upgrade(tmp_path):
    """F6: Board v4 omitted carry stays None across admission/detail/history; explicit carry=0.0 stays 0.0."""
    import sqlite3
    from db.database import MIGRATIONS_DIR

    db = Database(tmp_path / "f6_carry.db")
    try:
        session_repo = SessionRepository(db)
        shot_repo = ShotRepository(db)
        ledger_repo = SimDeliveryLedgerRepository(db)

        class _NoSim:
            def connected_targets_for_shot(self, _shot):
                return []

        # 1) Normal Board v4 payload: valid speed/angles, unavailable spin, NO carry key
        r_missing = await admit_and_dispatch_hit(
            body={
                "event_key": "v4-hit-no-carry",
                "shot_id": 501,
                "speed_mps": 45.0,
                "launch_angle": 14.2,
                "side_angle": -1.1,
                "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": False},
                "trigger_kind": "DETECTED",
                "strobe_mode": "LIVE",
                "reconstruction_mode": "STEREO_V4",
                "publish_eligible": True,
            },
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=_NoSim(),
            dispatch_inline=True,
        )
        # 2) Distinct hit with explicit measured carry=0.0
        r_zero = await admit_and_dispatch_hit(
            body={
                "event_key": "v4-hit-zero-carry",
                "shot_id": 502,
                "speed_mps": 45.0,
                "carry": 0.0,
                "launch_angle": 14.2,
                "side_angle": -1.1,
                "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": False},
                "trigger_kind": "DETECTED",
                "strobe_mode": "LIVE",
                "reconstruction_mode": "STEREO_V4",
                "publish_eligible": True,
            },
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=_NoSim(),
            dispatch_inline=True,
        )
        # 3) Explicit carry=0.0 but metric_validity.carry=False -> stays None
        r_invalid = await admit_and_dispatch_hit(
            body={
                "event_key": "v4-hit-invalid-carry",
                "shot_id": 503,
                "speed_mps": 45.0,
                "carry": 0.0,
                "launch_angle": 14.2,
                "side_angle": -1.1,
                "metric_validity": {"speed": True, "carry": False, "vla": True, "hla": True, "spin": False},
            },
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=_NoSim(),
            dispatch_inline=True,
        )

        # Display shots
        assert r_missing["shot_data"].carry is None
        assert r_missing["shot_data"].metric_validity["carry"] is False
        assert r_missing["shot_data"].back_spin is None
        assert r_zero["shot_data"].carry == 0.0
        assert r_zero["shot_data"].metric_validity["carry"] is True
        assert r_invalid["shot_data"].carry is None
        assert r_invalid["shot_data"].metric_validity["carry"] is False

        # Detail reads
        d_missing = shot_repo.get(r_missing["shot_data"].shot_id)
        d_zero = shot_repo.get(r_zero["shot_data"].shot_id)
        d_invalid = shot_repo.get(r_invalid["shot_data"].shot_id)
        assert d_missing["carry"] is None and d_missing["metric_validity"]["carry"] is False
        assert d_zero["carry"] == 0.0 and d_zero["metric_validity"]["carry"] is True
        assert d_invalid["carry"] is None and d_invalid["metric_validity"]["carry"] is False

        # Session history reads
        sessions = session_repo.list()
        assert len(sessions) == 1
        hist = {row["event_key"]: row for row in shot_repo.list_for_session(sessions[0]["id"])}
        assert hist["v4-hit-no-carry"]["carry"] is None
        assert hist["v4-hit-no-carry"]["metric_validity"]["carry"] is False
        assert hist["v4-hit-zero-carry"]["carry"] == 0.0
        assert hist["v4-hit-zero-carry"]["metric_validity"]["carry"] is True
        assert hist["v4-hit-invalid-carry"]["carry"] is None
    finally:
        db.close()

    # Schema 6 -> 7 upgrade preserves existing rows and supports explicit carry validity
    upg_path = tmp_path / "upgrade_6_to_7.db"
    conn = sqlite3.connect(upg_path)
    conn.execute("PRAGMA foreign_keys=ON")
    for script in sorted(MIGRATIONS_DIR.glob("*.sql"), key=lambda p: int(p.name.split("_")[0])):
        ver = int(script.name.split("_")[0])
        if ver <= 6:
            conn.executescript(script.read_text())
            conn.execute(f"PRAGMA user_version = {ver}")
    conn.execute("INSERT INTO sessions (id, started_at) VALUES (1, '2026-06-01T10:00:00')")
    conn.execute(
        "INSERT INTO shots (id, session_id, created_at, result_type, speed, carry) "
        "VALUES (601, 1, '2026-06-01T10:01:00', 'Hit', 100.0, 0.0)"
    )
    conn.execute(
        "INSERT INTO shots (id, session_id, created_at, result_type, speed, carry) "
        "VALUES (602, 1, '2026-06-01T10:02:00', 'Hit', 140.0, 182.5)"
    )
    conn.execute(
        "INSERT INTO shot_events (event_key, shot_id, speed_valid, speed_val, created_at) "
        "VALUES ('pre-v7-missing', 601, 1, 100.0, '2026-06-01T10:01:00')"
    )
    conn.execute(
        "INSERT INTO shot_events (event_key, shot_id, speed_valid, speed_val, created_at) "
        "VALUES ('pre-v7-measured', 602, 1, 140.0, '2026-06-01T10:02:00')"
    )
    conn.execute("INSERT INTO shots (id, session_id, created_at, result_type, carry) "
                 "VALUES (603, 1, '2026-06-01T10:03:00', 'Hit', 120.0)")
    conn.execute("INSERT INTO shot_events (event_key, shot_id, speed_valid, created_at) "
                 "VALUES ('pre-v7-carry-only', 603, 0, '2026-06-01T10:03:00')")
    conn.commit()
    conn.close()

    upgraded = Database(upg_path)
    try:
        assert upgraded.query("PRAGMA user_version")[0][0] == 8
        sr = ShotRepository(upgraded)
        assert sr.get(601)["carry"] is None
        assert sr.get(602)["carry"] == 182.5
        assert sr.get(603)["speed"] is None and sr.get(603)["carry"] == 120.0
        assert sr.get(603)["metric_validity"]["carry"] is True
    finally:
        upgraded.close()


def test_f7_calibrator_runs_via_subprocess_without_importing_gpl3_module(tmp_path):
    """F7: GPL-2.0-only web-server must never import GPL-3.0-or-later raw12_charuco_calibrator in-process."""
    import sys

    # Ensure clean module state before exercising mono & stereo solve paths
    sys.modules.pop("raw12_charuco_calibrator", None)
    assert "raw12_charuco_calibrator" not in sys.modules

    db = Database(tmp_path / "f7_cal.db")
    try:
        cfg = ConfigurationManager(db=db)
        cfg.user_settings_path = tmp_path / "u.json"
        cfg.calibration_data_path = tmp_path / "c.json"
        charuco_dir = tmp_path / "charuco"

        # 1) Failure path (mono): disconnected camera stub returns PHYSICAL_WITNESS_UNAVAILABLE
        #    and MUST NOT load raw12_charuco_calibrator into sys.modules!
        from v2_camera_manager import CamDaemonUnavailableError

        cam_disc = V2CameraManager(
            charuco_dir=str(charuco_dir),
            rpc_fn=lambda _req: (_ for _ in ()).throw(CamDaemonUnavailableError("camd offline")),
        )
        r_fail = cam_disc.solve_and_import_raw12(cfg)
        assert r_fail["ok"] is False
        assert r_fail["error"] == "PHYSICAL_WITNESS_UNAVAILABLE"
        assert "raw12_charuco_calibrator" not in sys.modules

        # 2) Failure path (stereo): missing intrinsics returns INTRINSICS_REQUIRED without importing
        r_st_fail = cam_disc.solve_and_import_stereo_and_world(cfg)
        assert r_st_fail["ok"] is False
        assert r_st_fail["error"] == "INTRINSICS_REQUIRED"
        assert "raw12_charuco_calibrator" not in sys.modules

        # 3) Success & fitted-rejection paths via standalone subprocess CLI boundary
        worker = tmp_path / "standalone_worker.py"
        worker.write_text(
            "import argparse, json, pathlib, sys\n"
            "ap = argparse.ArgumentParser()\n"
            "ap.add_argument('--stereo', action='store_true')\n"
            "ap.add_argument('--input-dir')\n"
            "ap.add_argument('--camera-role')\n"
            "ap.add_argument('--i2c-bus', type=int)\n"
            "ap.add_argument('--module-id')\n"
            "ap.add_argument('--lens-id')\n"
            "ap.add_argument('--focus-mark', default='')\n"
            "ap.add_argument('--cam0-dir')\n"
            "ap.add_argument('--cam1-dir')\n"
            "ap.add_argument('--world-cam0')\n"
            "ap.add_argument('--world-cam1')\n"
            "ap.add_argument('--cam0-intrinsics')\n"
            "ap.add_argument('--cam1-intrinsics')\n"
            "ap.add_argument('--board-placement', default='vertical_facing_lm')\n"
            "ap.add_argument('--output', required=True)\n"
            "args = ap.parse_args()\n"
            "out = pathlib.Path(args.output)\n"
            "if args.stereo:\n"
            "    assert pathlib.Path(args.world_cam0).is_file()\n"
            "    assert len(list(pathlib.Path(args.cam0_dir).glob('*.raw12'))) >= 9\n"
            "    assert len(list(pathlib.Path(args.cam1_dir).glob('*.raw12'))) >= 9\n"
            "    c0 = json.loads(pathlib.Path(args.cam0_intrinsics).read_text())\n"
            "    c1 = json.loads(pathlib.Path(args.cam1_intrinsics).read_text())\n"
            "    assert c0['camera_role'] == 'CAM0' and c1['camera_role'] == 'CAM1'\n"
            "    res = {\n"
            "        'status': 'validated',\n"
            "        'holdout_rms_px': 0.21,\n"
            "        'sampson_rms_px': 0.14,\n"
            "        'world_3d_rms_mm': 0.35,\n"
            "        'world_3d_max_mm': 0.60,\n"
            "        'stereo_holdout_validation': {'pose_disjoint': True, 'rms_px': 0.21, 'sampson_rms_px': 0.14},\n"
            "        'world_registration': {'world_3d_rms_mm': 0.35, 'world_3d_max_mm': 0.60, 'passed': True},\n"
            "        'cam0_calibration_revision': c0.get('calibration_revision'),\n"
            "        'cam1_calibration_revision': c1.get('calibration_revision'),\n"
            "        'cam0_witness': c0.get('physical_witness'),\n"
            "        'cam1_witness': c1.get('physical_witness'),\n"
            "        'board_placement': args.board_placement,\n"
            "        'world_method': 'stereo_kabsch',\n"
            "        'R_10': [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],\n"
            "        't_10': [-0.22, 0.0, 0.0],\n"
            "        'R_world_from_cam0': [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],\n"
            "        't_world_cam0': [-0.11, -0.78, 0.0],\n"
            "    }\n"
            "    out.write_text(json.dumps(res))\n"
            "    sys.exit(0)\n"
            "else:\n"
            "    assert len(list(pathlib.Path(args.input_dir).glob('*.raw12'))) >= 11\n"
            "    fitted = args.focus_mark == 'force-fitted'\n"
            "    res = {\n"
            "        'status': 'fitted' if fitted else 'validated',\n"
            "        'camera_role': args.camera_role,\n"
            "        'image_size': [1600, 1400],\n"
            "        'camera_matrix': [[1450.0, 0.0, 800.0], [0.0, 1450.0, 700.0], [0.0, 0.0, 1.0]],\n"
            "        'dist_coeffs': [-0.12, 0.02, 0.0, 0.0, 0.0],\n"
            "        'holdout_validation': {'pose_disjoint': True, 'rms_px': 0.72 if fitted else 0.19},\n"
            "        'physical_witness': {\n"
            "            'i2c_bus': args.i2c_bus,\n"
            "            'module_id': args.module_id,\n"
            "            'lens_id': args.lens_id,\n"
            "            'focus_mark': args.focus_mark,\n"
            "        },\n"
            "    }\n"
            "    out.write_text(json.dumps(res))\n"
            "    sys.exit(2 if fitted else 0)\n",
            encoding="utf-8",
        )

        for role in ("cam0", "cam1"):
            d = charuco_dir / role
            d.mkdir(parents=True, exist_ok=True)
            for i in range(11):
                (d / f"frame_{i:04d}.raw12").write_bytes(b"\x00" * 32)
        (charuco_dir / "world" / "cam0").mkdir(parents=True, exist_ok=True)
        (charuco_dir / "world" / "cam1").mkdir(parents=True, exist_ok=True)
        (charuco_dir / "world" / "cam0" / "frame_0000.raw12").write_bytes(b"\x00" * 32)
        (charuco_dir / "world" / "cam1" / "frame_0000.raw12").write_bytes(b"\x00" * 32)

        def fake_camd_ready(_req):
            return {
                "ok": True,
                "data": {
                    "discovered": True,
                    "cam0": {"i2c_bus": 10, "module": "mira220-0"},
                    "cam1": {"i2c_bus": 11, "module": "mira220-1"},
                },
            }

        cam_ok = V2CameraManager(
            charuco_dir=str(charuco_dir),
            rpc_fn=fake_camd_ready,
            calibrator_script=worker,
        )

        bad_discovery = fake_camd_ready(None)["data"]
        for role in ("cam0", "cam1"):
            bad_discovery[role]["i2c_bus"] = 10.9
        with (
            patch.object(cam_ok, "get_status", return_value=dict(bad_discovery, reachable=True)),
            patch.object(cam_ok, "_run_calibrator_subprocess") as worker_run,
        ):
            rejected = cam_ok.solve_and_import_raw12(cfg)
            assert all(entry["error"] == "PHYSICAL_WITNESS_UNAVAILABLE" for entry in rejected["results"].values())
            worker_run.assert_not_called()

        # Fitted-only (exit code 2) -> rejected cleanly as VALIDATION_REJECTED
        r_fit = cam_ok.solve_and_import_raw12(cfg, lens_id="6mm", focus_mark="force-fitted")
        assert r_fit["ok"] is False
        assert r_fit["results"]["cam0"]["error"] == "VALIDATION_REJECTED"
        assert "raw12_charuco_calibrator" not in sys.modules

        # Validated mono solve -> imports both CAM0 & CAM1 via subprocess
        r_mono = cam_ok.solve_and_import_raw12(cfg, lens_id="6mm", focus_mark="F3")
        assert r_mono["ok"] is True, r_mono
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics")["status"] == "validated"
        assert cfg.get_config("gs_config.board_v4.calibration.cam1.intrinsics")["status"] == "validated"
        assert "raw12_charuco_calibrator" not in sys.modules

        # Validated stereo + world solve -> imports bound stereo via subprocess
        r_stereo = cam_ok.solve_and_import_stereo_and_world(cfg, board_placement="vertical_facing_lm")
        assert r_stereo["ok"] is True, r_stereo
        assert cfg.get_config("gs_config.board_v4.calibration.stereo")["status"] == "validated"
        assert "raw12_charuco_calibrator" not in sys.modules
    finally:
        db.close()



def test_import_leaf_conflicts_with_descendant_despite_sorted_intervening_sibling():
    from config_manager import _canonicalize_import_tree
    pairs = [("option", 1), ("option-old", 2), ("option.value", 3)]
    for items in (pairs, reversed(pairs)):
        skipped = {}
        assert _canonicalize_import_tree(dict(items), skipped) == {"option-old": 2}
        assert set(skipped) == {"option", "option.value"}


def test_carry_validity_is_boolean_and_independent_of_speed():
    from shot_admission import parse_hit_payload
    for flag, expected in ((True, 0.0), (False, None), ("false", None)):
        shot, _, _ = parse_hit_payload({"carry": 0.0, "metric_validity": {"carry": flag, "speed": False}}, "Hit")
        assert shot.carry == expected
        assert shot.metric_validity["carry"] is (expected is not None)


def test_worker_failed_exit_cannot_import_success_json(tmp_path):
    camera = V2CameraManager()
    output = tmp_path / "result.json"
    output.write_text(json.dumps({"status": "validated"}))
    with patch("v2_camera_manager.subprocess.run", return_value=Mock(returncode=2, stdout="", stderr="")):
        result, error = camera._run_calibrator_subprocess(tmp_path / "worker.py", [], output_path=output)
    assert result is None and "disagrees" in error


def test_raw12_solve_http_rejects_non_text_lens_and_focus(monkeypatch, tmp_path):
    server = _make_v4_server(monkeypatch, tmp_path)
    try:
        client = TestClient(server.app)
        with patch.object(server.v2_camera_manager, "solve_and_import_raw12", return_value={"ok": True}) as solve:
            for bad in ({"lens_id": {"id": "old"}}, {"focus_mark": None}, {"lens_id": " "}):
                assert client.post("/api/v2/calibration/raw12/solve", json=bad).status_code == 400
            solve.assert_not_called()
            assert client.post("/api/v2/calibration/raw12/solve", json={}).status_code == 200
            assert solve.call_args.kwargs == {"lens_id": "mira220-stock", "focus_mark": ""}
    finally:
        server.db.close()


def test_f9_stereo_import_requires_matching_mono_bindings_and_witnesses(tmp_path):
    """F9: Unmodified stale stereo artifact cannot be relabeled onto refocused/recalibrated mono intrinsics."""
    from v2_calibration_importer import _compute_mono_intrinsics_digest

    db = Database(tmp_path / "f9_stereo_bind.db")
    try:
        cfg = ConfigurationManager(db=db)
        cfg.user_settings_path = tmp_path / "u.json"
        cfg.calibration_data_path = tmp_path / "c.json"

        m0_desk = _valid_mono("CAM0", i2c_bus=10, rms_px=0.18)
        m0_desk["physical_witness"]["focus_mark"] = "desk"
        m1_desk = _valid_mono("CAM1", i2c_bus=11, rms_px=0.20)
        m1_desk["physical_witness"]["focus_mark"] = "desk"

        c0 = import_v2_intrinsics_through_config(cfg, "CAM0", m0_desk)
        c1 = import_v2_intrinsics_through_config(cfg, "CAM1", m1_desk)

        # 1) Standalone worker-shaped artifact bound via input-content digests + witnesses (no revisions yet)
        worker_artifact = {
            "status": "validated",
            "holdout_rms_px": 0.19,
            "sampson_rms_px": 0.12,
            "world_3d_rms_mm": 0.31,
            "world_3d_max_mm": 0.55,
            "stereo_holdout_validation": {"pose_disjoint": True, "rms_px": 0.19, "sampson_rms_px": 0.12},
            "world_registration": {"world_3d_rms_mm": 0.31, "world_3d_max_mm": 0.55, "passed": True},
            "cam0_intrinsics_sha256": _compute_mono_intrinsics_digest("CAM0", c0),
            "cam1_intrinsics_sha256": _compute_mono_intrinsics_digest("CAM1", c1),
            "cam0_witness": dict(c0["physical_witness"]),
            "cam1_witness": dict(c1["physical_witness"]),
            "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
            "t_10": [-0.22, 0.0, 0.0],
            "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
            "t_world_cam0": [-0.11, -0.78, 0.0],
            "board_placement": "vertical_facing_lm",
        }
        imp = import_v2_stereo_through_config(cfg, worker_artifact)
        assert imp["status"] == "validated"
        assert imp["cam0_physical_witness"]["focus_mark"] == "desk"
        assert is_v2_stereo_bound_to_active_mono(c0, c1, imp) is True

        for field, value in (("i2c_bus", 10.9), ("focus_mark", None), ("module_id", ["m0"])):
            bad_witness = dict(c0["physical_witness"], **{field: value})
            with pytest.raises(CalibrationValidationError):
                import_v2_stereo_through_config(cfg, dict(worker_artifact, cam0_witness=bad_witness))
            with pytest.raises(CalibrationValidationError):
                import_v2_intrinsics_through_config(cfg, "CAM0", dict(m0_desk, physical_witness=bad_witness))
        with pytest.raises(CalibrationValidationError):
            import_v2_stereo_through_config(cfg, dict(worker_artifact, cam0_witness=None))
        revision_only = dict(worker_artifact, cam0_calibration_revision=c0["calibration_revision"])
        del revision_only["cam0_witness"], revision_only["cam0_intrinsics_sha256"]
        with pytest.raises(CalibrationValidationError):
            import_v2_stereo_through_config(cfg, revision_only)

        # 2) Refocus & recalibrate CAM0 -> invalidates stereo; unmodified old artifact MUST be rejected!
        m0_new = _valid_mono("CAM0", i2c_bus=10, rms_px=0.17)
        m0_new["camera_matrix"][0][0] = 2415.0
        m0_new["camera_matrix"][1][1] = 2415.0
        m0_new["physical_witness"]["focus_mark"] = "new-focus"
        c0_new = import_v2_intrinsics_through_config(cfg, "CAM0", m0_new)
        assert c0_new["calibration_revision"] != c0["calibration_revision"]
        assert cfg.get_config("gs_config.board_v4.calibration.stereo")["status"] == "invalidated"

        with pytest.raises(CalibrationValidationError):
            import_v2_stereo_through_config(cfg, worker_artifact)
        assert cfg.get_config("gs_config.board_v4.calibration.stereo")["status"] == "invalidated"

        # 3) Missing both revision and digest bindings MUST be rejected (never silently relabeled!)
        unbound = dict(worker_artifact)
        unbound.pop("cam0_intrinsics_sha256")
        unbound.pop("cam1_intrinsics_sha256")
        with pytest.raises(CalibrationValidationError):
            import_v2_stereo_through_config(cfg, unbound)

        # 4) Matching new revisions but stale witness focus_mark MUST still be rejected!
        mismatched_witness = dict(worker_artifact)
        mismatched_witness["cam0_calibration_revision"] = c0_new["calibration_revision"]
        mismatched_witness["cam1_calibration_revision"] = c1["calibration_revision"]
        mismatched_witness["cam0_intrinsics_sha256"] = _compute_mono_intrinsics_digest("CAM0", c0_new)
        mismatched_witness["cam0_witness"] = dict(c0["physical_witness"])  # stale "desk"
        with pytest.raises(CalibrationValidationError):
            import_v2_stereo_through_config(cfg, mismatched_witness)
    finally:
        db.close()


def test_f10_stereo_direct_and_bulk_import_reject_contradictory_holdout_evidence(tmp_path):
    """F10: Direct and bulk stereo import reject non-boolean/False pose_disjoint and negative/contradictory RMS."""
    from v2_calibration_importer import _compute_mono_intrinsics_digest

    db = Database(tmp_path / "f10_stereo_holdout.db")
    try:
        cfg = ConfigurationManager(db=db)
        cfg.user_settings_path = tmp_path / "u.json"
        cfg.calibration_data_path = tmp_path / "c.json"

        c0 = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", i2c_bus=10))
        c1 = import_v2_intrinsics_through_config(cfg, "CAM1", _valid_mono("CAM1", i2c_bus=11))

        worker_ok = {
            "status": "validated",
            "holdout_rms_px": 0.21,
            "sampson_rms_px": 0.14,
            "world_3d_rms_mm": 0.35,
            "world_3d_max_mm": 0.60,
            "stereo_holdout_validation": {"pose_disjoint": True, "rms_px": 0.21, "sampson_rms_px": 0.14},
            "world_registration": {"world_3d_rms_mm": 0.35, "world_3d_max_mm": 0.60, "passed": True},
            "cam0_calibration_revision": c0["calibration_revision"],
            "cam1_calibration_revision": c1["calibration_revision"],
            "cam0_intrinsics_sha256": _compute_mono_intrinsics_digest("CAM0", c0),
            "cam1_intrinsics_sha256": _compute_mono_intrinsics_digest("CAM1", c1),
            "cam0_witness": dict(c0["physical_witness"]),
            "cam1_witness": dict(c1["physical_witness"]),
            "R_10": [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]],
            "t_10": [-0.22, 0.0, 0.0],
            "R_world_from_cam0": [[1.0, 0.0, 0.0], [0.0, 0.0, 1.0], [0.0, -1.0, 0.0]],
            "t_world_cam0": [-0.11, -0.78, 0.0],
            "board_placement": "vertical_facing_lm",
        }

        # Direct negative cases
        for bad_patch in (
            {"stereo_holdout_validation": {"pose_disjoint": True, "rms_px": 0.21, "passed": False}},
            {"stereo_holdout_validation": {"pose_disjoint": True, "rms_px": 0.21, "metric_3d_rms_mm": -0.9}},
            {"world_holdout_validation": {"world_3d_rms_mm": 2.25}},
            {"world_registration": {"t_world_cam0": [0.0, 0.0, 0.0]}},
            {"stereo_holdout_validation": {"pose_disjoint": "false", "rms_px": 0.21}},
            {"stereo_holdout_validation": {"pose_disjoint": False, "rms_px": 0.21}},
            {"stereo_holdout_validation": {"pose_disjoint": True, "rms_px": -0.5}},
            {"stereo_holdout_validation": {"pose_disjoint": True, "rms_px": 0.39}},  # contradicts top-level 0.21
            {"world_registration": {"world_3d_rms_mm": 0.35, "world_3d_max_mm": 0.60, "passed": False}},
            {"world_registration": {"world_3d_rms_mm": 0.90, "world_3d_max_mm": 0.60, "passed": True}},
        ):
            bad = dict(worker_ok)
            bad.update(bad_patch)
            with pytest.raises(CalibrationValidationError):
                import_v2_stereo_through_config(cfg, bad)
            ok, _, skipped = cfg.import_config({"calibration_data": {"gs_config.board_v4.calibration": {
                "cam0": {"intrinsics": c0}, "cam1": {"intrinsics": c1}, "stereo": bad,
            }}})
            assert ok and "gs_config.board_v4.calibration.stereo" in skipped
        assert cfg.get_config("gs_config.board_v4.calibration.stereo") is None

        # Bulk negative case: positive top-level summary + explicit bad nested stereo_holdout_validation
        bulk_bad_stereo = dict(worker_ok)
        bulk_bad_stereo["stereo_holdout_validation"] = {"pose_disjoint": "false", "rms_px": -0.5}
        ok, _msg, skipped = cfg.import_config(
            {
                "calibration_data": {
                    "gs_config": {
                        "board_v4": {
                            "calibration": {
                                "cam0": {"intrinsics": c0},
                                "cam1": {"intrinsics": c1},
                                "stereo": bulk_bad_stereo,
                            }
                        }
                    }
                }
            }
        )
        assert ok is True
        assert "gs_config.board_v4.calibration.stereo" in skipped
        assert cfg.get_config("gs_config.board_v4.calibration.stereo") is None

        # Positive control: genuine worker-shaped output succeeds on BOTH direct and bulk import
        imp = import_v2_stereo_through_config(cfg, worker_ok)
        assert imp["status"] == "validated"
        assert imp["pose_disjoint"] is True

        ok_g, _msg_g, skipped_g = cfg.import_config(cfg.export_config())
        assert ok_g is True
        assert skipped_g == {}
        assert cfg.get_config("gs_config.board_v4.calibration.stereo")["status"] == "validated"
    finally:
        db.close()


@pytest.mark.asyncio
async def test_f11_delayed_ogs_result_after_session_delete_never_attaches_to_later_shot(tmp_path):
    """F11: Delayed OGS result for deleted shot A never attaches to later WITHHELD or reused-ID shot B."""
    from sims.ogs_sim import OGSSim

    db = Database(tmp_path / "f11_ogs_reused_id.db")
    try:
        session_repo = SessionRepository(db)
        shot_repo = ShotRepository(db)
        ledger_repo = SimDeliveryLedgerRepository(db)
        sim_repo = SimulatorRepository(db)
        sim_inst = sim_repo.add("ogs", "OGS", True, {"host": "127.0.0.1", "port": 3111, "keepalive_sec": 5})
        sim_id = sim_inst["id"]

        async def store_result(sid: str, shot_id: int, data: dict, event_key=None) -> None:
            shot_repo.add_sim_result(shot_id, sid, data, "2026-12-05T08:00:00", event_key=event_key)

        sim_mgr = SimManager(sim_repo, on_result=store_result)
        sim_mgr.build_sims()
        ogs = sim_mgr._sims[sim_id]
        assert isinstance(ogs, OGSSim)
        # Mock network write only; exercise real OGSSim._on_message, SimManager._record_result, ShotRepository
        ogs._status = "connected"
        ogs._writer = MagicMock()
        ogs._send_or_reconnect = AsyncMock()
        sim_mgr._sims[sim_id] = ogs

        # 1) Admit and send keyed shot A (ID 1)
        res_a = await admit_and_dispatch_hit(
            body={
                "event_key": "evt-f11-A",
                "shot_id": 1,
                "speed_mps": 45.0,
                "launch_angle": 13.5,
                "side_angle": 0.4,
                "back_spin": 2600,
                "side_spin": -100,
                "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
            },
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        assert res_a["admitted"] is True
        shot_a_id = res_a["shot_data"].shot_id
        assert shot_a_id == 1
        ogs._send_or_reconnect.assert_awaited_once()

        # 2) Delete shot A's session (tombstone survives; shots table now empty)
        sessions = session_repo.list()
        assert len(sessions) == 1
        session_repo.delete(sessions[0]["id"])
        assert shot_repo.get(shot_a_id) is None

        # 3) Admit keyed shot B (unavailable spin -> WITHHELD), even passing reused client shot_id=1!
        res_b = await admit_and_dispatch_hit(
            body={
                "event_key": "evt-f11-B",
                "shot_id": 1,
                "speed_mps": 42.0,
                "launch_angle": 12.0,
                "side_angle": 0.0,
                "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": False},
            },
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        assert res_b["admitted"] is True
        shot_b_id = res_b["shot_data"].shot_id
        # Monotonic allocator refuses to reuse deleted ID 1!
        assert shot_b_id > shot_a_id

        # 4) Deliver shot A's delayed OGS result through real OGSSim._on_message -> MUST be dropped!
        delayed_msg = {
            "type": "result",
            "data": {"result": {"carry": 173.25, "total": 182.0}, "club": {"id": "7I", "name": "7 Iron"}},
        }
        await ogs._on_message(delayed_msg)
        b_detail = shot_repo.get(shot_b_id)
        assert b_detail["sim_results"] == []
        assert b_detail["carry"] is None

        # 5) Even if a caller forces an eventless or mismatched event_key callback directly onto shot B,
        #    ShotRepository.add_sim_result refuses because B's ledger entry is WITHHELD (and event_key != B)!
        assert shot_repo.add_sim_result(shot_b_id, sim_id, delayed_msg["data"], "2026-12-05T08:00:01", event_key="evt-f11-A") is False
        assert shot_repo.add_sim_result(shot_b_id, sim_id, delayed_msg["data"], "2026-12-05T08:00:02", event_key=None) is False
        assert shot_repo.get(shot_b_id)["sim_results"] == []

        # 6) Positive control: surviving keyed shot C still receives its valid OGS result cleanly!
        res_c = await admit_and_dispatch_hit(
            body={
                "event_key": "evt-f11-C",
                "speed_mps": 48.0,
                "launch_angle": 14.0,
                "side_angle": -0.5,
                "back_spin": 2900,
                "side_spin": 150,
                "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
            },
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        shot_c_id = res_c["shot_data"].shot_id
        echo_c = ogs._send_or_reconnect.await_args.args[0]["shot"]
        # Two genuine sends on this socket: an untagged duplicate from A is not C.
        await ogs._on_message(delayed_msg)
        assert shot_repo.get(shot_c_id)["sim_results"] == []
        await ogs._on_message(
            {"type": "result", "data": {"shot": echo_c, "result": {"carry": 198.4, "total": 206.1}, "club": {"id": "6I"}}}
        )
        c_detail = shot_repo.get(shot_c_id)
        assert len(c_detail["sim_results"]) == 1
        assert c_detail["sim_results"][0]["carry"] == 198.4
    finally:
        db.close()


def test_f12_mono_direct_and_bulk_import_reject_failed_or_contradictory_holdout(tmp_path):
    """F12: Mono import rejects holdout_validation.passed=False and contradictory summary/nested fields."""
    db = Database(tmp_path / "f12_mono_holdout.db")
    try:
        cfg = ConfigurationManager(db=db)
        cfg.user_settings_path = tmp_path / "u.json"
        cfg.calibration_data_path = tmp_path / "c.json"

        base = _valid_mono("CAM0", i2c_bus=10, rms_px=0.12)
        base["holdout_validation"]["passed"] = True
        base["holdout_validation"]["limit_px"] = 0.50

        bad_cases = [
            # The native solver cannot produce an aggregate above every frame's RMS or with no frames.
            *(dict(base, holdout_validation=dict(base["holdout_validation"], **patch)) for patch in (
                {"max_frame_rms_px": -0.1}, {"max_frame_rms_px": 0.01}, {"num_frames": 0},
            )),
            dict(base, passed={}),
            # Nested holdout explicitly failed
            dict(base, holdout_validation={"pose_disjoint": True, "rms_px": 0.12, "passed": False}),
            # Nested holdout violates its own declared limit_px
            dict(base, holdout_validation={"pose_disjoint": True, "rms_px": 0.12, "limit_px": 0.10}),
            # Contradictory top-level pose_disjoint=False and negative holdout_rms_px alongside positive nested
            dict(base, pose_disjoint=False, holdout_rms_px=-0.5),
            # Contradictory top-level pose_disjoint="false" alongside positive nested
            dict(base, pose_disjoint="false"),
            # Contradictory top-level positive holdout_rms_px != nested rms_px
            dict(base, holdout_rms_px=0.25),
            # Top-level passed=False
            dict(base, passed=False),
        ]

        # 1) Direct import rejects every failed/contradictory payload
        for bad in bad_cases:
            with pytest.raises(CalibrationValidationError):
                import_v2_intrinsics_through_config(cfg, "CAM0", bad)
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics") is None

        # 2) Bulk import skips every failed/contradictory payload and leaves CAM0 inactive
        for bad in bad_cases:
            ok, _msg, skipped = cfg.import_config(
                {"calibration_data": {"gs_config": {"board_v4": {"calibration": {"cam0": {"intrinsics": bad}}}}}}
            )
            assert ok is True
            assert "gs_config.board_v4.calibration.cam0.intrinsics" in skipped
            assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics") is None

        # A conflicting optional field must reject its record, not disappear as if it was omitted.
        path = "gs_config.board_v4.calibration.cam0.intrinsics"
        for bad in (dict(base, holdout_validation=dict(base["holdout_validation"], passed=False),
                         **{"holdout_validation.passed": True}),
                    dict(base, pose_disjoint=True, holdout_rms_px=0.12, holdout_validation={})):
            ok, _, skipped = cfg.import_config({"calibration_data": {path: bad}})
            assert ok and path in skipped and cfg.get_config(path) is None

        base["holdout_validation"].update(num_frames=3, max_frame_rms_px=0.60)  # aggregate limit, not peak limit
        # 3) Positive controls: valid native worker JSON and compact exported record both pass
        imp = import_v2_intrinsics_through_config(cfg, "CAM0", base)
        assert imp["status"] == "validated"
        assert imp["pose_disjoint"] is True
        assert imp["holdout_rms_px"] == 0.12

        ok_exp, _msg_exp, skipped_exp = cfg.import_config(cfg.export_config())
        assert ok_exp is True
        assert skipped_exp == {}
        assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics")["status"] == "validated"
    finally:
        db.close()


def test_f13_mono_import_constrains_dist_coeffs_to_brown_conrady_4_or_5_terms(tmp_path):
    """F13: Direct and bulk mono import accept 4- and 5-term Brown-Conrady dist_coeffs and reject 6/8/12/14."""
    db = Database(tmp_path / "f13_dist_len.db")
    try:
        cfg = ConfigurationManager(db=db)
        cfg.user_settings_path = tmp_path / "u.json"
        cfg.calibration_data_path = tmp_path / "c.json"

        # Invalid lengths (3, 6, 8, 12, 14) must be rejected on both direct and bulk import
        for bad_dist in (
            [-0.05, 0.015, 0.0],
            [-0.05, 0.015, 0.0, 0.0, 0.0, 0.12],
            [-0.05, 0.015, 0.0, 0.0, 0.0, 0.12, 0.06, 0.03],
            [0.0] * 12,
            [0.0] * 14,
        ):
            bad = dict(_valid_mono("CAM0", i2c_bus=10), dist_coeffs=bad_dist)
            with pytest.raises(CalibrationValidationError):
                import_v2_intrinsics_through_config(cfg, "CAM0", bad)
            ok, _msg, skipped = cfg.import_config(
                {"calibration_data": {"gs_config": {"board_v4": {"calibration": {"cam0": {"intrinsics": bad}}}}}}
            )
            assert ok is True
            assert "gs_config.board_v4.calibration.cam0.intrinsics" in skipped
            assert cfg.get_config("gs_config.board_v4.calibration.cam0.intrinsics") is None

        for row, col in ((0, 1), (1, 0)):
            skewed = _valid_mono("CAM0")
            skewed["camera_matrix"][row][col] = 31.0
            with pytest.raises(CalibrationValidationError):
                import_v2_intrinsics_through_config(cfg, "CAM0", skewed)
            path = "gs_config.board_v4.calibration.cam0.intrinsics"
            ok, _, skipped = cfg.import_config({"calibration_data": {path: skewed}})
            assert ok and path in skipped and cfg.get_config(path) is None

        # Valid 4-term and 5-term Brown-Conrady arrays pass both direct and bulk import
        for good_dist in (
            [-0.05, 0.015, 0.0, 0.0],
            [-0.05, 0.015, 0.0, 0.0, -0.002],
        ):
            good = dict(_valid_mono("CAM0", i2c_bus=10), dist_coeffs=good_dist)
            imp = import_v2_intrinsics_through_config(cfg, "CAM0", good)
            assert imp["status"] == "validated"
            assert len(imp["dist_coeffs"]) == len(good_dist)
            ok_g, _msg_g, skipped_g = cfg.import_config(cfg.export_config())
            assert ok_g is True and skipped_g == {}
    finally:
        db.close()


@pytest.mark.asyncio
async def test_f14_strict_boolean_publish_eligible_and_metric_validity_flags(tmp_path):
    """F14: Non-boolean publish_eligible and metric_validity values fail closed; omitted legacy keys still work."""
    from sims.ogs_sim import OGSSim

    db = Database(tmp_path / "f14_strict_flags.db")
    try:
        session_repo = SessionRepository(db)
        shot_repo = ShotRepository(db)
        ledger_repo = SimDeliveryLedgerRepository(db)
        sim_repo = SimulatorRepository(db)
        sim_inst = sim_repo.add("ogs", "OGS", True, {"host": "127.0.0.1", "port": 3111, "keepalive_sec": 5})
        sim_id = sim_inst["id"]

        sim_mgr = SimManager(sim_repo)
        ogs = OGSSim(host="127.0.0.1", port=3111)
        ogs._status = "connected"
        ogs._writer = MagicMock()
        ogs._send_or_reconnect = AsyncMock()
        sim_mgr._sims[sim_id] = ogs

        base_body = {
            "speed_mps": 45.0,
            "launch_angle": 13.5,
            "side_angle": 0.4,
            "back_spin": 0,
            "side_spin": 0,
            "trigger_kind": "DETECTED",
            "strobe_mode": "LIVE",
        }

        # 1) Malformed / False publish_eligible values MUST withhold with zero simulator writes
        for idx, bad_pub in enumerate((False, "false", "true", "0", 1, None)):
            ek = f"evt-f14-pub-{idx}"
            body = dict(
                base_body,
                event_key=ek,
                publish_eligible=bad_pub,
                metric_validity={"speed": True, "vla": True, "hla": True, "spin": True},
            )
            res = await admit_and_dispatch_hit(
                body=body,
                result_type_str="Hit",
                session_repo=session_repo,
                shot_repo=shot_repo,
                ledger_repo=ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=True,
            )
            assert res["admitted"] is True
            assert res["shot_data"].publish_eligible is False
            ev = shot_repo.get_event(ek)
            assert ev["publish_eligible"] == 0
            led = ledger_repo.list_for_event(ek)
            assert len(led) == 1 and led[0]["state"] == "WITHHELD"
        assert ogs._send_or_reconnect.await_count == 0

        # 2) Malformed / False metric_validity.spin MUST keep back_spin=None and withhold (zero sends)
        for idx, bad_spin in enumerate((False, "false", "true", "0", 1, None)):
            ek = f"evt-f14-spin-{idx}"
            body = dict(
                base_body,
                event_key=ek,
                publish_eligible=True,
                metric_validity={"speed": True, "vla": True, "hla": True, "spin": bad_spin},
            )
            res = await admit_and_dispatch_hit(
                body=body,
                result_type_str="Hit",
                session_repo=session_repo,
                shot_repo=shot_repo,
                ledger_repo=ledger_repo,
                sim_manager=sim_mgr,
                dispatch_inline=True,
            )
            assert res["admitted"] is True
            assert res["shot_data"].back_spin is None
            assert res["shot_data"].side_spin is None
            assert res["shot_data"].metric_validity["spin"] is False
            detail = shot_repo.get(res["shot_data"].shot_id)
            assert detail["back_spin"] is None
            assert detail["metric_validity"]["spin"] is False
            led = ledger_repo.list_for_event(ek)
            assert len(led) == 1 and led[0]["state"] == "WITHHELD"
        assert ogs._send_or_reconnect.await_count == 0

        # 3) Non-dict metric_validity (e.g. "false") fails closed on all metrics & withholds
        res_bad_mv = await admit_and_dispatch_hit(
            body=dict(base_body, event_key="evt-f14-mv-str", publish_eligible=True, metric_validity="false"),
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        assert res_bad_mv["shot_data"].speed is None
        assert res_bad_mv["shot_data"].back_spin is None
        assert ogs._send_or_reconnect.await_count == 0

        # 4) Positive controls: omitted legacy keys AND explicit literal True flags BOTH send cleanly
        res_omitted = await admit_and_dispatch_hit(
            body=dict(base_body, event_key="evt-f14-legacy-omitted", back_spin=2400, side_spin=50),
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        assert res_omitted["shot_data"].publish_eligible is True
        assert res_omitted["shot_data"].back_spin == 2400
        assert ledger_repo.list_for_event("evt-f14-legacy-omitted")[0]["state"] == "SENT"

        res_true = await admit_and_dispatch_hit(
            body=dict(
                base_body,
                event_key="evt-f14-explicit-true",
                publish_eligible=True,
                metric_validity={"speed": True, "vla": True, "hla": True, "spin": True},
            ),
            result_type_str="Hit",
            session_repo=session_repo,
            shot_repo=shot_repo,
            ledger_repo=ledger_repo,
            sim_manager=sim_mgr,
            dispatch_inline=True,
        )
        assert res_true["shot_data"].back_spin == 0
        assert ledger_repo.list_for_event("evt-f14-explicit-true")[0]["state"] == "SENT"
        assert ogs._send_or_reconnect.await_count == 2
    finally:
        db.close()


def test_f13_persisted_unsupported_mono_never_becomes_a_validated_runtime_rig(tmp_path):
    db_path = tmp_path / "previous.db"
    db = Database(db_path)
    root = "gs_config.board_v4.calibration."
    try:
        cfg = ConfigurationManager(db=db)
        m0 = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0"))
        m1 = import_v2_intrinsics_through_config(cfg, "CAM1", _valid_mono("CAM1", i2c_bus=11))
        old_stereo = import_v2_stereo_through_config(cfg, _valid_stereo(m0, m1))
        # Historically accepted rational model, already marked validated in SQLite before upgrade.
        old = dict(m0, dist_coeffs=m0["dist_coeffs"] + [0.12, 0.06, 0.03])
        assert cfg.set_calibration_batch({root + "cam0.intrinsics": old})[0]
    finally:
        db.close()
    db = Database(db_path)
    try:
        cfg = ConfigurationManager(db=db)
        for _ in range(2):
            cfg.reload()
            effective = cfg.build_generated_config()["gs_config"]["board_v4"]["calibration"]
            assert cfg.get_config(root + "cam0.intrinsics")["status"] == "invalidated"
            assert effective["cam0"]["intrinsics"]["status"] == effective["stereo"]["status"] == "invalidated"
            assert effective["cam1"]["intrinsics"] == m1  # unrelated good record unchanged
        # Do not destroy the source data or reactivate the stale stereo during fresh mono import.
        assert cfg.export_config()["calibration_data"]["gs_config"]["board_v4"]["calibration"]["cam0"]["intrinsics"] == old
        fresh = import_v2_intrinsics_through_config(cfg, "CAM0", _valid_mono("CAM0", rms_px=0.11))
        assert cfg.get_config(root + "stereo")["status"] == "invalidated"
        with pytest.raises(CalibrationValidationError):
            import_v2_stereo_through_config(cfg, old_stereo)
        restored = import_v2_stereo_through_config(cfg, _valid_stereo(fresh, m1))
        assert cfg.get_config(root + "stereo") == restored
        # Already-inactive diagnostic states were not a claim of validation; preserve them.
        assert cfg.set_calibration_batch({root + "cam0.intrinsics": {"status": "unmeasured"}})[0]
        assert cfg.get_config(root + "cam0.intrinsics") == {"status": "unmeasured"}
        assert cfg.get_config(root + "stereo")["status"] == "invalidated"
    finally:
        db.close()


@pytest.mark.asyncio
async def test_f14_direct_model_and_legacy_fanout_cannot_promote_null_or_false(tmp_path):
    db = Database(tmp_path / "direct-shots.db")
    try:
        mgr = SimManager(SimulatorRepository(db))
        sink = OGSSim("127.0.0.1")
        sink._status = "connected"
        sink._writer = MagicMock()
        sink._send_or_reconnect = AsyncMock()
        mgr._sims["ogs"] = sink
        shots = ShotRepository(db)
        for index, flags in enumerate(({"metric_validity": None}, {"publish_eligible": "false"}, {})):
            shot = ShotData.from_dict({"speed": 80, "launch_angle": 10, "side_angle": 0,
                                       "back_spin": 0, "side_spin": 0, **flags})
            targets = mgr.connected_targets_for_shot(shot)
            expected = index == 2
            assert targets[0][1] is expected
            _, pending, sid = shots.admit_hit_event_atomic(event_key=f"direct-{index}", shot_id=None,
                session_repo=SessionRepository(db), shot=shot, images=[], target_sims=targets)
            detail = shots.get(sid)
            assert bool(pending) is expected
            if index == 0:
                assert not any(detail["metric_validity"].values()) and detail["back_spin"] is None
            await mgr.on_shot(shot)
            assert sink._send_or_reconnect.await_count == int(expected)
    finally:
        db.close()


@pytest.mark.asyncio
async def test_internal_config_put_supports_legacy_lm_calibration_and_blocks_v4_keys(monkeypatch, tmp_path):
    """PUT /api/internal/config/{key} works on loopback in production for legacy calibration
    without operator token/Origin, enforces optional internal token, and refuses Board v4 keys."""
    import httpx

    srv = _make_v4_server(monkeypatch, tmp_path, testing="false", operator_token="op-secret-pin", internal_token="")
    async with httpx.AsyncClient(
        transport=httpx.ASGITransport(app=srv.app, client=("127.0.0.1", 50000)),
        base_url="http://127.0.0.1:8080",
    ) as client:
        # Loopback JSON calibration update succeeds without X-PiTrac-Token or Origin
        r_ok = await client.put(
            "/api/internal/config/gs_config.cameras.kCamera1FocalLength",
            json={"value": 6.25},
        )
        assert r_ok.status_code == 200, r_ok.text
        assert r_ok.json()["success"] is True

        # Board v4 calibration and hardware-version keys are refused via internal config write
        for forbidden_key in (
            "gs_config.board_v4.calibration.cam0.intrinsics",
            "gs_config.strobing.kConnectionBoardVersion",
        ):
            r_v4 = await client.put(f"/api/internal/config/{forbidden_key}", json={"value": "3"})
            assert r_v4.status_code == 403

        # Forwarded headers and non-JSON media types are still blocked
        r_fwd = await client.put(
            "/api/internal/config/gs_config.cameras.kCamera1FocalLength",
            json={"value": 6.5},
            headers={"X-Forwarded-For": "10.0.0.5"},
        )
        assert r_fwd.status_code == 403

        r_ct = await client.put(
            "/api/internal/config/gs_config.cameras.kCamera1FocalLength",
            content='{"value": 6.5}',
            headers={"Content-Type": "text/plain"},
        )
        assert r_ct.status_code == 415

    # Non-loopback peer is rejected
    async with httpx.AsyncClient(
        transport=httpx.ASGITransport(app=srv.app, client=("192.168.1.50", 50000)),
        base_url="http://127.0.0.1:8080",
    ) as remote_client:
        r_rem = await remote_client.put(
            "/api/internal/config/gs_config.cameras.kCamera1FocalLength",
            json={"value": 6.5},
        )
        assert r_rem.status_code == 403

    # Optional internal token is enforced when configured
    srv_tok = _make_v4_server(monkeypatch, tmp_path / "tok", testing="false", operator_token="op-secret-pin", internal_token="int-secret")
    async with httpx.AsyncClient(
        transport=httpx.ASGITransport(app=srv_tok.app, client=("127.0.0.1", 50000)),
        base_url="http://127.0.0.1:8080",
    ) as client:
        r_missing = await client.put(
            "/api/internal/config/gs_config.cameras.kCamera1FocalLength",
            json={"value": 6.5},
        )
        assert r_missing.status_code == 403
        r_good = await client.put(
            "/api/internal/config/gs_config.cameras.kCamera1FocalLength",
            json={"value": 6.5},
            headers={"X-PiTrac-Internal-Token": "int-secret"},
        )
        assert r_good.status_code == 200


def test_live_once_http_separate_operator_confirmations(monkeypatch, tmp_path):
    srv = _make_v4_server(monkeypatch, tmp_path / "one", operator_token="test-once")
    try:
        monkeypatch.setattr(srv.pitrac_manager, "is_running", lambda: False)
        mgr = Mock(spec=V2BoardManager)
        srv.v2_board_manager = mgr
        mgr.get_status.return_value = {"reachable": True, "live_once": {"phase": "waiting"}}
        mgr.set_beam_duty.return_value = {"ok": True, "data": {"beam_duty_pct": 15}}
        mgr.run_guided_strobe_calibration.return_value = {"ok": True, "data": {"awaiting_confirmation": True}}
        mgr.confirm_live_once.return_value = {"ok": True, "data": {"approved": True}}
        client = TestClient(srv.app)
        hdrs = {"X-PiTrac-Token": "test-once", "Origin": "http://testserver"}
        url = "/api/v2/board/live-once/"
        old = srv.config_manager.get_config("gs_config.board_v4.session")
        denied = client.post("/api/v2/session/config", headers=hdrs, json={"mode": "live"})
        assert denied.status_code == 409 and denied.json()["error"] == "SESSION_BUSY"
        assert srv.config_manager.get_config("gs_config.board_v4.session") == old
        mgr.set_beam_duty.assert_not_called()
        mgr.get_status.return_value = {"reachable": True, "live_once": None}
        saved = client.post("/api/v2/session/config", headers=hdrs, json={"mode": "live_once", "beam_duty_pct": 15})
        assert saved.json()["data"]["mode"] == "live_once"
        for action, key in (("calibrate", "confirm_live_cal"), ("confirm", "confirm_one_shot")):
            assert client.post(url + action, json={}).status_code == 401
            for value in (1, "true", False):
                assert client.post(url + action, headers=hdrs, json={"request_id": "a"*32, key: value}).status_code == 400
        mgr.run_guided_strobe_calibration.assert_not_called()
        mgr.confirm_live_once.assert_not_called()
        cal = {"confirm_live_cal": True, "request_id": "a"*32, "target_amps": 4.0}
        # The LM may override the saved P6 setting. The reservation owns the policy.
        mgr.get_status.return_value = {"reachable": True, "stale": False, "live_once": {
            "phase": "waiting", "request_id": "a"*32, "require_ready_ball": False,
        }}
        mismatch = client.post(url + "calibrate", headers=hdrs, json={**cal, "require_ready_ball": True})
        assert mismatch.status_code == 409 and mismatch.json()["error"] == "READY_GATE_MISMATCH"
        mgr.run_guided_strobe_calibration.assert_not_called()
        result = client.post(url + "calibrate", headers=hdrs, json=cal).json()["data"]
        assert result["awaiting_confirmation"]
        assert result["ready_gate"] == "mat_mark_bypass" and result["require_ready_ball"] is False
        mgr.run_guided_strobe_calibration.assert_called_once_with(confirm_live_cal=True, target_amps=4.0, live_once_id="a"*32)
        mgr.confirm_live_once.assert_not_called()
        assert client.post(url + "confirm", headers=hdrs, json=cal).status_code == 400
        approve = {"confirm_one_shot": True, "request_id": "b"*32}
        assert client.post(url + "confirm", headers=hdrs, json=approve).status_code == 409
        mgr.confirm_live_once.assert_not_called()
        mgr.get_status.return_value["live_once"].update(phase="confirm", request_id="b"*32)
        result = client.post(url + "confirm", headers=hdrs, json=approve).json()["data"]
        assert result["approved"]
        assert result["ready_gate"] == "mat_mark_bypass" and result["require_ready_ball"] is False
        mgr.confirm_live_once.assert_called_once_with("b"*32)
        srv.v2_board_manager = V2BoardManager(socket_path=str(tmp_path / "no-board.sock"))
        for action, payload in (("calibrate", cal), ("confirm", approve)):
            broken = client.post(url + action, headers={**hdrs, "Content-Type": "application/json"}, content="{")
            assert broken.status_code == 400 and broken.json()["error"] == "INVALID_BODY"
            offline = client.post(url + action, headers=hdrs, json=payload)
            assert offline.status_code == 503 and offline.json()["error"] == "BOARD_UNAVAILABLE"
            assert offline.json()["disarmed"] is False
    finally:
        srv.db.close()


@pytest.mark.asyncio
async def test_phase_b_beam_duty_and_auto_shutoff_watchdog(monkeypatch, tmp_path):
    """Phase B: session beam_duty_pct/idle_sleep_sec validation, wake notice, and 1-hr auto-shutoff watchdog."""
    monkeypatch.delenv("PITRAC_DISABLE_AUTO_SHUTDOWN", raising=False)
    srv = _make_v4_server(
        monkeypatch,
        tmp_path / "phase_b",
        testing="true",
        operator_token="op-phase-b",
        internal_token="int-phase-b",
    )
    try:
        now_box = [1000.0]
        ssh_box = [False]
        monkeypatch.setattr(srv.pitrac_manager, "is_running", lambda: False)
        srv._power_clock_fn = lambda: now_box[0]
        srv._ssh_active_fn = lambda: ssh_box[0]
        srv._last_power_activity_mono = now_box[0]

        duty_calls = []
        poweroff_calls = []
        fail_next_poweroff = [False]
        fail_next_duty = [False]

        class _FakeBoardMgr:
            def get_status(self):
                return {"reachable": True, "live_once": None}

            def set_beam_duty(self, pct):
                duty_calls.append(pct)
                if fail_next_duty[0]:
                    return {"ok": False, "error": "INVALID_PARAMS", "message": "simulated mismatch"}
                return {"ok": True, "data": {"beam_duty_pct": pct, "live_applied_beam_duty_pct": None, "live_rearm_required": False}}

            def verify_live_readiness(self):
                return {"ok": True, "data": {"attested": True}}

            def request_idle_poweroff(self, *, confirm_poweroff=False):
                poweroff_calls.append(confirm_poweroff)
                if fail_next_poweroff[0]:
                    return {"ok": False, "error": "POWEROFF_FAILED", "message": "systemctl failed (exit 1)"}
                return {"ok": True, "data": {"poweroff_requested": True, "poweroff_status": "requested"}}

        srv.v2_board_manager = _FakeBoardMgr()
        op_hdrs = {
            "X-PiTrac-Token": "op-phase-b",
            "Origin": "http://testserver",
            "Content-Type": "application/json",
        }
        int_hdrs = {
            "X-PiTrac-Internal-Token": "int-phase-b",
            "Content-Type": "application/json",
        }
        client = TestClient(srv.app)

        # 1. Defaults in /api/v2/session/config and /api/v2/power/policy
        sd = client.get("/api/v2/session/config").json()["data"]
        assert sd["beam_duty_pct"] == 25
        assert sd["idle_sleep_sec"] == 0
        assert sd["standby_beam_duty_pct"] == 5
        assert sd["wake_live_prompt_ui_only"] is False

        # Explicit wake_live_prompt_ui_only=True remains configurable via API
        r_prompt_on = client.post(
            "/api/v2/session/config",
            headers=op_hdrs,
            json={"mode": "standby", "wake_live_prompt_ui_only": True},
        )
        assert r_prompt_on.status_code == 200
        assert r_prompt_on.json()["data"]["wake_live_prompt_ui_only"] is True
        assert client.get("/api/v2/session/config").json()["data"]["wake_live_prompt_ui_only"] is True
        assert client.post(
            "/api/v2/session/config",
            headers=op_hdrs,
            json={"mode": "standby", "wake_live_prompt_ui_only": False},
        ).json()["data"]["wake_live_prompt_ui_only"] is False
        duty_calls.clear()

        pd = client.get("/api/v2/power/policy").json()["data"]
        assert pd["auto_shutdown_sec"] == 3600
        assert pd["debug_stay_on"] is True
        assert pd["pause_on_ssh"] is True
        assert pd["pause_reason"] == "debug_stay_on"
        assert pd["countdown_active"] is False

        # 2. CR-12 hard cap: reject beam_duty_pct > 25 or < 2; accept 15% + 5-min sleep
        assert client.post("/api/v2/session/config", headers=op_hdrs, json={"mode": "dry", "beam_duty_pct": 26}).status_code == 400
        assert client.post("/api/v2/session/config", headers=op_hdrs, json={"mode": "dry", "beam_duty_pct": 1}).status_code == 400
        r_ok = client.post(
            "/api/v2/session/config",
            headers=op_hdrs,
            json={"mode": "dry", "beam_duty_pct": 15, "idle_sleep_sec": 300, "standby_beam_duty_pct": 5},
        )
        assert r_ok.status_code == 200, r_ok.text
        assert r_ok.json()["data"]["beam_duty_pct"] == 15
        assert r_ok.json()["data"]["idle_sleep_sec"] == 300
        assert duty_calls == [15]

        # 2b. Finding 05: failed boardd duty sync MUST fail loudly (502), never hide inside ok=True!
        fail_next_duty[0] = True
        r_sync_fail = client.post("/api/v2/session/config", headers=op_hdrs, json={"mode": "dry", "beam_duty_pct": 10})
        assert r_sync_fail.status_code == 502 and r_sync_fail.json()["error"] == "BEAM_DUTY_SYNC_FAILED"
        fail_next_duty[0] = False

        # 3. Watchdog MUST NOT fire when debug_stay_on=True even after 5000 s idle
        now_box[0] += 5000.0
        w1 = await srv.evaluate_power_watchdog_once()
        assert w1["triggered"] is False
        assert poweroff_calls == []

        # 4. Disable debug_stay_on, enable SSH -> paused by SSH even after 5000 s
        ssh_box[0] = True
        r_p2 = client.post(
            "/api/v2/power/policy",
            headers=op_hdrs,
            json={"debug_stay_on": False, "pause_on_ssh": True, "auto_shutdown_sec": 3600},
        )
        assert r_p2.status_code == 200
        assert r_p2.json()["data"]["pause_reason"] == "ssh_active"
        now_box[0] += 5000.0
        w2 = await srv.evaluate_power_watchdog_once()
        assert w2["triggered"] is False
        assert poweroff_calls == []

        # 5. Env override PITRAC_DISABLE_AUTO_SHUTDOWN=1 blocks even with no SSH
        ssh_box[0] = False
        monkeypatch.setenv("PITRAC_DISABLE_AUTO_SHUTDOWN", "1")
        w3 = await srv.evaluate_power_watchdog_once()
        assert w3["triggered"] is False
        assert w3["snapshot"]["pause_reason"] == "env_override"
        monkeypatch.delenv("PITRAC_DISABLE_AUTO_SHUTDOWN", raising=False)

        # 6. Internal heartbeat: enter_sleep -> wake_rearming -> wake_live_resumed -> wake_live_needs_rearm
        #    exposes sleep_state on BOTH /api/v2/power/policy and /api/v2/board/status!
        r_slp_0 = client.post(
            "/api/internal/power-heartbeat",
            headers=int_hdrs,
            json={"event": "enter_sleep", "detail": "5% standby"},
        )
        assert r_slp_0.status_code == 200
        assert r_slp_0.json()["data"]["sleep_state"] == "sleeping"
        assert r_slp_0.json()["data"]["wake_needs_live_rearm"] is False
        assert client.get("/api/v2/board/status").json()["sleep_state"] == "sleeping"

        now_box[0] += 45.0
        r_rearming = client.post(
            "/api/internal/power-heartbeat",
            headers=int_hdrs,
            json={"event": "wake_rearming", "detail": "warming 9.0 A"},
        )
        assert r_rearming.status_code == 200
        assert r_rearming.json()["data"]["sleep_state"] == "waking_rearming"
        assert r_rearming.json()["data"]["idle_sec"] == 0
        assert r_rearming.json()["data"]["wake_needs_live_rearm"] is False
        assert client.get("/api/v2/board/status").json()["sleep_state"] == "waking_rearming"

        r_resumed = client.post(
            "/api/internal/power-heartbeat",
            headers=int_hdrs,
            json={"event": "wake_live_resumed", "detail": "re-armed 9.0 A"},
        )
        assert r_resumed.status_code == 200
        assert r_resumed.json()["data"]["sleep_state"] == "awake"
        assert r_resumed.json()["data"]["wake_needs_live_rearm"] is False
        assert client.get("/api/v2/board/status").json()["sleep_state"] == "awake"
        assert client.get("/api/v2/board/status").json()["last_power_event"] == "wake_live_resumed"

        # Fallback wake_live_needs_rearm resets timer + flags banner;
        # saving mode="live" alone does NOT clear banner; verify_live_readiness(attested=True) DOES clear it!
        r_wk = client.post(
            "/api/internal/power-heartbeat",
            headers=int_hdrs,
            json={"event": "wake_live_needs_rearm", "detail": "club wave at 5%"},
        )
        assert r_wk.status_code == 200
        assert r_wk.json()["data"]["sleep_state"] == "needs_live_rearm"
        assert r_wk.json()["data"]["wake_needs_live_rearm"] is True
        assert r_wk.json()["data"]["idle_sec"] == 0
        assert client.get("/api/v2/board/status").json()["sleep_state"] == "needs_live_rearm"
        assert client.get("/api/v2/board/status").json()["wake_needs_live_rearm"] is True

        r_save_live = client.post("/api/v2/session/config", headers=op_hdrs, json={"mode": "live", "beam_duty_pct": 15})
        assert r_save_live.status_code == 200
        assert client.get("/api/v2/power/policy").json()["data"]["wake_needs_live_rearm"] is True

        r_att = client.post("/api/v2/board/verify-live-readiness", headers=op_hdrs, json={})
        assert r_att.status_code == 200 and r_att.json()["data"]["attested"] is True
        assert client.get("/api/v2/power/policy").json()["data"]["wake_needs_live_rearm"] is False
        assert client.get("/api/v2/power/policy").json()["data"]["sleep_state"] == "awake"

        # 7. enter_sleep preserves idle timer; failed poweroff does NOT wedge watchdog (retries after 60 s backoff)
        now_box[0] += 300.0
        r_slp = client.post(
            "/api/internal/power-heartbeat",
            headers=int_hdrs,
            json={"event": "enter_sleep", "detail": "5% standby"},
        )
        assert r_slp.status_code == 200
        assert r_slp.json()["data"]["idle_sec"] == 300

        now_box[0] += 3305.0
        fail_next_poweroff[0] = True
        w_fail = await srv.evaluate_power_watchdog_once()
        assert w_fail["triggered"] is False
        assert w_fail["snapshot"]["auto_shutdown_triggered"] is False
        assert len(poweroff_calls) == 1
        # Within 60 s backoff -> does not tight-loop
        now_box[0] += 10.0
        assert (await srv.evaluate_power_watchdog_once())["triggered"] is False and len(poweroff_calls) == 1
        # After 60 s backoff with healthy poweroff -> succeeds cleanly and latches!
        fail_next_poweroff[0] = False
        now_box[0] += 65.0
        w4 = await srv.evaluate_power_watchdog_once()
        assert w4["triggered"] is True
        assert len(poweroff_calls) == 2
        w5 = await srv.evaluate_power_watchdog_once()
        assert w5["triggered"] is False
        assert len(poweroff_calls) == 2

        srv._record_power_activity("reset")
        now_box[0] += 3601.0
        def uncertain(**kwargs):
            poweroff_calls.append(kwargs["confirm_poweroff"])
            return {"ok": True, "data": {"poweroff_requested": False, "poweroff_status": "uncertain"}}
        monkeypatch.setattr(srv.v2_board_manager, "request_idle_poweroff", uncertain)
        pending = await srv.evaluate_power_watchdog_once()
        assert not pending["triggered"] and pending["snapshot"]["auto_shutdown_uncertain"]
        now_box[0] += 120.0
        assert not (await srv.evaluate_power_watchdog_once())["triggered"]
        assert len(poweroff_calls) == 3
    finally:
        srv.db.close()


def test_sw4_board_v4_navigation_hud_and_config_banner_hygiene(monkeypatch, tmp_path):
    """SW-4 Change 1: Board v4 hides legacy V1-V3 nav items, keeps Simulators & routes intact,
    adds /config V4 banner, and routes / strobe/setup links to /board-v4 without changing non-v4 hosts."""
    import re as _re

    def _dropdown_html(page_text: str) -> str:
        m = _re.search(r'<details[^>]*id="nav-dropdown"[^>]*>(.*?)</details>', page_text, _re.S)
        assert m, "nav-dropdown missing from rendered page"
        return m.group(1)

    def _modal_html(page_text: str) -> str:
        m = _re.search(r'<dialog[^>]*id="strobe-safety-modal"[^>]*>(.*?)</dialog>', page_text, _re.S)
        assert m, "strobe-safety-modal missing from rendered page"
        return m.group(1)

    # 1) Board v4 host
    srv_v4 = _make_v4_server(monkeypatch, tmp_path / "v4", testing="true")
    try:
        c_v4 = TestClient(srv_v4.app)
        dash_v4 = c_v4.get("/")
        assert dash_v4.status_code == 200
        body_v4 = dash_v4.text
        assert 'data-board-v4="1"' in body_v4
        assert 'id="sims-menu"' in body_v4
        assert 'id="pitrac-btn"' in body_v4
        assert 'href="/board-v4"' in body_v4

        dd_v4 = _dropdown_html(body_v4)
        for legacy_href in ('href="/calibration"', 'href="/pico"', 'href="/testing"', 'href="/config"', 'href="/update"'):
            assert legacy_href not in dd_v4, f"{legacy_href} must be hidden from Board v4 #nav-dropdown"
        assert 'href="/logs"' in dd_v4
        assert "Advanced / Legacy" not in dd_v4

        # Dashboard strip-setup-btn and strobe-safety-modal route to /board-v4
        assert _re.search(r'id="strip-setup-btn"[^>]*href="/board-v4"', body_v4)
        assert "/calibration#strobe" not in body_v4
        modal_v4 = _modal_html(body_v4)
        assert 'href="/board-v4"' in modal_v4
        assert "/calibration#strobe" not in modal_v4

        # /config renders V4 info banner right above <section id="setup">
        cfg_v4 = c_v4.get("/config")
        assert cfg_v4.status_code == 200
        assert 'id="v4-config-banner"' in cfg_v4.text
        assert cfg_v4.text.index('id="v4-config-banner"') < cfg_v4.text.index('<section id="setup"')
        assert 'href="/board-v4"' in cfg_v4.text

        # Legacy routes remain intact (not deleted)
        for route in ("/calibration", "/pico", "/testing", "/update"):
            assert c_v4.get(route).status_code == 200
    finally:
        srv_v4.db.close()

    # 2) Non-v4 (legacy Board 3) host remains unchanged
    leg_dir = tmp_path / "legacy"
    leg_dir.mkdir(parents=True, exist_ok=True)
    monkeypatch.setenv("PITRAC_HARDWARE_PROFILE_FILE", str(leg_dir / "absent-profile.conf"))
    monkeypatch.setenv("PITRAC_V4_MARKER_FILE", str(leg_dir / "absent-marker"))
    monkeypatch.setenv("TESTING", "true")
    monkeypatch.delenv("PITRAC_OPERATOR_TOKEN", raising=False)
    monkeypatch.delenv("PITRAC_INTERNAL_TOKEN", raising=False)
    monkeypatch.setenv("PITRAC_OPERATOR_TOKEN_FILE", str(leg_dir / "missing_op.token"))
    monkeypatch.setenv("PITRAC_INTERNAL_TOKEN_FILE", str(leg_dir / "missing_int.token"))
    monkeypatch.setattr(server_module, "DB_PATH", leg_dir / "legacy_test.db")
    monkeypatch.setattr(server_module, "IMAGES_DIR", leg_dir / "images")
    db_leg = Database(leg_dir / "legacy_test.db")
    ConfigurationManager(db=db_leg).set_config("gs_config.strobing.kConnectionBoardVersion", "3")
    db_leg.close()

    srv_leg = server_module.PiTracServer()
    try:
        c_leg = TestClient(srv_leg.app)
        dash_leg = c_leg.get("/")
        assert dash_leg.status_code == 200
        body_leg = dash_leg.text
        assert 'data-board-v4="1"' not in body_leg
        dd_leg = _dropdown_html(body_leg)
        for legacy_href in ('href="/calibration"', 'href="/pico"', 'href="/testing"', 'href="/config"', 'href="/logs"', 'href="/update"'):
            assert legacy_href in dd_leg
        assert "Advanced / Legacy" not in dd_leg
        assert 'href="/board-v4"' not in dd_leg
        assert _re.search(r'id="strip-setup-btn"[^>]*href="/calibration#strobe"', body_leg)
        assert 'href="/calibration#strobe"' in _modal_html(body_leg)

        cfg_leg = c_leg.get("/config")
        assert cfg_leg.status_code == 200
        assert 'id="v4-config-banner"' not in cfg_leg.text
    finally:
        srv_leg.db.close()

