# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Peer-authenticated lease manager, unified handover, and four operational gates.

Enforces Rev 3.1 §2.3, §3, and §5 B1:
- Three distinct Linux service identities verified via kernel SO_PEERCRED UID:
  * pitrac-cam   -> SHOT_SESSION (exclusive arm/disarm/report/dry-test + fresh status)
  * pitrac-web   -> MONITOR (shared read-only), SUPERVISED_CAL, OTA_UPDATE
  * pitrac-board -> daemon/admin self-diagnostics
- Unified handover order:
  1. Block new arm requests on SHOT_SESSION.
  2. Explicitly disarm MCU and VERIFY disarmed/idle state.
  3. Confirm camera/LM stop when required (OTA / preview-cal handover).
  4. Grant exclusive lease.
- Client death / lost UART / competing USB while armed -> RECONCILE_REQUIRED
  (blocks all live arms and lease handovers until explicitly reconciled).
- Hard safety filter blocking seated power-cut / BOOTSEL / GPIO27 commands over IPC.
"""

from __future__ import annotations

import re
import time
from dataclasses import dataclass, field
from enum import Enum
from typing import Any, Callable, Dict, Optional, Set


class PeerRole(str, Enum):
    CAM = "pitrac-cam"
    WEB = "pitrac-web"
    BOARD = "pitrac-board"
    UNKNOWN = "unknown"


class LeaseKind(str, Enum):
    MONITOR = "MONITOR"
    SHOT_SESSION = "SHOT_SESSION"
    SUPERVISED_CAL = "SUPERVISED_CAL"
    OTA_UPDATE = "OTA_UPDATE"


ALLOWED_LEASES_BY_ROLE: Dict[PeerRole, Set[LeaseKind]] = {
    PeerRole.CAM: {LeaseKind.SHOT_SESSION},
    PeerRole.WEB: {LeaseKind.MONITOR, LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE},
    PeerRole.BOARD: {LeaseKind.MONITOR},
    PeerRole.UNKNOWN: set(),
}

# Commands strictly forbidden over seated-Pi IPC (Rev 3.1 §2.3 & §5 B1; HANDOFF §3).
_FORBIDDEN_CLI_PATTERNS = (
    re.compile(r"^\s*forceoff(\s|$)", re.IGNORECASE),
    re.compile(r"^\s*reset\s+force(\s|$)", re.IGNORECASE),
    re.compile(r"^\s*bootsel(\s|$)", re.IGNORECASE),
    re.compile(r"^\s*adc5vcal(\s|$)", re.IGNORECASE),
    re.compile(r"^\s*fault\s+clear\s+confirm(\s|$)", re.IGNORECASE),
    # GPIO27 is PIN_PULSE_LIMIT_DIS (strobe hardware watchdog defeat) — NEVER writable.
    re.compile(r"^\s*gpio\s+27(\s|$)", re.IGNORECASE),
    # Direct manual GPIO10 drive outside calibrated handshake is disallowed from web/LM.
    re.compile(r"^\s*gpio\s+10(\s|$)", re.IGNORECASE),
)

# Procedural 30% open-load stop threshold (BENCH_P6_STROBE.md 6c Step 3; HANDOFF §3 rule 9).
STROBE_OPEN_LOAD_STOP_PERCENT = 30.0
STROBE_OPEN_LOAD_MIN_CURRENT_A = 0.05


def validate_ipc_cli_command(line: str) -> Optional[str]:
    """Return an error reason if a CLI command is forbidden over seated-Pi IPC, else None."""
    stripped = line.strip()
    if not stripped:
        return "Empty CLI command"
    if len(stripped) > 95:
        return "CLI command exceeds 95-byte protocol limit"
    if any(ord(ch) < 32 or ord(ch) > 126 for ch in stripped):
        return "CLI command must be printable ASCII"
    for pat in _FORBIDDEN_CLI_PATTERNS:
        if pat.search(stripped):
            return f"Command forbidden over seated-Pi IPC by safety policy: '{stripped}'"
    return None


def check_open_load_staircase_stop(gate_percent: float, measured_peak_amps: float) -> Optional[str]:
    """Enforce BENCH_P6_STROBE.md 6c Step 3 procedural 30% open-load stop in software."""
    if gate_percent >= STROBE_OPEN_LOAD_STOP_PERCENT and measured_peak_amps < STROBE_OPEN_LOAD_MIN_CURRENT_A:
        return (
            f"OPEN-LOAD STOP: gate reached {gate_percent:.1f}% (>= {STROBE_OPEN_LOAD_STOP_PERCENT:.0f}%) "
            f"with measured current {measured_peak_amps:.3f} A (< {STROBE_OPEN_LOAD_MIN_CURRENT_A:.2f} A). "
            "Check J3 / LED bank continuity with PSU and USB off before continuing."
        )
    return None


@dataclass
class PeerIdentity:
    uid: int
    gid: int
    pid: int
    role: PeerRole


@dataclass
class ActiveLease:
    lease_id: str
    kind: LeaseKind
    owner: PeerIdentity
    acquired_monotonic_ms: int


@dataclass
class BoardCapabilities:
    """Frozen §4 capability view observed from the live board."""

    protocol: int = 0
    fw_version: int = 0
    fw_version_str: str = "0.0"
    partitioned: bool = False
    ticketed_cli: bool = False
    dry_test_trigger: bool = False
    detected_dry_pass_arm: bool = False
    live_strobe_attestation: bool = False
    binary_shot_report: bool = False

    def to_dict(self) -> Dict[str, Any]:
        return {
            "protocol": self.protocol,
            "fw_version": self.fw_version,
            "fw_version_str": self.fw_version_str,
            "partitioned": self.partitioned,
            "ticketed_cli": self.ticketed_cli,
            "dry_test_trigger": self.dry_test_trigger,
            "detected_dry_pass_arm": self.detected_dry_pass_arm,
            "live_strobe_attestation": self.live_strobe_attestation,
            "binary_shot_report": self.binary_shot_report,
        }


class LeaseError(Exception):
    def __init__(self, code: str, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


class LeaseCoordinator:
    """Enforces exclusive leases, unified handover order, and safety interlocks."""

    def __init__(self, clock_ms: Callable[[], int] = lambda: int(time.monotonic() * 1000)) -> None:
        self._clock_ms = clock_ms
        self._exclusive_lease: Optional[ActiveLease] = None
        self._monitor_clients: Dict[str, PeerIdentity] = {}
        self._seq = 0

        # Armed & reconciliation state
        self.arm_blocked: bool = False
        self.shot_armed: bool = False
        self.armed_live: bool = False
        self.armed_generation: int = 0
        self.reconcile_required: bool = False
        self.reconcile_reason: str = ""
        self.transport_epoch: int = 0
        self.last_ticket_session: Optional[int] = None

    def _next_id(self, prefix: str) -> str:
        self._seq += 1
        return f"{prefix}-{self._seq}"

    def authorize(self, peer: PeerIdentity, kind: LeaseKind) -> None:
        allowed = ALLOWED_LEASES_BY_ROLE.get(peer.role, set())
        if kind not in allowed:
            raise LeaseError(
                "PERMISSION_DENIED",
                f"Peer role '{peer.role.value}' (uid={peer.uid}, pid={peer.pid}) is not authorized for lease '{kind.value}'",
            )

    @property
    def exclusive_lease(self) -> Optional[ActiveLease]:
        return self._exclusive_lease

    def is_monitor_paused(self) -> bool:
        return self._exclusive_lease is not None

    def flag_reconcile_required(self, reason: str) -> None:
        self.reconcile_required = True
        self.reconcile_reason = reason
        self.arm_blocked = True

    def clear_reconcile(self, mcu_verified_idle: bool, detail: str = "") -> None:
        if not mcu_verified_idle:
            raise LeaseError(
                "RECONCILE_FAILED",
                f"Cannot clear RECONCILE_REQUIRED until MCU is verified disarmed/idle ({detail})",
            )
        self.reconcile_required = False
        self.reconcile_reason = ""
        self.shot_armed = False
        self.armed_live = False
        self.arm_blocked = False

    def acquire(
        self,
        peer: PeerIdentity,
        kind: LeaseKind,
        *,
        disarm_and_verify_fn: Optional[Callable[[], bool]] = None,
        stop_lm_and_release_cameras_fn: Optional[Callable[[], bool]] = None,
        require_camera_release: bool = False,
    ) -> ActiveLease:
        self.authorize(peer, kind)

        if kind == LeaseKind.MONITOR:
            lid = self._next_id("mon")
            self._monitor_clients[lid] = peer
            return ActiveLease(lid, kind, peer, self._clock_ms())

        # Any exclusive lease handover is blocked while RECONCILE_REQUIRED is latched.
        if self.reconcile_required:
            raise LeaseError(
                "RECONCILE_REQUIRED",
                f"Lease '{kind.value}' blocked until board arm state is reconciled: {self.reconcile_reason}",
            )

        # If an exclusive lease already exists:
        if self._exclusive_lease is not None:
            current = self._exclusive_lease
            # Same-role re-acquire or conflicting exclusive lease:
            if current.kind == kind and current.owner.uid == peer.uid and current.owner.pid == peer.pid:
                return current
            if kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE) and current.kind == LeaseKind.SHOT_SESSION:
                # Unified handover protocol (Rev 3.1 §5 B1):
                # Step 1: Block new arm requests on SHOT_SESSION.
                self.arm_blocked = True
                # Step 2: Explicitly disarm MCU and VERIFY MCU reports disarmed/idle.
                if disarm_and_verify_fn is None or not disarm_and_verify_fn():
                    self.flag_reconcile_required(
                        f"MCU disarm verification failed during handover to {kind.value}"
                    )
                    raise LeaseError(
                        "DISARM_VERIFY_FAILED",
                        "MCU could not be verified disarmed/idle; handover aborted and RECONCILE_REQUIRED latched",
                    )
                self.shot_armed = False
                self.armed_live = False
                # Step 3: For OTA_UPDATE (or camera-sharing preview/cal), stop LM / confirm camera lease released.
                if kind == LeaseKind.OTA_UPDATE or require_camera_release:
                    if stop_lm_and_release_cameras_fn is None or not stop_lm_and_release_cameras_fn():
                        self.arm_blocked = False
                        raise LeaseError(
                            "CAMERA_RELEASE_FAILED",
                            f"Could not stop pitrac-lm / release camera lease before {kind.value}",
                        )
                # Release SHOT_SESSION before granting maintenance/OTA lease.
                self._exclusive_lease = None
            else:
                raise LeaseError(
                    "LEASE_BUSY",
                    f"Cannot acquire '{kind.value}' while '{current.kind.value}' is held by pid={current.owner.pid}",
                )
        else:
            # Even when no SHOT_SESSION lease is active, OTA_UPDATE/SUPERVISED_CAL still
            # verifies MCU disarmed/idle and (for OTA/camera handover) camera release.
            if kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE):
                self.arm_blocked = True
                if disarm_and_verify_fn is not None and not disarm_and_verify_fn():
                    self.flag_reconcile_required(
                        f"MCU idle verification failed before {kind.value}"
                    )
                    raise LeaseError(
                        "DISARM_VERIFY_FAILED",
                        "MCU could not be verified disarmed/idle; RECONCILE_REQUIRED latched",
                    )
                if (kind == LeaseKind.OTA_UPDATE or require_camera_release) and stop_lm_and_release_cameras_fn is not None:
                    if not stop_lm_and_release_cameras_fn():
                        self.arm_blocked = False
                        raise LeaseError(
                            "CAMERA_RELEASE_FAILED",
                            f"Could not confirm camera/LM release before {kind.value}",
                        )

        lease = ActiveLease(self._next_id(kind.value.lower()), kind, peer, self._clock_ms())
        self._exclusive_lease = lease
        if kind == LeaseKind.SHOT_SESSION:
            self.arm_blocked = False
        return lease

    def release(
        self,
        lease_id: str,
        peer: PeerIdentity,
        *,
        disarm_and_verify_fn: Optional[Callable[[], bool]] = None,
    ) -> None:
        if lease_id in self._monitor_clients:
            self._monitor_clients.pop(lease_id, None)
            return

        if self._exclusive_lease is None or self._exclusive_lease.lease_id != lease_id:
            raise LeaseError("LEASE_NOT_FOUND", f"No active lease '{lease_id}'")
        if self._exclusive_lease.owner.uid != peer.uid:
            raise LeaseError("PERMISSION_DENIED", "Only lease owner may release its lease")

        was_shot_armed = self._exclusive_lease.kind == LeaseKind.SHOT_SESSION and self.shot_armed
        self._exclusive_lease = None
        self.arm_blocked = False

        if was_shot_armed:
            # Releasing a Pi lease NEVER equals MCU disarm!
            if disarm_and_verify_fn is None or not disarm_and_verify_fn():
                self.flag_reconcile_required("SHOT_SESSION released while armed and MCU disarm could not be verified")
            else:
                self.shot_armed = False
                self.armed_live = False

    def on_client_disconnect(
        self,
        peer: PeerIdentity,
        *,
        disarm_and_verify_fn: Optional[Callable[[], bool]] = None,
    ) -> None:
        """Handle unexpected client death / socket drop."""
        stale_mon = [lid for lid, owner in self._monitor_clients.items() if owner.pid == peer.pid and owner.uid == peer.uid]
        for lid in stale_mon:
            self._monitor_clients.pop(lid, None)

        if (
            self._exclusive_lease is not None
            and self._exclusive_lease.owner.pid == peer.pid
            and self._exclusive_lease.owner.uid == peer.uid
        ):
            was_armed = self._exclusive_lease.kind == LeaseKind.SHOT_SESSION and self.shot_armed
            self._exclusive_lease = None
            if was_armed:
                if disarm_and_verify_fn is None or not disarm_and_verify_fn():
                    self.flag_reconcile_required(
                        f"SHOT_SESSION client pid={peer.pid} died while armed; MCU disarm unverified"
                    )
                else:
                    self.shot_armed = False
                    self.armed_live = False
                    self.arm_blocked = False
            else:
                self.arm_blocked = False

    def compute_operational_gates(
        self,
        *,
        board_reachable: bool,
        stale: bool,
        fault_code: int,
        cameras_ready: bool,
        capabilities: BoardCapabilities,
        fresh_live_attestation_valid: bool,
    ) -> Dict[str, Any]:
        """Compute the four separated operational gates (Rev 3.1 §2.3)."""
        busy_kind = self._exclusive_lease.kind.value if self._exclusive_lease else None
        maintenance_active = busy_kind in (LeaseKind.SUPERVISED_CAL.value, LeaseKind.OTA_UPDATE.value)
        fault_free = board_reachable and not stale and fault_code == 0 and not self.reconcile_required

        can_start_diagnostics = board_reachable and not maintenance_active
        can_arm_dry = (
            fault_free
            and cameras_ready
            and not maintenance_active
            and not self.arm_blocked
            and capabilities.detected_dry_pass_arm
        )
        # Live arming requires fresh board attestation at arm time — NEVER cached green light!
        can_arm_live = (
            can_arm_dry
            and capabilities.live_strobe_attestation
            and fresh_live_attestation_valid
        )
        can_run_maintenance_or_ota = (
            board_reachable
            and not stale
            and not self.reconcile_required
            and not maintenance_active
        )

        return {
            "can_start_diagnostics": can_start_diagnostics,
            "can_arm_dry": can_arm_dry,
            "can_arm_live": can_arm_live,
            "can_run_maintenance_or_ota": can_run_maintenance_or_ota,
            "reconcile_required": self.reconcile_required,
            "reconcile_reason": self.reconcile_reason,
            "busy_lease": busy_kind,
        }
