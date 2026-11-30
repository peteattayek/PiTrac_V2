# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Board v4 Unix-socket client to pitrac-boardd (Rev 3.1 §2.3, §3, §5).

Runs under the least-privilege `pitrac-web` user: NEVER touches /dev/ttyAMA0,
spidev, /dev/gpiomem0, GPIO22/24/25/26, or video/i2c devices directly.
"""

from __future__ import annotations

import json
import os
import socket
import subprocess
from pathlib import Path
from typing import Any, Callable, Dict, Optional

DEFAULT_BOARDD_SOCKET = "/run/pitrac-boardd/board.sock"
SHUTDOWN_HOOK_PATH = "/usr/lib/systemd/system-shutdown/pitrac-rpi5-on.shutdown"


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

    def _open_session_socket(self) -> Optional[socket.socket]:
        if self._rpc_fn is not None:
            return None
        if not hasattr(socket, "AF_UNIX"):
            raise BoardDaemonUnavailableError("AF_UNIX socket unsupported on this host")
        if not Path(self.socket_path).exists():
            raise BoardDaemonUnavailableError(f"pitrac-boardd socket not found at {self.socket_path}")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(self.timeout_sec)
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
    ) -> Dict[str, Any]:
        """Acquire SUPERVISED_CAL lease, execute one guarded CLI command, and release lease on ONE persistent socket."""
        sock = self._open_session_socket()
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
        sock = self._open_session_socket()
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
