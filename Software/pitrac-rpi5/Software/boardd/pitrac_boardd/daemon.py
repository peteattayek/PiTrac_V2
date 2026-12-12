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

from contextlib import contextmanager
from datetime import datetime, timezone
import json
import os
import pathlib
import re
import socket
import stat
import struct
import subprocess
import sys
import threading
import time
from typing import Any, Callable, Dict, Iterator, Optional, Sequence, Tuple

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
from .ota import DEFAULT_APPROVED_OTA_DIRS, OtaError, OtaOrchestrator, parse_shutdown_check_output
from .ticket_journal import TicketJournal, _fsync_dir, atomic_write_json

DEFAULT_SOCKET_PATH = "/run/pitrac-boardd/board.sock"
DEFAULT_STATE_DIR = "/var/lib/pitrac-boardd"
DEFAULT_STALE_MS = 2500
DEFAULT_LIVE_ATTESTATION_TTL_MS = 30_000
DEFAULT_BEAM_OPERATING_DUTY_PCT = 25
DEFAULT_DRY_BEAM_SETTLE_S = 3.25  # ~5.0*tau HPF_TRACK settle (measured flat at 3.08s on Board 5) while staying < 5.0s RPC SO_RCVTIMEO
LIVE_SETTLE_GRACE_MS = 10500  # > 10.0 s SHOT_LIVE_SETTLE_MAX_US (FW 1.70)
BCM_SYSTEM_READY_PIN = 27  # J8.13 <- RP2354B GPIO2 (PIN_SYSTEM_READY)
DEFAULT_CAMERA_LOCK_PATH = "/run/pitrac-camera/camera.lock"
MAX_IPC_LINE_BYTES = 65536
DEFAULT_IPC_READ_TIMEOUT_SEC = 10.0
DEFAULT_IPC_IDLE_TIMEOUT_SEC = 300.0
MAX_CONCURRENT_IPC_CLIENTS = 32
# Checkpoint 3 (WP5 live detected shot) landed in independently reviewed image 1.63.
WP5_LIVE_MIN_FW_VERSION = (1 << 16) | 63
# LINK_SHOT_MIC (0x06), idle ch7 tap-to-wake status tail, and probe/mic_backup flags landed in 1.72.
SHOT_MIC_MIN_FW_VERSION = (1 << 16) | 72

# Operational faults that latch while the MCU stays in PS_RUNNING (state 3) without dropping
# the rail, and can be cleared safely via non-confirm `fault clear` during explicit reconcile:
# 7=ADC_OVERRUN, 8=BEAM_BLOCKED, 9=CAM_TIMEOUT. Hardware/power/strobe faults are NEVER auto-cleared.
_CLEARABLE_RUNNING_SOFT_FAULTS = frozenset({7, 8, 9})

# Typed allowlisted read-only / dry diagnostic commands exposed to the web Cockpit UI.
ALLOWED_DIAGNOSTIC_COMMANDS: Dict[str, str] = {
    "id": "id",
    "stat": "stat",
    "pins": "pins",
    "shot": "shot",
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

_READ_ONLY_SINGLE_CMDS = frozenset({"id", "stat", "pins", "shot", "strobe", "beam", "detect", "cam", "upd"})


def _is_readonly_cli_command(command: str) -> bool:
    """Return True only for pure read-only CLI queries that cannot mutate live strobe state."""
    tokens = command.strip().lower().split()
    if not tokens:
        return False
    if len(tokens) == 1 and tokens[0] in _READ_ONLY_SINGLE_CMDS:
        return True
    if tokens == ["strobe", "live"] or tokens == ["shot", "last"]:
        return True
    if len(tokens) >= 2 and tokens[:2] == ["strobe", "prof"]:
        return True
    if tokens[0] == "adc":
        return True
    return False


def _is_live_off_command(command: str) -> bool:
    tokens = command.strip().lower().split()
    return tokens == ["strobe", "live", "off"]


def _cli_result_ok_clean(res: Dict[str, Any]) -> bool:
    out = str(res.get("output", ""))
    return (
        res.get("outcome") == "done"
        and res.get("status") == 0
        and res.get("complete") is True
        and not (res.get("flags", 0) & (pitrac_link.F_STOPPED | pitrac_link.F_CANCELLED))
        and "REFUSED" not in out
        and "ERR:" not in out
    )


@contextmanager
def _camera_lock_held(
    lock_path: Optional[str] = None, *, allow_absent: bool = False, lock_wait_sec: float = 0.0,
) -> Iterator[None]:
    """Pin the camera sentinel read-only. Only an initial probe may accept absence."""
    path = str(lock_path or os.environ.get("PITRAC_CAMERA_LOCK_PATH") or DEFAULT_CAMERA_LOCK_PATH)
    parent = os.path.dirname(path) or "."
    if os.name != "posix":
        # The offline Windows host cannot certify a real flock for an update.
        if allow_absent and os.path.isdir(parent) and not os.path.lexists(path):
            yield
            return
        raise LeaseError("CAMERA_RELEASE_FAILED", "POSIX camera locking unavailable")

    import fcntl

    fd = None
    try:
        try:
            dir_fd = os.open(parent, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0))
            try:
                flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
                try:
                    fd = os.open(os.path.basename(path), flags, dir_fd=dir_fd)
                except FileNotFoundError:
                    if not allow_absent:
                        raise
            finally:
                os.close(dir_fd)
            if fd is not None:
                if not stat.S_ISREG(os.fstat(fd).st_mode):
                    raise LeaseError("CAMERA_RELEASE_FAILED", "Camera lock is not a regular file")
                deadline = time.monotonic() + max(0.0, lock_wait_sec)
                while True:
                    try:
                        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        break
                    except BlockingIOError:
                        if time.monotonic() >= deadline:
                            raise
                        time.sleep(0.1)
        except OSError as exc:
            raise LeaseError("CAMERA_RELEASE_FAILED", f"Camera lock unavailable: {exc}") from exc
        # Do not turn update/transport exceptions into camera-lock errors.
        yield
    finally:
        if fd is not None:
            os.close(fd)  # Last descriptor releases flock, including on errors.


def _stop_lm_and_verify_camera_release(
    *,
    unit: str = "pitrac-lm.service",
    lock_path: Optional[str] = None,
    runner: Any = subprocess.run,
    lock_wait_sec: float = 2.0,
) -> bool:
    """Stop pitrac-lm.service and verify /run/pitrac-camera/camera.lock is unheld."""
    try:
        def state():
            result = runner(["systemctl", "is-active", unit], capture_output=True,
                            text=True, timeout=5, check=False)
            return result.returncode, (result.stdout or "").strip()
        inactive = {(3, "inactive"), (3, "failed")}
        if state() not in inactive:
            stop = runner(["systemctl", "stop", unit], capture_output=True,
                          text=True, timeout=15, check=False)
            if stop.returncode or state() not in inactive:
                return False
    except Exception:
        return False

    try:
        with _camera_lock_held(lock_path, allow_absent=True, lock_wait_sec=lock_wait_sec):
            return True
    except LeaseError:
        return False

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
    *,
    conn_id: int = 0,
) -> PeerIdentity:
    """Extract kernel-verified peer (pid, uid, gid) via SO_PEERCRED on Linux AF_UNIX."""
    if hasattr(socket, "SO_PEERCRED") and conn.family == getattr(socket, "AF_UNIX", -1):
        cred = conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i"))
        pid, uid, gid = struct.unpack("3i", cred)
        return PeerIdentity(
            uid=uid,
            gid=gid,
            pid=pid,
            role=resolve_peer_role_from_uid(uid, role_uids),
            conn_id=conn_id,
        )
    raise PermissionError("Kernel SO_PEERCRED unavailable on this socket")


class _SystemReadyGpioReader:
    """Read-only BCM27 (J8.13, RP2354B PIN_SYSTEM_READY) reader via libgpiod v2."""

    def __init__(self, chip_path: str = "/dev/gpiochip0", line: int = BCM_SYSTEM_READY_PIN) -> None:
        self._chip_path = chip_path
        self._line = line
        self._lock = threading.Lock()
        self._req: Any = None
        self._gpiod: Any = None

    def read(self) -> Optional[bool]:
        with self._lock:
            try:
                if self._req is None:
                    import gpiod  # type: ignore[import-not-found]
                    self._gpiod = gpiod
                    self._req = gpiod.request_lines(
                        self._chip_path,
                        consumer="pitrac-boardd-ready",
                        config={self._line: gpiod.LineSettings(direction=gpiod.line.Direction.INPUT)},
                    )
                return bool(self._req.get_value(self._line) == self._gpiod.line.Value.ACTIVE)
            except Exception:
                if self._req is not None:
                    try:
                        self._req.release()
                    except Exception:
                        pass
                    self._req = None
                return None


class BoardDaemonCore:
    """Transport-agnostic core of pitrac-boardd with one serialized UART lock."""

    def __init__(
        self,
        link_factory: Callable[[], pitrac_link.Link],
        state_dir: pathlib.Path,
        *,
        clock_ms: Callable[[], int] = lambda: int(time.monotonic() * 1000),
        stale_threshold_ms: int = DEFAULT_STALE_MS,
        live_attestation_ttl_ms: int = DEFAULT_LIVE_ATTESTATION_TTL_MS,
        allowed_ota_dirs: Optional[Sequence[pathlib.Path | str]] = None,
        stop_lm_fn: Optional[Callable[[], bool]] = None,
        poweroff_fn: Optional[Callable[[], str]] = None,
        beam_duty_pct: int = DEFAULT_BEAM_OPERATING_DUTY_PCT,
        dry_beam_settle_s: float = DEFAULT_DRY_BEAM_SETTLE_S,
        sleep_fn: Callable[[float], None] = time.sleep,
        read_system_ready_fn: Optional[Callable[[], Optional[bool]]] = None,
    ) -> None:
        if not isinstance(beam_duty_pct, int) or isinstance(beam_duty_pct, bool) or not (1 <= beam_duty_pct <= 25):
            raise ValueError("beam_duty_pct must be an integer within 1..25 (CR-12 operating limit)")
        self._link_factory = link_factory
        self._state_dir = pathlib.Path(state_dir)
        self._state_dir.mkdir(parents=True, exist_ok=True)
        self._clock_ms = clock_ms
        self._stale_threshold_ms = stale_threshold_ms
        self._live_attestation_ttl_ms = int(live_attestation_ttl_ms)
        self._stop_lm_fn = stop_lm_fn
        self._camera_handover_pending = False
        self._poweroff_fn = poweroff_fn
        self._beam_duty_pct = beam_duty_pct
        self._dry_beam_settle_s = max(0.0, float(dry_beam_settle_s))
        self._sleep_fn = sleep_fn
        self._read_system_ready_fn = read_system_ready_fn
        self._armed_at_ms: int = 0
        self._armed_seen_ready_high: bool = False

        self._uart_lock = threading.RLock()
        self._link: Optional[pitrac_link.Link] = None
        self._reconcile_latch_path = self._state_dir / "reconcile_required.json"
        self._reconcile_latch_live_uncertain: bool = False
        self._loading_startup_state: bool = True
        self.leases = LeaseCoordinator(
            clock_ms=clock_ms,
            on_flag_reconcile=self._on_lease_flag_reconcile,
        )
        self.journal = TicketJournal(self._state_dir / "ticket_journal.json")
        ota_dirs = (
            tuple(allowed_ota_dirs)
            if allowed_ota_dirs is not None
            else (self._state_dir, *DEFAULT_APPROVED_OTA_DIRS)
        )
        self.ota = OtaOrchestrator(self._state_dir / "ota_intent.json", allowed_image_dirs=ota_dirs)

        self._capabilities = BoardCapabilities()
        self._last_status: Optional[Dict[str, Any]] = None
        self._last_status_ms: int = 0
        self._cameras_ready: bool = False
        self._cameras_ready_owner: Optional[PeerIdentity] = None
        self._fresh_live_attestation_valid: bool = False
        self._live_attestation_epoch: int = -1
        self._live_attestation_ms: int = 0
        self._dry_beam_owned: bool = False
        self._live_applied_beam_duty_pct: Optional[int] = None
        self._supervised_live_dirty: bool = False
        self._workflow_gate: Optional[int] = None
        self._workflow_load: Optional[float] = None
        self._last_reconciled_tickets: list[str] = []

        latched, latch_reason, may_own_beam = self._load_reconcile_latch()
        if latched:
            # A fresh process must verify both manual OFF and sequencer idle.
            self._reconcile_latch_live_uncertain = True
            self._supervised_live_dirty = True
            self._dry_beam_owned = may_own_beam
            self.leases.flag_reconcile_required(latch_reason)
        if self.journal.corrupt_on_load:
            self.leases.flag_reconcile_required(self.journal.corrupt_reason)
        if self.ota.corrupt_on_load:
            self.leases.flag_reconcile_required(self.ota.corrupt_reason)
        self._loading_startup_state = False

    def _load_reconcile_latch(self) -> Tuple[bool, str, bool]:
        """Load durable safety/live-uncertainty latch; fail closed on unreadable JSON."""
        if not self._reconcile_latch_path.exists():
            return False, "", False
        reason = f"Unreconciled board safety latch ({self._reconcile_latch_path.name})"
        may_own_beam = True  # Old or unreadable markers did not distinguish dry beam ownership.
        try:
            raw = json.loads(self._reconcile_latch_path.read_text(encoding="utf-8"))
            if isinstance(raw, dict):
                if isinstance(raw.get("reason"), str) and raw["reason"].strip():
                    reason = raw["reason"].strip()
                may_own_beam = raw.get("dry_beam_owned") is not False
        except (json.JSONDecodeError, OSError, TypeError, ValueError):
            pass
        return True, reason, may_own_beam

    def _write_reconcile_latch_locked(self, reason: str, *, live_uncertain: bool, enabling_beam: bool = False) -> None:
        """Durably persist live/reconcile obligation without downgrading live_uncertain."""
        eff_live = bool(live_uncertain or self._reconcile_latch_live_uncertain)
        atomic_write_json(
            self._reconcile_latch_path,
            {
                "version": 1,
                "reason": reason,
                "live_uncertain": eff_live,
                "dry_beam_owned": self._dry_beam_owned or enabling_beam,
                "recorded_at": datetime.now(timezone.utc).isoformat(),
            },
        )
        self._reconcile_latch_live_uncertain = eff_live

    def _clear_reconcile_latch_locked(self) -> None:
        """Remove durable safety latch ONLY after verified MCU recovery."""
        if self._reconcile_latch_path.exists():
            self._reconcile_latch_path.unlink()
            _fsync_dir(self._reconcile_latch_path.parent)
        self._reconcile_latch_live_uncertain = False

    def _on_lease_flag_reconcile(self, reason: str) -> None:
        if self._loading_startup_state:
            return
        # Failed or unverifiable teardown is not a normal, known-dry shot completion.
        try:
            self._write_reconcile_latch_locked(reason, live_uncertain=True)
        except OSError:
            self._reconcile_latch_live_uncertain = True

    def _invalidate_live_attestation_locked(self) -> None:
        self._fresh_live_attestation_valid = False
        self._live_attestation_epoch = -1
        self._live_attestation_ms = 0

    def _is_live_attestation_fresh_locked(self, now_ms: Optional[int] = None) -> bool:
        if not (
            self._capabilities.live_strobe_attestation
            and self._fresh_live_attestation_valid
            and self._live_attestation_epoch == self.leases.transport_epoch
        ):
            return False
        now = self._clock_ms() if now_ms is None else now_ms
        age = now - self._live_attestation_ms
        if age < 0 or age > self._live_attestation_ttl_ms:
            self._invalidate_live_attestation_locked()
            return False
        return True

    def _probe_and_reconcile_link_locked(self, link: pitrac_link.Link) -> list[str]:
        """Probe board protocol/version/capabilities and reconcile pending pre-write tickets."""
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
            shot_mic_telemetry=(proto >= pitrac_link.SHOT_PROTO and ver >= SHOT_MIC_MIN_FW_VERSION),
        )
        reconciled: list[str] = []
        if self._capabilities.ticketed_cli and self.journal.unresolved_records():
            reconciled = [r.ident for r in self.journal.reconcile_pending(link.cli_cancel)]
        self._last_reconciled_tickets = reconciled
        return reconciled

    def _ensure_link_locked(self) -> pitrac_link.Link:
        if self._link is None:
            link = self._link_factory()
            self.leases.transport_epoch += 1
            self._invalidate_live_attestation_locked()
            try:
                self._probe_and_reconcile_link_locked(link)
            except Exception:
                try:
                    link.port.close()
                except Exception:
                    pass
                self._capabilities = BoardCapabilities()
                raise
            self._link = link
        return self._link

    def _drop_link_locked(self) -> None:
        self._workflow_gate = self._workflow_load = None
        self._live_applied_beam_duty_pct = None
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
            already_open = self._link is not None
            link = self._ensure_link_locked()
            if already_open:
                self._invalidate_live_attestation_locked()
                reconciled = self._probe_and_reconcile_link_locked(link)
            else:
                reconciled = list(self._last_reconciled_tickets)
            status = self._poll_status_locked(force_fresh=True)
            return {
                "capabilities": self._capabilities.to_dict(),
                "reconciled_tickets": reconciled,
                "status": status,
            }

    def _poll_status_locked(self, force_fresh: bool = True) -> Dict[str, Any]:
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
            board_reachable = self._link is not None and self._last_status is not None

        now_ms = self._clock_ms()
        age_ms = max(0, now_ms - self._last_status_ms) if self._last_status is not None else -1
        stale = (not board_reachable) or (self._last_status is None) or (age_ms > self._stale_threshold_ms)
        fault_code = int(self._last_status["fault"]) if self._last_status else -1

        # Fresh live attestation is NEVER valid if faulted, reconciled, expired, or from an older epoch.
        if (
            fault_code != 0
            or self.leases.reconcile_required
            or not self._is_live_attestation_fresh_locked(now_ms)
        ):
            self._invalidate_live_attestation_locked()
        live_valid = (
            self._is_live_attestation_fresh_locked(now_ms)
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
        effective_shot_armed = self._effective_shot_armed_locked(now_ms)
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
            "shot_armed": effective_shot_armed,
            "armed_live": bool(self.leases.armed_live),
            "beam_duty_pct": int(self._beam_duty_pct),
            "live_applied_beam_duty_pct": self._live_applied_beam_duty_pct,
            "mic_tap_seq": int(self._last_status.get("mic_tap_seq", 0)) if self._last_status else 0,
            "last_tap_ms": int(self._last_status.get("last_tap_ms", 0)) if self._last_status else 0,
            "raw_status": self._last_status,
            "capabilities": self._capabilities.to_dict(),
            "gates": gates,
        }

    def _effective_shot_armed_locked(self, now_ms: int) -> bool:
        """Cross-check cached shot_armed against live hardware BCM27 (PIN_SYSTEM_READY).

        Leaves self.leases.shot_armed untouched so disarm/beam-off teardown obligations
        always run, while letting ShotJoiner detect silent MCU disarms (e.g. 1.67's
        DSHOT_ADC_DRIFT_FAULT) or missed-IRQ shots immediately and recover cleanly.
        """
        if not self.leases.shot_armed:
            return False
        if self._read_system_ready_fn is None:
            return True
        ready = self._read_system_ready_fn()
        if ready is None:
            return True
        if ready:
            self._armed_seen_ready_high = True
            return True
        if not self.leases.armed_live:
            return False
        if self._armed_seen_ready_high:
            return False
        return (now_ms - self._armed_at_ms) <= LIVE_SETTLE_GRACE_MS

    def _disarm_and_verify_mcu_locked(self, *, force_cli_disarm: bool = False) -> bool:
        """Always issue explicit `shot disarm` on Protocol 5+ and verify MCU reports idle/fault-free."""
        try:
            link = self._ensure_link_locked()
            # If the MCU already disarmed itself (e.g. ARMED_DRIFT_FAULT or SETTLE_TIMEOUT),
            # capture the board's `shot` diagnostic snapshot BEFORE `shot disarm` runs.
            if (
                self.leases.shot_armed
                and self._capabilities.detected_dry_pass_arm
                and self._capabilities.ticketed_cli
                and not self._effective_shot_armed_locked(self._clock_ms())
            ):
                try:
                    diag = self._run_ticketed_cli_locked("shot", intent="disarm_shot_diag")
                    if _cli_result_ok_clean(diag):
                        summary = " | ".join(
                            ln.strip()
                            for ln in diag["output"].splitlines()
                            if ln.strip().startswith(("shot state", "shot disarm"))
                        )
                        if summary:
                            sys.stderr.write(f"[pitrac-boardd] auto-disarm diag: {summary}\n")
                            sys.stderr.flush()
                except Exception:
                    pass
            # Always send `shot disarm` on Protocol 5+ regardless of in-memory `shot_armed`,
            # so MCU state is authoritative even across daemon restarts or state drift.
            if self._capabilities.detected_dry_pass_arm and self._capabilities.ticketed_cli:
                res = self._run_ticketed_cli_locked("shot disarm", intent="disarm_shot")
                if not _cli_result_ok_clean(res) or res["output"].strip() != "shot IDLE.":
                    return False
            if self._dry_beam_owned and self._capabilities.ticketed_cli:
                beam_res = self._run_ticketed_cli_locked("beam off", intent="disarm_shot_beam_off")
                if not _cli_result_ok_clean(beam_res) or beam_res["output"].strip().lower() != "beam off":
                    return False
                self._dry_beam_owned = False
            raw = link.status()
            self._last_status = raw
            self._last_status_ms = self._clock_ms()
            if raw["fault"] != 0:
                return False
            self.leases.shot_armed = False
            self.leases.armed_live = False
            if (
                not self.leases.reconcile_required
                and not self._supervised_live_dirty
                and not self._reconcile_latch_live_uncertain
                and not self.journal.corrupt_on_load
                and not self.journal.unresolved_records()
            ):
                self._clear_reconcile_latch_locked()
            return True
        except Exception:
            self._drop_link_locked()
            return False

    def _retire_shot_session_locked(self) -> bool:
        # Per-shot idle is intentionally not a manual OFF. End of ownership is.
        if self._reconcile_latch_live_uncertain:
            return self._disarm_supervised_cal_and_verify_locked()
        return self._disarm_and_verify_mcu_locked()

    def _disarm_supervised_cal_and_verify_locked(self) -> bool:
        """Run verified safe disarm (`strobe live off` + `shot disarm`) for SUPERVISED_CAL drop."""
        self._invalidate_live_attestation_locked()
        self._live_applied_beam_duty_pct = None
        self._supervised_live_dirty = True
        self._workflow_gate = self._workflow_load = None
        try:
            self._write_reconcile_latch_locked(
                "Supervised live OFF verification in progress",
                live_uncertain=True,
            )
        except OSError:
            self._reconcile_latch_live_uncertain = True
        live_off = False
        try:
            self._ensure_link_locked()
            res = self._run_ticketed_cli_locked("strobe live off", intent="supervised_cal_disarm")
            live_off = _cli_result_ok_clean(res) and bool(re.search(
                r"^(?:live OFF: gate 0, engine stopped|live mode was not armed\. Gate 0, engine stopped)",
                res["output"], re.MULTILINE,
            ))
            # Manual strobe OFF is not the newer detected-live-shot capability.
            # An unavailable or ambiguous status readback cannot retire this obligation.
            if live_off:
                check = self._run_ticketed_cli_locked("strobe live", intent="supervised_cal_verify_off")
                live_off = (_cli_result_ok_clean(check) and not parse_strobe_live_status(check["output"])["live_armed"]
                            and bool(re.search(r"^\s*live\s*:\s*OFF\b", check["output"], re.MULTILINE)))
        except Exception:
            self._drop_link_locked()
        # Independently attempt both stops, including after a refused or lost OFF reply.
        idle = self._disarm_and_verify_mcu_locked(force_cli_disarm=True)
        verified = live_off and idle and not self.journal.unresolved_records()
        if verified:
            if (
                not self.leases.reconcile_required
                and not self.journal.corrupt_on_load
                and not self.journal.unresolved_records()
            ):
                try:
                    self._clear_reconcile_latch_locked()
                except OSError:
                    verified = False
        self._supervised_live_dirty = not verified
        if not verified:
            self.leases.flag_reconcile_required("Supervised live OFF / shot disarm not verified")
        return verified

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

    def _wait_for_camera_release_locked(self) -> bool:
        """Called only by acquire_lease with one level of _uart_lock held.

        The MCU has been disarmed. Reserve the handover, but do not hold
        the dispatcher lock while systemctl waits for LM's shutdown RPCs.
        """
        if self._stop_lm_fn is None:
            return False
        self._camera_handover_pending = True
        self._uart_lock.release()
        try:
            released = self._stop_lm_fn()
        except Exception:
            released = False
        finally:
            self._uart_lock.acquire()
            self._camera_handover_pending = False
        # A release/disconnect may have failed its own disarm during the wait.
        if self.leases.reconcile_required:
            raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
        return released is True

    def handle_request(self, peer: PeerIdentity, req: Dict[str, Any]) -> Dict[str, Any]:
        """Dispatch one peer-authenticated JSON RPC through the single serialized UART lock."""
        op = str(req.get("op", ""))
        params = req.get("params") or {}
        if not isinstance(params, dict):
            return {"ok": False, "error": "INVALID_PARAMS", "message": "params must be an object"}

        try:
            with self._uart_lock:
                if self._camera_handover_pending:
                    current = self.leases.exclusive_lease
                    is_lm_owner = (current is not None and current.kind == LeaseKind.SHOT_SESSION
                                   and current.owner.same_connection(peer))
                    is_teardown = (op in ("disarm_shot", "release_lease") or
                                   (op == "set_cameras_ready" and params.get("ready") is False))
                    if not (is_lm_owner and is_teardown):
                        raise LeaseError("HANDOVER_IN_PROGRESS", "Waiting for LM exit and camera release")
                if op == "get_status":
                    # Monitor polling pauses UART writes during exclusive maintenance/OTA leases,
                    # returning honest busy/age metadata; SHOT_SESSION gets its own fresh status feed!
                    is_shot_owner = (
                        self.leases.exclusive_lease is not None
                        and self.leases.exclusive_lease.kind == LeaseKind.SHOT_SESSION
                        and self.leases.exclusive_lease.owner.same_connection(peer)
                    )
                    maintenance_busy = (
                        self.leases.exclusive_lease is not None
                        and self.leases.exclusive_lease.kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE)
                        and not self.leases.exclusive_lease.owner.same_connection(peer)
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
                    link = self._ensure_link_locked()
                    if not self._capabilities.binary_shot_report:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Binary shot report (LINK_SHOT_REPORT 0x05) requires Protocol 5 (image 1.46+)",
                        )
                    rep = link.shot_report()
                    for p in rep["pulses"]:
                        p["unwatched"] = bool(rep["live"] and p["peak_ma"] == pitrac_link.SHOT_PEAK_UNWATCHED)
                    rep["t_cam_us"] = rep["t_cam_ns"] / 1000.0
                    rep["observed_monotonic_ns"] = time.monotonic_ns()
                    rep["mcu_session"] = self.leases.last_ticket_session or 0
                    rep["host_generation"] = self.leases.armed_generation
                    if self._capabilities.shot_mic_telemetry and int(rep.get("seq", 0)) > 0:
                        try:
                            mic = link.shot_mic()
                            if int(mic.get("seq", -1)) == int(rep["seq"]):
                                rep["mic"] = mic
                        except pitrac_link.LinkError:
                            pass
                    return {"ok": True, "data": rep}

                if op == "get_shot_mic":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for get_shot_mic")
                    link = self._ensure_link_locked()
                    if not self._capabilities.shot_mic_telemetry:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Shot mic telemetry (LINK_SHOT_MIC 0x06) requires Firmware 1.72+",
                        )
                    return {"ok": True, "data": link.shot_mic()}

                if op == "verify_live_readiness":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for verify_live_readiness")
                    self._ensure_link_locked()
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
                        _cli_result_ok_clean(cli_res)
                        and parsed["ready_for_live_shot"]
                    )
                    if ok_live:
                        self._fresh_live_attestation_valid = True
                        self._live_attestation_epoch = self.leases.transport_epoch
                        self._live_attestation_ms = self._clock_ms()
                    else:
                        self._invalidate_live_attestation_locked()
                    return {
                        "ok": True,
                        "data": {
                            "attested": ok_live,
                            "transport_epoch": self.leases.transport_epoch,
                            "ttl_ms": self._live_attestation_ttl_ms,
                            "parsed": parsed,
                            "cli_ident": cli_res["ident"],
                            "status": self._poll_status_locked(force_fresh=False),
                        },
                    }

                if op == "set_cameras_ready":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if self.leases.exclusive_lease and not self.leases.exclusive_lease.owner.same_connection(peer):
                        raise LeaseError("LEASE_BUSY", "Only the active lease owner may change camera readiness")
                    if type(params.get("ready")) is not bool:
                        raise LeaseError("INVALID_PARAMS", "ready must be boolean")
                    ready = params["ready"]
                    self._cameras_ready = ready
                    self._cameras_ready_owner = peer if ready else None
                    return {"ok": True, "data": {"cameras_ready": self._cameras_ready}}

                if op == "acquire_lease":
                    kind = LeaseKind(str(params.get("kind", "")))
                    prev_kind = self.leases.exclusive_lease.kind if self.leases.exclusive_lease else None
                    lease = self.leases.acquire(
                        peer,
                        kind,
                        disarm_and_verify_fn=self._retire_shot_session_locked,
                        stop_lm_and_release_cameras_fn=self._wait_for_camera_release_locked,
                        require_camera_release=bool(params.get("require_camera_release", False)),
                    )
                    if lease.kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE) and prev_kind != lease.kind:
                        self._workflow_gate = self._workflow_load = None
                    if prev_kind == LeaseKind.SHOT_SESSION and lease.kind != LeaseKind.SHOT_SESSION:
                        self._cameras_ready = False
                        self._cameras_ready_owner = None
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
                    releasing_shot = (
                        self.leases.exclusive_lease is not None
                        and self.leases.exclusive_lease.lease_id == lease_id
                        and self.leases.exclusive_lease.kind == LeaseKind.SHOT_SESSION
                    )
                    self.leases.release(
                        lease_id,
                        peer,
                        disarm_and_verify_fn=self._retire_shot_session_locked,
                        supervised_disarm_and_verify_fn=self._disarm_supervised_cal_and_verify_locked,
                        supervised_live_dirty=self._supervised_live_dirty,
                    )
                    if releasing_shot:
                        self._cameras_ready = False
                        self._cameras_ready_owner = None
                    if self.leases.reconcile_required:
                        raise LeaseError("DISARM_UNVERIFIED", self.leases.reconcile_reason)
                    return {"ok": True, "data": {"released": lease_id}}

                if op == "arm_shot":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Caller must hold active SHOT_SESSION lease to arm")
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if self.leases.arm_blocked:
                        raise LeaseError("ARM_BLOCKED", "Arming temporarily blocked during lease handover")

                    if type(params.get("strobe_live", False)) is not bool:
                        raise LeaseError("INVALID_PARAMS", "strobe_live must be boolean")
                    live = params.get("strobe_live") is True
                    self._ensure_link_locked()
                    if not self._capabilities.detected_dry_pass_arm:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Detected-pass ARM/DISARM requires Protocol 5 (image 1.46+); not present in Protocol 4 / image 1.23",
                        )
                    if not self._cameras_ready or self._cameras_ready_owner is None or not self._cameras_ready_owner.same_connection(peer):
                        raise LeaseError(
                            "CAMERAS_NOT_READY",
                            "Cameras must report ready via set_cameras_ready before arming a shot",
                        )
                    st_fresh = self._poll_status_locked(force_fresh=True)
                    if not st_fresh["reachable"] or st_fresh["stale"] or st_fresh["fault_code"] != 0 or self.leases.reconcile_required:
                        raise LeaseError(
                            "BOARD_NOT_READY",
                            f"Fresh fault-free board status required before arming "
                            f"(reachable={st_fresh['reachable']}, stale={st_fresh['stale']}, fault={st_fresh['fault']})",
                        )
                    if not st_fresh["gates"]["can_arm_dry"]:
                        raise LeaseError("ARM_BLOCKED", "Dry arm gate is closed after fresh status")
                    if live and not (
                        self._is_live_attestation_fresh_locked(self._clock_ms())
                        and st_fresh["gates"]["can_arm_live"]
                    ):
                        raise LeaseError(
                            "LIVE_NOT_ATTESTED",
                            "Live strobe arming requires WP5 Checkpoint 3 (1.63+) and fresh non-expired verify_live_readiness attestation",
                        )
                    enable_beam_for_dry = (not live) and params.get("enable_beam_for_dry") is True
                    explicit_duty = "beam_duty_pct" in params and params["beam_duty_pct"] is not None
                    eff_duty_pct = self._beam_duty_pct
                    if explicit_duty:
                        raw_duty = params["beam_duty_pct"]
                        if type(raw_duty) is not int or not (2 <= raw_duty <= 25):
                            raise LeaseError(
                                "INVALID_PARAMS",
                                "beam_duty_pct must be an integer within 2..25 (CR-12 operating limit)",
                            )
                        eff_duty_pct = raw_duty
                    if live:
                        # Firmware blocks `beam duty` while `strobe live` is armed (cli.c).
                        # Never claim or arm an inconsistent/unverified LIVE beam duty.
                        if explicit_duty and self._live_applied_beam_duty_pct != eff_duty_pct:
                            raise LeaseError(
                                "BEAM_DUTY_MISMATCH",
                                f"Requested LIVE beam_duty_pct={eff_duty_pct}% does not match verified "
                                f"applied LIVE duty ({self._live_applied_beam_duty_pct}); re-run supervised "
                                f"live arm after setting beam duty.",
                            )
                        if (
                            not explicit_duty
                            and self._live_applied_beam_duty_pct is not None
                            and self._live_applied_beam_duty_pct != self._beam_duty_pct
                        ):
                            raise LeaseError(
                                "BEAM_DUTY_MISMATCH",
                                f"LIVE strobe was armed at {self._live_applied_beam_duty_pct}% beam duty, "
                                f"not configured {self._beam_duty_pct}%; re-run supervised live arm.",
                            )
                    # Persist arm obligation BEFORE sending beam/arm bytes so a crash or restart
                    # before verified disarm always latches RECONCILE_REQUIRED on next boot.
                    self._write_reconcile_latch_locked(
                        f"Shot arm ({'live' if live else 'dry'}) active or unverified",
                        live_uncertain=live, enabling_beam=enable_beam_for_dry,
                    )
                    if enable_beam_for_dry:
                        # Board 5 boots at 2 % beam duty by design (beam.c); explicitly set
                        # operating duty (<= 25 %) before lighting the beam and allow HPF_TRACK
                        # to settle briefly before 1.67's dry `shot arm` latches base_code/HPF_HOLD.
                        try:
                            duty_res = self._run_ticketed_cli_locked(
                                f"beam duty {eff_duty_pct}",
                                intent="arm_shot_dry_beam_duty",
                            )
                        except Exception:
                            self.leases.flag_reconcile_required("Dry beam duty acknowledgment lost")
                            raise
                        duty_out = duty_res["output"]
                        if not _cli_result_ok_clean(duty_res):
                            self.leases.flag_reconcile_required("Dry beam duty state not verified")
                            raise LeaseError(
                                "BOARD_REFUSED",
                                duty_out.strip() or f"MCU refused 'beam duty {eff_duty_pct}' (outcome={duty_res['outcome']})",
                            )
                        self._dry_beam_owned = True  # Obligation exists before first command byte.
                        try:
                            beam_res = self._run_ticketed_cli_locked("beam on", intent="arm_shot_dry_beam_on")
                        except Exception:
                            self.leases.flag_reconcile_required("Dry beam acknowledgment lost")
                            raise
                        beam_out = beam_res["output"]
                        if not _cli_result_ok_clean(beam_res):
                            self.leases.flag_reconcile_required("Dry beam state not verified")
                            raise LeaseError(
                                "BOARD_REFUSED",
                                beam_out.strip() or f"MCU refused 'beam on' (outcome={beam_res['outcome']})",
                            )
                        if self._dry_beam_settle_s > 0.0:
                            self._sleep_fn(self._dry_beam_settle_s)
                    arm_cmd = "shot arm live" if live else "shot arm"
                    arm_intent = "arm_shot_live" if live else "arm_shot_dry"
                    try:
                        cli_res = self._run_ticketed_cli_locked(arm_cmd, intent=arm_intent)
                    except Exception:
                        self.leases.flag_reconcile_required("Shot ARM acknowledgment lost")
                        raise
                    out_text = cli_res["output"]
                    if not _cli_result_ok_clean(cli_res):
                        if cli_res.get("outcome") not in ("not sent", "not run", "cancelled") and not cli_res.get("complete"):
                            self.leases.flag_reconcile_required("Shot ARM evidence incomplete")
                        if live:
                            self._invalidate_live_attestation_locked()
                        if enable_beam_for_dry and self._dry_beam_owned:
                            try:
                                off = self._run_ticketed_cli_locked("beam off", intent="arm_shot_dry_beam_rollback")
                            except Exception:
                                self.leases.flag_reconcile_required("Dry beam rollback acknowledgment lost")
                                raise
                            if not _cli_result_ok_clean(off) or off["output"].strip().lower() != "beam off":
                                self.leases.flag_reconcile_required("Dry beam rollback unverified")
                            else:
                                self._dry_beam_owned = False
                        if (
                            not self.leases.reconcile_required
                            and not self.leases.shot_armed
                            and not self._supervised_live_dirty
                            and not self._reconcile_latch_live_uncertain
                            and not self._dry_beam_owned
                            and not self.journal.unresolved_records()
                        ):
                            try:
                                self._clear_reconcile_latch_locked()
                            except OSError:
                                self.leases.flag_reconcile_required("Could not clear arm obligation latch")
                        raise LeaseError(
                            "BOARD_REFUSED",
                            out_text.strip() or f"MCU refused '{arm_cmd}' (outcome={cli_res['outcome']})",
                        )
                    self.leases.shot_armed = True
                    self.leases.armed_live = live
                    self.leases.armed_generation += 1
                    self._armed_at_ms = self._clock_ms()
                    self._armed_seen_ready_high = False
                    reported_duty = (
                        self._live_applied_beam_duty_pct
                        if live
                        else (eff_duty_pct if enable_beam_for_dry else None)
                    )
                    duty_verified = (
                        (self._live_applied_beam_duty_pct == eff_duty_pct)
                        if live
                        else bool(enable_beam_for_dry)
                    )
                    return {
                        "ok": True,
                        "data": {
                            "generation": self.leases.armed_generation,
                            "strobe_live": live,
                            "beam_duty_pct": reported_duty,
                            "requested_beam_duty_pct": eff_duty_pct,
                            "beam_duty_verified": duty_verified,
                            "arm_ack_monotonic_ns": time.monotonic_ns(),
                            "cli_ident": cli_res["ident"],
                            "output": out_text,
                        },
                    }

                if op == "set_beam_duty":
                    if peer.role not in (PeerRole.WEB, PeerRole.CAM, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for set_beam_duty")
                    raw_duty = params.get("beam_duty_pct")
                    if type(raw_duty) is not int or not (2 <= raw_duty <= 25):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            "beam_duty_pct must be an integer within 2..25 (CR-12 operating limit)",
                        )
                    self._beam_duty_pct = raw_duty
                    live_rearm_required = (
                        (
                            self._live_applied_beam_duty_pct is not None
                            and self._live_applied_beam_duty_pct != self._beam_duty_pct
                        )
                        or (
                            self._is_live_attestation_fresh_locked(self._clock_ms())
                            and self._live_applied_beam_duty_pct != self._beam_duty_pct
                        )
                    )
                    return {
                        "ok": True,
                        "data": {
                            "beam_duty_pct": self._beam_duty_pct,
                            "live_applied_beam_duty_pct": self._live_applied_beam_duty_pct,
                            "live_rearm_required": live_rearm_required,
                        },
                    }

                if op == "disarm_live_for_sleep":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Caller must hold active SHOT_SESSION lease")
                    ok = self._disarm_supervised_cal_and_verify_locked()
                    if not ok:
                        raise LeaseError("DISARM_VERIFY_FAILED", "Could not verify live strobe OFF and MCU idle for sleep")
                    return {"ok": True, "data": {"disarmed": True, "live_off": True, "verified": True}}

                if op == "request_idle_poweroff":
                    if peer.role not in (PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Only pitrac-web may request orderly idle poweroff")
                    if params.get("confirm_poweroff") is not True:
                        raise LeaseError("CONFIRMATION_REQUIRED", "confirm_poweroff=true is required")
                    cur_lease = self.leases.exclusive_lease
                    if cur_lease is not None and cur_lease.kind in (LeaseKind.OTA_UPDATE, LeaseKind.SUPERVISED_CAL):
                        raise LeaseError(
                            "LEASE_BUSY",
                            f"Cannot power off while {cur_lease.kind.value} lease is active",
                        )
                    if self._stop_lm_fn is not None:
                        # Release _uart_lock under _camera_handover_pending while stopping pitrac-lm
                        # so pitrac-lm's own clean disarm_shot / release_lease RPCs cannot deadlock!
                        if not self._wait_for_camera_release_locked():
                            raise LeaseError("LM_STOP_FAILED", "Failed to stop pitrac-lm and release camera.lock")
                    cur_after = self.leases.exclusive_lease
                    if cur_after is not None and cur_after.kind in (LeaseKind.OTA_UPDATE, LeaseKind.SUPERVISED_CAL):
                        raise LeaseError(
                            "LEASE_BUSY",
                            f"Cannot power off while {cur_after.kind.value} lease is active",
                        )
                    if self._capabilities.ticketed_cli:
                        ok_disarm = self._disarm_supervised_cal_and_verify_locked()
                        if not ok_disarm:
                            raise LeaseError(
                                "DISARM_VERIFY_FAILED",
                                "Refusing idle poweroff: could not verify strobe live OFF and MCU idle",
                            )
                    if self._poweroff_fn is None:
                        raise LeaseError("POWEROFF_UNAVAILABLE", "Orderly poweroff hook not configured")
                    pw_raw = self._poweroff_fn()
                    pw_text = str(pw_raw or "").strip()
                    pw_lower = pw_text.lower()
                    if pw_raw is True or pw_lower.startswith("requested"):
                        pw_status = "requested"
                    elif "was started" in pw_lower and "not finished" in pw_lower:
                        pw_status = "uncertain"
                    else:
                        raise LeaseError(
                            "POWEROFF_FAILED",
                            pw_text or "Orderly poweroff helper failed without confirmation",
                        )
                    return {
                        "ok": True,
                        "data": {
                            "poweroff_requested": pw_status == "requested",
                            "poweroff_status": pw_status,
                            "detail": pw_text or "requested",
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
                    # With lost ticket evidence or a durable live-uncertainty latch we cannot
                    # assume manual live strobe is OFF; require full verified two-stop recovery.
                    unknown_live = (
                        self._supervised_live_dirty
                        or self.journal.corrupt_on_load
                        or self._reconcile_latch_live_uncertain
                    )
                    idle_ok = (self._disarm_supervised_cal_and_verify_locked() if unknown_live
                               else self._disarm_and_verify_mcu_locked(force_cli_disarm=True))
                    if self.journal.unresolved_records():
                        reason = "Pending ticket outcome is still unknown after reconciliation"
                        self.leases.flag_reconcile_required(reason)
                        raise LeaseError("RECONCILE_FAILED", reason)
                    if not idle_ok:
                        self.leases.flag_reconcile_required(
                            self.leases.reconcile_reason or "MCU disarm/idle verification failed"
                        )
                        self.leases.clear_reconcile(mcu_verified_idle=False, detail="reconcile RPC")
                    # Clear durable barriers BEFORE releasing the in-memory latch so a failed
                    # marker removal keeps reconcile_required raised.
                    if self.journal.corrupt_on_load:
                        self.journal.clear_recovery_marker()
                    self._clear_reconcile_latch_locked()
                    self.leases.clear_reconcile(mcu_verified_idle=True, detail="reconcile RPC")
                    self._supervised_live_dirty = False
                    return {
                        "ok": True,
                        "data": {
                            "reconciled": True,
                            "cleared_soft_fault": cleared_soft_fault,
                            "status": self._poll_status_locked(force_fresh=True),
                        },
                    }

                if op == "run_diagnostic":
                    self.leases.authorize(peer, LeaseKind.SUPERVISED_CAL)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SUPERVISED_CAL
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "SUPERVISED_CAL lease required")
                    diag_name = str(params.get("diagnostic", "")).strip()
                    cmd = ALLOWED_DIAGNOSTIC_COMMANDS.get(diag_name)
                    if cmd is None:
                        raise LeaseError(
                            "INVALID_DIAGNOSTIC",
                            f"Unknown diagnostic '{diag_name}'. Allowed: {', '.join(sorted(ALLOWED_DIAGNOSTIC_COMMANDS))}",
                        )
                    res = self._run_ticketed_cli_locked(cmd, intent=f"diag_{diag_name}")
                    if not _is_readonly_cli_command(cmd):
                        self._invalidate_live_attestation_locked()
                    return {"ok": True, "data": res}

                if op == "run_supervised_cli":
                    self.leases.authorize(peer, LeaseKind.SUPERVISED_CAL)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SUPERVISED_CAL
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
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
                    if _is_live_off_command(cmd):
                        verified = self._disarm_supervised_cal_and_verify_locked()
                        return {"ok": verified, "data": {"disarmed": verified},
                                **({} if verified else {"error": "DISARM_UNVERIFIED"})}
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    # Only the typed cockpit operations may cross the web/board boundary.
                    # Derive progression and load proof from MCU tickets, not caller telemetry.
                    gate = re.fullmatch(r"strobe gate ([0-9]{1,2})", cmd)
                    pulse = re.fullmatch(r"strobe pulse ([0-9]{1,2})", cmd)
                    solve = re.fullmatch(r"strobe cal ([2-9]\.[0-9])", cmd)
                    profile = re.fullmatch(r"strobe prof (?:driver|putter|(?:short|mixed) [0-9]{1,3}\.[0-9]|lut [0-9]{1,3}\.[0-9] (?:rh|lh))", cmd)
                    arm = cmd == "strobe live on confirm"
                    if not (arm or gate or pulse or solve or profile or cmd in ALLOWED_DIAGNOSTIC_COMMANDS.values() or cmd == "beam off"):
                        raise LeaseError("FORBIDDEN_COMMAND", "Not a supported supervised workflow operation")
                    if gate:
                        level = int(gate[1])
                        if (self._workflow_gate is None or level > 42 or
                            not ((self._workflow_gate == -3 and level == 0) or
                                 (level == self._workflow_gate + 3 and self._workflow_load is not None and
                                  (self._workflow_gate < 30 or self._workflow_load >= 0.1)))):
                            raise LeaseError("STAIRCASE_STOPPED", "A verified preceding step is required")
                    if pulse and (self._workflow_gate is None or self._workflow_gate < 0 or not 10 <= int(pulse[1]) <= 80 or
                                  (int(pulse[1]) != 20 and not 0.5 <= (self._workflow_load or 0) <= 6.0)):
                        raise LeaseError("STAIRCASE_STOPPED", "A verified gate and load are required")
                    if solve and ((self._workflow_load or 0) < 0.1 or float(solve[1]) > 9.0):
                        raise LeaseError("NO_LOAD_PROOF", "No valid measured load at this gate")
                    if arm:
                        self._supervised_live_dirty = True
                        # Durably record live obligation BEFORE sending the first arm byte!
                        self._write_reconcile_latch_locked(
                            "Supervised live strobe arm attempted; live OFF not yet verified",
                            live_uncertain=True,
                        )
                        # Firmware blocks `beam` commands once `strobe live` is armed (cli.c)
                        # and boots at 2 % duty (beam.c). Set operating duty (beam stays OFF)
                        # right before entering live mode so later `shot arm live` runs at 25 %.
                        duty_res = self._run_ticketed_cli_locked(
                            f"beam duty {self._beam_duty_pct}",
                            intent="supervised_pre_live_beam_duty",
                        )
                        if not _cli_result_ok_clean(duty_res):
                            raise LeaseError(
                                "BOARD_REFUSED",
                                duty_res["output"].strip() or f"MCU refused 'beam duty {self._beam_duty_pct}' before live arm",
                            )
                    if not _is_readonly_cli_command(cmd):
                        self._invalidate_live_attestation_locked()
                    res = self._run_ticketed_cli_locked(cmd, intent=intent)
                    if cmd == "strobe live off":
                        self._live_applied_beam_duty_pct = None
                    if arm or gate or pulse or solve:
                        previous_gate = self._workflow_gate
                        self._workflow_gate = self._workflow_load = None
                        if not _cli_result_ok_clean(res) or "FAULT" in res["output"] or any(marker in res["output"].lower() for marker in
                                ("not clean", "not fired", "unusable", "overcurrent", "clamp", "live mode ended", "not proven complete", "no measurement", "nothing fired")):
                            raise LeaseError("BOARD_REFUSED", "Incomplete or refused supervised ticket")
                        if arm:
                            if not re.search(r"^LIVE: ARMED\. Gate 0;", res["output"], re.MULTILINE):
                                raise LeaseError("ARM_UNVERIFIED", "No affirmative initial gate-zero live arm")
                            self._live_applied_beam_duty_pct = self._beam_duty_pct
                            self._workflow_gate = -3
                        elif gate:
                            self._workflow_gate = int(gate[1])
                        elif pulse:
                            measured = re.search(r"([0-9]+(?:\.[0-9]+)?)\s*A plateau", res["output"], re.I)
                            self._workflow_load = (float(measured[1]) if measured else
                                                   0.0 if "no current pulse" in res["output"].lower() else None)
                            if previous_gate >= 30 and (self._workflow_load or 0) < 0.1:
                                self._workflow_gate = self._workflow_load = None
                                raise LeaseError("OPEN_LOAD_STOP", "No verified load at the 30% guard")
                            self._workflow_gate = previous_gate
                    return {"ok": True, "data": res}

                if op == "trigger_dry_test":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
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
                        allow_non_newer=(params.get("allow_non_newer") is True),
                    )
                    pf_out = {k: v for k, v in pf.items() if k != "data"}
                    return {"ok": True, "data": pf_out}

                if op == "ota_apply":
                    self.leases.authorize(peer, LeaseKind.OTA_UPDATE)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.OTA_UPDATE
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "OTA_UPDATE lease required before ota_apply")
                    with _camera_lock_held():
                        link = self._ensure_link_locked()
                        res = self.ota.stage_and_apply(
                            link,
                            pathlib.Path(str(params["image_path"])),
                            str(params["expected_sha256"]),
                            allow_non_newer=(params.get("allow_non_newer") is True),
                            poweroff_fn=self._poweroff_fn,
                        )
                    return {"ok": True, "data": res}

                if op == "ota_abort":
                    self.leases.authorize(peer, LeaseKind.OTA_UPDATE)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.OTA_UPDATE
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "OTA_UPDATE lease required before ota_abort")
                    with _camera_lock_held():
                        link = self._ensure_link_locked()
                        res = self.ota.abort_staged(
                            link,
                            confirm_abort=(params.get("confirm_abort") is True),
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
            if isinstance(exc.__cause__, (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError)):
                with self._uart_lock:
                    self._drop_link_locked()
            return {"ok": False, "error": exc.code, "message": exc.message, "detail": exc.detail}
        except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError) as exc:
            with self._uart_lock:
                self._drop_link_locked()
                if self.leases.shot_armed:
                    self.leases.flag_reconcile_required(f"UART serial error while armed: {exc}")
            return {"ok": False, "error": type(exc).__name__, "message": str(exc)}
        except Exception as exc:
            return {"ok": False, "error": type(exc).__name__, "message": str(exc)}

    def on_client_disconnect(self, peer: PeerIdentity) -> None:
        with self._uart_lock:
            if self._cameras_ready_owner is not None and self._cameras_ready_owner.same_connection(peer):
                self._cameras_ready = False
                self._cameras_ready_owner = None
            disconnected_kind = self.leases.on_client_disconnect(
                peer,
                disarm_and_verify_fn=self._retire_shot_session_locked,
                supervised_disarm_and_verify_fn=self._disarm_supervised_cal_and_verify_locked,
            )
            if disconnected_kind == LeaseKind.SHOT_SESSION:
                self._cameras_ready = False
                self._cameras_ready_owner = None


def _read_bounded_json_line(
    conn: socket.socket,
    buf: bytearray,
    *,
    max_line_bytes: int = MAX_IPC_LINE_BYTES,
    idle_timeout_sec: float = DEFAULT_IPC_IDLE_TIMEOUT_SEC,
    read_timeout_sec: float = DEFAULT_IPC_READ_TIMEOUT_SEC,
) -> Tuple[Optional[bytes], Optional[str]]:
    """Read one newline-terminated frame up to max_line_bytes with idle vs in-frame deadlines."""
    deadline = time.monotonic() + read_timeout_sec if buf else None
    while True:
        nl = buf.find(b"\n")
        if nl != -1:
            if nl > max_line_bytes:
                return None, "LINE_TOO_LARGE"
            line = bytes(buf[:nl])
            del buf[: nl + 1]
            return line, None
        if len(buf) > max_line_bytes:
            return None, "LINE_TOO_LARGE"
        remaining = deadline - time.monotonic() if deadline is not None else idle_timeout_sec
        if remaining <= 0:
            return None, "READ_TIMEOUT"
        conn.settimeout(remaining)
        try:
            chunk = conn.recv(min(4096, max_line_bytes + 1 - len(buf)))
        except socket.timeout:
            return None, "READ_TIMEOUT"
        except OSError:
            return None, "IO_ERROR"
        if not chunk:
            if buf:
                if len(buf) > max_line_bytes:
                    return None, "LINE_TOO_LARGE"
                return None, "TRUNCATED_FRAME"
            return None, None
        if deadline is None:
            deadline = time.monotonic() + read_timeout_sec
        buf.extend(chunk)


def serve_unix_socket(
    core: BoardDaemonCore,
    socket_path: str = DEFAULT_SOCKET_PATH,
    role_uids: Optional[Dict[int, PeerRole]] = None,
    *,
    max_line_bytes: int = MAX_IPC_LINE_BYTES,
    idle_timeout_sec: float = DEFAULT_IPC_IDLE_TIMEOUT_SEC,
    read_timeout_sec: float = DEFAULT_IPC_READ_TIMEOUT_SEC,
    max_clients: int = MAX_CONCURRENT_IPC_CLIENTS,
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

    conn_id_lock = threading.Lock()
    conn_id_seq = 0
    client_sem = threading.BoundedSemaphore(max(1, int(max_clients)))

    def _next_conn_id() -> int:
        nonlocal conn_id_seq
        with conn_id_lock:
            conn_id_seq += 1
            return conn_id_seq

    def _handle_client(conn: socket.socket, cid: int) -> None:
        peer: Optional[PeerIdentity] = None
        buf = bytearray()
        try:
            conn.settimeout(read_timeout_sec)
            peer = get_socket_peer_identity(conn, role_uids=role_uids, conn_id=cid)
            while True:
                raw_line, err = _read_bounded_json_line(
                    conn,
                    buf,
                    max_line_bytes=max_line_bytes,
                    idle_timeout_sec=idle_timeout_sec,
                    read_timeout_sec=read_timeout_sec,
                )
                if err is not None:
                    if err in ("LINE_TOO_LARGE", "READ_TIMEOUT", "TRUNCATED_FRAME"):
                        try:
                            err_resp = {
                                "ok": False,
                                "error": err,
                                "message": f"IPC connection terminated: {err}",
                            }
                            conn.settimeout(read_timeout_sec)
                            conn.sendall((json.dumps(err_resp) + "\n").encode("utf-8"))
                        except OSError:
                            pass
                    break
                if raw_line is None:
                    break
                if not raw_line.strip():
                    continue
                try:
                    req = json.loads(raw_line.decode("utf-8"))
                    if not isinstance(req, dict):
                        raise ValueError("RPC request must be a JSON object")
                except Exception as exc:
                    resp: Dict[str, Any] = {"ok": False, "error": "BAD_JSON", "message": str(exc)}
                else:
                    resp = core.handle_request(peer, req)
                conn.settimeout(read_timeout_sec)
                conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))
        except OSError:
            pass
        finally:
            if peer is not None:
                core.on_client_disconnect(peer)
            try:
                conn.close()
            except OSError:
                pass
            client_sem.release()

    try:
        while True:
            conn, _ = srv.accept()
            if not client_sem.acquire(blocking=False):
                try:
                    conn.settimeout(1.0)
                    conn.sendall(
                        (
                            json.dumps(
                                {
                                    "ok": False,
                                    "error": "TOO_MANY_CLIENTS",
                                    "message": "pitrac-boardd concurrent client limit reached",
                                }
                            )
                            + "\n"
                        ).encode("utf-8")
                    )
                except OSError:
                    pass
                finally:
                    conn.close()
                continue
            cid = _next_conn_id()
            t = threading.Thread(target=_handle_client, args=(conn, cid), daemon=True)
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
    env_ota_dirs = os.environ.get("PITRAC_OTA_IMAGE_DIRS", "").strip()
    allowed_ota_dirs = (
        tuple(p for p in env_ota_dirs.split(os.pathsep) if p.strip())
        if env_ota_dirs
        else DEFAULT_APPROVED_OTA_DIRS
    )

    core = BoardDaemonCore(
        link_factory=lambda: pitrac_link.Link(pitrac_link.SerialPort(port_path)),
        state_dir=state_dir,
        allowed_ota_dirs=allowed_ota_dirs,
        stop_lm_fn=_stop_lm_and_verify_camera_release,
        poweroff_fn=pitrac_link.request_poweroff,
        read_system_ready_fn=_SystemReadyGpioReader().read,
    )
    try:
        core.connect_and_reconcile()
    except Exception:
        pass
    serve_unix_socket(core, socket_path=sock_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
