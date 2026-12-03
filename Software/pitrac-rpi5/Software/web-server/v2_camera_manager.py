# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Least-privilege Board v4 native Mira220 camera & RAW12 calibration client.

Runs inside `pitrac-web` (which has ZERO video/i2c/gpio/sudo privileges).
All physical camera operations execute in `pitrac-camd` under `pitrac-cam`
over `/run/pitrac-camd/camd.sock` with kernel SO_PEERCRED and `/run/pitrac-camera/camera.lock`.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import socket
import sys
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

DEFAULT_CAMD_SOCKET = "/run/pitrac-camd/camd.sock"
DEFAULT_CHARUCO_DIR = "/var/lib/pitrac/shots/charuco_v4"
DEFAULT_IMAGES_DIR = "/var/lib/pitrac/images"


class CamDaemonUnavailableError(RuntimeError):
    """Raised when pitrac-camd cannot be reached or returns an invalid reply."""


def _parse_plateau_amps(text: str) -> Optional[float]:
    m = re.search(r"(?:plateau|settled|peak)[^0-9]*([0-9]+(?:\.[0-9]+)?)\s*A", text, re.I)
    if m:
        return float(m.group(1))
    m2 = re.search(r"([0-9]+(?:\.[0-9]+)?)\s*A\b", text)
    if m2:
        return float(m2.group(1))
    if "no current pulse" in text.lower():
        return 0.0
    return None


def _count_charuco_corners_in_jpeg(jpeg_path: str) -> Dict[str, Any]:
    """Quick live ChArUco corner count feedback on an 8-bit preview JPEG (DICT_5X5_250, 11x8, 20/15mm)."""
    try:
        import cv2
    except Exception:
        return {"available": False, "corners": 0, "markers": 0}
    img = cv2.imread(jpeg_path, cv2.IMREAD_GRAYSCALE)
    if img is None:
        return {"available": False, "corners": 0, "markers": 0}
    aruco = cv2.aruco
    dictionary = aruco.getPredefinedDictionary(aruco.DICT_5X5_250)
    board = aruco.CharucoBoard((11, 8), 0.020, 0.015, dictionary)
    detector = aruco.CharucoDetector(board)
    corners, ids, marker_corners, marker_ids = detector.detectBoard(img)
    n_corners = int(len(ids)) if ids is not None else 0
    n_markers = int(len(marker_ids)) if marker_ids is not None else 0
    return {"available": True, "corners": n_corners, "markers": n_markers}


class V2CameraManager:
    """Unix-socket client for pitrac-camd + interactive M5a RAW12 ChArUco calibration controller."""

    def __init__(
        self,
        socket_path: Optional[str] = None,
        *,
        charuco_dir: Optional[str] = None,
        images_dir: Optional[str] = None,
        rpc_fn: Optional[Callable[[Dict[str, Any]], Dict[str, Any]]] = None,
        timeout_sec: float = 20.0,
    ) -> None:
        self.socket_path = socket_path or os.environ.get("PITRAC_CAMD_SOCKET") or DEFAULT_CAMD_SOCKET
        self.charuco_dir = Path(charuco_dir or os.environ.get("PITRAC_CHARUCO_DIR") or DEFAULT_CHARUCO_DIR)
        self.images_dir = Path(images_dir or os.environ.get("PITRAC_IMAGES_DIR") or DEFAULT_IMAGES_DIR)
        self._rpc_fn = rpc_fn
        self.timeout_sec = timeout_sec

    def _call(self, req: Dict[str, Any]) -> Dict[str, Any]:
        if self._rpc_fn is not None:
            return self._rpc_fn(req)
        if not hasattr(socket, "AF_UNIX"):
            raise CamDaemonUnavailableError("AF_UNIX socket unsupported on this host")
        if not Path(self.socket_path).exists():
            raise CamDaemonUnavailableError(f"pitrac-camd socket not found at {self.socket_path}")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(self.timeout_sec)
        try:
            sock.connect(self.socket_path)
            sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
            buf = bytearray()
            while b"\n" not in buf:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                buf.extend(chunk)
            if not buf:
                raise CamDaemonUnavailableError("Empty response from pitrac-camd")
            return json.loads(buf.split(b"\n", 1)[0].decode("utf-8"))
        except OSError as exc:
            raise CamDaemonUnavailableError(f"Failed talking to pitrac-camd ({self.socket_path}): {exc}") from exc
        finally:
            sock.close()

    def get_status(self) -> Dict[str, Any]:
        try:
            resp = self._call({"op": "status"})
        except CamDaemonUnavailableError as exc:
            return {
                "reachable": False,
                "discovered": False,
                "lock_busy": False,
                "yolo_ready": False,
                "error": str(exc),
            }
        if not resp.get("ok"):
            return {
                "reachable": True,
                "discovered": False,
                "lock_busy": resp.get("error") == "CAMERA_BUSY",
                "yolo_ready": False,
                "error": resp.get("message", "pitrac-camd error"),
            }
        data = dict(resp.get("data", {}))
        data["reachable"] = True
        return data

    def capture_snapshot(
        self,
        *,
        camera: str = "both",
        exposure_us: int = 25000,
        yolo: bool = False,
        quality: int = 82,
    ) -> Dict[str, Any]:
        if camera not in ("cam0", "cam1", "both"):
            return {"ok": False, "error": "INVALID_CAMERA", "message": "camera must be cam0, cam1, or both"}
        exp = max(50, min(250000, int(exposure_us)))
        out_prefix = str(self.images_dir / "v4_preview")
        try:
            resp = self._call(
                {
                    "op": "snapshot",
                    "camera": camera,
                    "exposure_us": exp,
                    "yolo": bool(yolo),
                    "quality": max(40, min(98, int(quality))),
                    "out_prefix": out_prefix,
                }
            )
        except CamDaemonUnavailableError as exc:
            return {"ok": False, "error": "CAMD_UNAVAILABLE", "message": str(exc)}
        if not resp.get("ok"):
            return resp
        ts = int(time.time() * 1000)
        data = resp.get("data", {})
        for role in ("cam0", "cam1"):
            if role in data and "path" in data[role]:
                fname = Path(data[role]["path"]).name
                data[role]["image_url"] = f"/images/{fname}?t={ts}"
        return {"ok": True, "data": data}

    @staticmethod
    def classify_ambient_nir(cam0: Dict[str, Any], cam1: Dict[str, Any]) -> Dict[str, Any]:
        """Classify dry ambient 850 nm NIR floor (I6) from dual-Mira220 dark snapshots."""
        m0 = float(cam0.get("mean", 0.0))
        m1 = float(cam1.get("mean", 0.0))
        x0 = float(cam0.get("max", 0.0))
        x1 = float(cam1.get("max", 0.0))
        worst_mean = max(m0, m1)
        worst_max = max(x0, x1)
        # Classify primarily by frame mean so isolated hot CMOS pixels (e.g. 135 DN at 25 ms)
        # on a dark sensor never trigger false glare alarms; only near-saturation (>= 245 DN)
        # downgrades a dark frame from EXCELLENT to OK.
        if worst_mean <= 25.0 and worst_max < 245.0:
            grade = "EXCELLENT"
            warning = ""
        elif worst_mean <= 45.0:
            grade = "OK"
            if worst_max >= 245.0:
                warning = "Localized bright/saturated spot in dark frame; overall ambient NIR is low."
            else:
                warning = "Low ambient NIR detected; strobe contrast remains strong."
        elif worst_mean <= 85.0:
            grade = "ELEVATED_GLARE"
            warning = "Moderate ambient 850 nm glare detected — shade direct sunlight or reduce exposure."
        else:
            grade = "HIGH_SUNLIGHT_GLARE"
            warning = "High ambient NIR glare! Direct sunlight or IR source may degrade ball/dimple contrast."
        return {
            "grade": grade,
            "healthy": grade in ("EXCELLENT", "OK"),
            "worst_mean": round(worst_mean, 2),
            "worst_max": round(worst_max, 1),
            "warning": warning,
        }

    def check_ambient_nir_health(self, *, exposure_us: int = 25000) -> Dict[str, Any]:
        """Run a dry dual-Mira220 dark frame check (no strobe) to measure ambient NIR glare (I6)."""
        snap = self.capture_snapshot(camera="both", exposure_us=exposure_us, yolo=False, quality=80)
        if not snap.get("ok"):
            return snap
        data = snap["data"]
        c0 = data.get("cam0", {})
        c1 = data.get("cam1", {})
        health = self.classify_ambient_nir(c0, c1)
        health["exposure_us"] = int(exposure_us)
        health["cam0"] = {
            "mean": c0.get("mean", 0.0),
            "max": c0.get("max", 0.0),
            "sharpness": c0.get("sharpness", 0.0),
            "image_url": c0.get("image_url"),
        }
        health["cam1"] = {
            "mean": c1.get("mean", 0.0),
            "max": c1.get("max", 0.0),
            "sharpness": c1.get("sharpness", 0.0),
            "image_url": c1.get("image_url"),
        }
        return {"ok": True, "data": health}

    def capture_guarded_flash_snapshot(
        self,
        board_manager: Any,
        *,
        confirm_live_flash: bool = False,
        target_amps: float = 3.5,
        pulse_us: int = 50,
        exposure_us: int = 120000,
        yolo: bool = True,
    ) -> Dict[str, Any]:
        """Guarded single-flash dual-Mira220 snapshot via pitrac-boardd + pitrac-camd.

        Strictly enforces:
        - Explicit operator confirmation (`confirm_live_flash=True`).
        - Safe current cap (target_amps <= 6.0 A, pulse_us <= 80 us).
        - 3%-stepped staircase with ADC0 readback and 30% open-load stop (< 0.1 A -> ABORT).
        - Mandatory `strobe live off` in `finally:` so Board 5 always returns to DRY.
        """
        if not confirm_live_flash:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "Explicit confirm_live_flash=true required (verify garage clear, eyes clear, heatsink verified).",
            }
        target_a = max(0.5, min(6.0, float(target_amps)))
        p_us = max(10, min(80, int(pulse_us)))
        exp_us = max(20000, min(200000, int(exposure_us)))

        if not hasattr(socket, "AF_UNIX") or not Path(self.socket_path).exists():
            return {"ok": False, "error": "CAMD_UNAVAILABLE", "message": f"pitrac-camd socket missing at {self.socket_path}"}

        board_sock = board_manager._open_session_socket()
        lease_id: Optional[str] = None
        armed_live = False
        staircase: List[Dict[str, Any]] = []
        flash_output = ""
        try:
            lease_resp = board_manager._call_on_socket(board_sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]

            r_arm = board_manager._call_on_socket(
                board_sock,
                "run_supervised_cli",
                {"command": "strobe live on confirm", "intent": "web_guarded_flash_arm"},
            )
            if not r_arm.get("ok") or r_arm.get("data", {}).get("status", 1) != 0:
                return {"ok": False, "error": "ARM_FAILED", "message": r_arm.get("data", {}).get("output", str(r_arm))}
            armed_live = True

            # Safe 3%-stepped staircase up to target_a (hard stop at >= 30% open-load < 0.1 A or 42% cap)
            reached_gate: Optional[int] = None
            last_amps = 0.0
            for pct in range(0, 45, 3):
                params: Dict[str, Any] = {"command": f"strobe gate {pct}", "intent": "web_flash_staircase"}
                if pct >= 30:
                    params["gate_percent"] = float(pct)
                    params["measured_peak_amps"] = last_amps
                r_g = board_manager._call_on_socket(board_sock, "run_supervised_cli", params)
                out_g = r_g.get("data", {}).get("output", str(r_g))
                if not r_g.get("ok") or "REFUSED" in out_g or "ERR:" in out_g:
                    return {"ok": False, "error": "STAIRCASE_STOPPED", "message": out_g.strip(), "staircase": staircase}
                time.sleep(0.12)
                r_p = board_manager._call_on_socket(
                    board_sock,
                    "run_supervised_cli",
                    {"command": "strobe pulse 20", "intent": "web_flash_staircase_pulse"},
                )
                out_p = r_p.get("data", {}).get("output", str(r_p))
                amps = _parse_plateau_amps(out_p)
                staircase.append({"gate_percent": pct, "amps": amps})
                if any(b in out_p for b in ("FAULT", "OVERCURRENT", "CLAMP", "NOT CLEAN", "live mode ended", "NOT FIRED")):
                    return {"ok": False, "error": "FIRMWARE_GUARD", "message": out_p.strip(), "staircase": staircase}
                if amps is not None:
                    last_amps = amps
                if pct >= 30 and (amps is None or amps < 0.1):
                    return {
                        "ok": False,
                        "error": "OPEN_LOAD_STOP",
                        "message": f"Hard 30% open-load stop triggered at {pct}% ({amps} A < 0.1 A).",
                        "staircase": staircase,
                    }
                if amps is not None and amps >= target_a:
                    reached_gate = pct
                    break

            if reached_gate is None:
                return {
                    "ok": False,
                    "error": "TARGET_NOT_REACHED",
                    "message": f"Did not reach {target_a:.1f} A within safe 42% gate ceiling.",
                    "staircase": staircase,
                }

            # Open two-stage flash_capture on pitrac-camd
            cam_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            cam_sock.settimeout(self.timeout_sec)
            try:
                cam_sock.connect(self.socket_path)
                req = {
                    "op": "flash_capture",
                    "exposure_us": exp_us,
                    "nframes": 8,
                    "yolo": bool(yolo),
                    "out_prefix": str(self.images_dir / "v4_flash"),
                }
                cam_sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
                fp = cam_sock.makefile("r", encoding="utf-8")
                ready_line = fp.readline()
                if not ready_line:
                    return {"ok": False, "error": "CAMD_EOF", "message": "pitrac-camd closed before cameras_ready"}
                ready_obj = json.loads(ready_line)
                if ready_obj.get("event") != "cameras_ready":
                    return ready_obj

                time.sleep(0.18)
                r_flash = board_manager._call_on_socket(
                    board_sock,
                    "run_supervised_cli",
                    {"command": f"strobe pulse {p_us}", "intent": "web_guarded_flash_pulse"},
                )
                flash_output = r_flash.get("data", {}).get("output", "")

                final_line = fp.readline()
                if not final_line:
                    return {"ok": False, "error": "CAMD_EOF", "message": "pitrac-camd closed before final result"}
                cam_resp = json.loads(final_line)
            finally:
                cam_sock.close()

            if not cam_resp.get("ok"):
                return cam_resp
            ts = int(time.time() * 1000)
            data = cam_resp.get("data", {})
            for role in ("cam0", "cam1"):
                if role in data and "path" in data[role]:
                    fname = Path(data[role]["path"]).name
                    data[role]["image_url"] = f"/images/{fname}?t={ts}"
            data["flash"] = {
                "gate_percent": reached_gate,
                "pulse_us": p_us,
                "measured_amps": _parse_plateau_amps(flash_output),
                "raw_readback": flash_output.strip(),
                "staircase": staircase,
            }
            return {"ok": True, "data": data}
        finally:
            if armed_live and board_sock is not None:
                try:
                    board_manager._call_on_socket(
                        board_sock,
                        "run_supervised_cli",
                        {"command": "strobe live off", "intent": "mandatory_disarm"},
                    )
                except Exception:
                    pass
            if lease_id is not None and board_sock is not None:
                try:
                    board_manager._call_on_socket(board_sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
            if board_sock is not None:
                board_sock.close()

    # ------------------------------------------------------------------
    # Interactive M5a RAW12 (Y12P) ChArUco Calibration Workflow
    # ------------------------------------------------------------------

    def get_charuco_session_status(self) -> Dict[str, Any]:
        cam0_files = sorted((self.charuco_dir / "cam0").glob("*.raw12")) if (self.charuco_dir / "cam0").exists() else []
        cam1_files = sorted((self.charuco_dir / "cam1").glob("*.raw12")) if (self.charuco_dir / "cam1").exists() else []
        cam0_names = {p.name for p in cam0_files}
        cam1_names = {p.name for p in cam1_files}
        paired_count = len(cam0_names & cam1_names)
        w0 = self.charuco_dir / "world" / "cam0" / "frame_0000.raw12"
        w1 = self.charuco_dir / "world" / "cam1" / "frame_0000.raw12"
        has_world_pose = w0.exists() and w1.exists()
        return {
            "session_dir": str(self.charuco_dir),
            "board_spec": {
                "dictionary": "DICT_5X5_250",
                "squares_x": 11,
                "squares_y": 8,
                "square_mm": 20.0,
                "marker_mm": 15.0,
            },
            "cam0_frames": len(cam0_files),
            "cam1_frames": len(cam1_files),
            "paired_frames": paired_count,
            "has_world_pose": has_world_pose,
            "target_frames": 25,
            "min_frames": 11,
            "min_stereo_pairs": 9,
            "ready_to_solve": len(cam0_files) >= 11 and len(cam1_files) >= 11,
            "ready_to_solve_stereo": paired_count >= 9 and has_world_pose,
        }

    def capture_charuco_raw12_pair(self, *, exposure_us: int = 25000) -> Dict[str, Any]:
        status = self.get_charuco_session_status()
        next_idx = max(status["cam0_frames"], status["cam1_frames"]) + 1
        try:
            resp = self._call(
                {
                    "op": "capture_raw12",
                    "exposure_us": max(100, min(250000, int(exposure_us))),
                    "session_dir": str(self.charuco_dir),
                    "frame_index": next_idx,
                }
            )
        except CamDaemonUnavailableError as exc:
            return {"ok": False, "error": "CAMD_UNAVAILABLE", "message": str(exc)}
        if not resp.get("ok"):
            return resp
        ts = int(time.time() * 1000)
        data = resp.get("data", {})
        for role in ("cam0", "cam1"):
            if role in data and "preview_path" in data[role]:
                pp = data[role]["preview_path"]
                data[role]["image_url"] = f"/images/{Path(pp).name}?t={ts}"
                data[role]["charuco"] = _count_charuco_corners_in_jpeg(pp)
        data["session"] = self.get_charuco_session_status()
        return {"ok": True, "data": data}

    def capture_world_pose_raw12_pair(self, *, exposure_us: int = 25000) -> Dict[str, Any]:
        """Capture one synchronized RAW12 ChArUco pair for world-axis registration (M6)."""
        world_dir = self.charuco_dir / "world"
        try:
            resp = self._call(
                {
                    "op": "capture_raw12",
                    "exposure_us": max(100, min(250000, int(exposure_us))),
                    "session_dir": str(world_dir),
                    "frame_index": 0,
                }
            )
        except CamDaemonUnavailableError as exc:
            return {"ok": False, "error": "CAMD_UNAVAILABLE", "message": str(exc)}
        if not resp.get("ok"):
            return resp
        ts = int(time.time() * 1000)
        data = resp.get("data", {})
        for role in ("cam0", "cam1"):
            if role in data and "preview_path" in data[role]:
                pp = data[role]["preview_path"]
                data[role]["image_url"] = f"/images/{Path(pp).name}?t={ts}"
                data[role]["charuco"] = _count_charuco_corners_in_jpeg(pp)
        data["session"] = self.get_charuco_session_status()
        return {"ok": True, "data": data}

    def reset_charuco_session(self) -> Dict[str, Any]:
        if self.charuco_dir.exists():
            for base in (self.charuco_dir, self.charuco_dir / "world"):
                for sub in ("cam0", "cam1"):
                    p = base / sub
                    if p.exists():
                        for f in p.glob("*.raw12"):
                            f.unlink(missing_ok=True)
        return {"ok": True, "session": self.get_charuco_session_status()}

    def solve_and_import_raw12(
        self,
        config_manager: Any,
        *,
        lens_id: str = "mira220-stock",
        focus_mark: str = "",
    ) -> Dict[str, Any]:
        """Run offline raw12_charuco_calibrator.py on captured CAM0/CAM1 RAW12 frames and import if validated."""
        tools_dir = Path("/usr/lib/pitrac/ImageProcessing/CameraTools")
        if not (tools_dir / "raw12_charuco_calibrator.py").exists():
            # Fallback for repo-local test runs
            tools_dir = Path(__file__).resolve().parent.parent / "LMSourceCode" / "ImageProcessing" / "CameraTools"
        if str(tools_dir) not in sys.path:
            sys.path.insert(0, str(tools_dir))
        try:
            import raw12_charuco_calibrator as cal
        except Exception as exc:
            return {"ok": False, "error": "CALIBRATOR_UNAVAILABLE", "message": str(exc)}

        from v2_calibration_importer import CalibrationValidationError, import_v2_intrinsics_through_config

        cam_status = self.get_status()
        results: Dict[str, Any] = {}
        all_ok = True
        for role in ("cam0", "cam1"):
            role_dir = self.charuco_dir / role
            raw_files = sorted(role_dir.glob("*.raw12")) if role_dir.exists() else []
            if len(raw_files) < 11:
                results[role] = {
                    "ok": False,
                    "error": "INSUFFICIENT_FRAMES",
                    "message": f"{role.upper()} has {len(raw_files)} RAW12 frames (minimum 11 required for pose-disjoint 8+3 split; 20-25 recommended).",
                }
                all_ok = False
                continue
            try:
                frames = [cal.u16_to_linear_u8(cal.unpack_y12p_to_u16(p.read_bytes())) for p in raw_files]
                cam_info = cam_status.get(role) or {}
                witness = {
                    "i2c_bus": int(cam_info.get("i2c_bus", 10 if role == "cam0" else 11)),
                    "module_id": str(cam_info.get("module", f"mira220-{role}")),
                    "lens_id": str(lens_id or "mira220-stock"),
                    "focus_mark": str(focus_mark or ""),
                }
                solved = cal.calibrate_with_pose_disjoint_holdout(
                    frames,
                    camera_role=role.upper(),
                    physical_witness=witness,
                )
            except Exception as exc:
                results[role] = {"ok": False, "error": "SOLVE_FAILED", "message": str(exc)}
                all_ok = False
                continue

            try:
                imported = import_v2_intrinsics_through_config(config_manager, role.upper(), solved)
                results[role] = {"ok": True, "solve": solved, "imported": imported}
            except CalibrationValidationError as exc:
                results[role] = {"ok": False, "error": "VALIDATION_REJECTED", "message": str(exc), "solve": solved}
                all_ok = False

        return {"ok": all_ok, "results": results, "session": self.get_charuco_session_status()}

    def solve_and_import_stereo_and_world(
        self,
        config_manager: Any,
        *,
        board_placement: str = "vertical_facing_lm",
    ) -> Dict[str, Any]:
        """Solve M6 joint stereo extrinsics (R_10, t_10) + world registration and import if validated."""
        tools_dir = Path("/usr/lib/pitrac/ImageProcessing/CameraTools")
        if not (tools_dir / "raw12_charuco_calibrator.py").exists():
            tools_dir = Path(__file__).resolve().parent.parent / "LMSourceCode" / "ImageProcessing" / "CameraTools"
        if str(tools_dir) not in sys.path:
            sys.path.insert(0, str(tools_dir))
        try:
            import raw12_charuco_calibrator as cal
        except Exception as exc:
            return {"ok": False, "error": "CALIBRATOR_UNAVAILABLE", "message": str(exc)}

        from v2_calibration_importer import CalibrationValidationError, import_v2_stereo_through_config

        c0_intr = config_manager.get_config("gs_config.board_v4.calibration.cam0.intrinsics")
        c1_intr = config_manager.get_config("gs_config.board_v4.calibration.cam1.intrinsics")
        if not (isinstance(c0_intr, dict) and c0_intr.get("status") == "validated" and isinstance(c1_intr, dict) and c1_intr.get("status") == "validated"):
            return {
                "ok": False,
                "error": "INTRINSICS_REQUIRED",
                "message": "Solve & import validated CAM0 and CAM1 intrinsics first before solving stereo extrinsics.",
            }

        cam0_dir = self.charuco_dir / "cam0"
        cam1_dir = self.charuco_dir / "cam1"
        cam0_map = {p.name: p for p in sorted(cam0_dir.glob("*.raw12"))} if cam0_dir.exists() else {}
        cam1_map = {p.name: p for p in sorted(cam1_dir.glob("*.raw12"))} if cam1_dir.exists() else {}
        common_names = sorted(set(cam0_map.keys()) & set(cam1_map.keys()))
        if len(common_names) < 9:
            return {
                "ok": False,
                "error": "INSUFFICIENT_STEREO_PAIRS",
                "message": f"Found {len(common_names)} synchronized RAW12 pairs (minimum 9 required for pose-disjoint 6+3 stereo solve).",
            }

        w0_path = self.charuco_dir / "world" / "cam0" / "frame_0000.raw12"
        w1_path = self.charuco_dir / "world" / "cam1" / "frame_0000.raw12"
        if not w0_path.exists():
            return {
                "ok": False,
                "error": "WORLD_POSE_REQUIRED",
                "message": "Capture a leveled target-line World-Reference Pose first before solving Stereo + World.",
            }

        try:
            pairs = [
                (
                    cal.u16_to_linear_u8(cal.unpack_y12p_to_u16(cam0_map[name].read_bytes())),
                    cal.u16_to_linear_u8(cal.unpack_y12p_to_u16(cam1_map[name].read_bytes())),
                )
                for name in common_names
            ]
            w0_img = cal.u16_to_linear_u8(cal.unpack_y12p_to_u16(w0_path.read_bytes()))
            w1_img = cal.u16_to_linear_u8(cal.unpack_y12p_to_u16(w1_path.read_bytes())) if w1_path.exists() else None
            solved = cal.calibrate_stereo_and_world(
                pairs,
                (w0_img, w1_img),
                c0_intr,
                c1_intr,
                board_placement=board_placement,
            )
        except Exception as exc:
            return {"ok": False, "error": "STEREO_SOLVE_FAILED", "message": str(exc)}

        try:
            imported = import_v2_stereo_through_config(config_manager, solved)
        except CalibrationValidationError as exc:
            return {
                "ok": False,
                "error": "VALIDATION_REJECTED",
                "message": str(exc),
                "solve": solved,
                "session": self.get_charuco_session_status(),
            }

        return {
            "ok": True,
            "solve": solved,
            "imported": imported,
            "session": self.get_charuco_session_status(),
        }
