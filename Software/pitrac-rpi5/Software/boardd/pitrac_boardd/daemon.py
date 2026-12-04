# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""pitrac-boardd -- Single serialized UART owner and SO_PEERCRED Unix-socket daemon.

Implements Rev 3.1 §3 and §5 B1/B2:
- One serialized UART worker owning /dev/ttyAMA0 via GPL-3.0-or-later pitrac_link.py.
- Kernel SO_PEERCRED UID authorization (pitrac-cam vs pitrac-web vs pitrac-board).
- Exclusive leases (SHOT_SESSION, SUPERVISED_CAL, OTA_UPDATE) + shared MONITOR.
- Honest status freshness: {observed_monotonic_ms, age_ms, busy_lease, stale,
  transport_epoch, ticket_session} — never returning a cached green light.
- Durable pre-write fsync ticket journal before first CLI byte is transmitted.
- Protocol 4 (1.23): fail-closed on detected-pass arm & shot reports (CAPABILITY_UNAVAILABLE).
- Protocol 5 (1.46, Checkpoint 2 DRY ONLY): supports ticketed dry `shot arm` / `shot disarm`
  and binary `LINK_SHOT_REPORT` (`0x05`) via `get_shot_report`, while keeping
  `live_strobe_attestation=False` and `can_arm_live=False`.
- Protocol 5 (1.63+, Checkpoint 3 WP5 LIVE): sets `live_strobe_attestation=True`, requires
  fresh `verify_live_readiness` against live `strobe live` output on the current transport
  epoch before allowing `arm_shot(strobe_live=True)` (`shot arm live`), and decodes watched
  `peak_ma` vs `SHOT_PEAK_UNWATCHED` (`0xFFFF`) D3 tail pulses (`> 30 ms`).
"""

from __future__ import annotations

import json
import os
import pathlib
import re
import socket
import struct
import threading
import time
from typing import Any, Callable, Dict, Optional, Tuple

from . import pitrac_link
from .leases import (
    BoardCapabilities,
    LeaseCoordinator,
    LeaseError,
    LeaseKind,
    PeerIdentity,
    PeerRole,
    check_open_load_staircase_stop,
    validate_ipc_cli_command,
)
from .ota import OtaError, OtaOrchestrator, parse_shutdown_check_output
from .ticket_journal import TicketJournal

DEFAULT_SOCKET_PATH = "/run/pitrac-boardd/board.sock"
DEFAULT_STATE_DIR = "/var/lib/pitrac-boardd"
DEFAULT_STALE_MS = 2500
# Checkpoint 3 (WP5 live detected shot) landed in independently reviewed image 1.63.
WP5_LIVE_MIN_FW_VERSION = (1 << 16) | 63

# Operational faults that latch while the MCU stays in PS_RUNNING (state 3) without dropping
# the rail, and can be cleared safely via non-confirm `fault clear` during explicit reconcile:
# 7=ADC_OVERRUN, 8=BEAM_BLOCKED, 9=CAM_TIMEOUT. Hardware/power/strobe faults are NEVER auto-cleared.
_CLEARABLE_RUNNING_SOFT_FAULTS = frozenset({7, 8, 9})

_RE_LIVE_ARMED = re.compile(r"^\s*live\s*:\s*\*\*\*\s*ARMED\s*\*\*\*", re.MULTILINE)
_RE_PROVEN_LEVEL = re.compile(r"staircase:\s*proven to level\s+(\d+)", re.IGNORECASE)
_RE_SESSION_CAP = re.compile(r"^\s*cap\s*:\s*level\s+(\d+)", re.MULTILINE | re.IGNORECASE)
_RE_MAY_FIRE_YES = re.compile(r"^\s*may fire\s*:\s*yes\s*$", re.MULTILINE | re.IGNORECASE)


def parse_strobe_live_status(output: str) -> Dict[str, Any]:
    """Parse `strobe live` CLI output (1.63 cli.c live_status()) fail-closed."""
    live_armed = bool(_RE_LIVE_ARMED.search(output))
    m_prov = _RE_PROVEN_LEVEL.search(output)
    m_cap = _RE_SESSION_CAP.search(output)
    proven_level = int(m_prov.group(1)) if m_prov else 0
    session_cap_level = int(m_cap.group(1)) if m_cap else 0
    may_fire = bool(_RE_MAY_FIRE_YES.search(output))
    ready = live_armed and proven_level > 0 and session_cap_level > 0 and may_fire
    return {
        "live_armed": live_armed,
        "proven_level": proven_level,
        "session_cap_level": session_cap_level,
        "may_fire": may_fire,
        "ready_for_live_shot": ready,
    }


def resolve_peer_role_from_uid(uid: int, role_uids: Optional[Dict[int, PeerRole]] = None) -> PeerRole:
    if role_uids is not None:
        return role_uids.get(uid, PeerRole.UNKNOWN)
    if os.name == "posix":
        import pwd

        try:
            name = pwd.getpwuid(uid).pw_name
        except KeyError:
            return PeerRole.UNKNOWN
        if name == "pitrac-cam":
            return PeerRole.CAM
        if name == "pitrac-web":
            return PeerRole.WEB
        if name in ("pitrac-board", "root"):
            return PeerRole.BOARD
    return PeerRole.UNKNOWN


def get_socket_peer_identity(
    conn: socket.socket,
    role_uids: Optional[Dict[int, PeerRole]] = None,
) -> PeerIdentity:
    """Extract kernel-verified peer (pid, uid, gid) via SO_PEERCRED on Linux AF_UNIX."""
    if hasattr(socket, "SO_PEERCRED") and conn.family == getattr(socket, "AF_UNIX", -1):
        cred = conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
        pid, uid, gid = struct.unpack("3i", cred)
        return PeerIdentity(uid=uid, gid=gid, pid=pid, role=resolve_peer_role_from_uid(uid, role_uids))
    raise PermissionError("Kernel SO_PEERCRED unavailable on this socket")


class BoardDaemonCore:
    """Transport-agnostic core of pitrac-boardd with one serialized UART lock."""

    def __init__(
        self,
        link_factory: Callable[[], pitrac_link.Link],
        state_dir: pathlib.Path,
        *,
        clock_ms: Callable[[], int] = lambda: int(time.monotonic() * 1000),
        stale_threshold_ms: int = DEFAULT_STALE_MS,
        stop_lm_fn: Optional[Callable[[], bool]] = None,
        poweroff_fn: Optional[Callable[[], str]] = None,
    ) -> None:
        self._link_factory = link_factory
        self._state_dir = pathlib.Path(state_dir)
        self._state_dir.mkdir(parents=True, exist_ok=True)
        self._clock_ms = clock_ms
        self._stale_threshold_ms = stale_threshold_ms
        self._stop_lm_fn = stop_lm_fn
        self._poweroff_fn = poweroff_fn

        self._uart_lock = threading.RLock()
        self._link: Optional[pitrac_link.Link] = None
        self.leases = LeaseCoordinator(clock_ms=clock_ms)
        self.journal = TicketJournal(self._state_dir / "ticket_journal.json")
        self.ota = OtaOrchestrator(self._state_dir / "ota_intent.json")

        self._capabilities = BoardCapabilities()
        self._last_status: Optional[Dict[str, Any]] = None
        self._last_status_ms: int = 0
        self._cameras_ready: bool = False
        self._fresh_live_attestation_valid: bool = False
        self._live_attestation_epoch: int = -1
        self._dry_beam_owned: bool = False

    def _invalidate_live_attestation_locked(self) -> None:
        self._fresh_live_attestation_valid = False
        self._live_attestation_epoch = -1

    def _ensure_link_locked(self) -> pitrac_link.Link:
        if self._link is None:
            self._link = self._link_factory()
            self.leases.transport_epoch += 1
            self._invalidate_live_attestation_locked()
        return self._link

    def _drop_link_locked(self) -> None:
        if self._link is not None:
            try:
                self._link.port.close()
            except Exception:
                pass
            self._link = None
        self._invalidate_live_attestation_locked()

    def connect_and_reconcile(self) -> Dict[str, Any]:
        """Connect UART, probe capabilities, and reconcile any unresolved pre-write tickets."""
        with self._uart_lock:
            link = self._ensure_link_locked()
            self._invalidate_live_attestation_locked()
            ping = link.ping()
            info = link.info()
            proto = int(ping["proto"])
            ver = int(ping["version"])
            self._capabilities = BoardCapabilities(
                protocol=proto,
                fw_version=ver,
                fw_version_str=pitrac_link.vstr(ver),
                partitioned=bool(info["partitioned"]),
                ticketed_cli=(proto >= pitrac_link.CLI_PROTO),
                dry_test_trigger=(proto >= pitrac_link.CLI_PROTO),
                # Protocol 5 (1.46+) adds dry WP3 detected-pass arm/disarm and WP6 LINK_SHOT_REPORT.
                # Checkpoint 3 WP5 live detected shots landed in reviewed image 1.63+; live arming
                # still stays fail-closed until `verify_live_readiness` proves live MCU state.
                detected_dry_pass_arm=(proto >= pitrac_link.SHOT_PROTO),
                live_strobe_attestation=(proto >= pitrac_link.SHOT_PROTO and ver >= WP5_LIVE_MIN_FW_VERSION),
                binary_shot_report=(proto >= pitrac_link.SHOT_PROTO),
            )
            reconciled = []
            if self._capabilities.ticketed_cli and self.journal.unresolved_records():
                reconciled = [r.ident for r in self.journal.reconcile_pending(link.cli_cancel)]
            status = self._poll_status_locked(force_fresh=True)
            return {
                "capabilities": self._capabilities.to_dict(),
                "reconciled_tickets": reconciled,
                "status": status,
            }

    def _poll_status_locked(self, force_fresh: bool = True) -> Dict[str, Any]:
        now_ms = self._clock_ms()
        board_reachable = False
        if force_fresh:
            try:
                link = self._ensure_link_locked()
                raw = link.status()
                self._last_status = raw
                self._last_status_ms = self._clock_ms()
                board_reachable = True
                # Detect competing USB fault or unexpected state while armed
                if self.leases.shot_armed and raw["fault"] != 0:
                    self.leases.flag_reconcile_required(
                        f"Board latched fault={raw['fault']} while SHOT_SESSION armed"
                    )
            except Exception as exc:
                self._drop_link_locked()
                if self.leases.shot_armed:
                    self.leases.flag_reconcile_required(f"UART lost while armed: {exc}")
                board_reachable = False
        else:
            board_reachable = self._last_status is not None

        age_ms = max(0, self._clock_ms() - self._last_status_ms) if self._last_status is not None else -1
        stale = (not board_reachable) or (self._last_status is None) or (age_ms > self._stale_threshold_ms)
        fault_code = int(self._last_status["fault"]) if self._last_status else -1

        # Fresh live attestation is NEVER valid if faulted, reconciled, or from an older transport epoch.
        if (
            fault_code != 0
            or self.leases.reconcile_required
            or self._live_attestation_epoch != self.leases.transport_epoch
        ):
            self._invalidate_live_attestation_locked()
        live_valid = (
            self._capabilities.live_strobe_attestation
            and self._fresh_live_attestation_valid
            and self._live_attestation_epoch == self.leases.transport_epoch
            and not stale
            and fault_code == 0
            and not self.leases.reconcile_required
        )
        gates = self.leases.compute_operational_gates(
            board_reachable=board_reachable,
            stale=stale,
            fault_code=fault_code,
            cameras_ready=self._cameras_ready,
            capabilities=self._capabilities,
            fresh_live_attestation_valid=live_valid,
        )
        power_name = (
            pitrac_link.POWER[self._last_status["state"]]
            if self._last_status and self._last_status["state"] < len(pitrac_link.POWER)
            else "UNREACHABLE"
        )
        fault_name = (
            pitrac_link.FAULTS[fault_code]
            if 0 <= fault_code < len(pitrac_link.FAULTS)
            else "UNKNOWN"
        )
        return {
            "reachable": board_reachable,
            "observed_monotonic_ms": self._last_status_ms if self._last_status else 0,
            "age_ms": age_ms,
            "stale": stale,
            "busy_lease": self.leases.exclusive_lease.kind.value if self.leases.exclusive_lease else None,
            "transport_epoch": self.leases.transport_epoch,
            "ticket_session": self.leases.last_ticket_session,
            "power_state": power_name,
            "fault": fault_name,
            "fault_code": fault_code,
            "shot_armed": bool(self.leases.shot_armed),
            "armed_live": bool(self.leases.armed_live),
            "raw_status": self._last_status,
            "capabilities": self._capabilities.to_dict(),
            "gates": gates,
        }

    def _disarm_and_verify_mcu_locked(self, *, force_cli_disarm: bool = False) -> bool:
        """Issue explicit disarm (on Protocol 5+) and verify MCU reports disarmed/idle."""
        try:
            link = self._ensure_link_locked()
            if (
                self._capabilities.detected_dry_pass_arm
                and self._capabilities.ticketed_cli
                and (self.leases.shot_armed or force_cli_disarm)
            ):
                res = self._run_ticketed_cli_locked("shot disarm", intent="disarm_shot")
                if res["outcome"] != "done" or res["status"] != 0 or "ERR:" in res["output"]:
                    return False
            if self._dry_beam_owned and self._capabilities.ticketed_cli:
                try:
                    self._run_ticketed_cli_locked("beam off", intent="disarm_shot_beam_off")
                finally:
                    self._dry_beam_owned = False
            raw = link.status()
            self._last_status = raw
            self._last_status_ms = self._clock_ms()
            if raw["fault"] != 0:
                return False
            self.leases.shot_armed = False
            self.leases.armed_live = False
            return True
        except Exception:
            self._drop_link_locked()
            return False

    def _run_ticketed_cli_locked(
        self,
        command: str,
        intent: str,
        *,
        pre_send_hook: Optional[Callable[[int, int], None]] = None,
    ) -> Dict[str, Any]:
        err = validate_ipc_cli_command(command)
        if err is not None:
            raise LeaseError("FORBIDDEN_COMMAND", err)
        if not self._capabilities.ticketed_cli:
            raise LeaseError(
                "CAPABILITY_UNAVAILABLE",
                f"Ticketed CLI requires Protocol 4 (image 1.23+); board speaks protocol {self._capabilities.protocol}",
            )

        link = self._ensure_link_locked()
        chunks: list[str] = []

        def on_ticket(session: int, ticket: int) -> None:
            # Durably fsync BEFORE the first CLI command byte goes out on UART!
            self.leases.last_ticket_session = session
            self.journal.record_issued_before_send(session, ticket, intent=intent, command=command)
            if pre_send_hook is not None:
                pre_send_hook(session, ticket)

        res = link.cli(command, out=chunks.append, on_ticket=on_ticket)
        if res.session or res.ticket:
            self.journal.update_from_cli_result(res.session, res.ticket, res)
        return {
            "session": res.session,
            "ticket": res.ticket,
            "ident": res.ident(),
            "outcome": res.outcome,
            "status": res.status,
            "flags": res.flags,
            "complete": res.complete,
            "why": res.why,
            "output": "".join(chunks),
        }

    def handle_request(self, peer: PeerIdentity, req: Dict[str, Any]) -> Dict[str, Any]:
        """Dispatch one peer-authenticated JSON RPC through the single serialized UART lock."""
        op = str(req.get("op", ""))
        params = req.get("params") or {}
        if not isinstance(params, dict):
            return {"ok": False, "error": "INVALID_PARAMS", "message": "params must be an object"}

        try:
            with self._uart_lock:
                if op == "get_status":
                    # Monitor polling pauses UART writes during exclusive maintenance/OTA leases,
                    # returning honest busy/age metadata; SHOT_SESSION gets its own fresh status feed!
                    is_shot_owner = (
                        self.leases.exclusive_lease is not None
                        and self.leases.exclusive_lease.kind == LeaseKind.SHOT_SESSION
                        and self.leases.exclusive_lease.owner.uid == peer.uid
                        and self.leases.exclusive_lease.owner.pid == peer.pid
                    )
                    maintenance_busy = (
                        self.leases.exclusive_lease is not None
                        and self.leases.exclusive_lease.kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE)
                        and self.leases.exclusive_lease.owner.pid != peer.pid
                    )
                    force_fresh = bool(params.get("fresh", True)) and (is_shot_owner or not maintenance_busy)
                    return {"ok": True, "data": self._poll_status_locked(force_fresh=force_fresh)}

                if op == "get_capabilities":
                    return {"ok": True, "data": self._capabilities.to_dict()}

                if op == "get_info":
                    link = self._ensure_link_locked()
                    info = link.info()
                    return {"ok": True, "data": info}

                if op == "get_hist":
                    link = self._ensure_link_locked()
                    return {"ok": True, "data": {"words": link.hist()}}

                if op == "get_shot_report":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for get_shot_report")
                    if not self._capabilities.binary_shot_report:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Binary shot report (LINK_SHOT_REPORT 0x05) requires Protocol 5 (image 1.46+)",
                        )
                    link = self._ensure_link_locked()
                    rep = link.shot_report()
                    for p in rep["pulses"]:
                        p["unwatched"] = bool(rep["live"] and p["peak_ma"] == pitrac_link.SHOT_PEAK_UNWATCHED)
                    rep["t_cam_us"] = rep["t_cam_ns"] / 1000.0
                    rep["observed_monotonic_ns"] = time.monotonic_ns()
                    rep["mcu_session"] = self.leases.last_ticket_session or 0
                    rep["host_generation"] = self.leases.armed_generation
                    return {"ok": True, "data": rep}

                if op == "verify_live_readiness":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for verify_live_readiness")
                    if not self._capabilities.live_strobe_attestation:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Live detected-shot readiness requires WP5 Checkpoint 3 firmware (image 1.63+)",
                        )
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    st_fresh = self._poll_status_locked(force_fresh=True)
                    if st_fresh["stale"] or st_fresh["fault_code"] != 0:
                        self._invalidate_live_attestation_locked()
                        return {
                            "ok": True,
                            "data": {
                                "attested": False,
                                "reason": f"Board status not healthy (stale={st_fresh['stale']}, fault={st_fresh['fault']})",
                                "status": st_fresh,
                            },
                        }
                    cli_res = self._run_ticketed_cli_locked("strobe live", intent="verify_live_readiness")
                    parsed = parse_strobe_live_status(cli_res["output"])
                    ok_live = (
                        cli_res["outcome"] == "done"
                        and cli_res["status"] == 0
                        and parsed["ready_for_live_shot"]
                    )
                    if ok_live:
                        self._fresh_live_attestation_valid = True
                        self._live_attestation_epoch = self.leases.transport_epoch
                    else:
                        self._invalidate_live_attestation_locked()
                    return {
                        "ok": True,
                        "data": {
                            "attested": ok_live,
                            "transport_epoch": self.leases.transport_epoch,
                            "parsed": parsed,
                            "cli_ident": cli_res["ident"],
                            "status": self._poll_status_locked(force_fresh=False),
                        },
                    }

                if op == "set_cameras_ready":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    self._cameras_ready = bool(params.get("ready", False))
                    return {"ok": True, "data": {"cameras_ready": self._cameras_ready}}

                if op == "acquire_lease":
                    kind = LeaseKind(str(params.get("kind", "")))
                    lease = self.leases.acquire(
                        peer,
                        kind,
                        disarm_and_verify_fn=self._disarm_and_verify_mcu_locked,
                        stop_lm_and_release_cameras_fn=self._stop_lm_fn,
                        require_camera_release=bool(params.get("require_camera_release", False)),
                    )
                    return {
                        "ok": True,
                        "data": {
                            "lease_id": lease.lease_id,
                            "kind": lease.kind.value,
                            "acquired_monotonic_ms": lease.acquired_monotonic_ms,
                        },
                    }

                if op == "release_lease":
                    lease_id = str(params.get("lease_id", ""))
                    self.leases.release(lease_id, peer, disarm_and_verify_fn=self._disarm_and_verify_mcu_locked)
                    return {"ok": True, "data": {"released": lease_id}}

                if op == "arm_shot":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or self.leases.exclusive_lease.owner.pid != peer.pid
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Caller must hold active SHOT_SESSION lease to arm")
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if self.leases.arm_blocked:
                        raise LeaseError("ARM_BLOCKED", "Arming temporarily blocked during lease handover")

                    live = bool(params.get("strobe_live", False))
                    if not self._capabilities.detected_dry_pass_arm:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Detected-pass ARM/DISARM requires Protocol 5 (image 1.46+); not present in Protocol 4 / image 1.23",
                        )
                    if live and not (
                        self._capabilities.live_strobe_attestation
                        and self._fresh_live_attestation_valid
                        and self._live_attestation_epoch == self.leases.transport_epoch
                    ):
                        raise LeaseError(
                            "LIVE_NOT_ATTESTED",
                            "Live strobe arming requires WP5 Checkpoint 3 (1.63+) and fresh verify_live_readiness attestation",
                        )
                    enable_beam_for_dry = (not live) and bool(params.get("enable_beam_for_dry", False))
                    if enable_beam_for_dry:
                        beam_res = self._run_ticketed_cli_locked("beam on", intent="arm_shot_dry_beam_on")
                        beam_out = beam_res["output"]
                        if (
                            beam_res["outcome"] != "done"
                            or beam_res["status"] != 0
                            or "REFUSED" in beam_out
                            or "ERR:" in beam_out
                        ):
                            raise LeaseError(
                                "BOARD_REFUSED",
                                beam_out.strip() or f"MCU refused 'beam on' (outcome={beam_res['outcome']})",
                            )
                        self._dry_beam_owned = True
                    arm_cmd = "shot arm live" if live else "shot arm"
                    arm_intent = "arm_shot_live" if live else "arm_shot_dry"
                    cli_res = self._run_ticketed_cli_locked(arm_cmd, intent=arm_intent)
                    out_text = cli_res["output"]
                    if (
                        cli_res["outcome"] != "done"
                        or cli_res["status"] != 0
                        or "REFUSED" in out_text
                        or "ERR:" in out_text
                    ):
                        if live:
                            self._invalidate_live_attestation_locked()
                        if enable_beam_for_dry and self._dry_beam_owned:
                            try:
                                self._run_ticketed_cli_locked("beam off", intent="arm_shot_dry_beam_rollback")
                            finally:
                                self._dry_beam_owned = False
                        raise LeaseError(
                            "BOARD_REFUSED",
                            out_text.strip() or f"MCU refused '{arm_cmd}' (outcome={cli_res['outcome']})",
                        )
                    self.leases.shot_armed = True
                    self.leases.armed_live = live
                    self.leases.armed_generation += 1
                    return {
                        "ok": True,
                        "data": {
                            "generation": self.leases.armed_generation,
                            "strobe_live": live,
                            "arm_ack_monotonic_ns": time.monotonic_ns(),
                            "cli_ident": cli_res["ident"],
                            "output": out_text,
                        },
                    }

                if op == "disarm_shot":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    ok = self._disarm_and_verify_mcu_locked(force_cli_disarm=True)
                    if not ok:
                        self.leases.flag_reconcile_required("Explicit disarm_shot could not verify MCU idle")
                        raise LeaseError("DISARM_VERIFY_FAILED", "Could not verify MCU disarmed/idle")
                    return {"ok": True, "data": {"disarmed": True, "verified": True}}

                if op == "reconcile":
                    if peer.role not in (PeerRole.WEB, PeerRole.CAM, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for reconcile")
                    link = self._ensure_link_locked()
                    if self._capabilities.ticketed_cli and self.journal.unresolved_records():
                        self.journal.reconcile_pending(link.cli_cancel)
                    cleared_soft_fault: Optional[str] = None
                    if bool(params.get("clear_soft_fault", True)) and self._capabilities.ticketed_cli:
                        pre = link.status()
                        pre_fault = int(pre.get("fault", 0))
                        if int(pre.get("state", 0)) == 3 and pre_fault in _CLEARABLE_RUNNING_SOFT_FAULTS:
                            self._run_ticketed_cli_locked("fault clear", intent="reconcile_clear_soft_fault")
                            cleared_soft_fault = (
                                pitrac_link.FAULTS[pre_fault]
                                if 0 <= pre_fault < len(pitrac_link.FAULTS)
                                else str(pre_fault)
                            )
                    idle_ok = self._disarm_and_verify_mcu_locked()
                    self.leases.clear_reconcile(mcu_verified_idle=idle_ok, detail="reconcile RPC")
                    return {
                        "ok": True,
                        "data": {
                            "reconciled": True,
                            "cleared_soft_fault": cleared_soft_fault,
                            "status": self._poll_status_locked(force_fresh=True),
                        },
                    }

                if op == "run_supervised_cli":
                    self.leases.authorize(peer, LeaseKind.SUPERVISED_CAL)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SUPERVISED_CAL
                        or self.leases.exclusive_lease.owner.pid != peer.pid
                    ):
                        raise LeaseError("LEASE_REQUIRED", "SUPERVISED_CAL lease required")
                    cmd = str(params.get("command", ""))
                    intent = str(params.get("intent", "supervised_cal"))
                    # Procedural 30% open-load guard when caller supplies staircase readback
                    if "gate_percent" in params and "measured_peak_amps" in params:
                        stop_msg = check_open_load_staircase_stop(
                            float(params["gate_percent"]),
                            float(params["measured_peak_amps"]),
                        )
                        if stop_msg is not None:
                            raise LeaseError("OPEN_LOAD_STOP", stop_msg)
                    res = self._run_ticketed_cli_locked(cmd, intent=intent)
                    tokens = cmd.strip().lower().split()
                    if (len(tokens) >= 2 and tokens[:2] == ["strobe", "off"]) or (
                        len(tokens) >= 3 and tokens[:3] == ["strobe", "live", "off"]
                    ):
                        self._invalidate_live_attestation_locked()
                    return {"ok": True, "data": res}

                if op == "trigger_dry_test":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or self.leases.exclusive_lease.owner.pid != peer.pid
                    ):
                        raise LeaseError("LEASE_REQUIRED", "SHOT_SESSION lease required for dry test trigger")
                    hold_us = int(params.get("hold_us", 10000))
                    if not 100 <= hold_us <= 200000:
                        raise LeaseError("INVALID_PARAMS", "hold_us must be within [100, 200000]")
                    res = self._run_ticketed_cli_locked(f"cam trig {hold_us}", intent="dry_test_trigger")
                    return {"ok": True, "data": res}

                if op == "ota_preflight":
                    self.leases.authorize(peer, LeaseKind.OTA_UPDATE)
                    link = self._ensure_link_locked()
                    pf = self.ota.preflight(
                        link,
                        pathlib.Path(str(params["image_path"])),
                        str(params["expected_sha256"]),
                        allow_non_newer=bool(params.get("allow_non_newer", False)),
                    )
                    pf_out = {k: v for k, v in pf.items() if k != "data"}
                    return {"ok": True, "data": pf_out}

                if op == "ota_apply":
                    self.leases.authorize(peer, LeaseKind.OTA_UPDATE)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.OTA_UPDATE
                        or self.leases.exclusive_lease.owner.pid != peer.pid
                    ):
                        raise LeaseError("LEASE_REQUIRED", "OTA_UPDATE lease required before ota_apply")
                    link = self._ensure_link_locked()
                    res = self.ota.stage_and_apply(
                        link,
                        pathlib.Path(str(params["image_path"])),
                        str(params["expected_sha256"]),
                        allow_non_newer=bool(params.get("allow_non_newer", False)),
                        poweroff_fn=self._poweroff_fn,
                    )
                    return {"ok": True, "data": res}

                if op == "ota_reconcile":
                    self.leases.authorize(peer, LeaseKind.MONITOR)
                    link = self._ensure_link_locked()
                    return {"ok": True, "data": self.ota.reconcile(link)}

                if op == "parse_shutdown_check":
                    return {"ok": True, "data": parse_shutdown_check_output(str(params.get("stdout", "")))}

                return {"ok": False, "error": "UNKNOWN_OP", "message": f"Unknown op '{op}'"}
        except LeaseError as exc:
            return {"ok": False, "error": exc.code, "message": exc.message}
        except OtaError as exc:
            return {"ok": False, "error": exc.code, "message": exc.message, "detail": exc.detail}
        except Exception as exc:
            return {"ok": False, "error": type(exc).__name__, "message": str(exc)}

    def on_client_disconnect(self, peer: PeerIdentity) -> None:
        with self._uart_lock:
            self.leases.on_client_disconnect(peer, disarm_and_verify_fn=self._disarm_and_verify_mcu_locked)


def serve_unix_socket(
    core: BoardDaemonCore,
    socket_path: str = DEFAULT_SOCKET_PATH,
    role_uids: Optional[Dict[int, PeerRole]] = None,
) -> None:
    """Serve pitrac-boardd over an AF_UNIX stream socket (Linux production entry point)."""
    if not hasattr(socket, "AF_UNIX"):
        raise RuntimeError("AF_UNIX sockets require POSIX/Linux")
    sock_file = pathlib.Path(socket_path)
    sock_file.parent.mkdir(parents=True, exist_ok=True)
    if sock_file.exists():
        sock_file.unlink()

    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(sock_file))
    # Group-writable by pitrac-board-ipc so pitrac-cam and pitrac-web can connect
    # while kernel SO_PEERCRED authorizes exact per-UID capabilities.
    if os.name == "posix":
        import grp

        try:
            ipc_gid = grp.getgrnam("pitrac-board-ipc").gr_gid
            if sock_file.parent.name == "pitrac-boardd":
                os.chown(sock_file.parent, -1, ipc_gid)
                os.chmod(sock_file.parent, 0o750)
            os.chown(sock_file, -1, ipc_gid)
        except (KeyError, PermissionError):
            pass
    os.chmod(sock_file, 0o660)
    srv.listen(16)

    def _handle_client(conn: socket.socket) -> None:
        peer: Optional[PeerIdentity] = None
        try:
            peer = get_socket_peer_identity(conn, role_uids=role_uids)
            with conn.makefile("rwb") as fp:
                for raw_line in fp:
                    if not raw_line.strip():
                        continue
                    try:
                        req = json.loads(raw_line.decode("utf-8"))
                    except Exception as exc:
                        resp = {"ok": False, "error": "BAD_JSON", "message": str(exc)}
                    else:
                        resp = core.handle_request(peer, req)
                    fp.write((json.dumps(resp) + "\n").encode("utf-8"))
                    fp.flush()
        finally:
            if peer is not None:
                core.on_client_disconnect(peer)
            conn.close()

    try:
        while True:
            conn, _ = srv.accept()
            t = threading.Thread(target=_handle_client, args=(conn,), daemon=True)
            t.start()
    finally:
        srv.close()
        sock_file.unlink(missing_ok=True)


def main() -> int:
    profile_file = pathlib.Path(os.environ.get("PITRAC_HARDWARE_PROFILE_FILE", "/etc/pitrac/hardware-profile.conf"))
    if not profile_file.exists() or "HARDWARE_PROFILE=board_v4" not in profile_file.read_text(encoding="utf-8"):
        raise SystemExit(f"pitrac-boardd FAIL-CLOSED: {profile_file} missing or not board_v4")

    port_path = os.environ.get("PITRAC_LINK_PORT", "/dev/ttyAMA0")
    sock_path = os.environ.get("PITRAC_BOARDD_SOCKET", DEFAULT_SOCKET_PATH)
    state_dir = pathlib.Path(os.environ.get("PITRAC_BOARDD_STATE_DIR", DEFAULT_STATE_DIR))

    core = BoardDaemonCore(
        link_factory=lambda: pitrac_link.Link(pitrac_link.SerialPort(port_path)),
        state_dir=state_dir,
        poweroff_fn=pitrac_link.request_poweroff,
    )
    try:
        core.connect_and_reconcile()
    except Exception:
        pass
    serve_unix_socket(core, socket_path=sock_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
