# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Board v4 Unix-socket client to pitrac-boardd (Rev 3.1 §2.3, §3, §5).

Runs under the least-privilege `pitrac-web` user: NEVER touches /dev/ttyAMA0,
spidev, /dev/gpiomem0, GPIO22/24/25/26, or video/i2c devices directly.
"""

from __future__ import annotations

import hashlib
import json
import math
import os
import re
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

DEFAULT_BOARDD_SOCKET = "/run/pitrac-boardd/board.sock"
SHUTDOWN_HOOK_PATH = "/usr/lib/systemd/system-shutdown/pitrac-rpi5-on.shutdown"
DEFAULT_OTA_IMAGE_DIRS = (
    "/var/lib/pitrac/ota_images",
    "/usr/lib/pitrac/boardd/ota_images",
)
MAX_OTA_IMAGE_BYTES = 1016 * 1024  # 1,016 KiB (1,040,384 B: RP2354B A/B slot minus 8 KiB config_store)

PIV_PERIOD_MIN_US = 4500
PIV_PERIOD_MAX_US = 25000
PIV_PERIOD_DEFAULT_US = 11500
BEAM_PATH_MIN_MM = 0.01
BEAM_PATH_MAX_MM = 1000.0
BEAM_PATH_DEFAULT_MM = 38.0
TARGET_A_DEFAULT = 9.0
STROBE_CAL_REUSE_TOL_A = 0.05
STROBE_CAL_WARM_REARM_TOL_A = 0.10
PLAY_MODES = frozenset({"auto", "full_swing", "putt"})
EXPOSURE_MODES = frozenset({"indoor", "outdoor"})
OUTDOOR_HOLD_MIN_US = 110
OUTDOOR_HOLD_MAX_US = 500
OUTDOOR_HOLD_DEFAULT_US = 120
OUTDOOR_MAX_HOLD0_MIN_US = 110
OUTDOOR_MAX_HOLD0_MAX_US = 2500
OUTDOOR_MAX_HOLD0_DEFAULT_US = 1500
SHOT_GAIN_ALLOWED = frozenset({4, 8})
SHOT_GAIN_DEFAULT = 8

_UNSET = object()


def recommended_piv_period_us_for_roi_height(roi_h: int) -> int:
    """Return recommended FW 1.82 PIV frame period (us) for Mira220 vertical ROI height.

    Mirrors pitrac_boardd.daemon.recommended_piv_period_us_for_roi_height:
      1400 -> 11500, 1000 -> 8350, 900 -> 7550, 64 -> 4500.
    """
    if type(roi_h) is not int or roi_h < 64 or roi_h > 1400 or (roi_h % 4) != 0:
        raise ValueError("roi_h must be an integer in [64, 1400] divisible by 4")
    raw_us = (5000 + 95 * roi_h + 11) // 12
    rounded_us = ((raw_us + 49) // 50) * 50
    return max(PIV_PERIOD_MIN_US, min(PIV_PERIOD_MAX_US, rounded_us))


def is_in_ram_strobe_cal_valid(
    strobe_cal: Any,
    target_amps: float,
    *,
    tolerance_amps: float = STROBE_CAL_REUSE_TOL_A,
) -> bool:
    """Return True iff Board 5 status reports a valid, confirmed, live-ready calibration for target_amps."""
    if not isinstance(strobe_cal, dict):
        return False
    if strobe_cal.get("confirm_ok") is not True:
        return False
    if strobe_cal.get("ready_for_live_shot") is not True or strobe_cal.get("live_armed") is not True:
        return False
    raw_cal_a = strobe_cal.get("target_a")
    if raw_cal_a is None:
        raw_cal_a = strobe_cal.get("cal_target_a")
    if isinstance(raw_cal_a, bool) or raw_cal_a is None:
        return False
    try:
        cal_a = float(raw_cal_a)
        req_a = float(target_amps)
    except (TypeError, ValueError):
        return False
    if not (math.isfinite(cal_a) and math.isfinite(req_a)):
        return False
    return (2.0 <= req_a <= 9.0 and 0.0 <= tolerance_amps <= STROBE_CAL_REUSE_TOL_A
            and abs(cal_a - req_a) <= (tolerance_amps + 1e-9))


def is_same_boot_strobe_cal_warm_eligible(
    status: Any,
    target_amps: float,
    *,
    tolerance_amps: float = STROBE_CAL_WARM_REARM_TOL_A,
) -> bool:
    """Return True iff boardd status confirms a valid same-boot confirmed strobe_cal for warm re-arm."""
    if not isinstance(status, dict):
        return False
    if status.get("reachable") is not True or status.get("stale") is True:
        return False
    if status.get("power_state") != "RUNNING" or status.get("fault_code") != 0:
        return False
    gates = status.get("gates")
    if isinstance(gates, dict) and gates.get("reconcile_required") is True:
        return False
    strobe_cal = status.get("strobe_cal")
    if not isinstance(strobe_cal, dict):
        return False
    if strobe_cal.get("valid") is not True or strobe_cal.get("confirm_ok") is not True:
        return False
    raw_lvl = strobe_cal.get("level")
    if type(raw_lvl) is not int or raw_lvl <= 0:
        return False
    caps = status.get("capabilities")
    cap_boot = caps.get("boot_session_id") if isinstance(caps, dict) else None
    sup = status.get("sup_status")
    if type(cap_boot) is not int or cap_boot <= 0 or strobe_cal.get("boot_session_id") != cap_boot:
        return False
    if not isinstance(sup, dict) or sup.get("boot_session_id") != cap_boot or sup.get("fault_code") != 0:
        return False
    raw_cal_a = strobe_cal.get("target_a")
    if raw_cal_a is None:
        raw_cal_a = strobe_cal.get("cal_target_a")
    if isinstance(raw_cal_a, bool) or raw_cal_a is None:
        return False
    try:
        cal_a = float(raw_cal_a)
        req_a = float(target_amps)
    except (TypeError, ValueError):
        return False
    if not (math.isfinite(cal_a) and math.isfinite(req_a)):
        return False
    return (
        2.0 <= cal_a <= 9.0
        and 2.0 <= req_a <= 9.0
        and 0.0 <= tolerance_amps <= STROBE_CAL_WARM_REARM_TOL_A
        and abs(cal_a - req_a) <= (tolerance_amps + 1e-9)
    )

ALLOWED_DIAGNOSTICS: Dict[str, str] = {
    "id": "id",
    "stat": "stat",
    "pins": "pins",
    "shot": "shot",
    "shot_cfg": "shot cfg",
    "shot_mic": "shot mic",
    "shot_pat_custom": "shot pat custom",
    "shot_last": "shot last",
    "strobe": "strobe",
    "strobe_live": "strobe live",
    "beam": "beam",
    "detect": "detect",
    "cam": "cam",
    "adc0": "adc 0 4096",
    "adc_ringtest": "adc ringtest 100",
    "upd": "upd",
    "cam_trig_dry": "cam trig 2000 5000",
}

_PULSE_GUARD_MARKERS = (
    "FAULT",
    "OVERCURRENT",
    "CLAMP",
    "NOT CLEAN",
    "live mode ended",
    "NOT FIRED",
    "REFUSED",
    "ERR:",
    "unusable",
)


def is_verified_disarm_response(resp: Any) -> bool:
    """Return True ONLY on an affirmative, clean, completed `strobe live off` response."""
    # This flag is minted only by boardd after both stops and OFF readback.
    return (isinstance(resp, dict) and resp.get("ok") is True and
            isinstance(resp.get("data"), dict) and resp["data"].get("disarmed") is True)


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
        and m_solved is not None and "within 5 % -- pass" in text.lower()
        and "do not trust this level" not in text.lower()
        and "cal failed" not in text.lower()
    ):
        out["solved"] = True
    out["confirm_ok"] = out["solved"]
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
        self._ota_approval_lock = threading.Lock()
        self._approved_ota_preflight: Optional[Dict[str, Any]] = None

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
            if b"\n" not in buf:
                raise BoardDaemonUnavailableError("Incomplete response from pitrac-boardd")
            return json.loads(buf.split(b"\n", 1)[0].decode("utf-8"))
        except (OSError, ValueError, BoardDaemonUnavailableError) as exc:
            sock.close()  # Never interpret a late reply as the next command acknowledgment.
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
            "strobe_cal": status.get("strobe_cal"),
        }

    def get_info(self) -> Dict[str, Any]:
        return self._call("get_info")

    def get_hist(self) -> Dict[str, Any]:
        return self._call("get_hist")

    def get_sup_status(self) -> Dict[str, Any]:
        """Fetch fresh Firmware 1.74+ LINK_SUP_STATUS (0x08); fails closed on pre-1.74 FW."""
        return self._call("get_sup_status")

    def get_shot_ext(self) -> Dict[str, Any]:
        """Fetch Firmware 1.74+ LINK_SHOT_EXT (0x0A) provenance & observables; fails closed on pre-1.74 FW."""
        return self._call("get_shot_ext")

    def sup_cancel(self, *, boot_session_id: int = 0, sup_session_id: int = 0) -> Dict[str, Any]:
        """Cancel a Firmware 1.74+ supervised session and require verified SAFE_OFF_PROVEN."""
        if (
            type(boot_session_id) is not int
            or boot_session_id < 0
            or type(sup_session_id) is not int
            or sup_session_id < 0
        ):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "boot_session_id and sup_session_id must be non-negative integers",
            }
        return self._call(
            "sup_cancel",
            {"boot_session_id": boot_session_id, "sup_session_id": sup_session_id},
        )

    def reconcile(self) -> Dict[str, Any]:
        return self._call("reconcile")

    def run_typed_diagnostic(self, diagnostic: str, *, timeout_sec: float = 20.0) -> Dict[str, Any]:
        """Run one strictly allowlisted read-only/dry diagnostic via pitrac-boardd."""
        diag_key = str(diagnostic or "").strip()
        if diag_key not in ALLOWED_DIAGNOSTICS:
            return {
                "ok": False,
                "error": "INVALID_DIAGNOSTIC",
                "message": f"Unsupported diagnostic '{diag_key}'. Allowed: {', '.join(sorted(ALLOWED_DIAGNOSTICS))}",
            }
        sock = None
        try:
            sock = self._open_session_socket(timeout_sec=timeout_sec)
            if diag_key in ("shot_cfg", "beam", "shot_mic", "shot_pat_custom"):
                return self._call_on_socket(sock, "read_idle_diagnostic", {"diagnostic": diag_key})
            lease_resp = self._call_on_socket(sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]
            try:
                return self._call_on_socket(sock, "run_diagnostic", {"diagnostic": diag_key})
            finally:
                try:
                    self._call_on_socket(sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
        except BoardDaemonUnavailableError as exc:
            return {"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)}
        finally:
            if sock is not None:
                sock.close()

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

    def confirm_live_once(self, request_id: str) -> Dict[str, Any]:
        return self._call("confirm_live_once", {"request_id": request_id, "confirm_one_shot": True})

    def set_beam_duty(self, duty_pct: int) -> Dict[str, Any]:
        """Set Board v4 active light-sheet duty cycle (2..25 %, CR-12 hard-capped)."""
        if type(duty_pct) is not int or not (2 <= duty_pct <= 25):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "beam_duty_pct must be an integer within 2..25 (CR-12 operating limit)",
            }
        return self._call("set_beam_duty", {"beam_duty_pct": duty_pct})

    def request_idle_poweroff(self, *, confirm_poweroff: bool = False) -> Dict[str, Any]:
        """Request orderly Pi+board idle poweroff via pitrac-boardd's least-privilege polkit boundary."""
        return self._call("request_idle_poweroff", {"confirm_poweroff": bool(confirm_poweroff)})

    def disarm_live_session(self) -> Dict[str, Any]:
        """Verify pending continuous LIVE session is disarmed if no LM lease owns it."""
        return self._call("disarm_live_session")

    def sync_optical_timing(
        self,
        *,
        piv_period_us: Any = _UNSET,
        beam_path_mm: Any = _UNSET,
        roi_height: Optional[int] = None,
        exposure_mode: Optional[str] = None,
        outdoor_hold_us: Optional[int] = None,
        outdoor_max_hold0_us: Optional[int] = None,
        apply_now: bool = True,
    ) -> Dict[str, Any]:
        """Sync persisted piv_period_us (None = ROI auto), beam_path_mm, and shutter exposure to pitrac-boardd."""
        params: Dict[str, Any] = {"apply_now": bool(apply_now)}
        if roi_height is not None:
            try:
                recommended_piv_period_us_for_roi_height(roi_height)
            except ValueError as exc:
                return {"ok": False, "error": "INVALID_PARAMS", "message": str(exc)}
            params["roi_height"] = roi_height
        if piv_period_us is not _UNSET:
            if piv_period_us is not None and (
                type(piv_period_us) is not int
                or not (PIV_PERIOD_MIN_US <= piv_period_us <= PIV_PERIOD_MAX_US)
            ):
                return {
                    "ok": False,
                    "error": "INVALID_PARAMS",
                    "message": f"piv_period_us must be None or integer {PIV_PERIOD_MIN_US}..{PIV_PERIOD_MAX_US}",
                }
            params["piv_period_us"] = piv_period_us
        if beam_path_mm is not _UNSET:
            if beam_path_mm is not None:
                if isinstance(beam_path_mm, bool):
                    return {"ok": False, "error": "INVALID_PARAMS", "message": "beam_path_mm must be finite 0.01..1000.0"}
                try:
                    bp_f = float(beam_path_mm)
                except (TypeError, ValueError, OverflowError):
                    return {"ok": False, "error": "INVALID_PARAMS", "message": "beam_path_mm must be finite 0.01..1000.0"}
                if not math.isfinite(bp_f) or not (BEAM_PATH_MIN_MM <= bp_f <= BEAM_PATH_MAX_MM):
                    return {"ok": False, "error": "INVALID_PARAMS", "message": "beam_path_mm must be finite 0.01..1000.0"}
                params["beam_path_mm"] = round(bp_f, 2)
            else:
                params["beam_path_mm"] = None
        if exposure_mode is not None:
            if not isinstance(exposure_mode, str) or exposure_mode not in EXPOSURE_MODES:
                return {"ok": False, "error": "INVALID_PARAMS", "message": "exposure_mode must be 'indoor' or 'outdoor'"}
            params["exposure_mode"] = exposure_mode
        if outdoor_hold_us is not None:
            if type(outdoor_hold_us) is not int or not (OUTDOOR_HOLD_MIN_US <= outdoor_hold_us <= OUTDOOR_HOLD_MAX_US):
                return {"ok": False, "error": "INVALID_PARAMS", "message": f"outdoor_hold_us must be integer {OUTDOOR_HOLD_MIN_US}..{OUTDOOR_HOLD_MAX_US}"}
            params["outdoor_hold_us"] = outdoor_hold_us
        if outdoor_max_hold0_us is not None:
            if type(outdoor_max_hold0_us) is not int or not (OUTDOOR_MAX_HOLD0_MIN_US <= outdoor_max_hold0_us <= OUTDOOR_MAX_HOLD0_MAX_US):
                return {"ok": False, "error": "INVALID_PARAMS", "message": f"outdoor_max_hold0_us must be integer {OUTDOOR_MAX_HOLD0_MIN_US}..{OUTDOOR_MAX_HOLD0_MAX_US}"}
            params["outdoor_max_hold0_us"] = outdoor_max_hold0_us
        return self._call("sync_optical_timing", params)

    def set_exposure_mode(
        self,
        *,
        exposure_mode: str = "indoor",
        outdoor_hold_us: Optional[int] = None,
        outdoor_max_hold0_us: Optional[int] = None,
        shot_gain: Optional[int] = None,
    ) -> Dict[str, Any]:
        """Apply Indoor/Outdoor shutter exposure mode (FW 1.86+) and shot gain via pitrac-boardd."""
        if not isinstance(exposure_mode, str) or exposure_mode not in EXPOSURE_MODES:
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "exposure_mode must be 'indoor' or 'outdoor'",
            }
        params: Dict[str, Any] = {"exposure_mode": exposure_mode}
        if outdoor_hold_us is not None:
            if type(outdoor_hold_us) is not int or not (OUTDOOR_HOLD_MIN_US <= outdoor_hold_us <= OUTDOOR_HOLD_MAX_US):
                return {
                    "ok": False,
                    "error": "INVALID_PARAMS",
                    "message": f"outdoor_hold_us must be integer {OUTDOOR_HOLD_MIN_US}..{OUTDOOR_HOLD_MAX_US}",
                }
            params["outdoor_hold_us"] = outdoor_hold_us
        if outdoor_max_hold0_us is not None:
            if type(outdoor_max_hold0_us) is not int or not (
                OUTDOOR_MAX_HOLD0_MIN_US <= outdoor_max_hold0_us <= OUTDOOR_MAX_HOLD0_MAX_US
            ):
                return {
                    "ok": False,
                    "error": "INVALID_PARAMS",
                    "message": f"outdoor_max_hold0_us must be integer {OUTDOOR_MAX_HOLD0_MIN_US}..{OUTDOOR_MAX_HOLD0_MAX_US}",
                }
            params["outdoor_max_hold0_us"] = outdoor_max_hold0_us
        if shot_gain is not None:
            if type(shot_gain) is not int or shot_gain not in SHOT_GAIN_ALLOWED:
                return {
                    "ok": False,
                    "error": "INVALID_PARAMS",
                    "message": "shot_gain must be integer 4 or 8",
                }
            params["shot_gain"] = shot_gain
        return self._call("set_exposure_mode", params)

    def try_reuse_live_session(
        self,
        *,
        confirm_continuous_live: bool = False,
        target_amps: float = 9.0,
        piv_period_us: Any = _UNSET,
        beam_path_mm: Optional[float] = None,
        roi_height: Optional[int] = None,
        exposure_mode: Optional[str] = None,
        outdoor_hold_us: Optional[int] = None,
        outdoor_max_hold0_us: Optional[int] = None,
        tolerance_amps: float = STROBE_CAL_REUSE_TOL_A,
    ) -> Dict[str, Any]:
        """Reuse a valid in-RAM Board 5 strobe calibration when confirm_ok matches target_amps."""
        if confirm_continuous_live is not True:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "confirm_continuous_live=true required",
            }
        params: Dict[str, Any] = {
            "confirm_continuous_live": True,
            "target_amps": target_amps,
            "tolerance_amps": tolerance_amps,
        }
        if roi_height is not None:
            params["roi_height"] = roi_height
        if piv_period_us is not _UNSET:
            params["piv_period_us"] = piv_period_us
        if beam_path_mm is not None:
            params["beam_path_mm"] = beam_path_mm
        if exposure_mode is not None:
            params["exposure_mode"] = exposure_mode
        if outdoor_hold_us is not None:
            params["outdoor_hold_us"] = outdoor_hold_us
        if outdoor_max_hold0_us is not None:
            params["outdoor_max_hold0_us"] = outdoor_max_hold0_us
        return self._call("reuse_live_session", params)

    def configure_optical_pilot(
        self,
        *,
        path_hundredths_mm: int = 3800,
        confirm_optical_pilot: bool = False,
        gaps_preset: Optional[str] = None,
        pattern_mode: Optional[str] = None,
        short_width_us: Optional[int] = None,
        short_count: Optional[int] = None,
        piv_period_us: Optional[int] = None,
        auto_piv_roi_height: Optional[int] = None,
        timeout_sec: float = 25.0,
    ) -> Dict[str, Any]:
        """Configure OPTICAL_ONLY RAM detection settings on one SUPERVISED_CAL lease."""
        if confirm_optical_pilot is not True or type(path_hundredths_mm) is not int or not (1 <= path_hundredths_mm <= 100000):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "confirm_optical_pilot=true and integer path_hundredths_mm (1..100000) required",
            }
        if gaps_preset is not None and (
            not isinstance(gaps_preset, str)
            or gaps_preset not in ("default", "t1_opt", "wide_halfball", "alt_56", "alt_53")
        ):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "gaps_preset must be 'default', 't1_opt', 'wide_halfball', 'alt_56', or 'alt_53'",
            }
        if pattern_mode is not None and (not isinstance(pattern_mode, str) or pattern_mode not in ("lut", "short")):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "pattern_mode must be 'lut' or 'short'",
            }
        if pattern_mode != "short" and (short_width_us is not None or short_count is not None):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "short_width_us and short_count are only valid when pattern_mode == 'short'",
            }
        if short_width_us is not None and (type(short_width_us) is not int or not (5 <= short_width_us <= 100)):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "short_width_us must be int 5..100",
            }
        if short_count is not None and (type(short_count) is not int or not (2 <= short_count <= 10)):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "short_count must be int 2..10",
            }
        if piv_period_us is not None and (type(piv_period_us) is not int or not (4500 <= piv_period_us <= 25000)):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "piv_period_us must be int 4500..25000",
            }
        sock = None
        try:
            sock = self._open_session_socket(timeout_sec=timeout_sec)
            lease_resp = self._call_on_socket(sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]
            try:
                params: Dict[str, Any] = {
                    "confirm_optical_pilot": True,
                    "path_hundredths_mm": path_hundredths_mm,
                }
                if gaps_preset is not None:
                    params["gaps_preset"] = gaps_preset
                if pattern_mode is not None:
                    params["pattern_mode"] = pattern_mode
                if short_width_us is not None:
                    params["short_width_us"] = short_width_us
                if short_count is not None:
                    params["short_count"] = short_count
                if piv_period_us is not None:
                    params["piv_period_us"] = piv_period_us
                if auto_piv_roi_height is not None:
                    params["auto_piv_roi_height"] = auto_piv_roi_height
                return self._call_on_socket(sock, "configure_optical_pilot", params)
            finally:
                try:
                    self._call_on_socket(sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
        except BoardDaemonUnavailableError as exc:
            return {"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)}
        finally:
            if sock is not None:
                sock.close()

    def configure_mic_only(
        self,
        *,
        preset: str = "t1_a",
        confirm_mic_only: bool = False,
        mic_min_dev: Optional[int] = None,
        mic_snr_mult: Optional[int] = None,
        mic_rise_max_us: Optional[int] = None,
        timeout_sec: float = 25.0,
    ) -> Dict[str, Any]:
        """Configure Firmware 1.74 genuine beam-off MIC_ONLY (+ T1-A) on one SUPERVISED_CAL lease."""
        if confirm_mic_only is not True:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "Explicit confirm_mic_only=true is required",
            }
        if not isinstance(preset, str) or preset not in ("t1_a", "t1_a_20us", "driver", "iron", "wedge", "short", "mixed", "putter"):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "preset must be one of t1_a, t1_a_20us, driver, iron, wedge, short, mixed, putter",
            }
        params: Dict[str, Any] = {"confirm_mic_only": True, "preset": preset}
        for k, v, lo, hi in (
            ("mic_min_dev", mic_min_dev, 12, 2000),
            ("mic_snr_mult", mic_snr_mult, 3, 32),
            ("mic_rise_max_us", mic_rise_max_us, 100, 20000),
        ):
            if v is not None:
                if type(v) is not int or not (lo <= v <= hi):
                    return {"ok": False, "error": "INVALID_PARAMS", "message": f"{k} must be integer {lo}..{hi}"}
                params[k] = v
        if ("mic_snr_mult" in params and "mic_min_dev" not in params) or (
            "mic_rise_max_us" in params and ("mic_min_dev" not in params or "mic_snr_mult" not in params)
        ):
            return {
                "ok": False,
                "error": "INVALID_PARAMS",
                "message": "mic_min_dev, mic_snr_mult, and mic_rise_max_us must be supplied in order",
            }
        sock = None
        try:
            sock = self._open_session_socket(timeout_sec=timeout_sec)
            lease_resp = self._call_on_socket(sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]
            try:
                return self._call_on_socket(sock, "configure_mic_only", params)
            finally:
                try:
                    self._call_on_socket(sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
        except BoardDaemonUnavailableError as exc:
            return {"ok": False, "error": "BOARD_UNAVAILABLE", "message": str(exc)}
        finally:
            if sock is not None:
                sock.close()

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
        live_once_id: Optional[str] = None,
        hold_for_live_session: bool = False,
        warm_rearm: bool = False,
        stop_requested: Optional[Callable[[], bool]] = None,
    ) -> Dict[str, Any]:
        """Guided 6c 3%-staircase + `strobe cal <A>` on ONE SUPERVISED_CAL lease with verified DRY disarm.

        Enforces:
        - Strict literal confirm_live_cal is True.
        - Safe current target_amps in [2.0, 9.0] (matching firmware STROBE_CAL bounds).
        - Pre-arm `beam off` + `adc 0 4096` quiescent baseline read.
        - 3% staircase up to min(max_staircase_pct, 42)% checking 30% open-load AFTER pulsing 30%.
        - Positive load proof (>= 0.1 A) required before invoking `strobe cal <target_amps>`.
        - `cal_parsed["solved"] is True` required for `ok=True`.
        - Mandatory `strobe live off` attempted even on timeout, except on acknowledged
          transfer to the original waiting camera owner. Transfer does not authorize arming.
        """
        if confirm_live_cal is not True:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "Explicit literal confirm_live_cal=true required before firing live strobe calibration.",
                "disarmed": False,
            }
        if isinstance(target_amps, bool):
            return {
                "ok": False,
                "error": "INVALID_TARGET_AMPS",
                "message": "target_amps must be a number in [2.0, 9.0] A",
                "disarmed": False,
            }
        try:
            target_a = float(target_amps)
        except (TypeError, ValueError):
            return {
                "ok": False,
                "error": "INVALID_TARGET_AMPS",
                "message": "target_amps must be a number in [2.0, 9.0] A",
                "disarmed": False,
            }
        if not math.isfinite(target_a) or target_a < 2.0 or target_a > 9.0:
            return {
                "ok": False,
                "error": "INVALID_TARGET_AMPS",
                "message": f"target_amps={target_a} out of valid range [2.0, 9.0] A",
                "disarmed": False,
            }
        # Use the exact controller precision for both the staircase and its receipt.
        target_a = float(f"{target_a:.1f}")
        ceil_pct = max(24, min(42, int(max_staircase_pct)))

        if live_once_id is not None and hold_for_live_session:
            return {"ok": False, "error": "INVALID_PARAMS", "message": "Choose either live_once_id or hold_for_live_session"}
        if live_once_id is not None and (not isinstance(live_once_id, str) or not re.fullmatch("[0-9a-f]{32}", live_once_id)):
            return {"ok": False, "error": "INVALID_HANDOVER", "message": "A waiting LM session is required"}
        sock = self._open_session_socket(timeout_sec=45.0)
        lease_id: Optional[str] = None
        attempted_live_arm = False
        attempted_live_handover = False
        handed_over = False
        used_warm_rearm = False
        staircase: List[Dict[str, Any]] = []
        baseline_adc0 = ""
        result: Optional[Dict[str, Any]] = None
        try:
            lease_params = {"kind": "SUPERVISED_CAL"}
            if live_once_id is not None:
                lease_params["live_once_id"] = live_once_id
            lease_resp = self._call_on_socket(sock, "acquire_lease", lease_params)
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]
            if live_once_id is not None and lease_resp["data"].get("live_once") is not True:
                return {"ok": False, "error": "HANDOVER_UNAVAILABLE", "message": "Daemon did not reserve LM"}

            # Shared FW-3 contract: only skip Python's 3% staircase when warm_rearm=True,
            # NOT in live_once, and boardd confirms a valid same-boot _last_strobe_cal.
            if warm_rearm is True and live_once_id is None:
                st_resp = self._call_on_socket(sock, "get_status", {})
                if isinstance(st_resp, dict) and st_resp.get("ok") is True:
                    used_warm_rearm = is_same_boot_strobe_cal_warm_eligible(
                        st_resp.get("data"),
                        target_a,
                        tolerance_amps=STROBE_CAL_WARM_REARM_TOL_A,
                    )

            def run_cli(cmd: str, intent: str, extra: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
                if stop_requested and stop_requested():
                    raise RuntimeError("Stop LM requested; cancelling calibration")
                p: Dict[str, Any] = {"command": cmd, "intent": intent}
                if extra:
                    p.update(extra)
                return self._call_on_socket(sock, "run_supervised_cli", p)

            def _check_clean_precheck(resp: Any, label: str) -> Tuple[bool, str, str]:
                if not isinstance(resp, dict) or resp.get("ok") is not True:
                    msg = str((resp or {}).get("message") or (resp or {}).get("error") or resp) if isinstance(resp, dict) else str(resp)
                    return False, "", f"{label} RPC failed: {msg}"
                data = resp.get("data")
                if not isinstance(data, dict):
                    return False, "", f"{label} returned no ticket data"
                out = str(data.get("output", "")).strip()
                if type(data.get("status")) is not int or data["status"] != 0:
                    return False, out, f"{label} returned non-zero status ({data.get('status')}): {out}"
                # Only normal completion (or a repeated receipt) certifies a precheck.
                flags = data.get("flags")
                if (data.get("outcome") != "done" or data.get("complete") is not True
                        or type(flags) is not int or flags not in (0, 1)):
                    return False, out, (
                        f"{label} ticket incomplete (outcome={data.get('outcome')!r}, "
                        f"complete={data.get('complete')!r}, flags={flags!r}): {out}"
                    )
                upper = out.upper()
                if not out or any(bad in upper for bad in ("REFUSED", "ERR:", "FAULT", "USAGE:", "NO MEASUREMENT", "NOT RUN", "NOT SENT", "CANCELLED")):
                    return False, out, f"{label} reported error or empty output: {out or '<empty>'}"
                return True, out, ""

            # Ensure beam is off and sample quiescent ADC0 BEFORE any live arm request.
            r_beam = run_cli("beam off", "web_strobe_cal_beam_off")
            beam_ok, beam_out, beam_err = _check_clean_precheck(r_beam, "beam off")
            if not beam_ok or beam_out.lower() != "beam off":
                return {
                    "ok": False,
                    "error": "PRECHECK_FAILED",
                    "step": "beam_off",
                    "message": beam_err or f"beam off precheck lacked affirmative confirmation: {beam_out!r}",
                    "disarmed": False,
                }

            r_b0 = run_cli("adc 0 4096", "web_strobe_cal_adc0")
            b0_ok, baseline_adc0, b0_err = _check_clean_precheck(r_b0, "adc 0 4096")
            measurement = re.fullmatch(r"ch0 = ([0-9]{1,4})\s+\([0-9]+\.[0-9]+ V at pin, n=4096\)", baseline_adc0)
            if not b0_ok or not measurement or int(measurement[1]) > 4095:
                return {
                    "ok": False,
                    "error": "PRECHECK_FAILED",
                    "step": "adc0_baseline",
                    "message": b0_err or f"ADC0 baseline precheck lacked ch0 measurement evidence: {baseline_adc0!r}",
                    "baseline_adc0": baseline_adc0,
                    "disarmed": False,
                }

            # Mark BEFORE sending so even a timeout/ambiguous reply triggers mandatory disarm!
            attempted_live_arm = True
            r_arm = run_cli("strobe live on confirm", "web_strobe_cal_arm")
            arm_data = r_arm.get("data") if isinstance(r_arm, dict) else {}
            arm_out = str((arm_data or {}).get("output", ""))
            if (
                not r_arm.get("ok")
                or (arm_data or {}).get("status", 1) != 0
                or (arm_data or {}).get("outcome", "done") != "done"
                or "REFUSED" in arm_out
                or "ERR:" in arm_out
            ):
                result = {"ok": False, "error": "ARM_FAILED", "message": arm_out.strip() or str(r_arm)}
            else:
                aborted = False
                if not used_warm_rearm:
                    last_amps = 0.0
                    max_measured_amps = 0.0
                    prev_pct = -1
                    for pct in range(0, ceil_pct + 1, 3):
                        extra: Dict[str, Any] = {}
                        # Enforce daemon open-load check when stepping PAST an already-pulsed >= 30% step
                        if prev_pct >= 30:
                            extra["gate_percent"] = float(prev_pct)
                            extra["measured_peak_amps"] = last_amps
                        r_g = run_cli(f"strobe gate {pct}", "web_strobe_cal_gate", extra)
                        g_data = r_g.get("data") if isinstance(r_g, dict) else {}
                        out_g = str((g_data or {}).get("output", str(r_g)))
                        if (
                            not r_g.get("ok")
                            or (g_data or {}).get("status", 1) != 0
                            or (g_data or {}).get("outcome", "done") != "done"
                            or "REFUSED" in out_g
                            or "ERR:" in out_g
                        ):
                            result = {
                                "ok": False,
                                "error": "STAIRCASE_STOPPED",
                                "message": out_g.strip(),
                                "baseline_adc0": baseline_adc0,
                                "staircase": staircase,
                            }
                            aborted = True
                            break
                        if step_pause_sec > 0:
                            time.sleep(min(step_pause_sec, 0.25))
                        r_p = run_cli("strobe pulse 20", "web_strobe_cal_pulse")
                        p_data = r_p.get("data") if isinstance(r_p, dict) else {}
                        out_p = str((p_data or {}).get("output", str(r_p)))
                        if (
                            not r_p.get("ok")
                            or (p_data or {}).get("status", 1) != 0
                            or (p_data or {}).get("outcome", "done") != "done"
                            or any(b in out_p for b in _PULSE_GUARD_MARKERS)
                        ):
                            result = {
                                "ok": False,
                                "error": "FIRMWARE_GUARD",
                                "message": out_p.strip(),
                                "baseline_adc0": baseline_adc0,
                                "staircase": staircase,
                            }
                            aborted = True
                            break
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
                        prev_pct = pct
                        if pl_a is not None:
                            last_amps = pl_a
                            if pl_a > max_measured_amps:
                                max_measured_amps = pl_a
                        # Hard 30% open-load stop evaluated AFTER pulsing 30%!
                        if pct >= 30 and (pl_a is None or pl_a < 0.1):
                            result = {
                                "ok": False,
                                "error": "OPEN_LOAD_STOP",
                                "message": f"Hard 30% open-load stop at {pct}% ({pl_a} A < 0.1 A).",
                                "baseline_adc0": baseline_adc0,
                                "staircase": staircase,
                            }
                            aborted = True
                            break
                        if pl_a is not None and pl_a >= target_a:
                            break

                    if not aborted and max_measured_amps < 0.1:
                        result = {
                            "ok": False,
                            "error": "NO_LOAD_PROOF",
                            "message": (
                                f"Staircase ended at {prev_pct}% without positive LED load proof "
                                f"(max measured {max_measured_amps:.3f} A < 0.10 A); refusing to run strobe cal."
                            ),
                            "baseline_adc0": baseline_adc0,
                            "staircase": staircase,
                        }
                        aborted = True

                if not aborted:
                    cal_extra = {"warm_rearm": True} if used_warm_rearm else None
                    cal_intent = "web_strobe_cal_solve_warm" if used_warm_rearm else "web_strobe_cal_solve"
                    r_cal = run_cli(f"strobe cal {target_a:.1f}", cal_intent, cal_extra)
                    cal_data = r_cal.get("data") if isinstance(r_cal, dict) else {}
                    cal_out = str((cal_data or {}).get("output", str(r_cal)))
                    if (
                        not r_cal.get("ok")
                        or (cal_data or {}).get("status", 1) != 0
                        or (cal_data or {}).get("complete") is not True
                        or (cal_data or {}).get("outcome") != "done"
                        or any(b in cal_out for b in ("FAULT", "OVERCURRENT", "CLAMP", "REFUSED", "ERR:"))
                    ):
                        result = {
                            "ok": False,
                            "error": "CAL_FAILED",
                            "message": cal_out.strip(),
                            "baseline_adc0": baseline_adc0,
                            "staircase": staircase,
                        }
                    else:
                        cal_parsed = _parse_strobe_cal_result(cal_out)
                        cal_parsed["target_amps"] = target_a
                        cal_parsed["raw_output"] = cal_out.strip()
                        if cal_parsed.get("solved") is not True or cal_parsed.get("confirm_ok") is not True:
                            result = {
                                "ok": False,
                                "error": "CAL_NOT_SOLVED",
                                "message": cal_out.strip() or "strobe cal did not produce a verified solved level",
                                "baseline_adc0": baseline_adc0,
                                "staircase": staircase,
                                "cal": cal_parsed,
                            }
                        else:
                            result = {
                                "ok": True,
                                "data": {
                                    "baseline_adc0": baseline_adc0,
                                    "staircase": staircase,
                                    "cal": cal_parsed,
                                    "warm_rearm": used_warm_rearm,
                                },
                            }
                            if live_once_id is not None:
                                # Allow the ordinary post-calibration firing interval to elapse.
                                time.sleep(0.2)
                                handover = self._call_on_socket(sock, "handover_live_once", {"lease_id": lease_id})
                                if (handover.get("ok") is True
                                        and (handover.get("data") or {}).get("awaiting_confirmation") is True):
                                    handed_over = True
                                    result["data"]["awaiting_confirmation"] = True
                                else:
                                    result = {"ok": False, "error": "HANDOVER_REFUSED",
                                              "message": handover.get("message") or "Missing handover acknowledgement"}
                            elif hold_for_live_session:
                                time.sleep(0.2)
                                if stop_requested and stop_requested():
                                    raise RuntimeError("Stop LM requested; cancelling LIVE handover")
                                attempted_live_handover = True
                                handover = self._call_on_socket(
                                    sock,
                                    "handover_live_session",
                                    {"lease_id": lease_id, "confirm_continuous_live": True},
                                )
                                hd = handover.get("data") if isinstance(handover, dict) else {}
                                if handover.get("ok") is True and (hd or {}).get("live_session_armed") is True:
                                    handed_over = True
                                    lease_id = None  # Released cleanly by handover_live_session
                                    result["data"]["live_session_armed"] = True
                                    result["data"]["beam_duty_pct"] = hd.get("beam_duty_pct")
                                else:
                                    result = {"ok": False, "error": "HANDOVER_REFUSED",
                                              "message": (handover or {}).get("message") or "Continuous LIVE handover refused"}
        except Exception as exc:
            result = {
                "ok": False,
                "error": "BOARD_UNAVAILABLE" if isinstance(exc, BoardDaemonUnavailableError) else type(exc).__name__,
                "message": str(exc),
                "baseline_adc0": baseline_adc0,
                "staircase": staircase,
            }
        finally:
            can_call = sock is not None or self._rpc_fn is not None
            disarmed_verified = False
            disarm_detail = ""
            if attempted_live_arm and not handed_over and can_call:
                try:
                    r_off = self._call_on_socket(
                        sock,
                        "run_supervised_cli",
                        {"command": "strobe live off", "intent": "web_strobe_cal_mandatory_disarm"},
                    )
                    disarmed_verified = is_verified_disarm_response(r_off)
                    if not disarmed_verified:
                        disarm_detail = str((r_off.get("data") or {}).get("output") or r_off.get("message") or r_off)
                except Exception as exc:
                    disarmed_verified = False
                    disarm_detail = str(exc)
            if lease_id is not None and not handed_over and can_call:
                try:
                    self._call_on_socket(sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
            if sock is not None:
                sock.close()

            # A lost handover reply can mean boardd has *already* released
            # SUPERVISED_CAL. The lease-scoped stop above cannot then retire
            # LIVE. Cancel the unclaimed handover on a fresh connection now.
            if attempted_live_handover and not handed_over and not disarmed_verified:
                try:
                    pending_off = self.disarm_live_session()
                    disarmed_verified = is_verified_disarm_response(pending_off)
                    if not disarmed_verified:
                        disarm_detail = str(pending_off)
                except Exception as exc:
                    disarm_detail = str(exc)

            if result is not None:
                if handed_over:
                    result["disarmed"] = False
                    result["data"]["disarmed"] = False
                elif attempted_live_arm and not disarmed_verified:
                    if result.get("ok"):
                        prev_data = dict(result.get("data") or {})
                        prev_data["disarmed"] = False
                        result = {
                            "ok": False,
                            "error": "DISARM_UNVERIFIED",
                            "message": (
                                "Calibration finished but strobe disarm to DRY could NOT be verified "
                                f"({disarm_detail.strip() or 'no affirmative OFF'}). Board state UNKNOWN — run Reconcile!"
                            ),
                            "disarmed": False,
                            "data": prev_data,
                        }
                    else:
                        result["disarmed"] = False
                        if disarm_detail:
                            result["disarm_error"] = disarm_detail.strip()
                else:
                    result["disarmed"] = bool(disarmed_verified)
                    if result.get("ok") and isinstance(result.get("data"), dict):
                        result["data"]["disarmed"] = bool(disarmed_verified)
        assert result is not None
        return result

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
        """Validate and atomically save an uploaded `.bin` firmware image for OTA preflight/apply."""
        raw_base = Path(filename or "pitrac_upload.bin").name
        safe_name = re.sub(r"[^A-Za-z0-9._-]", "_", raw_base).lstrip(".")
        if not safe_name or not safe_name.lower().endswith(".bin"):
            return {"ok": False, "error": "INVALID_FILENAME", "message": "Firmware upload must be a .bin file"}
        if not payload or len(payload) > MAX_OTA_IMAGE_BYTES:
            return {"ok": False, "error": "INVALID_SIZE", "message": f"Firmware .bin must be 1..{MAX_OTA_IMAGE_BYTES} bytes"}
        dp = Path(dest_dir)
        dp.mkdir(parents=True, exist_ok=True)
        try:
            os.chmod(dp, 0o755)
        except OSError:
            pass
        out_path = dp / safe_name
        if out_path.is_symlink():
            return {"ok": False, "error": "SYMLINK_REJECTED", "message": "Refusing to overwrite symlinked OTA image path"}
        fd, tmp_name = tempfile.mkstemp(prefix=".ota_upload_", suffix=".tmp", dir=str(dp))
        tmp_path = Path(tmp_name)
        try:
            with os.fdopen(fd, "wb") as fh:
                fh.write(payload)
                fh.flush()
                os.fsync(fh.fileno())
            try:
                os.chmod(tmp_path, 0o644)
            except OSError:
                pass
            os.replace(tmp_path, out_path)
        except BaseException:
            tmp_path.unlink(missing_ok=True)
            raise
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

    @staticmethod
    def _normalize_ota_path(image_path: str) -> str:
        raw = str(image_path or "").strip()
        if not raw:
            return ""
        try:
            return str(Path(raw).resolve())
        except OSError:
            return raw

    def ota_preflight(self, image_path: str, expected_sha256: str, *, allow_non_newer: bool = False) -> Dict[str, Any]:
        strict_non_newer = allow_non_newer is True
        resp = self._call(
            "ota_preflight",
            {
                "image_path": image_path,
                "expected_sha256": expected_sha256,
                "allow_non_newer": strict_non_newer,
            },
        )
        if resp.get("ok") and isinstance(resp.get("data"), dict):
            actual_sha = str(resp["data"].get("sha256") or expected_sha256).strip().upper()
            resolved = str(resp["data"].get("resolved_path") or self._normalize_ota_path(image_path))
            with self._ota_approval_lock:
                self._approved_ota_preflight = {
                    "image_path": resolved,
                    "raw_path": str(image_path),
                    "sha256": actual_sha,
                    "allow_non_newer": strict_non_newer,
                    "preflight_at": time.monotonic(),
                }
            resp["data"]["approval_sha256"] = actual_sha
        return resp

    def ota_apply(
        self,
        image_path: str,
        expected_sha256: str,
        *,
        allow_non_newer: bool = False,
        require_preflight_approval: bool = False,
        confirm_ota_apply: bool = False,
        confirm_sha256: Optional[str] = None,
    ) -> Dict[str, Any]:
        strict_non_newer = allow_non_newer is True
        want_sha = str(expected_sha256 or "").strip().upper()
        if require_preflight_approval:
            if confirm_ota_apply is not True:
                return {
                    "ok": False,
                    "error": "CONFIRMATION_REQUIRED",
                    "message": "Explicit literal confirm_ota_apply=true required before applying OTA.",
                }
            bound_sha = str(confirm_sha256 or "").strip().upper()
            if not want_sha or len(want_sha) != 64 or bound_sha != want_sha:
                return {
                    "ok": False,
                    "error": "APPROVAL_SHA_MISMATCH",
                    "message": "OTA approval confirm_sha256 must exactly match staged image expected_sha256.",
                }
            norm_path = self._normalize_ota_path(image_path)
            with self._ota_approval_lock:
                approved = self._approved_ota_preflight
                if (
                    approved is None
                    or approved["sha256"] != want_sha
                    or approved["allow_non_newer"] != strict_non_newer
                    or (approved["image_path"] != norm_path and approved["raw_path"] != str(image_path))
                ):
                    return {
                        "ok": False,
                        "error": "PREFLIGHT_APPROVAL_REQUIRED",
                        "message": "Run OTA Preflight for this exact staged image SHA-256 and options before Apply.",
                    }
                # Single-use preflight approval
                self._approved_ota_preflight = None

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
                        "allow_non_newer": strict_non_newer,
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

    def ota_abort(self, *, confirm_abort: bool = False) -> Dict[str, Any]:
        """Guarded recovery abort for a confirmed STAGED OTA image on the board."""
        if confirm_abort is not True:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "Explicit literal confirm_abort=true required before aborting a staged OTA image.",
            }
        sock = self._open_session_socket(timeout_sec=20.0)
        try:
            lease_resp = self._call_on_socket(sock, "acquire_lease", {"kind": "OTA_UPDATE", "require_camera_release": True})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]
            try:
                return self._call_on_socket(sock, "ota_abort", {"confirm_abort": True})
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
