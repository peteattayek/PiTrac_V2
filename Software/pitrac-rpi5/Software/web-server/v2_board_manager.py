# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Board v4 Unix-socket client to pitrac-boardd (Rev 3.1 §2.3, §3, §5).

Runs under the least-privilege `pitrac-web` user: NEVER touches /dev/ttyAMA0,
spidev, /dev/gpiomem0, GPIO22/24/25/26, or video/i2c devices directly.
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import socket
import subprocess
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

DEFAULT_BOARDD_SOCKET = "/run/pitrac-boardd/board.sock"
SHUTDOWN_HOOK_PATH = "/usr/lib/systemd/system-shutdown/pitrac-rpi5-on.shutdown"
DEFAULT_OTA_IMAGE_DIRS = (
    "/var/lib/pitrac/ota_images",
    "/usr/lib/pitrac/boardd/ota_images",
)


def _parse_strobe_amps(text: str) -> Dict[str, Optional[float]]:
    plateau = None
    peak = None
    charge_mc = None
    m_pl = re.search(r"([0-9]+(?:\.[0-9]+)?)\s*A\s+plateau", text, re.I)
    if m_pl:
        plateau = float(m_pl.group(1))
    m_pk = re.search(r"peak\s+([0-9]+(?:\.[0-9]+)?)\s*A", text, re.I)
    if m_pk:
        peak = float(m_pk.group(1))
    m_q = re.search(r"measured\s+charge\s+([0-9]+(?:\.[0-9]+)?)\s*mC", text, re.I)
    if m_q:
        charge_mc = float(m_q.group(1))
    if plateau is None and "no current pulse" in text.lower():
        plateau = 0.0
        peak = 0.0
    return {"plateau_amps": plateau, "peak_amps": peak, "charge_mc": charge_mc}


def _parse_strobe_cal_result(text: str) -> Dict[str, Any]:
    out: Dict[str, Any] = {
        "solved": False,
        "level": None,
        "gate_percent": None,
        "confirm_mean_amps": None,
        "session_cap_level": None,
        "session_cap_percent": None,
    }
    # Match exact 1.64 cli.c format:
    #   SOLVED: level 437 (42.68 %, TP3 nominal 5.29 V) for 9.00 A.
    #     confirmation mean 8.999 A (-0.0 %) over 3 pulses: every pulse within 5 % -- PASS
    #     Session cap: level 462 (45.12 %, TP3 nominal 5.60 V).
    m_solved = re.search(r"SOLVED:\s*level\s+(\d+)\s*\(([0-9]+(?:\.[0-9]+)?)\s*%", text, re.I)
    if m_solved:
        out["level"] = int(m_solved.group(1))
        out["gate_percent"] = float(m_solved.group(2))
    else:
        m_lvl = re.search(r"level\s+(\d+)\s*\(([0-9]+(?:\.[0-9]+)?)\s*%", text, re.I)
        if m_lvl:
            out["level"] = int(m_lvl.group(1))
            out["gate_percent"] = float(m_lvl.group(2))

    m_mean = re.search(r"(?:confirmation\s+mean|confirmed\s+mean|mean)\s+([0-9]+(?:\.[0-9]+)?)\s*A", text, re.I)
    if m_mean:
        out["confirm_mean_amps"] = float(m_mean.group(1))

    m_cap = re.search(r"Session\s+cap:\s*level\s+(\d+)\s*\(([0-9]+(?:\.[0-9]+)?)\s*%", text, re.I)
    if m_cap:
        out["session_cap_level"] = int(m_cap.group(1))
        out["session_cap_percent"] = float(m_cap.group(2))

    amps = _parse_strobe_amps(text)
    out.update(amps)
    if out["confirm_mean_amps"] is None and amps["plateau_amps"] is not None:
        out["confirm_mean_amps"] = amps["plateau_amps"]
    if (
        out["level"] is not None
        and out["confirm_mean_amps"] is not None
        and ("within 5 % -- pass" in text.lower() or "within limits" in text.lower() or m_solved is not None)
        and "do not trust this level" not in text.lower()
        and "cal failed" not in text.lower()
    ):
        out["solved"] = True
    return out


def _parse_strobe_prof_output(text: str) -> Dict[str, Any]:
    res: Dict[str, Any] = {
        "pulses": None,
        "span_us": None,
        "charge_mc": None,
        "lut_hit": None,
        "raw_output": text.strip(),
    }
    m_p = re.search(r"pulses=(\d+)", text)
    if m_p:
        res["pulses"] = int(m_p.group(1))
    m_s = re.search(r"span=(\d+)\s*us", text)
    if m_s:
        res["span_us"] = int(m_s.group(1))
    m_q = re.search(r"charge=([0-9]+(?:\.[0-9]+)?)\s*mC", text)
    if m_q:
        res["charge_mc"] = float(m_q.group(1))
    if "(LUT hit)" in text:
        res["lut_hit"] = True
    elif "FALLBACK" in text:
        res["lut_hit"] = False
    return res


class BoardDaemonUnavailableError(RuntimeError):
    """Raised when pitrac-boardd cannot be reached or returns an error."""


class V2BoardManager:
    """RPC client for pitrac-boardd using Unix domain socket (or injectable transport for tests)."""

    def __init__(
        self,
        socket_path: Optional[str] = None,
        *,
        rpc_fn: Optional[Callable[[Dict[str, Any]], Dict[str, Any]]] = None,
        timeout_sec: float = 5.0,
    ) -> None:
        self.socket_path = socket_path or os.environ.get("PITRAC_BOARDD_SOCKET") or DEFAULT_BOARDD_SOCKET
        self._rpc_fn = rpc_fn
        self.timeout_sec = timeout_sec

    def _open_session_socket(self, *, timeout_sec: Optional[float] = None) -> Optional[socket.socket]:
        if self._rpc_fn is not None:
            return None
        if not hasattr(socket, "AF_UNIX"):
            raise BoardDaemonUnavailableError("AF_UNIX socket unsupported on this host")
        if not Path(self.socket_path).exists():
            raise BoardDaemonUnavailableError(f"pitrac-boardd socket not found at {self.socket_path}")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(float(timeout_sec) if timeout_sec is not None else self.timeout_sec)
        try:
            sock.connect(self.socket_path)
        except OSError as exc:
            sock.close()
            raise BoardDaemonUnavailableError(f"Failed talking to pitrac-boardd ({self.socket_path}): {exc}") from exc
        return sock

    def _call_on_socket(
        self,
        sock: Optional[socket.socket],
        op: str,
        params: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        req = {"op": op, "params": params or {}}
        if self._rpc_fn is not None:
            return self._rpc_fn(req)
        assert sock is not None
        try:
            sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
            buf = bytearray()
            while b"\n" not in buf:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                buf.extend(chunk)
            if not buf:
                raise BoardDaemonUnavailableError("Empty response from pitrac-boardd")
            return json.loads(buf.split(b"\n", 1)[0].decode("utf-8"))
        except OSError as exc:
            raise BoardDaemonUnavailableError(f"Failed talking to pitrac-boardd ({self.socket_path}): {exc}") from exc

    def _call(self, op: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        if self._rpc_fn is not None:
            return self._rpc_fn({"op": op, "params": params or {}})
        sock = self._open_session_socket()
        try:
            return self._call_on_socket(sock, op, params)
        finally:
            if sock is not None:
                sock.close()

    def get_status(self, *, fresh: bool = True) -> Dict[str, Any]:
        """Fetch live status with honest freshness metadata; never returns a cached green light."""
        try:
            resp = self._call("get_status", {"fresh": fresh})
        except BoardDaemonUnavailableError as exc:
            return {
                "reachable": False,
                "stale": True,
                "age_ms": -1,
                "observed_monotonic_ms": 0,
                "busy_lease": None,
                "error": str(exc),
                "gates": {
                    "can_start_diagnostics": False,
                    "can_arm_dry": False,
                    "can_arm_live": False,
                    "can_run_maintenance_or_ota": False,
                    "reconcile_required": True,
                    "reconcile_reason": str(exc),
                    "busy_lease": None,
                },
            }
        if not resp.get("ok"):
            msg = resp.get("message", "pitrac-boardd status error")
            return {
                "reachable": False,
                "stale": True,
                "age_ms": -1,
                "error": msg,
                "gates": {
                    "can_start_diagnostics": False,
                    "can_arm_dry": False,
                    "can_arm_live": False,
                    "can_run_maintenance_or_ota": False,
                    "reconcile_required": True,
                    "reconcile_reason": msg,
                    "busy_lease": None,
                },
            }
        return resp["data"]

    def get_strobe_safety_and_gates(self) -> Dict[str, Any]:
        """Return legacy-compatible strict boolean `safe` + all four Board v4 operational gates."""
        status = self.get_status(fresh=True)
        gates = status.get("gates", {})
        # Strict boolean `safe` governs starting pitrac_lm / diagnostics without blocking
        # dry commissioning on live strobe calibration (Rev 3.1 §2.3).
        can_start = bool(gates.get("can_start_diagnostics", False))
        reason = ""
        if not can_start:
            if not status.get("reachable", False):
                reason = f"Board v4 daemon unreachable: {status.get('error', 'pitrac-boardd offline')}"
            elif gates.get("busy_lease"):
                reason = f"Board v4 busy with exclusive lease: {gates['busy_lease']}"
            else:
                reason = gates.get("reconcile_reason") or "Board v4 not ready for diagnostics"
        return {
            "safe": can_start,
            "board_version": 4,
            "reason": reason,
            "reachable": bool(status.get("reachable", False)),
            "stale": bool(status.get("stale", True)),
            "age_ms": status.get("age_ms", -1),
            "gates": gates,
            "capabilities": status.get("capabilities", {}),
            "power_state": status.get("power_state", "UNREACHABLE"),
            "fault": status.get("fault", "UNKNOWN"),
        }

    def get_info(self) -> Dict[str, Any]:
        return self._call("get_info")

    def get_hist(self) -> Dict[str, Any]:
        return self._call("get_hist")

    def reconcile(self) -> Dict[str, Any]:
        return self._call("reconcile")

    def run_supervised_cal_command(
        self,
        command: str,
        *,
        intent: str = "supervised_cal",
        gate_percent: Optional[float] = None,
        measured_peak_amps: Optional[float] = None,
        timeout_sec: float = 45.0,
    ) -> Dict[str, Any]:
        """Acquire SUPERVISED_CAL lease, execute one guarded CLI command, and release lease on ONE persistent socket."""
        sock = self._open_session_socket(timeout_sec=timeout_sec)
        try:
            lease_resp = self._call_on_socket(sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]
            try:
                params: Dict[str, Any] = {"command": command, "intent": intent}
                if gate_percent is not None:
                    params["gate_percent"] = gate_percent
                if measured_peak_amps is not None:
                    params["measured_peak_amps"] = measured_peak_amps
                return self._call_on_socket(sock, "run_supervised_cli", params)
            finally:
                try:
                    self._call_on_socket(sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
        finally:
            if sock is not None:
                sock.close()

    def verify_live_readiness(self) -> Dict[str, Any]:
        """Ask pitrac-boardd to perform a fresh live-strobe readiness check against MCU `strobe live`."""
        return self._call("verify_live_readiness")

    def preview_strobe_profile(
        self,
        *,
        mode: str = "lut",
        speed_mps: float = 40.0,
        hand: str = "rh",
    ) -> Dict[str, Any]:
        """Read-only `strobe prof` pattern planner query (NEVER fires the strobe)."""
        m = mode.strip().lower()
        h = "lh" if hand.strip().lower() == "lh" else "rh"
        v = max(1.0, min(110.0, float(speed_mps)))
        if m == "lut":
            cmd = f"strobe prof lut {v:.1f} {h}"
        elif m in ("driver", "putter"):
            cmd = f"strobe prof {m}"
        elif m == "short":
            cmd = f"strobe prof short {v:.1f}"
        elif m == "mixed":
            cmd = f"strobe prof mixed {v:.1f}"
        else:
            return {"ok": False, "error": "INVALID_MODE", "message": f"Unsupported strobe prof mode '{mode}'"}
        res = self.run_supervised_cal_command(cmd, intent="web_strobe_prof_preview", timeout_sec=15.0)
        if not res.get("ok"):
            return res
        out = res.get("data", {}).get("output", "")
        parsed = _parse_strobe_prof_output(out)
        parsed["command"] = cmd
        return {"ok": True, "data": parsed}

    def run_guided_strobe_calibration(
        self,
        *,
        confirm_live_cal: bool = False,
        target_amps: float = 9.0,
        max_staircase_pct: int = 36,
        step_pause_sec: float = 0.15,
    ) -> Dict[str, Any]:
        """Guided 6c 3%-staircase + `strobe cal <A>` on ONE SUPERVISED_CAL lease with guaranteed DRY disarm.

        Enforces:
        - Explicit confirm_live_cal=True.
        - Safe current cap target_amps in [1.0, 9.0] (matching firmware STROBE_TARGET_CURRENT_A).
        - Pre-arm `beam off` + `adc 0 4096` quiescent baseline read.
        - 3% staircase up to min(max_staircase_pct, 42)% with hard 30% open-load stop (< 0.1 A -> ABORT).
        - `strobe cal <target_amps>` bisection solve with 45 s socket timeout.
        - Mandatory `strobe live off` in `finally:` so Board 5 ALWAYS returns to DRY.
        """
        if not confirm_live_cal:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "Explicit confirm_live_cal=true required before firing live strobe calibration.",
            }
        target_a = max(1.0, min(9.0, float(target_amps)))
        ceil_pct = max(24, min(42, int(max_staircase_pct)))

        sock = self._open_session_socket(timeout_sec=45.0)
        lease_id: Optional[str] = None
        armed_live = False
        staircase: List[Dict[str, Any]] = []
        baseline_adc0 = ""
        try:
            lease_resp = self._call_on_socket(sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]

            def run_cli(cmd: str, intent: str, extra: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
                p: Dict[str, Any] = {"command": cmd, "intent": intent}
                if extra:
                    p.update(extra)
                return self._call_on_socket(sock, "run_supervised_cli", p)

            # Ensure beam is off and sample quiescent ADC0
            run_cli("beam off", "web_strobe_cal_beam_off")
            r_b0 = run_cli("adc 0 4096", "web_strobe_cal_adc0")
            baseline_adc0 = r_b0.get("data", {}).get("output", "").strip()

            r_arm = run_cli("strobe live on confirm", "web_strobe_cal_arm")
            arm_out = r_arm.get("data", {}).get("output", "")
            if not r_arm.get("ok") or r_arm.get("data", {}).get("status", 1) != 0 or "REFUSED" in arm_out:
                return {"ok": False, "error": "ARM_FAILED", "message": arm_out.strip() or str(r_arm)}
            armed_live = True

            last_amps = 0.0
            for pct in range(0, ceil_pct + 1, 3):
                extra: Dict[str, Any] = {}
                if pct >= 30:
                    extra["gate_percent"] = float(pct)
                    extra["measured_peak_amps"] = last_amps
                r_g = run_cli(f"strobe gate {pct}", "web_strobe_cal_gate", extra)
                out_g = r_g.get("data", {}).get("output", str(r_g))
                if not r_g.get("ok") or "REFUSED" in out_g or "ERR:" in out_g:
                    return {
                        "ok": False,
                        "error": "STAIRCASE_STOPPED",
                        "message": out_g.strip(),
                        "baseline_adc0": baseline_adc0,
                        "staircase": staircase,
                    }
                if step_pause_sec > 0:
                    time.sleep(min(step_pause_sec, 0.25))
                r_p = run_cli("strobe pulse 20", "web_strobe_cal_pulse")
                out_p = r_p.get("data", {}).get("output", str(r_p))
                if any(b in out_p for b in ("FAULT", "OVERCURRENT", "CLAMP", "NOT CLEAN", "live mode ended", "NOT FIRED")):
                    return {
                        "ok": False,
                        "error": "FIRMWARE_GUARD",
                        "message": out_p.strip(),
                        "baseline_adc0": baseline_adc0,
                        "staircase": staircase,
                    }
                parsed = _parse_strobe_amps(out_p)
                pl_a = parsed["plateau_amps"]
                staircase.append(
                    {
                        "gate_percent": pct,
                        "plateau_amps": pl_a,
                        "peak_amps": parsed["peak_amps"],
                        "charge_mc": parsed["charge_mc"],
                    }
                )
                if pl_a is not None:
                    last_amps = pl_a
                if pct >= 30 and (pl_a is None or pl_a < 0.1):
                    return {
                        "ok": False,
                        "error": "OPEN_LOAD_STOP",
                        "message": f"Hard 30% open-load stop at {pct}% ({pl_a} A < 0.1 A).",
                        "baseline_adc0": baseline_adc0,
                        "staircase": staircase,
                    }
                if pl_a is not None and pl_a >= target_a:
                    break

            r_cal = run_cli(f"strobe cal {target_a:.1f}", "web_strobe_cal_solve")
            cal_out = r_cal.get("data", {}).get("output", str(r_cal))
            if not r_cal.get("ok") or any(b in cal_out for b in ("FAULT", "OVERCURRENT", "CLAMP", "REFUSED", "ERR:")):
                return {
                    "ok": False,
                    "error": "CAL_FAILED",
                    "message": cal_out.strip(),
                    "baseline_adc0": baseline_adc0,
                    "staircase": staircase,
                }
            cal_parsed = _parse_strobe_cal_result(cal_out)
            cal_parsed["target_amps"] = target_a
            cal_parsed["raw_output"] = cal_out.strip()
            return {
                "ok": True,
                "data": {
                    "baseline_adc0": baseline_adc0,
                    "staircase": staircase,
                    "cal": cal_parsed,
                    "disarmed": True,
                },
            }
        finally:
            can_call = sock is not None or self._rpc_fn is not None
            if armed_live and can_call:
                try:
                    self._call_on_socket(
                        sock,
                        "run_supervised_cli",
                        {"command": "strobe live off", "intent": "web_strobe_cal_mandatory_disarm"},
                    )
                except Exception:
                    pass
            if lease_id is not None and can_call:
                try:
                    self._call_on_socket(sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
            if sock is not None:
                sock.close()

    def list_ota_images(self, search_dirs: Optional[List[str]] = None) -> Dict[str, Any]:
        """List staged `.bin` firmware images with exact sizes and SHA-256 digests."""
        dirs = search_dirs if search_dirs is not None else list(DEFAULT_OTA_IMAGE_DIRS)
        images: List[Dict[str, Any]] = []
        seen_paths: set[str] = set()
        for d in dirs:
            dp = Path(d)
            if not dp.is_dir():
                continue
            for fp in sorted(dp.glob("*.bin"), key=lambda p: p.stat().st_mtime, reverse=True):
                key = str(fp.resolve())
                if key in seen_paths:
                    continue
                seen_paths.add(key)
                try:
                    data = fp.read_bytes()
                except OSError:
                    continue
                images.append(
                    {
                        "name": fp.name,
                        "path": str(fp),
                        "size": len(data),
                        "sha256": hashlib.sha256(data).hexdigest().upper(),
                        "mtime": int(fp.stat().st_mtime),
                    }
                )
        try:
            info = self.get_info()
        except BoardDaemonUnavailableError:
            info = {}
        board_info = info.get("data") if isinstance(info, dict) and info.get("ok") else None
        cap = board_info.get("capacity") if isinstance(board_info, dict) else None
        for item in images:
            item["fits_capacity"] = (item["size"] <= cap) if isinstance(cap, int) else None
        return {"ok": True, "data": {"capacity": cap, "board_info": board_info, "images": images}}

    def save_uploaded_ota_image(
        self,
        filename: str,
        payload: bytes,
        *,
        dest_dir: str = DEFAULT_OTA_IMAGE_DIRS[0],
    ) -> Dict[str, Any]:
        """Validate and save an uploaded `.bin` firmware image for OTA preflight/apply."""
        safe_name = re.sub(r"[^A-Za-z0-9._-]", "_", Path(filename or "pitrac_upload.bin").name)
        if not safe_name.lower().endswith(".bin"):
            return {"ok": False, "error": "INVALID_FILENAME", "message": "Firmware upload must be a .bin file"}
        if not payload or len(payload) > 512 * 1024:
            return {"ok": False, "error": "INVALID_SIZE", "message": "Firmware .bin must be 1..524288 bytes"}
        dp = Path(dest_dir)
        dp.mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(dp, 0o755)
        except OSError:
            pass
        out_path = dp / safe_name
        out_path.write_bytes(payload)
        try:
            os.chmod(out_path, 0o644)
        except OSError:
            pass
        sha = hashlib.sha256(payload).hexdigest().upper()
        return {
            "ok": True,
            "data": {
                "name": safe_name,
                "path": str(out_path),
                "size": len(payload),
                "sha256": sha,
            },
        }

    def ota_preflight(self, image_path: str, expected_sha256: str, *, allow_non_newer: bool = False) -> Dict[str, Any]:
        return self._call(
            "ota_preflight",
            {
                "image_path": image_path,
                "expected_sha256": expected_sha256,
                "allow_non_newer": allow_non_newer,
            },
        )

    def ota_apply(self, image_path: str, expected_sha256: str, *, allow_non_newer: bool = False) -> Dict[str, Any]:
        sock = self._open_session_socket(timeout_sec=90.0)
        try:
            lease_resp = self._call_on_socket(sock, "acquire_lease", {"kind": "OTA_UPDATE", "require_camera_release": True})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]
            try:
                return self._call_on_socket(
                    sock,
                    "ota_apply",
                    {
                        "image_path": image_path,
                        "expected_sha256": expected_sha256,
                        "allow_non_newer": allow_non_newer,
                    },
                )
            finally:
                try:
                    self._call_on_socket(sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
        finally:
            if sock is not None:
                sock.close()

    def ota_reconcile(self) -> Dict[str, Any]:
        return self._call("ota_reconcile")

    def check_shutdown_hook(self, hook_path: str = SHUTDOWN_HOOK_PATH) -> Dict[str, Any]:
        """Run `sh <hook> check` and parse stdout text (NEVER relying on exit code 0 alone!)."""
        try:
            proc = subprocess.run(
                ["sh", hook_path, "check"],
                capture_output=True,
                text=True,
                timeout=5,
                check=False,
            )
        except Exception as exc:
            return {"ok": False, "error": str(exc)}
        return self._call("parse_shutdown_check", {"stdout": proc.stdout or proc.stderr})
