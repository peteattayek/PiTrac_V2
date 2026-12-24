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
from dataclasses import dataclass
from datetime import datetime, timezone
import json
import math
import os
import pathlib
import re
import secrets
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
    ActiveLease,
    BoardCapabilities,
    CAP_F_APPLIED_BEAM_DUTY,
    CAP_F_CUSTOM_STRICT_07,
    CAP_F_MIC_ONLY_BEAM_OFF,
    CAP_F_MULTI_FRAME,
    CAP_F_SAT_HISTORY_06,
    CAP_F_SHOT_EXT_EVIDENCE,
    CAP_F_SUPERVISED_ONESHOT,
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


class _StorageIOError(OSError):
    """Sentinel wrapper when a storage OSError cannot accept a dynamic attribute."""


def _is_storage_oserror(exc: BaseException) -> bool:
    return (
        isinstance(exc, OSError)
        and not isinstance(exc, (pitrac_link.LinkError, pitrac_link.WriteFailure))
        and (isinstance(exc, _StorageIOError) or getattr(exc, "_pitrac_storage_io", False) is True)
    )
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

# Firmware 1.74+ additive supervised control & SAFE_OFF_PROVEN polling allowance (DAC_SETTLE_MS = 20 ms).
SUP_KIND_DRY_ONCE = 1
SUP_KIND_LIVE_ONCE = 2
TRIG_MODE_OPTICAL_ONLY = 0
TRIG_MODE_OPTICAL_MIC_LOG = 1
TRIG_MODE_OPTICAL_MIC_BACKUP = 2
TRIG_MODE_MIC_ONLY = 3
V174_SAFE_OFF_POLL_ATTEMPTS = 4
V174_SAFE_OFF_POLL_INTERVAL_S = 0.025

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

# Fixed, argument-free queries only. Supervised diagnostics include actions such as camera triggers.
_IDLE_READBACKS = {
    "shot_cfg": "shot cfg",
    "beam": "beam",
    "shot_mic": "shot mic",
    "shot_pat_custom": "shot pat custom",
}
_SAFETY_STOPS = frozenset(("strobe live off", "shot disarm", "beam off"))

_READ_ONLY_SINGLE_CMDS = frozenset({"id", "stat", "pins", "shot", "strobe", "beam", "detect", "cam", "upd"})

# Verified T1-A 13-pulse 10 us beam-off audio-only pattern (`VISION_IMPROVEMENT_TEST_PLAN.md` §3.5 / cli_optical_test.c).
# Low gaps = rise_interval - 10 us, split into <= 95-char ticketed CLI lines.
T1_A_CUSTOM_COMMANDS: Tuple[Tuple[str, str], ...] = (
    (
        "shot pat custom 10 810 10 800 10 1050 10 1190 10 2000 10",
        r"^custom\s*:\s*count=6\b",
    ),
    (
        "shot pat custom add 2520 10 1810 10 2340 10 4630 10",
        r"^custom\s*:\s*count=10\b",
    ),
    (
        "shot pat custom add 3410 10 6950 10 7230 10",
        r"^custom\s*:\s*count=13\s+span=34870 us\b.*34860\(10\)",
    ),
)
# Check the entire planned pulse list, not just its span and last pulse.
_T1_A_RISES_US = (0, 820, 1630, 2690, 3890, 5900, 8430, 10250, 12600, 17240, 20660, 27620, 34860)
_T1_A_20US_READBACK = (
    r"\A\s*custom\s*:\s*count=13\s+span=34880 us\s+charge=\d+\.\d+ mC\s+t_rise="
    + re.escape(",".join(f"{rise}(20)" for rise in _T1_A_RISES_US))
    + r" us\s*\Z"
)
# Low gaps = rise_interval - 20 us, split into < 96-char ticketed CLI lines.
T1_A_20US_CUSTOM_COMMANDS: Tuple[Tuple[str, str], ...] = (
    (
        "shot pat custom 20 800 20 790 20 1040 20 1180 20 1990 20",
        r"^custom\s*:\s*count=6\b",
    ),
    (
        "shot pat custom add 2510 20 1800 20 2330 20 4620 20",
        r"^custom\s*:\s*count=10\b",
    ),
    (
        "shot pat custom add 3400 20 6940 20 7220 20",
        _T1_A_20US_READBACK,
    ),
)
T1_OPT_GAPS_COMMAND = "shot pat gaps 40 58 58 58"
WIDE_HALFBALL_GAPS_COMMAND = "shot pat gaps 64 72 108 68"
ALT_56_GAPS_COMMAND = "shot pat gaps 56 98 65 79"
ALT_53_GAPS_COMMAND = "shot pat gaps 53 99 64 78"
OPTICAL_GAPS_PRESETS = frozenset({"default", "t1_opt", "wide_halfball", "alt_56", "alt_53"})
OPTICAL_PATTERN_MODES = frozenset({"lut", "short"})
MIC_ONLY_PRESETS = frozenset({"t1_a", "t1_a_20us", "driver", "iron", "wedge", "short", "mixed", "putter"})
LIVE_TRIGGER_MODES = frozenset({"optical_short", "mic_putter"})
SHOT_PROBE_MIN_WIDTH_US = 10
SHOT_PROBE_MAX_WIDTH_US = 15
SHOT_PROBE_DEFAULT_WIDTH_US = 15
EXPOSURE_MODES = frozenset({"indoor", "outdoor"})
OUTDOOR_HOLD_MIN_US = 110
OUTDOOR_HOLD_MAX_US = 500
OUTDOOR_HOLD_DEFAULT_US = 120
OUTDOOR_MAX_HOLD0_MIN_US = 110
OUTDOOR_MAX_HOLD0_MAX_US = 2500
OUTDOOR_MAX_HOLD0_DEFAULT_US = 1500
SHOT_GAIN_ALLOWED = frozenset({4, 8})
SHOT_GAIN_DEFAULT = 8
PIV_PERIOD_MIN_US = 4500
PIV_PERIOD_MAX_US = 25000
PIV_PERIOD_DEFAULT_US = 11500
BEAM_PATH_MIN_MM = 0.01
BEAM_PATH_MAX_MM = 1000.0
BEAM_PATH_DEFAULT_MM = 38.0
DEFAULT_ROI_HEIGHT = 1400


def recommended_piv_period_us_for_roi_height(roi_h: int) -> int:
    """Return recommended FW 1.82 PIV frame period (us) for Mira220 vertical ROI height.

    Uses exact Mira220 row-clock timing T_fw(H) = ceil((5000 + 95 * H) / 12) us
    (= ceil(416.6667 + 7.916667 * H) us), rounded up to 50 us and clamped to [4500, 25000]:
      1400 -> 11500, 1000 -> 8350, 900 -> 7550.
    """
    if type(roi_h) is not int or roi_h < 64 or roi_h > 1400 or (roi_h % 4) != 0:
        raise ValueError("roi_h must be an integer in [64, 1400] divisible by 4")
    raw_us = (5000 + 95 * roi_h + 11) // 12
    rounded_us = ((raw_us + 49) // 50) * 50
    return max(PIV_PERIOD_MIN_US, min(PIV_PERIOD_MAX_US, rounded_us))


def _parse_valid_roi_height(raw: Optional[str]) -> Optional[int]:
    if raw is None:
        return None
    s = str(raw).strip()
    if len(s) >= 2 and s[0] == s[-1] == '"':
        s = s[1:-1].strip()
    if not s or not s.isascii() or not s.isdecimal():
        return None
    s = s.lstrip("0") or "0"
    if len(s) > 4:
        return None
    val = int(s)
    if 64 <= val <= 1400 and (val % 4) == 0:
        return val
    return None


def _read_roi_height_from_profile(profile_file: Optional[pathlib.Path] = None) -> int:
    """Read Board v4 vertical ROI height from PITRAC_V4_ROI_HEIGHT env or hardware-profile.conf."""
    env_h = _parse_valid_roi_height(os.environ.get("PITRAC_V4_ROI_HEIGHT"))
    if env_h is not None:
        return env_h
    if profile_file is not None and profile_file.exists():
        try:
            for raw_line in profile_file.read_text(encoding="utf-8").splitlines():
                line = raw_line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                if k.strip() == "PITRAC_V4_ROI_HEIGHT":
                    parsed = _parse_valid_roi_height(v)
                    if parsed is not None:
                        return parsed
        except OSError:
            pass
    return DEFAULT_ROI_HEIGHT
_MIC_ONLY_LIVE_ACK_RE = re.compile(
    r"^shot SETTLING \(LIVE, mic warmup, detection beam OFF\)\.\s*$",
    re.MULTILINE,
)


def _is_readonly_cli_command(command: str) -> bool:
    """Return True only for pure read-only CLI queries that cannot mutate live strobe state."""
    tokens = command.strip().lower().split()
    if not tokens:
        return False
    if len(tokens) == 1 and tokens[0] in _READ_ONLY_SINGLE_CMDS:
        return True
    if tokens in (["strobe", "live"], ["shot", "last"], ["shot", "cfg"], ["shot", "mic"], ["shot", "pat", "custom"]):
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
_RE_STROBE_CAL_SOLVED = re.compile(
    r"^\s*cal\s*:\s*([0-9]+(?:\.[0-9]+)?)\s*A\s*->\s*level\s+(\d+)\s*\(([0-9]+(?:\.[0-9]+)?)\s*%\),\s*"
    r"confirmation\s+mean\s+([0-9]+(?:\.[0-9]+)?)\s*A,\s*(within\s+5\s*%|\*{3}\s*NOT\s+within\s+5\s*%\s*\*{3})\.",
    re.MULTILINE | re.IGNORECASE,
)


def parse_strobe_live_status(output: str) -> Dict[str, Any]:
    """Parse `strobe live` CLI output (1.63+ cli.c live_status()) fail-closed."""
    live_armed = bool(_RE_LIVE_ARMED.search(output))
    m_prov = _RE_PROVEN_LEVEL.search(output)
    m_cap = _RE_SESSION_CAP.search(output)
    m_cal = _RE_STROBE_CAL_SOLVED.search(output)
    proven_level = int(m_prov.group(1)) if m_prov else 0
    session_cap_level = int(m_cap.group(1)) if m_cap else 0
    may_fire = bool(_RE_MAY_FIRE_YES.search(output))
    ready = live_armed and proven_level > 0 and session_cap_level > 0 and may_fire
    cal_valid = m_cal is not None
    cal_target_a = float(m_cal.group(1)) if m_cal else None
    cal_level = int(m_cal.group(2)) if m_cal else None
    cal_gate_percent = float(m_cal.group(3)) if m_cal else None
    cal_confirm_mean_a = float(m_cal.group(4)) if m_cal else None
    confirm_ok = bool(m_cal and m_cal.group(5).lower().startswith("within"))
    return {
        "live_armed": live_armed,
        "proven_level": proven_level,
        "session_cap_level": session_cap_level,
        "may_fire": may_fire,
        "ready_for_live_shot": ready,
        "cal_valid": cal_valid,
        "confirm_ok": confirm_ok,
        "cal_target_a": cal_target_a,
        "cal_level": cal_level,
        "cal_gate_percent": cal_gate_percent,
        "cal_confirm_mean_a": cal_confirm_mean_a,
    }


@dataclass
class _LiveOnce:
    camera: ActiveLease
    epoch: int
    duty: int
    ready_ball: bool
    phase: str = "waiting"
    request_id: str = ""
    deadline_ms: int = 0
    session: Optional[int] = None
    solved_level: int = 0
    cap: int = 0
    target_amps: float = 0.0
    confirm_mean: float = 0.0
    arm_attempted: bool = False
    verified_off: bool = False
    timer: Optional[threading.Timer] = None


def _status_field(output: str, key: str) -> str:
    """Reject ambiguous duplicate lines, even when one of them looks healthy."""
    fields = (line.partition(":") for line in output.splitlines())
    values = [value.strip() for name, sep, value in fields if sep and name.strip() == key]
    return values[0] if len(values) == 1 else ""


def _matches_once_solve(run: _LiveOnce, output: str) -> bool:
    cal = re.fullmatch(r"(\d+\.\d+) A -> level (\d+) \([0-9.]+ %\), confirmation mean (\d+\.\d+) A, within 5 %\.",
                       _status_field(output, "cal"))
    proven = re.match(r"proven to level (\d+)\b", _status_field(output, "staircase"))
    cap = re.match(r"level (\d+)\b", _status_field(output, "cap"))
    return bool(
        cal and proven and cap and "LIVE MODE ENDED" not in output
        and _status_field(output, "live").startswith("*** ARMED ***")
        and _status_field(output, "watchdog").startswith("off: not armed with a Pi powered")
        and _status_field(output, "may fire") == "yes"
        and 0 < run.solved_level == int(cal[2]) <= int(proven[1]) and run.solved_level <= run.cap == int(cap[1])
        and 2.0 <= float(cal[1]) == run.target_amps <= 9.0 and float(cal[3]) == run.confirm_mean
        and abs(run.confirm_mean - run.target_amps) <= run.target_amps * 0.05
    )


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
        live_session_start_timeout_s: float = 60.0,
        roi_height: int = DEFAULT_ROI_HEIGHT,
        piv_period_us: Optional[int] = None,
        beam_path_mm: Optional[float] = None,
    ) -> None:
        if not isinstance(beam_duty_pct, int) or isinstance(beam_duty_pct, bool) or not (1 <= beam_duty_pct <= 25):
            raise ValueError("beam_duty_pct must be an integer within 1..25 (CR-12 operating limit)")
        # Validate roi_height via recommended_piv_period_us_for_roi_height
        recommended_piv_period_us_for_roi_height(roi_height)
        if piv_period_us is not None and (
            type(piv_period_us) is not int or not (PIV_PERIOD_MIN_US <= piv_period_us <= PIV_PERIOD_MAX_US)
        ):
            raise ValueError(f"piv_period_us must be None or integer {PIV_PERIOD_MIN_US}..{PIV_PERIOD_MAX_US} us")
        if beam_path_mm is not None:
            if isinstance(beam_path_mm, bool):
                raise ValueError("beam_path_mm must be a finite number in 0.01..1000.0 mm")
            bp_val = float(beam_path_mm)
            if not math.isfinite(bp_val) or not (BEAM_PATH_MIN_MM <= bp_val <= BEAM_PATH_MAX_MM):
                raise ValueError("beam_path_mm must be a finite number in 0.01..1000.0 mm")
            beam_path_mm = round(bp_val, 2)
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
        self._roi_height: int = roi_height
        self._piv_period_us: Optional[int] = piv_period_us
        self._beam_path_mm: Optional[float] = beam_path_mm
        self._pattern_mode: str = "short"
        self._exposure_mode: str = "indoor"
        self._outdoor_hold_us: int = OUTDOOR_HOLD_DEFAULT_US
        self._outdoor_max_hold0_us: int = OUTDOOR_MAX_HOLD0_DEFAULT_US
        self._shot_gain: int = SHOT_GAIN_DEFAULT
        self._supports_outdoor_shutter: bool = False
        self._live_trigger_mode: str = "optical_short"
        self._session_timing_path = self._state_dir / "session_timing.json"
        self._load_session_timing(
            load_piv=(piv_period_us is None and beam_path_mm is None),
            load_bp=(piv_period_us is None and beam_path_mm is None),
        )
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
        self._last_strobe_cal: Optional[Dict[str, Any]] = None
        self._last_strobe_cal_epoch: int = -1
        self._cameras_ready: bool = False
        self._cameras_ready_owner: Optional[PeerIdentity] = None
        self._fresh_live_attestation_valid: bool = False
        self._live_attestation_epoch: int = -1
        self._live_attestation_ms: int = 0
        self._dry_beam_owned: bool = False
        self._live_applied_beam_duty_pct: Optional[int] = None
        self._live_session_pending: bool = False
        # A calibration survives Stop LM; authorization to fire on wake must not.
        self._continuous_live_lease_id: Optional[str] = None
        self._live_session_timer: Optional[threading.Timer] = None
        self._live_session_start_timeout_s: float = max(0.01, float(live_session_start_timeout_s))
        self._supervised_live_dirty: bool = False
        self._workflow_gate: Optional[int] = None
        self._workflow_load: Optional[float] = None
        self._live_once: Optional[_LiveOnce] = None
        self._calibration_view: Optional[Tuple[PeerIdentity, int, Dict[str, Any]]] = None
        self._v174_sup_active: bool = False
        self._v174_sup_dirty: bool = False
        self._v174_sup_owner: Optional[PeerIdentity] = None
        self._v174_sup_session_id: int = 0
        self._v174_sup_boot_id: int = 0
        self._v174_sup_kind: int = 0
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

    def _effective_piv_period_us(self) -> int:
        if self._piv_period_us is not None:
            return self._piv_period_us
        return recommended_piv_period_us_for_roi_height(self._roi_height)

    def _load_session_timing(self, *, load_piv: bool = True, load_bp: bool = True) -> None:
        if not self._session_timing_path.exists():
            return
        try:
            raw = json.loads(self._session_timing_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError, ValueError):
            return
        if not isinstance(raw, dict):
            return
        if load_piv:
            piv = raw.get("piv_period_us")
            if type(piv) is int and PIV_PERIOD_MIN_US <= piv <= PIV_PERIOD_MAX_US:
                self._piv_period_us = piv
        if load_bp:
            bp = raw.get("beam_path_mm")
            if not isinstance(bp, bool) and isinstance(bp, (int, float)):
                bp_f = float(bp)
                if math.isfinite(bp_f) and BEAM_PATH_MIN_MM <= bp_f <= BEAM_PATH_MAX_MM:
                    self._beam_path_mm = round(bp_f, 2)
        pm = raw.get("pattern_mode")
        if isinstance(pm, str) and pm in OPTICAL_PATTERN_MODES:
            self._pattern_mode = pm
        exp_mode = raw.get("exposure_mode")
        if isinstance(exp_mode, str) and exp_mode in EXPOSURE_MODES:
            self._exposure_mode = exp_mode
        out_hold = raw.get("outdoor_hold_us")
        if type(out_hold) is int and OUTDOOR_HOLD_MIN_US <= out_hold <= OUTDOOR_HOLD_MAX_US:
            self._outdoor_hold_us = out_hold
        out_h0 = raw.get("outdoor_max_hold0_us")
        if type(out_h0) is int and OUTDOOR_MAX_HOLD0_MIN_US <= out_h0 <= OUTDOOR_MAX_HOLD0_MAX_US:
            self._outdoor_max_hold0_us = out_h0
        sg = raw.get("shot_gain")
        if type(sg) is int and sg in SHOT_GAIN_ALLOWED:
            self._shot_gain = sg

    def _save_session_timing_locked(self) -> None:
        with self._storage_io():
            atomic_write_json(
                self._session_timing_path,
                {
                    "version": 2,
                    "piv_period_us": self._piv_period_us,
                    "beam_path_mm": self._beam_path_mm,
                    "pattern_mode": self._pattern_mode,
                    "exposure_mode": self._exposure_mode,
                    "outdoor_hold_us": self._outdoor_hold_us,
                    "outdoor_max_hold0_us": self._outdoor_max_hold0_us,
                    "shot_gain": self._shot_gain,
                    "updated_at": datetime.now(timezone.utc).isoformat(),
                },
            )

    def _record_strobe_cal_locked(self, parsed: Dict[str, Any]) -> Dict[str, Any]:
        entry: Dict[str, Any] = {
            "valid": bool(parsed.get("cal_valid", False)),
            "confirm_ok": bool(parsed.get("confirm_ok", False)),
            "target_a": parsed.get("cal_target_a"),
            "level": parsed.get("cal_level") if parsed.get("cal_level") is not None else parsed.get("proven_level"),
            "gate_percent": parsed.get("cal_gate_percent"),
            "confirm_mean_a": parsed.get("cal_confirm_mean_a"),
            "live_armed": bool(parsed.get("live_armed", False)),
            "proven_level": int(parsed.get("proven_level") or 0),
            "session_cap_level": int(parsed.get("session_cap_level") or 0),
            "may_fire": bool(parsed.get("may_fire", False)),
            "ready_for_live_shot": bool(parsed.get("ready_for_live_shot", False)),
            "boot_session_id": self._capabilities.boot_session_id,
            "observed_monotonic_ms": self._clock_ms(),
        }
        self._last_strobe_cal = entry
        self._last_strobe_cal_epoch = self.leases.transport_epoch
        return entry

    def _check_same_boot_warm_cal_locked(
        self,
        target_a: float,
        status: Dict[str, Any],
        *,
        tol_a: float = 0.1,
    ) -> Tuple[bool, str]:
        """Verify same-boot confirmed _last_strobe_cal eligibility for warm LIVE re-arm."""
        if not math.isfinite(target_a) or not (2.0 <= target_a <= 9.0):
            return False, "target_amps out of valid range [2.0, 9.0] A"
        if not status.get("reachable") or status.get("stale"):
            return False, "board status unreachable or stale"
        if status.get("power_state") != "RUNNING" or status.get("fault_code", -1) != 0:
            return False, "board is not fault-free RUNNING"
        if self.leases.reconcile_required:
            return False, "reconcile_required is set"
        sc = self._last_strobe_cal
        if sc is None or self._last_strobe_cal_epoch != self.leases.transport_epoch:
            return False, "no same-epoch strobe calibration recorded"
        cap_boot = self._capabilities.boot_session_id
        sup = status.get("sup_status") if isinstance(status.get("sup_status"), dict) else None
        if type(cap_boot) is not int or cap_boot <= 0 or sc.get("boot_session_id") != cap_boot:
            return False, "no matching strobe calibration boot_session_id"
        if not sup or sup.get("boot_session_id") != cap_boot or sup.get("fault_code") != 0:
            return False, "fresh, fault-free same-boot SUP_STATUS required"
        if sc.get("valid") is not True or sc.get("confirm_ok") is not True:
            return False, "last strobe calibration is not confirmed within 5%"
        raw_lvl = sc.get("level")
        if type(raw_lvl) is not int or raw_lvl <= 0:
            return False, "last strobe calibration lacks a positive solved level"
        raw_cal_a = sc.get("target_a")
        if isinstance(raw_cal_a, bool) or raw_cal_a is None:
            return False, "last strobe calibration lacks target_a"
        try:
            cal_a = float(raw_cal_a)
        except (TypeError, ValueError):
            return False, "last strobe calibration target_a is invalid"
        if not math.isfinite(cal_a) or not (2.0 <= cal_a <= 9.0):
            return False, "last strobe calibration target_a out of [2.0, 9.0] A"
        if abs(cal_a - target_a) > tol_a + 1e-9:
            return False, f"last strobe calibration target ({cal_a:.2f} A) mismatches requested {target_a:.2f} A"
        return True, ""

    @contextmanager
    def _storage_io(self) -> Iterator[None]:
        try:
            yield
        except OSError as exc:
            if isinstance(exc, (pitrac_link.LinkError, pitrac_link.WriteFailure)):
                raise
            try:
                setattr(exc, "_pitrac_storage_io", True)
            except Exception:
                raise _StorageIOError(exc.errno, exc.strerror, exc.filename) from exc
            raise

    def _write_reconcile_latch_locked(self, reason: str, *, live_uncertain: bool, enabling_beam: bool = False) -> None:
        """Durably persist live/reconcile obligation without downgrading live_uncertain."""
        eff_live = bool(live_uncertain or self._reconcile_latch_live_uncertain)
        with self._storage_io():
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
            with self._storage_io():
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

    def _cancel_live_session_timer_locked(self) -> None:
        if self._live_session_timer is not None:
            self._live_session_timer.cancel()
            self._live_session_timer = None
        self._live_session_pending = False

    def _start_live_session_timer_locked(self) -> None:
        self._cancel_live_session_timer_locked()
        # No exclusive owner exists during handover. If the watchdog cannot
        # start, never leave a live session waiting for a client to stop it.
        try:
            timer = threading.Timer(self._live_session_start_timeout_s, self._on_live_session_start_timeout)
            timer.daemon = True
            self._live_session_timer = timer
            self._live_session_pending = True
            timer.start()
        except Exception:
            self._disarm_supervised_cal_and_verify_locked()
            raise

    def _on_live_session_start_timeout(self) -> None:
        with self._uart_lock:
            if not self._live_session_pending:
                return
            self._live_session_timer = None
            self._live_session_pending = False
            if self.leases.exclusive_lease is None and (
                self._reconcile_latch_live_uncertain
                or self._supervised_live_dirty
                or self._fresh_live_attestation_valid
            ):
                self._disarm_supervised_cal_and_verify_locked()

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

    def _probe_and_reconcile_link_locked(self, link: pitrac_link.Link, *, for_stop: bool = False) -> list[str]:
        """Probe board protocol/version/capabilities and reconcile pending pre-write tickets."""
        ping = link.ping()
        info = link.info()
        proto = int(ping["proto"])
        ver = int(ping["version"])
        caps_doc: Optional[Dict[str, Any]] = None
        if proto >= pitrac_link.SHOT_PROTO:
            try:
                candidate = link.caps()
                if (
                    int(candidate.get("ext_version", -1)) == pitrac_link.EXT_CONTRACT_VERSION
                    and int(candidate.get("boot_session_id", 0)) != 0
                    and int(candidate.get("fw_version", -1)) == ver
                ):
                    caps_doc = candidate
            except pitrac_link.LinkError as exc:
                msg = str(exc)
                if "has no capability discovery" not in msg and "unsupported capability version" not in msg:
                    raise
        cap_flags = int(caps_doc["cap_flags"]) if caps_doc is not None else 0
        v174_limits: Optional[Dict[str, int]] = None
        if caps_doc is not None:
            v174_limits = {
                "max_pulses": int(caps_doc["max_pulses"]),
                "lease_min_ms": int(caps_doc["lease_min_ms"]),
                "lease_max_ms": int(caps_doc["lease_max_ms"]),
                "cal_max_ms": int(caps_doc["cal_max_ms"]),
                "confirm_max_ms": int(caps_doc["confirm_max_ms"]),
                "ttl_max_ms": int(caps_doc["ttl_max_ms"]),
            }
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
            caps_discovered=(caps_doc is not None),
            ext_contract_version=(int(caps_doc["ext_version"]) if caps_doc is not None else 0),
            cap_flags=cap_flags,
            boot_session_id=(int(caps_doc["boot_session_id"]) if caps_doc is not None else None),
            sat_history_truthful=bool(cap_flags & CAP_F_SAT_HISTORY_06),
            custom_profile_strict=bool(cap_flags & CAP_F_CUSTOM_STRICT_07),
            supervised_oneshot_v174=bool(cap_flags & CAP_F_SUPERVISED_ONESHOT),
            mic_only_beam_off=bool(cap_flags & CAP_F_MIC_ONLY_BEAM_OFF),
            shot_ext_evidence=bool(cap_flags & CAP_F_SHOT_EXT_EVIDENCE),
            applied_beam_duty=bool(cap_flags & CAP_F_APPLIED_BEAM_DUTY),
            multi_frame_shots=bool(cap_flags & CAP_F_MULTI_FRAME),
            v174_limits=v174_limits,
        )
        reconciled: list[str] = []
        if self._capabilities.ticketed_cli and self.journal.unresolved_records():
            def _cancel_serial(session: int, ticket: int) -> Any:
                try:
                    return link.cli_cancel(session, ticket)
                except OSError as exc:
                    if isinstance(exc, (pitrac_link.LinkError, pitrac_link.WriteFailure)):
                        raise
                    raise pitrac_link.LinkError(f"Serial error during cli_cancel: {exc}") from exc

            try:
                with self._storage_io():
                    reconciled = [r.ident for r in self.journal.reconcile_pending(_cancel_serial)]
            except OSError as exc:
                if not for_stop or not _is_storage_oserror(exc):
                    raise
                self.leases.flag_reconcile_required(f"Journal recovery failed during emergency stop: {exc}")
        self._last_reconciled_tickets = reconciled
        return reconciled

    def _ensure_link_locked(self, *, for_stop: bool = False) -> pitrac_link.Link:
        if self._link is None:
            link = self._link_factory()
            self.leases.transport_epoch += 1
            self._invalidate_live_attestation_locked()
            try:
                self._probe_and_reconcile_link_locked(link, for_stop=for_stop)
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
        self._calibration_view = None
        self._continuous_live_lease_id = None
        self._workflow_gate = self._workflow_load = None
        self._live_applied_beam_duty_pct = None
        self._last_strobe_cal = None
        self._last_strobe_cal_epoch = -1
        self._supports_outdoor_shutter = False
        self._live_trigger_mode = "optical_short"
        if self._v174_sup_active:
            self._v174_sup_dirty = True
        if self._link is not None:
            try:
                self._link.port.close()
            except Exception:
                pass
            self._link = None
        self._invalidate_live_attestation_locked()

    def _is_mcu_idle_for_timing_sync_locked(self, status: Dict[str, Any]) -> bool:
        sup = status.get("sup_status")
        return bool(
            status.get("reachable")
            and not status.get("stale")
            and status.get("power_state") == "RUNNING"
            and status.get("fault_code") == 0
            and not self.leases.reconcile_required
            and self.leases.exclusive_lease is None
            and not self.leases.shot_armed
            and not self.leases.armed_live
            and not self._live_once
            and not self._v174_sup_active
            and not self._v174_sup_dirty
            and not self._supervised_live_dirty
            and not self.journal.unresolved_records()
            and (not self._capabilities.supervised_oneshot_v174 or (
                sup and sup.get("sup_state_name") in ("IDLE", "TERMINAL") and sup.get("shot_state") == 0
            ))
        )

    def _parse_piv_readback_locked(self, output: str) -> Dict[str, Any]:
        """Parse `shot pat piv` output and update `_supports_outdoor_shutter` from `exp=`."""
        m_exp = re.search(r"\bexp=(indoor|outdoor)\b", output)
        m_hold = re.search(r"\bout_hold=(\d+)\b", output)
        m_h0 = re.search(r"\bout_h0=(\d+)\b", output)
        m_per = re.search(r"\bperiod=(\d+)\b", output)
        self._supports_outdoor_shutter = m_exp is not None
        return {
            "period": int(m_per.group(1)) if m_per else None,
            "exp": m_exp.group(1) if m_exp else None,
            "out_hold": int(m_hold.group(1)) if m_hold else None,
            "out_h0": int(m_h0.group(1)) if m_h0 else None,
            "supports_outdoor_shutter": self._supports_outdoor_shutter,
        }

    def _apply_exposure_mode_to_mcu_locked(
        self,
        target_mode: str,
        target_hold: int,
        target_h0: int,
        *,
        cur_piv_output: Optional[str] = None,
        fail_closed: bool = False,
    ) -> Dict[str, Any]:
        """Probe `exp=` in `shot pat piv` and apply exposure_mode/outdoor_hold/outdoor_max_hold0."""
        if not (self._capabilities.ticketed_cli and self._capabilities.multi_frame_shots):
            self._supports_outdoor_shutter = False
            if target_mode == "outdoor":
                if fail_closed:
                    raise LeaseError("CAPABILITY_UNAVAILABLE", "Outdoor shutter mode requires FW 1.86+")
                return {
                    "synced": False,
                    "skipped": True,
                    "reason": "capability_unavailable",
                    "supports_outdoor_shutter": False,
                }
            return {
                "synced": True,
                "skipped": True,
                "changed": False,
                "exposure_mode": "indoor",
                "supports_outdoor_shutter": False,
            }
        try:
            piv_out = cur_piv_output
            if piv_out is None:
                cur_res = self._run_ticketed_cli_locked("shot pat piv", intent="exposure_mode_readback")
                if not _cli_result_ok_clean(cur_res):
                    msg = cur_res["output"].strip() or "Could not read MCU PIV exposure settings"
                    if fail_closed:
                        raise LeaseError("PILOT_UNVERIFIED", msg)
                    return {"synced": False, "skipped": False, "changed": False, "error": msg}
                piv_out = cur_res["output"]
            parsed = self._parse_piv_readback_locked(piv_out)
            if not re.search(r"^piv\s*:\s*(?:on|off)\s+\(.*\bperiod=\d+\b.*\)\s*$", piv_out, re.MULTILINE) or (
                not self._supports_outdoor_shutter and re.search(r"\bexp=", piv_out)
            ):
                raise LeaseError("PILOT_UNVERIFIED", "Invalid MCU PIV exposure readback")
            if not self._supports_outdoor_shutter:
                if target_mode == "outdoor":
                    if fail_closed:
                        raise LeaseError("CAPABILITY_UNAVAILABLE", "Outdoor shutter mode requires FW 1.86+")
                    return {
                        "synced": False,
                        "skipped": True,
                        "reason": "capability_unavailable",
                        "supports_outdoor_shutter": False,
                    }
                return {
                    "synced": True,
                    "skipped": True,
                    "changed": False,
                    "exposure_mode": "indoor",
                    "outdoor_hold_us": target_hold,
                    "outdoor_max_hold0_us": target_h0,
                    "supports_outdoor_shutter": False,
                    "output": piv_out,
                }
            # Both target values can be individually in range but impossible
            # together. Reject before the first write can partially change a shot.
            if target_hold > target_h0:
                raise LeaseError("INVALID_PARAMS", "outdoor_hold_us must not exceed outdoor_max_hold0_us")
            cur_h0 = parsed["out_h0"]
            if cur_h0 is None or parsed["out_hold"] is None or parsed["out_hold"] > cur_h0:
                raise LeaseError("PILOT_UNVERIFIED", "Invalid MCU PIV outdoor hold readback")
            if (
                parsed["exp"] == target_mode
                and parsed["out_hold"] == target_hold
                and parsed["out_h0"] == target_h0
            ):
                return {
                    "synced": True,
                    "skipped": False,
                    "changed": False,
                    "exposure_mode": target_mode,
                    "outdoor_hold_us": target_hold,
                    "outdoor_max_hold0_us": target_h0,
                    "supports_outdoor_shutter": True,
                    "output": piv_out,
                }
            # Keep hold <= max_hold0 across every intermediate CLI step: raise max_hold0
            # before hold when increasing max_hold0, and lower hold before max_hold0 otherwise.
            if target_h0 > cur_h0:
                param_steps = (
                    ("piv_outdoor_max_hold0_us", target_h0, cur_h0),
                    ("piv_outdoor_hold_us", target_hold, parsed["out_hold"]),
                    ("piv_exposure_mode", target_mode, parsed["exp"]),
                )
            else:
                param_steps = (
                    ("piv_outdoor_hold_us", target_hold, parsed["out_hold"]),
                    ("piv_outdoor_max_hold0_us", target_h0, cur_h0),
                    ("piv_exposure_mode", target_mode, parsed["exp"]),
                )
            for param_name, val, cur_val in param_steps:
                if cur_val == val:
                    continue
                upd = self._run_ticketed_cli_locked(
                    f"shot pat {param_name} {val}",
                    intent=f"exposure_sync_{param_name}",
                )
                if not _cli_result_ok_clean(upd) or not re.search(
                    rf"^shot param updated \(runtime-only\):\s*{re.escape(param_name)}={re.escape(str(val))}\s*$",
                    upd["output"],
                    re.MULTILINE,
                ):
                    msg = upd["output"].strip() or f"MCU rejected {param_name}={val}"
                    if fail_closed:
                        raise LeaseError("PILOT_UNVERIFIED", msg)
                    return {"synced": False, "skipped": False, "changed": False, "error": msg}
            ver_res = self._run_ticketed_cli_locked("shot pat piv", intent="exposure_mode_verify")
            if not _cli_result_ok_clean(ver_res):
                msg = ver_res["output"].strip() or "Could not verify MCU PIV exposure settings"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "skipped": False, "changed": False, "error": msg}
            ver_parsed = self._parse_piv_readback_locked(ver_res["output"])
            if (
                ver_parsed["exp"] != target_mode
                or ver_parsed["out_hold"] != target_hold
                or ver_parsed["out_h0"] != target_h0
            ):
                msg = ver_res["output"].strip() or "MCU readback mismatch for PIV exposure settings"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "skipped": False, "changed": False, "error": msg}
            return {
                "synced": True,
                "skipped": False,
                "changed": True,
                "exposure_mode": target_mode,
                "outdoor_hold_us": target_hold,
                "outdoor_max_hold0_us": target_h0,
                "supports_outdoor_shutter": True,
                "output": ver_res["output"],
            }
        except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError, LeaseError) as exc:
            if fail_closed:
                raise
            return {"synced": False, "skipped": False, "changed": False, "error": str(exc)}

    def _observe_live_trigger_mode_locked(self, cfg_output: str) -> None:
        # A daemon restart need not reset the MCU's runtime-only microphone mode.
        if re.search(r"^shot cfg\s*:.*\bmic=only\(putter,beam=off\)", cfg_output, re.MULTILINE):
            self._live_trigger_mode = "mic_putter"
        elif re.search(r"^shot cfg\s*:.*\bmic=(log|off)\b", cfg_output, re.MULTILINE):
            self._live_trigger_mode = "optical_short"

    def _sync_pattern_mode_if_idle_locked(
        self,
        status: Dict[str, Any],
        *,
        fail_closed: bool = False,
    ) -> Dict[str, Any]:
        """Prevent reboot reversion to legacy 45 ms LUT by syncing mode=short while IDLE and LIVE OFF."""
        if not (self._capabilities.ticketed_cli and self._capabilities.multi_frame_shots):
            return {"synced": False, "skipped": True, "reason": "capability_unavailable", "pattern_mode": self._pattern_mode}
        if not self._is_mcu_idle_for_timing_sync_locked(status):
            return {"synced": False, "skipped": True, "reason": "mcu_not_idle", "pattern_mode": self._pattern_mode}
        try:
            shot_chk = self._run_ticketed_cli_locked("shot", intent="pattern_mode_check_idle")
            if not _cli_result_ok_clean(shot_chk) or not re.search(
                r"^shot state\s*:\s*IDLE\b", shot_chk["output"], re.MULTILINE
            ):
                return {"synced": False, "skipped": True, "reason": "shot_not_idle", "pattern_mode": self._pattern_mode}
            # `shot cfg` is read-only, including while LIVE. Skipping a pattern
            # write must not skip the trigger readback used by LM at startup.
            cfg_res = self._run_ticketed_cli_locked("shot cfg", intent="pattern_mode_readback")
            if not _cli_result_ok_clean(cfg_res):
                msg = cfg_res["output"].strip() or "Could not read shot cfg for pattern_mode sync"
                raise LeaseError("PILOT_UNVERIFIED", msg)
            self._observe_live_trigger_mode_locked(cfg_res["output"])
            if self._pattern_mode == "lut":
                return {"synced": True, "skipped": True, "reason": "explicit_lut", "pattern_mode": "lut"}
            live_chk = self._run_ticketed_cli_locked("strobe live", intent="pattern_mode_check_live")
            parsed_live = parse_strobe_live_status(live_chk["output"]) if _cli_result_ok_clean(live_chk) else {}
            if parsed_live:
                self._record_strobe_cal_locked(parsed_live)
            if parsed_live.get("live_armed"):
                return {
                    "synced": False,
                    "skipped": True,
                    "reason": "live_armed_deferred",
                    "pattern_mode": self._pattern_mode,
                }
            if not parsed_live or not re.search(r"^\s*live\s*:\s*OFF\b", live_chk["output"], re.MULTILINE):
                msg = "LIVE OFF not confirmed before syncing pattern_mode"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "skipped": True, "reason": "live_unknown", "pattern_mode": self._pattern_mode}
            if re.search(r"\bmode=short\b", cfg_res["output"]):
                return {"synced": True, "changed": False, "pattern_mode": "short"}
            if not re.search(r"\bmode=lut\b", cfg_res["output"]):
                if not re.search(r"^shot cfg\s*:.*\bmode=\w+", cfg_res["output"], re.MULTILINE):
                    raise LeaseError("PILOT_UNVERIFIED", "Missing MCU shot pattern mode")
                return {"synced": True, "skipped": True, "reason": "non_lut_mode", "pattern_mode": self._pattern_mode}
            upd_res = self._run_ticketed_cli_locked("shot cfg mode short", intent="pattern_mode_sync_short")
            if not _cli_result_ok_clean(upd_res) or not re.search(
                r"^shot cfg updated \(use 'cfg save' when quiet to persist\)\.\s*$",
                upd_res["output"],
                re.MULTILINE,
            ):
                msg = upd_res["output"].strip() or "MCU rejected shot cfg mode short"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "changed": False, "pattern_mode": "short", "error": msg}
            ver_res = self._run_ticketed_cli_locked("shot cfg", intent="pattern_mode_verify_short")
            if not _cli_result_ok_clean(ver_res) or not re.search(r"\bmode=short\b", ver_res["output"]):
                msg = ver_res["output"].strip() or "MCU readback mismatch for shot cfg mode short"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "changed": False, "pattern_mode": "short", "error": msg}
            return {"synced": True, "changed": True, "pattern_mode": "short"}
        except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError, LeaseError) as exc:
            if fail_closed:
                raise
            return {"synced": False, "changed": False, "pattern_mode": self._pattern_mode, "error": str(exc)}

    def _sync_piv_period_if_idle_locked(
        self,
        status: Dict[str, Any],
        *,
        fail_closed: bool = False,
    ) -> Dict[str, Any]:
        target_piv = self._effective_piv_period_us()
        if not (self._capabilities.ticketed_cli and self._capabilities.multi_frame_shots):
            return {"synced": False, "skipped": True, "reason": "capability_unavailable", "piv_period_us": target_piv}
        if not self._is_mcu_idle_for_timing_sync_locked(status):
            return {"synced": False, "skipped": True, "reason": "mcu_not_idle", "piv_period_us": target_piv}
        try:
            # Verify shot sequencer is IDLE before modifying runtime shot params (never cfg save).
            shot_chk = self._run_ticketed_cli_locked("shot", intent="piv_sync_check_idle")
            if not _cli_result_ok_clean(shot_chk) or not re.search(
                r"^shot state\s*:\s*IDLE\b", shot_chk["output"], re.MULTILINE
            ):
                return {"synced": False, "skipped": True, "reason": "shot_not_idle", "piv_period_us": target_piv}

            cur_res = self._run_ticketed_cli_locked("shot pat piv", intent="piv_sync_readback")
            if not _cli_result_ok_clean(cur_res):
                raise LeaseError("PILOT_UNVERIFIED", "Could not read MCU PIV timing")
            self._parse_piv_readback_locked(cur_res["output"])
            if re.search(
                rf"^piv\s*:\s*(?:on|off)\s+\(.*\bperiod={target_piv}\b.*\)\s*$",
                cur_res["output"],
                re.MULTILINE,
            ):
                return {"synced": True, "changed": False, "piv_period_us": target_piv, "output": cur_res["output"]}

            upd_res = self._run_ticketed_cli_locked(
                f"shot pat piv_period_us {target_piv}",
                intent="piv_sync_apply",
            )
            if not _cli_result_ok_clean(upd_res) or not re.search(
                rf"^shot param updated \(runtime-only\):\s*piv_period_us={target_piv}\s*$",
                upd_res["output"],
                re.MULTILINE,
            ):
                msg = upd_res["output"].strip() or f"MCU rejected piv_period_us={target_piv}"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "changed": False, "piv_period_us": target_piv, "error": msg}

            ver_res = self._run_ticketed_cli_locked("shot pat piv", intent="piv_sync_verify")
            if not _cli_result_ok_clean(ver_res) or not re.search(
                rf"^piv\s*:\s*(?:on|off)\s+\(.*\bperiod={target_piv}\b.*\)\s*$",
                ver_res["output"],
                re.MULTILINE,
            ):
                msg = ver_res["output"].strip() or f"MCU readback mismatch for piv_period_us={target_piv}"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "changed": False, "piv_period_us": target_piv, "error": msg}
            self._parse_piv_readback_locked(ver_res["output"])
            return {"synced": True, "changed": True, "piv_period_us": target_piv, "output": ver_res["output"]}
        except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError, LeaseError) as exc:
            if fail_closed:
                raise
            return {"synced": False, "changed": False, "piv_period_us": target_piv, "error": str(exc)}

    def _sync_beam_path_if_idle_locked(
        self,
        status: Dict[str, Any],
        *,
        fail_closed: bool = False,
    ) -> Dict[str, Any]:
        if self._beam_path_mm is None:
            return {"synced": False, "skipped": True, "reason": "unset"}
        path_hmm = int(round(self._beam_path_mm * 100.0))
        mm = f"{path_hmm // 100}.{path_hmm % 100:02d}"
        if not (self._capabilities.ticketed_cli and self._capabilities.shot_mic_telemetry):
            return {"synced": False, "skipped": True, "reason": "capability_unavailable", "beam_path_mm": self._beam_path_mm}
        if not self._is_mcu_idle_for_timing_sync_locked(status):
            return {"synced": False, "skipped": True, "reason": "mcu_not_idle", "beam_path_mm": self._beam_path_mm}
        try:
            self._run_checked_config_cli_locked("shot", r"^shot state\s*:\s*IDLE\b", intent="beam_path_check_idle")
            cfg_res = self._run_ticketed_cli_locked("shot cfg", intent="beam_path_readback")
            if not _cli_result_ok_clean(cfg_res):
                raise LeaseError("PILOT_UNVERIFIED", "Could not read MCU beam path")
            if re.search(
                rf"\bpath={re.escape(mm)} mm\s*$", cfg_res["output"], re.MULTILINE
            ):
                return {"synced": True, "changed": False, "beam_path_mm": self._beam_path_mm}

            live_chk = self._run_ticketed_cli_locked("strobe live", intent="beam_path_check_live")
            parsed_live = parse_strobe_live_status(live_chk["output"]) if _cli_result_ok_clean(live_chk) else {}
            if parsed_live:
                self._record_strobe_cal_locked(parsed_live)
            if parsed_live.get("live_armed"):
                return {
                    "synced": False,
                    "skipped": True,
                    "reason": "live_armed_deferred",
                    "beam_path_mm": self._beam_path_mm,
                }
            if not parsed_live or not re.search(r"^\s*live\s*:\s*OFF\b", live_chk["output"], re.MULTILINE):
                raise LeaseError("PILOT_UNVERIFIED", "LIVE OFF not confirmed before changing beam path")

            upd_res = self._run_ticketed_cli_locked(f"detect path {mm}", intent="beam_path_apply")
            if not _cli_result_ok_clean(upd_res) or not re.search(
                rf"^beam path <- {re.escape(mm)} mm\s*$", upd_res["output"], re.MULTILINE
            ):
                msg = upd_res["output"].strip() or f"MCU rejected detect path {mm}"
                if fail_closed:
                    raise LeaseError("PILOT_UNVERIFIED", msg)
                return {"synced": False, "changed": False, "beam_path_mm": self._beam_path_mm, "error": msg}
            return {"synced": True, "changed": True, "beam_path_mm": self._beam_path_mm}
        except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError, LeaseError) as exc:
            if fail_closed:
                raise
            return {"synced": False, "changed": False, "beam_path_mm": self._beam_path_mm, "error": str(exc)}

    def connect_and_reconcile(self) -> Dict[str, Any]:
        """Connect UART, probe capabilities, reconcile unresolved tickets, and sync PIV/path if idle."""
        with self._uart_lock:
            already_open = self._link is not None
            link = self._ensure_link_locked()
            if already_open:
                self._invalidate_live_attestation_locked()
                reconciled = self._probe_and_reconcile_link_locked(link)
            else:
                reconciled = list(self._last_reconciled_tickets)
            status = self._poll_status_locked(force_fresh=True)
            piv_sync: Optional[Dict[str, Any]] = None
            pattern_mode_sync: Optional[Dict[str, Any]] = None
            exposure_sync: Optional[Dict[str, Any]] = None
            beam_path_sync: Optional[Dict[str, Any]] = None
            if self._is_mcu_idle_for_timing_sync_locked(status):
                if self._capabilities.multi_frame_shots:
                    piv_sync = self._sync_piv_period_if_idle_locked(status, fail_closed=False)
                    if piv_sync.get("synced"):
                        exposure_sync = self._apply_exposure_mode_to_mcu_locked(
                            self._exposure_mode,
                            self._outdoor_hold_us,
                            self._outdoor_max_hold0_us,
                            cur_piv_output=piv_sync["output"],
                            fail_closed=False,
                        )
                    pattern_mode_sync = self._sync_pattern_mode_if_idle_locked(status, fail_closed=False)
                if self._beam_path_mm is not None:
                    beam_path_sync = self._sync_beam_path_if_idle_locked(status, fail_closed=False)
                status = self._poll_status_locked(force_fresh=False)
            out: Dict[str, Any] = {
                "capabilities": self._capabilities.to_dict(),
                "reconciled_tickets": reconciled,
                "status": status,
            }
            if piv_sync is not None:
                out["piv_sync"] = piv_sync
            if pattern_mode_sync is not None:
                out["pattern_mode_sync"] = pattern_mode_sync
            if exposure_sync is not None:
                out["exposure_sync"] = exposure_sync
            if beam_path_sync is not None:
                out["beam_path_sync"] = beam_path_sync
            return out

    def _poll_status_locked(self, force_fresh: bool = True) -> Dict[str, Any]:
        board_reachable = False
        fresh_sup_status: Optional[Dict[str, Any]] = None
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
                if self._capabilities.supervised_oneshot_v174:
                    fresh_sup_status = link.sup_status()
                    if (
                        self._v174_sup_active
                        and int(fresh_sup_status.get("sup_session_id", -1)) == self._v174_sup_session_id
                        and fresh_sup_status.get("sup_state_name") in ("IDLE", "TERMINAL")
                        and fresh_sup_status.get("safe_off_proven") is True
                    ):
                        self._v174_sup_active = False
            except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError) as exc:
                self._io_failure_locked(exc)
                board_reachable = False
                fresh_sup_status = None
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
        if stale or not force_fresh:
            fresh_sup_status = None
        strobe_cal_out: Optional[Dict[str, Any]] = None
        if (
            self._last_strobe_cal is not None
            and self._last_strobe_cal_epoch == self.leases.transport_epoch
            and not stale
            and fault_code == 0
            and not self.leases.reconcile_required
            and (
                self._capabilities.boot_session_id is None
                or self._last_strobe_cal.get("boot_session_id") == self._capabilities.boot_session_id
            )
            and (
                fresh_sup_status is None
                or fresh_sup_status.get("boot_session_id") is None
                or self._capabilities.boot_session_id is None
                or fresh_sup_status.get("boot_session_id") == self._capabilities.boot_session_id
            )
        ):
            strobe_cal_out = dict(self._last_strobe_cal)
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
            "roi_height": int(self._roi_height),
            "piv_period_us": self._piv_period_us,
            "effective_piv_period_us": self._effective_piv_period_us(),
            "beam_path_mm": self._beam_path_mm,
            "pattern_mode": self._pattern_mode,
            "live_trigger_mode": self._live_trigger_mode,
            "exposure_mode": self._exposure_mode,
            "outdoor_hold_us": int(self._outdoor_hold_us),
            "outdoor_max_hold0_us": int(self._outdoor_max_hold0_us),
            "supports_outdoor_shutter": bool(self._supports_outdoor_shutter),
            "shot_gain": int(self._shot_gain),
            "strobe_cal": strobe_cal_out,
            "live_once": self._once_status_locked(now_ms),
            "sup_status": fresh_sup_status,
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
        transport_fault = False
        for _attempt in range(2):
            try:
                link = self._ensure_link_locked(for_stop=True)
            except Exception:
                self._drop_link_locked()
                return False
            try:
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
                        if self._link is None:
                            raise pitrac_link.LinkError("Link dropped during shot diagnostic")
                # Always send `shot disarm` on Protocol 5+ regardless of in-memory `shot_armed`,
                # so MCU state is authoritative even across daemon restarts or state drift.
                shot_ok = True
                shot_persistence_err = False
                if self._capabilities.detected_dry_pass_arm and self._capabilities.ticketed_cli:
                    res = self._run_ticketed_cli_locked("shot disarm", intent="disarm_shot")
                    if res["outcome"] == "unknown":
                        raise pitrac_link.LinkError(res["why"] or "shot disarm transport outcome unknown")
                    shot_persistence_err = bool(res.get("persistence_error"))
                    shot_ok = _cli_result_ok_clean(res) and res["output"].strip() == "shot IDLE."
                beam_persistence_err = False
                if self._dry_beam_owned and self._capabilities.ticketed_cli:
                    beam_res = self._run_ticketed_cli_locked("beam off", intent="disarm_shot_beam_off")
                    if beam_res["outcome"] == "unknown":
                        raise pitrac_link.LinkError(beam_res["why"] or "beam off transport outcome unknown")
                    beam_persistence_err = bool(beam_res.get("persistence_error"))
                    if not _cli_result_ok_clean(beam_res) or beam_res["output"].strip().lower() != "beam off":
                        return False
                if shot_persistence_err or beam_persistence_err:
                    return False
                raw = link.status()
                self._last_status = raw
                self._last_status_ms = self._clock_ms()
                if raw["fault"] != 0 or not shot_ok:
                    return False
                if self._capabilities.ticketed_cli:
                    self._dry_beam_owned = False
                self.leases.shot_armed = False
                self.leases.armed_live = False
                if (
                    not transport_fault
                    and not self.leases.reconcile_required
                    and not self._supervised_live_dirty
                    and not self._reconcile_latch_live_uncertain
                    and not self.journal.corrupt_on_load
                    and not self.journal.unresolved_records()
                ):
                    self._clear_reconcile_latch_locked()
                return not transport_fault
            except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError) as exc:
                storage_err = _is_storage_oserror(exc)
                if storage_err:
                    self.leases.flag_reconcile_required(f"Storage error verifying MCU idle: {exc}")
                    return False
                transport_fault = True
                self._drop_link_locked()
                self.leases.flag_reconcile_required(f"Transport error during shot disarm: {exc}")
            except Exception:
                self._drop_link_locked()
                return False
        return False

    def _retire_shot_session_locked(self) -> bool:
        # Per-shot idle is intentionally not a manual OFF. End of ownership is.
        self._continuous_live_lease_id = None
        if self._reconcile_latch_live_uncertain:
            return self._disarm_supervised_cal_and_verify_locked()
        return self._disarm_and_verify_mcu_locked()

    def _disarm_supervised_cal_and_verify_locked(self) -> bool:
        """Run verified safe disarm (`strobe live off` + `shot disarm`) for SUPERVISED_CAL drop."""
        self._cancel_live_session_timer_locked()
        self._invalidate_live_attestation_locked()
        self._live_applied_beam_duty_pct = None
        self._supervised_live_dirty = True
        self._workflow_gate = self._workflow_load = None
        marker_ok = True
        try:
            self._write_reconcile_latch_locked(
                "Supervised live OFF verification in progress",
                live_uncertain=True,
            )
        except OSError as exc:
            marker_ok = False
            self.leases.flag_reconcile_required(f"Could not persist OFF obligation: {exc}")
        live_off = False
        transport_fault = False
        open_failed = False
        for _attempt in range(2):
            try:
                self._ensure_link_locked(for_stop=True)
            except Exception as exc:
                open_failed = True
                transport_fault = True
                self._drop_link_locked()
                self.leases.flag_reconcile_required(f"Could not open serial port for live OFF: {exc}")
                break
            try:
                res = self._run_ticketed_cli_locked("strobe live off", intent="supervised_cal_disarm")
                if res["outcome"] == "unknown":
                    raise pitrac_link.LinkError(res["why"] or "strobe live off transport outcome unknown")
                live_off = _cli_result_ok_clean(res) and bool(re.search(
                    r"^(?:live OFF: gate 0, engine stopped|live mode was not armed\. Gate 0, engine stopped)",
                    res["output"], re.MULTILINE,
                ))
                # Manual strobe OFF is not the newer detected-live-shot capability.
                # An unavailable or ambiguous status readback cannot retire this obligation.
                if live_off:
                    check = self._run_ticketed_cli_locked("strobe live", intent="supervised_cal_verify_off")
                    if check["outcome"] == "unknown":
                        live_off = False
                        raise pitrac_link.LinkError(check["why"] or "strobe live readback transport outcome unknown")
                    parsed_off = parse_strobe_live_status(check["output"]) if _cli_result_ok_clean(check) else None
                    live_off = (_cli_result_ok_clean(check) and parsed_off is not None and not parsed_off["live_armed"]
                                and bool(re.search(r"^\s*live\s*:\s*OFF\b", check["output"], re.MULTILINE)))
                    if live_off and parsed_off is not None:
                        self._record_strobe_cal_locked(parsed_off)
                # Clean non-unknown refusal or storage failure: do not retry strobe live off blindly.
                break
            except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError) as exc:
                storage_err = _is_storage_oserror(exc)
                if storage_err:
                    self.leases.flag_reconcile_required(f"Storage error verifying live OFF: {exc}")
                    break
                live_off = False
                transport_fault = True
                self._drop_link_locked()
                self.leases.flag_reconcile_required(f"Transport error during live OFF: {exc}")
            except Exception:
                live_off = False
                self._drop_link_locked()
                break
        # Independently attempt both stops whenever a serial link is open, including after a refused or lost OFF reply.
        idle = False if open_failed else self._disarm_and_verify_mcu_locked(force_cli_disarm=True)
        hardware_off = bool(live_off and idle)
        verified = (
            marker_ok
            and hardware_off
            and not transport_fault
            and not self.journal.unresolved_records()
        )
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

        link = self._ensure_link_locked(for_stop=(command in _SAFETY_STOPS))
        chunks: list[str] = []
        persistence_error = ""

        def on_ticket(session: int, ticket: int) -> None:
            nonlocal persistence_error
            self.leases.last_ticket_session = session
            try:
                with self._storage_io():
                    self.journal.record_issued_before_send(session, ticket, intent=intent, command=command)
            except OSError as exc:
                # Disk failure must inhibit activation, never an idempotent hardware stop.
                if command not in _SAFETY_STOPS:
                    raise
                persistence_error = f"Unjournaled safety stop {command}: {exc}"
                self.leases.flag_reconcile_required(persistence_error)
            run = self._live_once
            if (run and run.phase != "ended" and command not in _SAFETY_STOPS
                    and (session != run.session or self.leases.transport_epoch != run.epoch
                         or self._clock_ms() >= run.deadline_ms)):
                with self._storage_io():
                    self.journal.mark_state(session, ticket, "NOT_SENT", "One-shot binding expired before command")
                raise LeaseError("HANDOVER_EXPIRED", "Controller session or deadline changed before send")
            if pre_send_hook is not None:
                pre_send_hook(session, ticket)

        try:
            res = link.cli(command, out=chunks.append, on_ticket=on_ticket)
        except LeaseError:
            self._end_once_locked()
            raise
        if (res.session or res.ticket) and not persistence_error:
            try:
                with self._storage_io():
                    self.journal.update_from_cli_result(res.session, res.ticket, res)
            except OSError as exc:
                if command not in _SAFETY_STOPS:
                    raise
                persistence_error = f"Could not journal safety stop result {command}: {exc}"
                self.leases.flag_reconcile_required(persistence_error)
        if res.outcome == "unknown":
            self._drop_link_locked()
            if (command in _SAFETY_STOPS or self._supervised_live_dirty or self.leases.shot_armed
                    or self._dry_beam_owned or self._live_once is not None):
                self.leases.flag_reconcile_required(
                    f"Ambiguous CLI transport outcome ({res.outcome}) for '{command}': {res.why or 'unknown'}"
                )
        return {
            "session": res.session,
            "ticket": res.ticket,
            "ident": res.ident(),
            "outcome": res.outcome,
            "status": res.status,
            "flags": res.flags,
            "complete": res.complete and not persistence_error,
            "persistence_error": bool(persistence_error),
            "why": persistence_error or res.why,
            "output": "".join(chunks),
        }

    def _read_idle_diagnostic_locked(self, peer: PeerIdentity, params: Dict[str, Any]) -> Dict[str, Any]:
        self.leases.authorize(peer, LeaseKind.MONITOR)
        name = params.get("diagnostic")
        if set(params) != {"diagnostic"} or not isinstance(name, str) or name not in _IDLE_READBACKS:
            raise LeaseError(
                "INVALID_DIAGNOSTIC",
                f"Expected diagnostic in {', '.join(sorted(_IDLE_READBACKS))}",
            )
        # Never preempt an owner or acquire SUPERVISED_CAL: its handover sends shot disarm.
        if self.leases.is_monitor_paused() or self.leases.shot_armed or self.leases.armed_live:
            raise LeaseError("LEASE_BUSY", "Readback requires an idle board with no exclusive lease")
        if (self.leases.reconcile_required or self._supervised_live_dirty or self._reconcile_latch_live_uncertain
                or self.journal.unresolved_records()):
            raise LeaseError("RECONCILE_REQUIRED", "Cannot read settings with unresolved board state")
        if self._link is None:
            raise LeaseError("BOARD_UNAVAILABLE", "Wait for a healthy board connection before reading settings")
        status = self._poll_status_locked(force_fresh=True)
        if status["stale"] or status["fault_code"] != 0 or status["power_state"] != "RUNNING":
            raise LeaseError("BOARD_NOT_READY", "Readback requires a healthy RUNNING board")
        if self._fresh_live_attestation_valid:
            raise LeaseError("LEASE_BUSY", "Readback unavailable during live attestation")
        if name in ("shot_cfg", "shot_mic", "shot_pat_custom") and not self._capabilities.detected_dry_pass_arm:
            raise LeaseError("CAPABILITY_UNAVAILABLE", f"{name} requires Protocol 5")
        result = self._run_ticketed_cli_locked(_IDLE_READBACKS[name], intent=f"diag_{name}")
        output = result["output"]
        if not _cli_result_ok_clean(result):
            raise LeaseError("READBACK_FAILED", output.strip() or result["why"] or "Incomplete CLI response")
        if name == "shot_cfg":
            valid = re.search(r"^shot cfg\s*:\s*hand=(RH|LH)\b.*\bpath=\d+(?:\.\d+)? mm", output, re.MULTILINE)
        elif name == "beam":
            valid = re.search(r"^beam\s*:\s*(ON|off)\b", output, re.MULTILINE) and re.search(
                r"^duty\s*:\s*\d+(?:\.\d+)?\s*%", output, re.MULTILINE
            )
        elif name == "shot_mic":
            valid = re.search(r"^mic mode\s*:", output, re.MULTILINE)
        else:
            valid = re.search(r"^custom\s*:\s*(?:empty|count=\d+\b)", output, re.MULTILINE)
        if not valid:
            raise LeaseError("READBACK_FAILED", f"Unexpected {name} response: {output.strip() or 'empty'}")
        return {"ok": True, "data": result}

    def _preflight_supervised_config_locked(self) -> None:
        if (self.leases.shot_armed or self.leases.armed_live or self._supervised_live_dirty
                or self._reconcile_latch_live_uncertain or self.journal.unresolved_records()):
            raise LeaseError("BOARD_NOT_READY", "Resolve outstanding board operations before configuring detection")
        status = self._poll_status_locked(force_fresh=True)
        if status["stale"] or status["fault_code"] or status["power_state"] != "RUNNING" or self.leases.reconcile_required:
            raise LeaseError("BOARD_NOT_READY", "A healthy RUNNING board is required")

    def _run_checked_config_cli_locked(self, command: str, pattern: str, *, intent: str) -> Dict[str, Any]:
        res = self._run_ticketed_cli_locked(command, intent=intent)
        if not _cli_result_ok_clean(res) or not re.search(pattern, res["output"], re.MULTILINE):
            raise LeaseError(
                "PILOT_UNVERIFIED",
                f"{command}: {res['output'].strip() or res['why']}; "
                "settings may be partially applied; check shot cfg before proceeding",
            )
        return res

    def _configure_optical_pilot_locked(self, params: Dict[str, Any]) -> Dict[str, Any]:
        """Set the optical-only pilot in RAM while the supervised owner holds the UART lock."""
        allowed_keys = {
            "path_hundredths_mm",
            "confirm_optical_pilot",
            "gaps_preset",
            "pattern_mode",
            "short_width_us",
            "short_count",
            "piv_period_us",
            "auto_piv_roi_height",
        }
        default_path_hmm = int(round(self._beam_path_mm * 100.0)) if self._beam_path_mm is not None else 3800
        path = params.get("path_hundredths_mm", default_path_hmm)
        gaps_preset = params.get("gaps_preset")
        pattern_mode = params.get("pattern_mode")
        short_width_us = params.get("short_width_us")
        short_count = params.get("short_count")
        piv_period_us = params.get("piv_period_us")
        if (not set(params).issubset(allowed_keys)
                or params.get("confirm_optical_pilot") is not True
                or type(path) is not int or not 1 <= path <= 100000):
            raise LeaseError("INVALID_PARAMS", "Confirm optical pilot and supply 1..100000 hundredths of a mm")
        if gaps_preset is not None and (not isinstance(gaps_preset, str) or gaps_preset not in OPTICAL_GAPS_PRESETS):
            raise LeaseError("INVALID_PARAMS", f"gaps_preset must be one of: {', '.join(sorted(OPTICAL_GAPS_PRESETS))}")
        if pattern_mode is not None and (not isinstance(pattern_mode, str) or pattern_mode not in OPTICAL_PATTERN_MODES):
            raise LeaseError("INVALID_PARAMS", "pattern_mode must be 'lut' or 'short'")
        if pattern_mode != "short" and (short_width_us is not None or short_count is not None):
            raise LeaseError("INVALID_PARAMS", "short_width_us and short_count are only valid when pattern_mode == 'short'")
        if "piv_period_us" in params and (
            type(piv_period_us) is not int or not (PIV_PERIOD_MIN_US <= piv_period_us <= PIV_PERIOD_MAX_US)
        ):
            raise LeaseError(
                "INVALID_PARAMS",
                f"piv_period_us must be integer {PIV_PERIOD_MIN_US}..{PIV_PERIOD_MAX_US} us",
            )
        eff_piv_period_us = piv_period_us
        if "auto_piv_roi_height" in params:
            if piv_period_us is not None:
                raise LeaseError("INVALID_PARAMS", "Choose an explicit PIV period or automatic ROI timing")
            try:
                eff_piv_period_us = recommended_piv_period_us_for_roi_height(params["auto_piv_roi_height"])
            except ValueError as exc:
                raise LeaseError("INVALID_PARAMS", str(exc)) from exc
        elif piv_period_us is None and self._capabilities.multi_frame_shots:
            eff_piv_period_us = self._effective_piv_period_us()
        eff_short_w: Optional[int] = None
        eff_short_count: Optional[int] = None
        if pattern_mode == "short":
            eff_short_w = 20 if short_width_us is None else short_width_us
            eff_short_count = 5 if short_count is None else short_count
            if type(eff_short_w) is not int or not (5 <= eff_short_w <= 100):
                raise LeaseError("INVALID_PARAMS", "short_width_us must be integer 5..100 us")
            if type(eff_short_count) is not int or not (2 <= eff_short_count <= 10):
                raise LeaseError("INVALID_PARAMS", "short_count must be integer 2..10 pulses")
        self._preflight_supervised_config_locked()
        if not self._capabilities.shot_mic_telemetry:
            raise LeaseError("CAPABILITY_UNAVAILABLE", "Optical pilot requires firmware 1.72 or newer")

        checked = lambda command, pattern: self._run_checked_config_cli_locked(
            command, pattern, intent="optical_pilot"
        )

        live = checked("strobe live", r"^\s*live\s*:\s*OFF\b")
        if _RE_LIVE_ARMED.search(live["output"]):
            raise LeaseError("BOARD_NOT_READY", "LIVE mode is not confirmed off")
        checked("shot", r"^shot state\s*:\s*IDLE \(dry\)\s*$")
        checked("beam", r"^beam\s*:\s*off\s*$")
        self._invalidate_live_attestation_locked()
        self._live_applied_beam_duty_pct = None
        mm = f"{path // 100}.{path % 100:02d}"
        if gaps_preset == "alt_56":
            checked(ALT_56_GAPS_COMMAND, r"\A\s*gaps\(4\) *: +56\.0 +98\.0 +65\.0 +79\.0 mm\s*\Z")
        elif gaps_preset == "alt_53":
            checked(ALT_53_GAPS_COMMAND, r"\A\s*gaps\(4\) *: +53\.0 +99\.0 +64\.0 +78\.0 mm\s*\Z")
        elif gaps_preset == "wide_halfball":
            checked(WIDE_HALFBALL_GAPS_COMMAND, r"^gaps\(\d+\)\s*:\s*64\.0\s+72\.0\s+108\.0\s+68\.0\b")
        elif gaps_preset == "t1_opt":
            checked(T1_OPT_GAPS_COMMAND, r"^gaps\(\d+\)\s*:\s*40\.0\s+58\.0\s+58\.0\s+58\.0\b")
        elif gaps_preset == "default":
            checked(
                "shot pat gaps default",
                r"^gaps\(9\)\s*:\s*54\.0\s+60\.0\s+96\.0\s+58\.0\s+82\.0\s+64\.0\s+90\.0\s+56\.0\s+76\.0 mm\s*$",
            )
        if pattern_mode == "short":
            checked(
                f"shot pat short_count {eff_short_count}",
                rf"^shot param updated \(runtime-only\):\s*short_count={eff_short_count}\b",
            )
            checked(
                f"shot pat short_w {eff_short_w}",
                rf"^shot param updated \(runtime-only\):\s*short_w={eff_short_w}\b",
            )
            # 0 selects the aperiodic gap table instead of uniform spacing (force_uniform=false).
            checked(
                "shot pat short_spacing_mm 0",
                r"^shot param updated \(runtime-only\):\s*short_spacing_mm=0(?:\.0+)?\s*$",
            )
        if pattern_mode is not None:
            # Firmware 1.74 stages mode in RAM as a saveable field, unlike clip. Never issue cfg save.
            checked(f"shot cfg mode {pattern_mode}", r"^shot cfg updated \(use 'cfg save' when quiet to persist\)\.\s*$")
        if eff_piv_period_us is not None:
            checked(
                f"shot pat piv_period_us {eff_piv_period_us}",
                rf"^shot param updated \(runtime-only\):\s*piv_period_us={eff_piv_period_us}\s*$",
            )
        checked("shot cfg clip hybrid", r"^shot cfg updated \(runtime-only; not persisted in flash\)\.")
        checked("shot mic log", r"^shot mic updated \(runtime-only\): log\b")
        checked(f"detect path {mm}", rf"^beam path <- {re.escape(mm)} mm\s*$")
        if eff_piv_period_us is not None:
            # FW 1.82 prints piv_period_us via `shot pat piv` (`piv : on/off (... period=<us> ...)`)
            # rather than on the `shot cfg` summary line; verify live readback fail-closed.
            checked(
                "shot pat piv",
                rf"^piv\s*:\s*(?:on|off)\s+\(.*\bperiod={eff_piv_period_us}\b.*\)\s*$",
            )
        if pattern_mode is not None:
            cfg_pattern = (
                rf"^shot cfg\s*:.*\bmode={re.escape(pattern_mode)}\b"
                rf".*\bclip=hybrid\b.*\bmic=log path={re.escape(mm)} mm\s*$"
            )
        else:
            cfg_pattern = rf"^shot cfg\s*:.*\bclip=hybrid\b.*\bmic=log path={re.escape(mm)} mm\s*$"
        result = checked("shot cfg", cfg_pattern)
        timing_changed = False
        if "auto_piv_roi_height" in params:
            self._roi_height = params["auto_piv_roi_height"]
            self._piv_period_us = None
            timing_changed = True
        if "piv_period_us" in params and piv_period_us is not None:
            self._piv_period_us = piv_period_us
            timing_changed = True
        if "path_hundredths_mm" in params:
            new_bp = round(path / 100.0, 2)
            if self._beam_path_mm != new_bp:
                self._beam_path_mm = new_bp
                timing_changed = True
        if pattern_mode is not None and self._pattern_mode != pattern_mode:
            self._pattern_mode = pattern_mode
            timing_changed = True
        self._live_trigger_mode = "optical_short"
        if timing_changed:
            self._save_session_timing_locked()
        data: Dict[str, Any] = {
            **result,
            "path_hundredths_mm": path,
            "gaps_preset": gaps_preset,
            "pattern_mode": pattern_mode,
        }
        if pattern_mode == "short":
            data["short_width_us"] = eff_short_w
            data["short_count"] = eff_short_count
            data["short_spacing_mm"] = 0
        if eff_piv_period_us is not None:
            data["piv_period_us"] = eff_piv_period_us
        return {"ok": True, "data": data}

    def _configure_mic_only_locked(self, params: Dict[str, Any]) -> Dict[str, Any]:
        """Configure Firmware 1.74 genuine beam-off MIC_ONLY (+ optional T1-A CUSTOM pattern) in RAM."""
        allowed_keys = {"confirm_mic_only", "preset", "mic_min_dev", "mic_snr_mult", "mic_rise_max_us"}
        if not set(params).issubset(allowed_keys) or params.get("confirm_mic_only") is not True:
            raise LeaseError("INVALID_PARAMS", "confirm_mic_only=true and valid mic_only parameters required")
        preset = params.get("preset", "t1_a")
        if not isinstance(preset, str) or preset not in MIC_ONLY_PRESETS:
            raise LeaseError("INVALID_PARAMS", f"preset must be one of: {', '.join(sorted(MIC_ONLY_PRESETS))}")

        mdev = params.get("mic_min_dev")
        snr = params.get("mic_snr_mult")
        rise = params.get("mic_rise_max_us")
        if (snr is not None and mdev is None) or (rise is not None and (mdev is None or snr is None)):
            raise LeaseError("INVALID_PARAMS", "mic_min_dev, mic_snr_mult, and mic_rise_max_us must be supplied in positional order")
        if mdev is not None and (type(mdev) is not int or not (12 <= mdev <= 2000)):
            raise LeaseError("INVALID_PARAMS", "mic_min_dev must be integer 12..2000 codes")
        if snr is not None and (type(snr) is not int or not (3 <= snr <= 32)):
            raise LeaseError("INVALID_PARAMS", "mic_snr_mult must be integer 3..32")
        if rise is not None and (type(rise) is not int or not (100 <= rise <= 20000)):
            raise LeaseError("INVALID_PARAMS", "mic_rise_max_us must be integer 100..20000 us")

        self._preflight_supervised_config_locked()
        if not self._capabilities.mic_only_beam_off:
            raise LeaseError(
                "CAPABILITY_UNAVAILABLE",
                "Genuine beam-off MIC_ONLY requires firmware 1.74+ (CAP_F_MIC_ONLY_BEAM_OFF)",
            )

        checked = lambda command, pattern: self._run_checked_config_cli_locked(
            command, pattern, intent="mic_only"
        )

        live = checked("strobe live", r"^\s*live\s*:\s*OFF\b")
        if _RE_LIVE_ARMED.search(live["output"]):
            raise LeaseError("BOARD_NOT_READY", "LIVE mode is not confirmed off")
        checked("shot", r"^shot state\s*:\s*IDLE \(dry\)\s*$")
        checked("beam", r"^beam\s*:\s*off\s*$")
        self._invalidate_live_attestation_locked()
        self._live_applied_beam_duty_pct = None

        pat_name = "custom" if preset in ("t1_a", "t1_a_20us") else preset
        custom_out = ""
        if preset == "t1_a":
            for cmd, pat in T1_A_CUSTOM_COMMANDS:
                checked(cmd, pat)
        elif preset == "t1_a_20us":
            for cmd, pat in T1_A_20US_CUSTOM_COMMANDS:
                checked(cmd, pat)
        checked(
            f"shot mic only {pat_name}",
            rf"^shot mic updated \(runtime-only\):\s*only\({re.escape(pat_name)},beam=off\)",
        )
        if mdev is not None:
            thresh_cmd = f"shot mic thresh {mdev}"
            if snr is not None:
                thresh_cmd += f" {snr}"
            if rise is not None:
                thresh_cmd += f" {rise}"
            checked(thresh_cmd, r"^shot mic updated \(runtime-only\):")

        cfg_res = checked("shot cfg", rf"^shot cfg\s*:.*\bmic=only\({re.escape(pat_name)},beam=off\)")
        if preset == "putter":
            self._live_trigger_mode = "mic_putter"
        if preset == "t1_a":
            cust_res = checked(
                "shot pat custom",
                r"^custom\s*:\s*count=13\s+span=34870 us\b.*34860\(10\)",
            )
            custom_out = cust_res["output"]
        elif preset == "t1_a_20us":
            cust_res = checked("shot pat custom", _T1_A_20US_READBACK)
            custom_out = cust_res["output"]
        return {
            "ok": True,
            "data": {
                **cfg_res,
                "preset": preset,
                "pattern": pat_name,
                "beam_off": True,
                "custom_output": custom_out,
            },
        }

    def _once_status_locked(self, now: int) -> Optional[Dict[str, Any]]:
        run = self._live_once
        if run is None:
            return None
        return {
            "phase": run.phase, "request_id": run.request_id,
            "remaining_ms": max(0, run.deadline_ms - now), "beam_duty_pct": run.duty,
            "require_ready_ball": run.ready_ball,
        }

    def _once_phase_locked(self, run: _LiveOnce, phase: str, seconds: int) -> None:
        # A stalled socket must not keep a solved manual LIVE session open.
        request_id = secrets.token_hex(16)

        def expire() -> None:
            with self._uart_lock:
                if self._live_once is run and run.request_id == request_id:
                    self._end_once_locked()

        timer = threading.Timer(seconds, expire)
        timer.daemon = True
        timer.start()
        if run.timer:
            run.timer.cancel()
        run.timer = timer
        run.deadline_ms = self._clock_ms() + seconds * 1000
        run.phase, run.request_id = phase, request_id
        self._calibration_view = None
        if phase == "calibrating":
            # Publish a non-authorizing snapshot for the reserved camera while a
            # long calibration ticket owns the UART. No mutable gates are shared.
            status = self._poll_status_locked(force_fresh=False)
            status["stale"] = True
            status["gates"] = {k: False if k.startswith("can_") else v for k, v in status["gates"].items()}
            self._calibration_view = (run.camera.owner, run.deadline_ms, status)

    def _end_once_locked(
        self,
        *,
        reverify_if_ended: bool = True,
        verify_hardware_if_ended: bool = False,
    ) -> bool:
        run = self._live_once
        if run is None:
            return False
        dirty = bool(
            not run.verified_off
            or self.leases.reconcile_required
            or self._supervised_live_dirty
            or self._reconcile_latch_live_uncertain
            or self.leases.shot_armed
        )
        if run.phase == "ended":
            if not dirty:
                if verify_hardware_if_ended:
                    verified = self._disarm_supervised_cal_and_verify_locked() and not self.leases.reconcile_required
                    run.verified_off = verified
                    return verified
                return True
            if not reverify_if_ended:
                return False
            verified = self._disarm_supervised_cal_and_verify_locked() and not self.leases.reconcile_required
            run.verified_off = verified
            return verified
        if run.timer:
            run.timer.cancel()
        # Keep the spent reservation until its lease is released. Never let a retry
        # fall through to the ordinary continuous LIVE path on the same connection.
        run.phase, run.request_id, run.deadline_ms = "ended", "", 0
        self._calibration_view = None
        self._invalidate_live_attestation_locked()
        verified = self._disarm_supervised_cal_and_verify_locked() and not self.leases.reconcile_required
        run.verified_off = verified
        return verified

    def _clear_v174_latch_if_clean_locked(self) -> None:
        if (
            not self.leases.reconcile_required
            and not self._supervised_live_dirty
            and not self.leases.shot_armed
            and not self._dry_beam_owned
            and not self.journal.corrupt_on_load
            and not self.journal.unresolved_records()
        ):
            try:
                self._clear_reconcile_latch_locked()
            except OSError as exc:
                self.leases.flag_reconcile_required(f"Failed clearing reconcile latch after SUP_OP_CANCEL: {exc}")

    def _cancel_v174_sup_and_verify_locked(
        self,
        *,
        boot_session_id: int = 0,
        sup_session_id: int = 0,
        wildcard: bool = False,
    ) -> Tuple[bool, Optional[Dict[str, Any]], Optional[Dict[str, Any]]]:
        """Issue Firmware 1.74 SUP_OP_CANCEL and require fresh SAFE_OFF_PROVEN postcondition."""
        req_boot = 0 if wildcard else int(boot_session_id)
        req_sup = 0 if wildcard else int(sup_session_id)
        resp: Optional[Dict[str, Any]] = None
        latest: Optional[Dict[str, Any]] = None
        for _attempt in range(2):
            try:
                link = self._ensure_link_locked(for_stop=True)
            except OSError as exc:
                if _is_storage_oserror(exc):
                    self._v174_sup_dirty = True
                    self.leases.flag_reconcile_required(f"Storage error opening link for SUP_OP_CANCEL: {exc}")
                    return False, None, None
                self._v174_sup_dirty = True
                self._drop_link_locked()
                self.leases.flag_reconcile_required(f"Transport error opening link for SUP_OP_CANCEL: {exc}")
                continue
            except Exception as exc:
                self._v174_sup_dirty = True
                self._drop_link_locked()
                self.leases.flag_reconcile_required(f"Could not open serial link for SUP_OP_CANCEL: {exc}")
                return False, None, None

            if not self._capabilities.supervised_oneshot_v174:
                return False, None, None

            eff_boot, eff_sup = req_boot, req_sup
            if (
                _attempt > 0
                and eff_boot != 0
                and self._capabilities.boot_session_id is not None
                and int(self._capabilities.boot_session_id) != eff_boot
            ):
                eff_boot, eff_sup = 0, 0

            try:
                resp = link.sup_cancel(eff_boot, eff_sup)
                latest = resp
                safe_ok = bool(
                    latest.get("safe_off_proven") is True
                    and latest.get("sup_state_name") in ("IDLE", "TERMINAL")
                )
                prev_uptime_ms = int(latest.get("uptime_ms", 0))
                if not safe_ok:
                    for _poll in range(V174_SAFE_OFF_POLL_ATTEMPTS):
                        if V174_SAFE_OFF_POLL_INTERVAL_S > 0:
                            self._sleep_fn(V174_SAFE_OFF_POLL_INTERVAL_S)
                        fresh = link.sup_status()
                        cur_uptime_ms = int(fresh.get("uptime_ms", -1))
                        if cur_uptime_ms < prev_uptime_ms:
                            break
                        prev_uptime_ms = cur_uptime_ms
                        latest = fresh
                        if (
                            fresh.get("safe_off_proven") is True
                            and fresh.get("sup_state_name") in ("IDLE", "TERMINAL")
                        ):
                            safe_ok = True
                            break
                if safe_ok:
                    self._v174_sup_active = False
                    self._v174_sup_dirty = False
                    self._v174_sup_owner = None
                    self._v174_sup_session_id = 0
                    self._v174_sup_boot_id = 0
                    self._v174_sup_kind = 0
                    self._clear_v174_latch_if_clean_locked()
                else:
                    self._v174_sup_dirty = True
                    self.leases.flag_reconcile_required(
                        "Firmware 1.74 SUP_OP_CANCEL did not achieve SAFE_OFF_PROVEN"
                    )
                return safe_ok, resp, latest
            except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError) as exc:
                if _is_storage_oserror(exc):
                    self._v174_sup_dirty = True
                    self.leases.flag_reconcile_required(f"Storage error during SUP_OP_CANCEL: {exc}")
                    return False, resp, latest
                self._v174_sup_dirty = True
                self._drop_link_locked()
                self.leases.flag_reconcile_required(f"Transport error during SUP_OP_CANCEL: {exc}")
        return False, resp, latest

    def _io_failure_locked(self, exc: Exception) -> None:
        storage_err = _is_storage_oserror(exc)
        active = self._live_once is not None and self._live_once.phase != "ended"
        v174_sup = self._v174_sup_active or self._v174_sup_dirty
        live = self._supervised_live_dirty or self._reconcile_latch_live_uncertain or self.leases.armed_live
        if not storage_err:
            # Drop dead/failed transport (including raw serial OSError such as EIO) before retrying stops.
            self._drop_link_locked()
        if active or live or self.leases.shot_armed or v174_sup:
            self.leases.flag_reconcile_required(f"Controller or persistence error during session: {exc}")
            v174_cancelled = False
            if v174_sup:
                v174_cancelled, _, _ = self._cancel_v174_sup_and_verify_locked(wildcard=True)
            if active:
                self._end_once_locked()
            elif (
                (live and (not v174_sup or not v174_cancelled or self._supervised_live_dirty))
            ):
                self._disarm_supervised_cal_and_verify_locked()
            elif self.leases.shot_armed:
                self._disarm_and_verify_mcu_locked()
        self._drop_link_locked()

    @contextmanager
    def _request_lock(self, peer: PeerIdentity, op: str) -> Iterator[Optional[Dict[str, Any]]]:
        if op == "get_status":
            while not self._uart_lock.acquire(timeout=0.05):
                view = self._calibration_view
                if view and view[0].same_connection(peer):
                    _, deadline, snapshot = view
                    now = self._clock_ms()
                    if now >= deadline:
                        raise LeaseError("HANDOVER_EXPIRED", "Calibration deadline elapsed")
                    yield {**snapshot, "age_ms": max(0, now - snapshot["observed_monotonic_ms"]),
                           "live_once": {**snapshot["live_once"], "remaining_ms": deadline - now}}
                    return
        else:
            self._uart_lock.acquire()
        try:
            yield None
        except (pitrac_link.LinkError, pitrac_link.WriteFailure, OSError) as exc:
            self._io_failure_locked(exc)
            raise
        except (LeaseError, ValueError, TypeError, OverflowError):
            run = self._live_once
            owner = self.leases.exclusive_lease
            if (run and run.phase == "calibrating" and owner and owner.owner.same_connection(peer)
                    and op in ("run_supervised_cli", "handover_live_once")):
                self._end_once_locked()
            raise
        finally:
            self._uart_lock.release()

    def _return_ended_camera_locked(self, peer: PeerIdentity, *, verified_off: Optional[bool] = None) -> bool:
        run = self._live_once
        current = self.leases.exclusive_lease
        if (run and run.phase == "ended" and current and current.kind == LeaseKind.SUPERVISED_CAL
                and current.owner.same_connection(peer) and self._cameras_ready_owner
                and self._cameras_ready_owner.same_connection(run.camera.owner)):
            ok = self._end_once_locked() if verified_off is None else bool(verified_off)
            if ok:
                # Keep the OFF receipt and spent lease available until the LM retires.
                self.leases.return_supervised_lease(peer, run.camera)
                return True
        return False

    def _check_once_locked(self, run: _LiveOnce) -> None:
        if (run.phase == "ended" or self._clock_ms() >= run.deadline_ms
                or run.epoch != self.leases.transport_epoch or self._link is None
                or self.leases.reconcile_required or self.journal.unresolved_records()
                or run.duty != self._beam_duty_pct or not self._cameras_ready
                or not self._cameras_ready_owner or not run.camera.owner.same_connection(self._cameras_ready_owner)):
            self._end_once_locked()
            raise LeaseError("HANDOVER_EXPIRED", "Single-shot session closed; stop LM and start a new session")

    def _register_once_locked(self, peer: PeerIdentity, params: Dict[str, Any]) -> Dict[str, Any]:
        lease = self.leases.exclusive_lease
        if not lease or lease.kind != LeaseKind.SHOT_SESSION or not lease.owner.same_connection(peer):
            raise LeaseError("LEASE_REQUIRED", "Only the current camera owner can request one shot")
        if (self._live_once or self.leases.shot_armed or self.leases.armed_live or self._supervised_live_dirty
                or self._reconcile_latch_live_uncertain or self._dry_beam_owned or self.leases.reconcile_required
                or not self._cameras_ready_owner or not self._cameras_ready_owner.same_connection(peer)
                or not self._cameras_ready or self.journal.unresolved_records()):
            raise LeaseError("BOARD_NOT_READY", "A new, idle camera session is required")
        duty, ready = params.get("beam_duty_pct"), params.get("require_ready_ball")
        if type(duty) is not int or not 2 <= duty <= 25 or duty != self._beam_duty_pct or type(ready) is not bool:
            raise LeaseError("INVALID_PARAMS", "LM duty and P6 policy must be explicit and duty synchronized")
        status = self._poll_status_locked()
        if (status["stale"] or status["fault_code"] or status["power_state"] != "RUNNING"
                or not self._capabilities.live_strobe_attestation or not self._capabilities.shot_mic_telemetry):
            raise LeaseError("BOARD_NOT_READY", "Healthy LIVE-capable board required")
        off = self._run_ticketed_cli_locked("strobe live", intent="single_shot_precheck")
        if (not _cli_result_ok_clean(off) or _RE_LIVE_ARMED.search(off["output"])
                or not re.search(r"^\s*live\s*:\s*OFF\b", off["output"], re.MULTILINE)):
            raise LeaseError("LIVE_NOT_OFF", "Verify manual LIVE off before starting a one-shot session")
        self._invalidate_live_attestation_locked()
        run = _LiveOnce(lease, self.leases.transport_epoch, duty, ready, session=off["session"])
        self._once_phase_locked(run, "waiting", 120)
        self._live_once = run
        return {"ok": True, "data": {"waiting": True}}

    def _once_evidence_locked(self, run: _LiveOnce, result: Dict[str, Any]) -> bool:
        live_ok = bool(
            _cli_result_ok_clean(result) and result["session"] == run.session
            and self._live_applied_beam_duty_pct == run.duty and self._supervised_live_dirty
            and self._reconcile_latch_live_uncertain and _matches_once_solve(run, result["output"])
        )
        if not live_ok:
            return False
        # A stored solve and a nonzero cap alone do not prove the DAC is still at that solve.
        hw = self._run_ticketed_cli_locked("strobe", intent="one_shot_gate_readback")
        level = run.solved_level
        self._check_once_locked(run)
        output = hw["output"]
        return bool(
            _cli_result_ok_clean(hw) and hw["session"] == run.session and _matches_once_solve(run, output)
            and _status_field(output, "strobe").startswith("*** LIVE ***")
            and re.fullmatch(r"up \(state RUNNING\)\s+fault none\s+pi PRESENT", _status_field(output, "rail"))
            and re.fullmatch(r"SIO output, driven 0, pad 0\s+-> U5 pulse limiter armed", _status_field(output, "GPIO27"))
            and _status_field(output, "A7").startswith("GPIO12 ready LED on SIO")
            and re.fullmatch(r"idle\b.*\bGPIO25 SIO, pad 0", _status_field(output, "engine"))
            and re.fullmatch(rf"level {level} of \d+ \([0-9.]+ %\)\s+hw compare {level}\s+GPIO28 PWM",
                             _status_field(output, "gate DAC"))
        )

    def _wait_for_camera_release_locked(self) -> bool:
        """Called by lease handover or idle poweroff with one level of _uart_lock held.

        Reserve the handover, but do not hold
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
            with self._request_lock(peer, op) as snapshot:
                if snapshot is not None:
                    return {"ok": True, "data": snapshot}
                if self._camera_handover_pending:
                    current = self.leases.exclusive_lease
                    is_lm_owner = (current is not None and current.kind == LeaseKind.SHOT_SESSION
                                   and current.owner.same_connection(peer))
                    is_teardown = (op in ("disarm_shot", "release_lease") or
                                   (op == "set_cameras_ready" and params.get("ready") is False))
                    if not (is_lm_owner and is_teardown):
                        raise LeaseError("HANDOVER_IN_PROGRESS", "Waiting for LM exit and camera release")
                run = self._live_once
                if run and run.phase != "ended" and self._clock_ms() >= run.deadline_ms:
                    self._end_once_locked()
                if op == "register_live_once":
                    return self._register_once_locked(peer, params)
                if op == "confirm_live_once":
                    self.leases.authorize(peer, LeaseKind.SUPERVISED_CAL)
                    if (not run or run.phase != "confirm" or params.get("confirm_one_shot") is not True
                            or params.get("request_id") != run.request_id or self.leases.exclusive_lease is not run.camera):
                        raise LeaseError("CONFIRMATION_REQUIRED", "Confirm the current pending shot only")
                    self._check_once_locked(run)
                    status = self._poll_status_locked()
                    if status["stale"] or status["fault_code"] or status["power_state"] != "RUNNING":
                        self._end_once_locked()
                        raise LeaseError("BOARD_NOT_READY", "No fresh, healthy board status")
                    self._check_once_locked(run)
                    self._once_phase_locked(run, "approved", 30)
                    return {"ok": True, "data": {"approved": True}}
                if op == "handover_live_once":
                    lease = self.leases.exclusive_lease
                    if (not run or run.phase != "calibrating" or not lease or lease.kind != LeaseKind.SUPERVISED_CAL
                            or lease.lease_id != params.get("lease_id") or not lease.owner.same_connection(peer)
                            or not run.solved_level):
                        raise LeaseError("HANDOVER_REFUSED", "A verified solve on this supervised connection is required")
                    self._check_once_locked(run)
                    status = self._poll_status_locked()
                    if status["stale"] or status["fault_code"] or status["power_state"] != "RUNNING":
                        self._end_once_locked()
                        raise LeaseError("BOARD_NOT_READY", "No fresh, healthy board status")
                    evidence = self._run_ticketed_cli_locked("strobe live", intent="handover_live_once")
                    self._check_once_locked(run)
                    if not self._once_evidence_locked(run, evidence):
                        self._end_once_locked()
                        raise LeaseError("HANDOVER_REFUSED", "Current LIVE evidence does not match the supervised solve")
                    self._invalidate_live_attestation_locked()
                    self.leases.return_supervised_lease(peer, run.camera)
                    # The durable LIVE teardown obligation follows the original camera
                    # connection. An ambiguous web response cannot authorize an arm.
                    self._once_phase_locked(run, "confirm", 30)
                    return {"ok": True, "data": {"awaiting_confirmation": True}}
                if op == "handover_live_session":
                    self.leases.authorize(peer, LeaseKind.SUPERVISED_CAL)
                    if run:
                        raise LeaseError("LEASE_BUSY", "Stop the one-shot session before starting continuous LIVE")
                    if params.get("confirm_continuous_live") is not True:
                        raise LeaseError("CONFIRMATION_REQUIRED", "confirm_continuous_live=true is required")
                    lease = self.leases.exclusive_lease
                    if (
                        lease is None
                        or lease.kind != LeaseKind.SUPERVISED_CAL
                        or lease.lease_id != params.get("lease_id")
                        or not lease.owner.same_connection(peer)
                        or self.leases.reconcile_required
                        or self.leases.shot_armed
                        or self.leases.armed_live
                        or not self._supervised_live_dirty
                        or self._live_applied_beam_duty_pct != self._beam_duty_pct
                    ):
                        raise LeaseError("HANDOVER_REFUSED", "Verified supervised LIVE solve matching beam duty required")
                    status = self._poll_status_locked(force_fresh=True)
                    if status["stale"] or status["fault_code"] != 0 or status["power_state"] != "RUNNING":
                        raise LeaseError("BOARD_NOT_READY", "Fresh, fault-free RUNNING board required")
                    cli_res = self._run_ticketed_cli_locked("strobe live", intent="handover_live_session")
                    parsed = parse_strobe_live_status(cli_res["output"])
                    if _cli_result_ok_clean(cli_res):
                        self._record_strobe_cal_locked(parsed)
                    if not (_cli_result_ok_clean(cli_res) and parsed["ready_for_live_shot"]):
                        raise LeaseError("HANDOVER_REFUSED", "Board did not report LIVE ready_for_live_shot")
                    # Preserve _reconcile_latch_live_uncertain=True and _live_applied_beam_duty_pct
                    # so SHOT_SESSION owns mandatory teardown until LM exits or disconnects.
                    self._fresh_live_attestation_valid = True
                    self._live_attestation_epoch = self.leases.transport_epoch
                    self._live_attestation_ms = self._clock_ms()
                    self._supervised_live_dirty = False
                    self.leases.release(lease.lease_id, peer, supervised_live_dirty=False)
                    self._start_live_session_timer_locked()
                    return {
                        "ok": True,
                        "data": {
                            "live_session_armed": True,
                            "beam_duty_pct": self._live_applied_beam_duty_pct,
                            "proven_level": parsed["proven_level"],
                            "session_cap_level": parsed["session_cap_level"],
                            "start_timeout_sec": self._live_session_start_timeout_s,
                        },
                    }
                if op == "reuse_live_session":
                    self.leases.authorize(peer, LeaseKind.SUPERVISED_CAL)
                    if run:
                        raise LeaseError("LEASE_BUSY", "Stop the one-shot session before starting continuous LIVE")
                    if params.get("confirm_continuous_live") is not True:
                        raise LeaseError("CONFIRMATION_REQUIRED", "confirm_continuous_live=true is required")
                    raw_target_a = params.get("target_amps")
                    if isinstance(raw_target_a, bool) or raw_target_a is None:
                        raise LeaseError("INVALID_PARAMS", "target_amps must be a number in [2.0, 9.0]")
                    try:
                        target_a = float(raw_target_a)
                    except (TypeError, ValueError) as exc:
                        raise LeaseError("INVALID_PARAMS", "target_amps must be a number in [2.0, 9.0]") from exc
                    if not math.isfinite(target_a) or not (2.0 <= target_a <= 9.0):
                        raise LeaseError("INVALID_PARAMS", "target_amps must be within [2.0, 9.0] A")
                    raw_tol = params.get("tolerance_amps", 0.05)
                    if isinstance(raw_tol, bool):
                        raise LeaseError("INVALID_PARAMS", "tolerance_amps must be numeric")
                    try:
                        tol_a = float(raw_tol)
                    except (TypeError, ValueError) as exc:
                        raise LeaseError("INVALID_PARAMS", "tolerance_amps must be numeric") from exc
                    if not math.isfinite(tol_a) or not (0.0 <= tol_a <= 0.05):
                        raise LeaseError("INVALID_PARAMS", "tolerance_amps must be within [0.0, 0.05] A")
                    req_roi_h = params.get("roi_height")
                    if "roi_height" in params and req_roi_h is not None:
                        try:
                            recommended_piv_period_us_for_roi_height(req_roi_h)
                        except ValueError as exc:
                            raise LeaseError("INVALID_PARAMS", str(exc)) from exc
                    req_piv = params.get("piv_period_us")
                    if "piv_period_us" in params and req_piv is not None and (
                        type(req_piv) is not int or not (PIV_PERIOD_MIN_US <= req_piv <= PIV_PERIOD_MAX_US)
                    ):
                        raise LeaseError("INVALID_PARAMS", f"piv_period_us must be integer {PIV_PERIOD_MIN_US}..{PIV_PERIOD_MAX_US} us")
                    req_bp = self._beam_path_mm if self._beam_path_mm is not None else BEAM_PATH_DEFAULT_MM
                    if "beam_path_mm" in params and params["beam_path_mm"] is not None:
                        raw_bp = params["beam_path_mm"]
                        if isinstance(raw_bp, bool):
                            raise LeaseError("INVALID_PARAMS", "beam_path_mm must be finite 0.01..1000.0")
                        try:
                            req_bp = float(raw_bp)
                        except (TypeError, ValueError, OverflowError) as exc:
                            raise LeaseError("INVALID_PARAMS", "beam_path_mm must be finite 0.01..1000.0") from exc
                        if not math.isfinite(req_bp) or not (BEAM_PATH_MIN_MM <= req_bp <= BEAM_PATH_MAX_MM):
                            raise LeaseError("INVALID_PARAMS", "beam_path_mm must be finite 0.01..1000.0")
                        req_bp = round(req_bp, 2)
                    if (
                        self.leases.exclusive_lease is not None
                        or self.leases.reconcile_required
                        or self.leases.shot_armed
                        or self.leases.armed_live
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Idle, fault-free, unreconciled-clear board required")
                    if not self._capabilities.live_strobe_attestation:
                        raise LeaseError("CAPABILITY_UNAVAILABLE", "Live detected-shot readiness requires firmware 1.63+")
                    status = self._poll_status_locked(force_fresh=True)
                    if not self._is_mcu_idle_for_timing_sync_locked(status):
                        raise LeaseError("BOARD_NOT_READY", "Idle, fault-free RUNNING board required")
                    cli_res = self._run_ticketed_cli_locked("strobe live", intent="reuse_live_session_check")
                    parsed = parse_strobe_live_status(cli_res["output"])
                    if not _cli_result_ok_clean(cli_res) or not (
                        parsed["live_armed"] or re.search(r"^\s*live\s*:\s*OFF\b", cli_res["output"], re.MULTILINE)
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Could not verify fresh strobe live state")
                    self._record_strobe_cal_locked(parsed)
                    if not parsed["ready_for_live_shot"]:
                        return {
                            "ok": True,
                            "data": {
                                "reused": False,
                                "live_armed": parsed["live_armed"],
                                "reason": "not_live_ready",
                                "parsed": parsed,
                            },
                        }
                    if not parsed["confirm_ok"] or parsed["cal_target_a"] is None:
                        return {
                            "ok": True,
                            "data": {
                                "reused": False,
                                "live_armed": True,
                                "reason": "cal_not_confirmed",
                                "parsed": parsed,
                            },
                        }
                    if abs(parsed["cal_target_a"] - target_a) > tol_a + 1e-9:
                        return {
                            "ok": True,
                            "data": {
                                "reused": False,
                                "live_armed": True,
                                "reason": f"target_amps_mismatch ({parsed['cal_target_a']:.2f} A vs {target_a:.2f} A)",
                                "parsed": parsed,
                            },
                        }
                    # A RAM solve outlives gate changes. Check the actual setpoint and
                    # configured duty (permille, not the currently-dark applied PWM).
                    sup = status.get("sup_status") or {}
                    if (sup.get("strobe_gate_cmd") != parsed["cal_level"]
                            or sup.get("strobe_gate_hw") != parsed["cal_level"]
                            or not 0 < parsed["cal_level"] <= min(parsed["proven_level"], parsed["session_cap_level"])):
                        return {"ok": True, "data": {"reused": False, "live_armed": True, "reason": "gate_unverified"}}
                    if (sup.get("beam_cfg_duty_pm") != 10 * self._beam_duty_pct
                            or self._live_applied_beam_duty_pct not in (None, self._beam_duty_pct)):
                        return {
                            "ok": True,
                            "data": {
                                "reused": False,
                                "live_armed": True,
                                "reason": "beam_duty_changed_or_unverified",
                                "parsed": parsed,
                            },
                        }
                    if not self._capabilities.shot_mic_telemetry or not self._capabilities.multi_frame_shots:
                        raise LeaseError("CAPABILITY_UNAVAILABLE", "Cannot verify LIVE optical timing")
                    cfg_res = self._run_ticketed_cli_locked("shot cfg", intent="reuse_live_session_path_check")
                    if req_bp is not None:
                        m_path = re.search(r"\bpath=([0-9]+(?:\.[0-9]+)?)\s*mm\b", cfg_res["output"]) if _cli_result_ok_clean(cfg_res) else None
                        mcu_path = float(m_path.group(1)) if m_path else None
                        if mcu_path != req_bp:
                            return {
                                "ok": True,
                                "data": {
                                    "reused": False,
                                    "live_armed": True,
                                    "reason": f"beam_path_changed ({mcu_path} mm vs {req_bp:.2f} mm)",
                                    "parsed": parsed,
                                },
                            }
                    if not _cli_result_ok_clean(cfg_res) or not re.search(r"^shot cfg\s*:.*\bmode=\w+", cfg_res["output"], re.MULTILINE):
                        raise LeaseError("PILOT_UNVERIFIED", "Cannot verify LIVE shot pattern mode")
                    self._observe_live_trigger_mode_locked(cfg_res["output"])
                    if self._pattern_mode == "short" and re.search(r"\bmode=lut\b", cfg_res["output"]):
                        return {
                            "ok": True,
                            "data": {
                                "reused": False,
                                "live_armed": True,
                                "reason": "pattern_mode_lut_requires_short_sync",
                                "parsed": parsed,
                            },
                        }
                    req_exp_mode = params.get("exposure_mode", self._exposure_mode)
                    if not isinstance(req_exp_mode, str) or req_exp_mode not in EXPOSURE_MODES:
                        raise LeaseError("INVALID_PARAMS", "exposure_mode must be 'indoor' or 'outdoor'")
                    req_out_hold = params.get("outdoor_hold_us", self._outdoor_hold_us)
                    if type(req_out_hold) is not int or not (OUTDOOR_HOLD_MIN_US <= req_out_hold <= OUTDOOR_HOLD_MAX_US):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"outdoor_hold_us must be integer {OUTDOOR_HOLD_MIN_US}..{OUTDOOR_HOLD_MAX_US}",
                        )
                    req_out_h0 = params.get("outdoor_max_hold0_us", self._outdoor_max_hold0_us)
                    if type(req_out_h0) is not int or not (OUTDOOR_MAX_HOLD0_MIN_US <= req_out_h0 <= OUTDOOR_MAX_HOLD0_MAX_US):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"outdoor_max_hold0_us must be integer {OUTDOOR_MAX_HOLD0_MIN_US}..{OUTDOOR_MAX_HOLD0_MAX_US}",
                        )
                    timing_changed = False
                    if req_roi_h is not None:
                        self._roi_height = req_roi_h
                    if "piv_period_us" in params and self._piv_period_us != req_piv:
                        self._piv_period_us = req_piv
                        timing_changed = True
                    if req_bp is not None and self._beam_path_mm != req_bp:
                        self._beam_path_mm = req_bp
                        timing_changed = True
                    if timing_changed:
                        self._save_session_timing_locked()
                    piv_sync_res = self._sync_piv_period_if_idle_locked(status, fail_closed=True)
                    if not piv_sync_res.get("synced"):
                        raise LeaseError("PILOT_UNVERIFIED", "LIVE PIV sync not verified")
                    exp_sync_res = self._apply_exposure_mode_to_mcu_locked(
                        req_exp_mode, req_out_hold, req_out_h0,
                        cur_piv_output=piv_sync_res["output"], fail_closed=True,
                    )
                    if (
                        self._exposure_mode != req_exp_mode
                        or self._outdoor_hold_us != req_out_hold
                        or self._outdoor_max_hold0_us != req_out_h0
                    ):
                        self._exposure_mode = req_exp_mode
                        self._outdoor_hold_us = req_out_hold
                        self._outdoor_max_hold0_us = req_out_h0
                        self._save_session_timing_locked()
                    # Record durable live teardown obligation so SHOT_SESSION owns disarm on exit.
                    self._write_reconcile_latch_locked(
                        "Reused valid in-RAM live strobe calibration for continuous LIVE session",
                        live_uncertain=True,
                    )
                    self._fresh_live_attestation_valid = True
                    self._live_applied_beam_duty_pct = self._beam_duty_pct
                    self._live_attestation_epoch = self.leases.transport_epoch
                    self._live_attestation_ms = self._clock_ms()
                    self._supervised_live_dirty = False
                    self._start_live_session_timer_locked()
                    return {
                        "ok": True,
                        "data": {
                            "reused": True,
                            "live_session_armed": True,
                            "beam_duty_pct": self._live_applied_beam_duty_pct,
                            "proven_level": parsed["proven_level"],
                            "session_cap_level": parsed["session_cap_level"],
                            "piv_period_us": self._effective_piv_period_us(),
                            "piv_sync": piv_sync_res,
                            "exposure_sync": exp_sync_res,
                            "beam_path_mm": req_bp if req_bp is not None else self._beam_path_mm,
                            "start_timeout_sec": self._live_session_start_timeout_s,
                            "cal": {
                                "solved": True,
                                "confirm_ok": True,
                                "target_amps": parsed["cal_target_a"],
                                "level": parsed["cal_level"] if parsed["cal_level"] is not None else parsed["proven_level"],
                                "gate_percent": parsed["cal_gate_percent"],
                                "confirm_mean_amps": parsed["cal_confirm_mean_a"],
                                "session_cap_level": parsed["session_cap_level"],
                            },
                            "staircase": [],
                        },
                    }
                if op == "sync_optical_timing":
                    if peer.role not in (PeerRole.WEB, PeerRole.CAM, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for sync_optical_timing")
                    if run:
                        raise LeaseError("LEASE_BUSY", "Stop the one-shot session before changing board timing")
                    roi_height = self._roi_height
                    piv = self._piv_period_us
                    bp = self._beam_path_mm
                    if "roi_height" in params and params["roi_height"] is not None:
                        try:
                            recommended_piv_period_us_for_roi_height(params["roi_height"])
                        except ValueError as exc:
                            raise LeaseError("INVALID_PARAMS", str(exc)) from exc
                        roi_height = params["roi_height"]
                    if "piv_period_us" in params:
                        raw_piv = params["piv_period_us"]
                        if raw_piv is not None and (
                            type(raw_piv) is not int or not (PIV_PERIOD_MIN_US <= raw_piv <= PIV_PERIOD_MAX_US)
                        ):
                            raise LeaseError(
                                "INVALID_PARAMS",
                                f"piv_period_us must be None or integer {PIV_PERIOD_MIN_US}..{PIV_PERIOD_MAX_US} us",
                            )
                        piv = raw_piv
                    if "beam_path_mm" in params:
                        raw_bp = params["beam_path_mm"]
                        if raw_bp is None:
                            bp = None
                        else:
                            if isinstance(raw_bp, bool):
                                raise LeaseError("INVALID_PARAMS", "beam_path_mm must be finite 0.01..1000.0")
                            try:
                                bp_f = float(raw_bp)
                            except (TypeError, ValueError, OverflowError) as exc:
                                raise LeaseError("INVALID_PARAMS", "beam_path_mm must be finite 0.01..1000.0") from exc
                            if not math.isfinite(bp_f) or not (BEAM_PATH_MIN_MM <= bp_f <= BEAM_PATH_MAX_MM):
                                raise LeaseError("INVALID_PARAMS", "beam_path_mm must be finite 0.01..1000.0")
                            bp = round(bp_f, 2)
                    exp_mode = self._exposure_mode
                    out_hold = self._outdoor_hold_us
                    out_h0 = self._outdoor_max_hold0_us
                    if "exposure_mode" in params and params["exposure_mode"] is not None:
                        raw_exp = params["exposure_mode"]
                        if not isinstance(raw_exp, str) or raw_exp not in EXPOSURE_MODES:
                            raise LeaseError("INVALID_PARAMS", "exposure_mode must be 'indoor' or 'outdoor'")
                        exp_mode = raw_exp
                    if "outdoor_hold_us" in params and params["outdoor_hold_us"] is not None:
                        raw_hold = params["outdoor_hold_us"]
                        if type(raw_hold) is not int or not (OUTDOOR_HOLD_MIN_US <= raw_hold <= OUTDOOR_HOLD_MAX_US):
                            raise LeaseError(
                                "INVALID_PARAMS",
                                f"outdoor_hold_us must be integer {OUTDOOR_HOLD_MIN_US}..{OUTDOOR_HOLD_MAX_US}",
                            )
                        out_hold = raw_hold
                    if "outdoor_max_hold0_us" in params and params["outdoor_max_hold0_us"] is not None:
                        raw_h0 = params["outdoor_max_hold0_us"]
                        if type(raw_h0) is not int or not (OUTDOOR_MAX_HOLD0_MIN_US <= raw_h0 <= OUTDOOR_MAX_HOLD0_MAX_US):
                            raise LeaseError(
                                "INVALID_PARAMS",
                                f"outdoor_max_hold0_us must be integer {OUTDOOR_MAX_HOLD0_MIN_US}..{OUTDOOR_MAX_HOLD0_MAX_US}",
                            )
                        out_h0 = raw_h0
                    apply_now = params.get("apply_now", True) is not False
                    if not apply_now and any(params.get(k) is not None for k in (
                        "exposure_mode", "outdoor_hold_us", "outdoor_max_hold0_us"
                    )):
                        raise LeaseError("INVALID_PARAMS", "Exposure settings require apply_now=true and MCU verification")
                    self._roi_height, self._piv_period_us, self._beam_path_mm = roi_height, piv, bp
                    self._save_session_timing_locked()
                    piv_sync_res = None
                    pattern_mode_sync_res = None
                    exposure_sync_res = None
                    bp_sync_res = None
                    if apply_now:
                        status = self._poll_status_locked(force_fresh=True)
                        if self._is_mcu_idle_for_timing_sync_locked(status) and not self._live_session_pending:
                            piv_sync_res = self._sync_piv_period_if_idle_locked(status, fail_closed=True)
                            if piv_sync_res.get("synced"):
                                exposure_sync_res = self._apply_exposure_mode_to_mcu_locked(
                                    exp_mode,
                                    out_hold,
                                    out_h0,
                                    cur_piv_output=piv_sync_res["output"],
                                    fail_closed=True,
                                )
                                if (
                                    self._exposure_mode != exp_mode
                                    or self._outdoor_hold_us != out_hold
                                    or self._outdoor_max_hold0_us != out_h0
                                ):
                                    self._exposure_mode = exp_mode
                                    self._outdoor_hold_us = out_hold
                                    self._outdoor_max_hold0_us = out_h0
                                    self._save_session_timing_locked()
                                pattern_mode_sync_res = self._sync_pattern_mode_if_idle_locked(
                                    status, fail_closed=True
                                )
                            if self._beam_path_mm is not None and "beam_path_mm" in params:
                                bp_sync_res = self._sync_beam_path_if_idle_locked(status, fail_closed=True)
                    return {
                        "ok": True,
                        "data": {
                            "roi_height": self._roi_height,
                            "piv_period_us": self._piv_period_us,
                            "effective_piv_period_us": self._effective_piv_period_us(),
                            "beam_path_mm": self._beam_path_mm,
                            "pattern_mode": self._pattern_mode,
                            "piv_sync": piv_sync_res,
                            "pattern_mode_sync": pattern_mode_sync_res,
                            "exposure_sync": exposure_sync_res,
                            "beam_path_sync": bp_sync_res,
                        },
                    }
                if op == "set_exposure_mode":
                    if peer.role not in (PeerRole.WEB, PeerRole.CAM, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for set_exposure_mode")
                    if run:
                        raise LeaseError("LEASE_BUSY", "Stop the one-shot session before changing exposure mode")
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    cur_lease = self.leases.exclusive_lease
                    if (
                        cur_lease is not None
                        and cur_lease.kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE)
                        and not cur_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_BUSY", f"Board busy under {cur_lease.kind.value} lease")
                    if self.leases.shot_armed or self.leases.armed_live or self._v174_sup_active or self._v174_sup_dirty:
                        raise LeaseError("BOARD_NOT_READY", "MCU shot must be IDLE before changing exposure mode")

                    raw_mode = params.get("exposure_mode", self._exposure_mode)
                    if not isinstance(raw_mode, str) or raw_mode not in EXPOSURE_MODES:
                        raise LeaseError("INVALID_PARAMS", "exposure_mode must be 'indoor' or 'outdoor'")
                    raw_hold = params.get("outdoor_hold_us", self._outdoor_hold_us)
                    if type(raw_hold) is not int or not (OUTDOOR_HOLD_MIN_US <= raw_hold <= OUTDOOR_HOLD_MAX_US):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"outdoor_hold_us must be integer {OUTDOOR_HOLD_MIN_US}..{OUTDOOR_HOLD_MAX_US}",
                        )
                    raw_h0 = params.get("outdoor_max_hold0_us", self._outdoor_max_hold0_us)
                    if type(raw_h0) is not int or not (OUTDOOR_MAX_HOLD0_MIN_US <= raw_h0 <= OUTDOOR_MAX_HOLD0_MAX_US):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"outdoor_max_hold0_us must be integer {OUTDOOR_MAX_HOLD0_MIN_US}..{OUTDOOR_MAX_HOLD0_MAX_US}",
                        )
                    raw_gain = params.get("shot_gain", self._shot_gain)
                    if type(raw_gain) is not int or raw_gain not in SHOT_GAIN_ALLOWED:
                        raise LeaseError("INVALID_PARAMS", "shot_gain must be integer 4 or 8")

                    status = self._poll_status_locked(force_fresh=True)
                    if (
                        not status.get("reachable")
                        or status.get("stale")
                        or status.get("power_state") != "RUNNING"
                        or status.get("fault_code", -1) != 0
                        or self.leases.reconcile_required
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Fresh, fault-free RUNNING board required")
                    # Allowed while strobe live is armed as long as MCU shot sequencer is IDLE.
                    if self._capabilities.ticketed_cli and self._capabilities.detected_dry_pass_arm:
                        shot_chk = self._run_ticketed_cli_locked("shot", intent="set_exposure_mode_check_idle")
                        if not _cli_result_ok_clean(shot_chk) or not re.search(
                            r"^shot state\s*:\s*IDLE\b", shot_chk["output"], re.MULTILINE
                        ):
                            raise LeaseError(
                                "BOARD_NOT_READY",
                                f"MCU shot must be IDLE before changing exposure mode ({shot_chk['output'].strip() or 'busy'})",
                            )
                    apply_res = self._apply_exposure_mode_to_mcu_locked(
                        raw_mode,
                        raw_hold,
                        raw_h0,
                        fail_closed=True,
                    )
                    self._exposure_mode = raw_mode
                    self._outdoor_hold_us = raw_hold
                    self._outdoor_max_hold0_us = raw_h0
                    self._shot_gain = raw_gain
                    self._save_session_timing_locked()
                    return {
                        "ok": True,
                        "data": {
                            "exposure_mode": self._exposure_mode,
                            "outdoor_hold_us": self._outdoor_hold_us,
                            "outdoor_max_hold0_us": self._outdoor_max_hold0_us,
                            "shot_gain": self._shot_gain,
                            "supports_outdoor_shutter": bool(self._supports_outdoor_shutter),
                            "skipped": bool(apply_res.get("skipped", False)),
                            "changed": bool(apply_res.get("changed", False)),
                            "output": apply_res.get("output", ""),
                        },
                    }
                if op == "set_live_trigger_mode":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Caller must hold active SHOT_SESSION lease")
                    if run:
                        raise LeaseError("LEASE_BUSY", "Cannot change live trigger mode during LIVE once")
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if self.leases.shot_armed or self.leases.armed_live:
                        raise LeaseError("BOARD_NOT_READY", "Disarm shot before switching live trigger mode")
                    mode = params.get("mode")
                    if not isinstance(mode, str) or mode not in LIVE_TRIGGER_MODES:
                        raise LeaseError("INVALID_PARAMS", "mode must be 'optical_short' or 'mic_putter'")
                    status = self._poll_status_locked(force_fresh=True)
                    if (
                        not status.get("reachable")
                        or status.get("stale")
                        or status.get("power_state") != "RUNNING"
                        or status.get("fault_code", -1) != 0
                        or self.leases.reconcile_required
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Fresh, fault-free RUNNING board required")
                    if mode == "mic_putter":
                        if not self._capabilities.mic_only_beam_off:
                            raise LeaseError(
                                "CAPABILITY_UNAVAILABLE",
                                "mic_putter trigger mode requires FW 1.74+ (CAP_F_MIC_ONLY_BEAM_OFF)",
                            )
                    else:
                        if not self._capabilities.shot_mic_telemetry:
                            raise LeaseError(
                                "CAPABILITY_UNAVAILABLE",
                                "optical_short trigger mode requires FW 1.72+",
                            )
                    shot_chk = self._run_ticketed_cli_locked("shot", intent="set_live_trigger_mode_check_idle")
                    if not _cli_result_ok_clean(shot_chk) or not re.search(
                        r"^shot state\s*:\s*IDLE\b", shot_chk["output"], re.MULTILINE
                    ):
                        raise LeaseError(
                            "BOARD_NOT_READY",
                            f"MCU shot must be IDLE before switching live trigger mode ({shot_chk['output'].strip() or 'busy'})",
                        )
                    if mode == "mic_putter":
                        res = self._run_ticketed_cli_locked(
                            "shot mic only putter", intent="set_live_trigger_mode_putter"
                        )
                        if not _cli_result_ok_clean(res) or not re.search(
                            r"^shot mic updated \(runtime-only\):\s*only\(putter,beam=off\)",
                            res["output"],
                            re.MULTILINE,
                        ):
                            raise LeaseError(
                                "TRIGGER_MODE_UNVERIFIED",
                                res["output"].strip() or "MCU refused 'shot mic only putter'",
                            )
                    else:
                        res = self._run_ticketed_cli_locked(
                            "shot mic log", intent="set_live_trigger_mode_optical"
                        )
                        if not _cli_result_ok_clean(res) or not re.search(
                            r"^shot mic updated \(runtime-only\):\s*log\b",
                            res["output"],
                            re.MULTILINE,
                        ):
                            raise LeaseError(
                                "TRIGGER_MODE_UNVERIFIED",
                                res["output"].strip() or "MCU refused 'shot mic log'",
                            )
                    self._live_trigger_mode = mode
                    return {
                        "ok": True,
                        "data": {
                            "mode": mode,
                            "beam_off": (mode == "mic_putter"),
                            "cli_ident": res["ident"],
                            "output": res["output"],
                        },
                    }
                if op == "fire_shot_probe":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Caller must hold active SHOT_SESSION lease")
                    if run:
                        raise LeaseError("LEASE_BUSY", "Cannot fire shot probe during LIVE once")
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if self.leases.shot_armed or self.leases.armed_live:
                        raise LeaseError("BOARD_NOT_READY", "MCU shot must be IDLE before firing shot probe")
                    width_us = params.get("width_us", SHOT_PROBE_DEFAULT_WIDTH_US)
                    if type(width_us) is not int or not (SHOT_PROBE_MIN_WIDTH_US <= width_us <= SHOT_PROBE_MAX_WIDTH_US):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"width_us must be integer {SHOT_PROBE_MIN_WIDTH_US}..{SHOT_PROBE_MAX_WIDTH_US}",
                        )
                    self._ensure_link_locked()
                    if not (
                        self._capabilities.live_strobe_attestation
                        and self._capabilities.binary_shot_report
                        and self._capabilities.ticketed_cli
                    ):
                        raise LeaseError("CAPABILITY_UNAVAILABLE", "shot probe requires LIVE-capable Protocol 5 firmware")
                    if not self._cameras_ready or self._cameras_ready_owner is None or not self._cameras_ready_owner.same_connection(peer):
                        raise LeaseError("CAMERAS_NOT_READY", "Cameras must report ready before firing shot probe")
                    st_fresh = self._poll_status_locked(force_fresh=True)
                    if (
                        not st_fresh["reachable"]
                        or st_fresh["stale"]
                        or st_fresh["fault_code"] != 0
                        or st_fresh["power_state"] != "RUNNING"
                        or self.leases.reconcile_required
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Fresh, fault-free RUNNING board required for shot probe")
                    if not (
                        self._is_live_attestation_fresh_locked(self._clock_ms())
                        and st_fresh["gates"]["can_arm_live"]
                    ):
                        raise LeaseError(
                            "LIVE_NOT_ATTESTED",
                            "fire_shot_probe requires fresh live strobe attestation",
                        )
                    shot_chk = self._run_ticketed_cli_locked("shot", intent="fire_shot_probe_check_idle")
                    if not _cli_result_ok_clean(shot_chk) or not re.search(
                        r"^shot state\s*:\s*IDLE\b", shot_chk["output"], re.MULTILINE
                    ):
                        raise LeaseError(
                            "BOARD_NOT_READY",
                            f"MCU shot must be IDLE before firing shot probe ({shot_chk['output'].strip() or 'busy'})",
                        )
                    probe_start_ns = [time.monotonic_ns()]

                    def _mark_probe_send(_sess: int, _tkt: int) -> None:
                        probe_start_ns[0] = time.monotonic_ns()

                    cli_res = self._run_ticketed_cli_locked(
                        f"shot probe {width_us}",
                        intent="fire_shot_probe",
                        pre_send_hook=_mark_probe_send,
                    )
                    out_text = str(cli_res.get("output", ""))
                    # Firmware appends the remaining wait to shot_probe_err_text(),
                    # which already contains "(min 1500 ms interval)".
                    m_rl = re.fullmatch(
                        r"REFUSED: probe rate-limited(?: \(min \d+ ms interval\))? \(wait (\d+) ms\)\.",
                        out_text.strip(),
                    )
                    if (m_rl and cli_res["complete"] and cli_res["outcome"] == "done"
                            and cli_res["status"] == 0
                            and not cli_res["flags"] & (pitrac_link.F_STOPPED | pitrac_link.F_CANCELLED)):
                        return {
                            "ok": False,
                            "error": "RATE_LIMITED",
                            "wait_ms": int(m_rl.group(1)),
                            "message": out_text.strip(),
                        }
                    if not _cli_result_ok_clean(cli_res) or out_text.strip() != "shot probe accepted; poll shot-last for the result.":
                        raise LeaseError(
                            "PROBE_FAILED",
                            out_text.strip() or f"MCU refused 'shot probe {width_us}' (outcome={cli_res['outcome']})",
                        )
                    self.leases.armed_generation += 1
                    return {
                        "ok": True,
                        "data": {
                            "generation": self.leases.armed_generation,
                            "arm_ack_monotonic_ns": probe_start_ns[0],
                            "probe_ack_monotonic_ns": time.monotonic_ns(),
                            "width_us": width_us,
                            "cli_ident": cli_res["ident"],
                            "output": out_text,
                        },
                    }
                if op == "disarm_live_session":
                    if peer.role not in (PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Only pitrac-web or board may disarm pending live session")
                    if self.leases.exclusive_lease is not None:
                        raise LeaseError("LEASE_BUSY", "Stop the active lease owner to disarm LIVE")
                    # No cached obligation does not mean DRY: the operator may have
                    # armed via the bench CLI before daemon startup.
                    if not (self._reconcile_latch_live_uncertain or self._supervised_live_dirty
                            or self._fresh_live_attestation_valid or self._live_session_pending
                            or self.leases.reconcile_required or self.leases.shot_armed):
                        check = self._run_ticketed_cli_locked("strobe live", intent="check_already_off")
                        if (_cli_result_ok_clean(check) and not _RE_LIVE_ARMED.search(check["output"])
                                and re.search(r"^\s*live\s*:\s*OFF\b", check["output"], re.MULTILINE)):
                            self._record_strobe_cal_locked(parse_strobe_live_status(check["output"]))
                            return {"ok": True, "data": {"disarmed": True, "already_idle": True}}
                    ok = self._disarm_supervised_cal_and_verify_locked()
                    if not ok or self.leases.reconcile_required or self._supervised_live_dirty:
                        raise LeaseError("DISARM_VERIFY_FAILED", "Could not verify LIVE strobe OFF")
                    return {"ok": True, "data": {"disarmed": True}}
                if run and op in ("set_beam_duty", "trigger_dry_test", "configure_optical_pilot", "configure_mic_only", "run_diagnostic"):
                    raise LeaseError("LEASE_BUSY", "Stop the one-shot session before changing board settings")
                if run and op in ("reconcile", "disarm_shot", "disarm_live_for_sleep", "set_cameras_ready"):
                    if op == "set_cameras_ready" and params.get("ready") is not False:
                        raise LeaseError("LEASE_BUSY", "Camera readiness is bound to the original one-shot owner")
                    if op == "reconcile":
                        if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                            raise LeaseError("PERMISSION_DENIED", "Unauthorized peer")
                    elif not run.camera.owner.same_connection(peer):
                        raise LeaseError("LEASE_REQUIRED", "Not the reserved camera owner")
                    verified_off = self._end_once_locked(
                        reverify_if_ended=(op != "set_cameras_ready"),
                        verify_hardware_if_ended=(op in ("disarm_shot", "disarm_live_for_sleep", "reconcile")),
                    )
                    if op in ("disarm_shot", "disarm_live_for_sleep"):
                        if not verified_off:
                            raise LeaseError("DISARM_VERIFY_FAILED", self.leases.reconcile_reason or "LIVE OFF unverified")
                        return {"ok": True, "data": {"disarmed": True, "live_off": True, "verified": True}}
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
                    if self._capabilities.shot_ext_evidence and int(rep.get("seq", 0)) > 0:
                        try:
                            ext = link.shot_ext()
                            if (
                                int(ext.get("shot_seq", -1)) == int(rep["seq"])
                                and int(ext.get("t_ms", -1)) == int(rep["t_ms"])
                                and self._capabilities.boot_session_id is not None
                                and int(ext.get("boot_session_id", -1)) == int(self._capabilities.boot_session_id)
                                and int(ext.get("n_pulses_programmed", -1)) == len(rep["pulses"])
                            ):
                                rep["shot_ext"] = ext
                            else:
                                rep["shot_ext_join_error"] = (
                                    f"LINK_SHOT_EXT correlation mismatch "
                                    f"(ext seq={ext.get('shot_seq')} t_ms={ext.get('t_ms')} "
                                    f"boot={ext.get('boot_session_id')} n={ext.get('n_pulses_programmed')}; "
                                    f"report seq={rep.get('seq')} t_ms={rep.get('t_ms')} "
                                    f"boot={self._capabilities.boot_session_id} n={len(rep['pulses'])})"
                                )
                        except pitrac_link.LinkError as exc:
                            rep["shot_ext_join_error"] = str(exc)
                    if self._capabilities.multi_frame_shots and int(rep.get("seq", 0)) > 0:
                        try:
                            sf = link.shot_frames()
                            pfi_list = sf.get("pulse_frame_idx")
                            if pfi_list is None:
                                pfi_list = sf.get("pulse_frame_indices", [])
                            if (
                                int(sf.get("seq", -1)) == int(rep["seq"])
                                and self._capabilities.boot_session_id is not None
                                and int(sf.get("boot_session_id", -1)) == int(self._capabilities.boot_session_id)
                                and int(sf.get("n_pulses", -1)) == len(rep["pulses"])
                                and len(pfi_list) == len(rep["pulses"])
                            ):
                                rep["shot_frames"] = sf
                                rep["frame_count"] = int(sf["frame_count"])
                                rep["strobe_frames"] = int(sf["strobe_frames"])
                                rep["bg_frame_index"] = sf["bg_frame_index"]
                                for idx, p in enumerate(rep["pulses"]):
                                    p["frame_index"] = int(pfi_list[idx])
                            else:
                                rep["shot_frames_join_error"] = (
                                    f"LINK_SHOT_FRAMES correlation mismatch "
                                    f"(frames seq={sf.get('seq')} boot={sf.get('boot_session_id')} "
                                    f"n={sf.get('n_pulses')}; "
                                    f"report seq={rep.get('seq')} boot={self._capabilities.boot_session_id} "
                                    f"n={len(rep['pulses'])})"
                                )
                        except pitrac_link.LinkError as exc:
                            rep["shot_frames_join_error"] = str(exc)
                    elif not self._capabilities.multi_frame_shots:
                        rep["frame_count"] = 1
                        rep["strobe_frames"] = 1
                        rep["bg_frame_index"] = None
                        for p in rep["pulses"]:
                            p["frame_index"] = 0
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

                if op == "get_shot_ext":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for get_shot_ext")
                    link = self._ensure_link_locked()
                    if not self._capabilities.shot_ext_evidence:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Extended shot evidence (LINK_SHOT_EXT 0x0A) requires Firmware 1.74+",
                        )
                    return {"ok": True, "data": link.shot_ext()}

                if op == "get_shot_frames":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for get_shot_frames")
                    link = self._ensure_link_locked()
                    if not self._capabilities.multi_frame_shots:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Multi-frame shot metadata (LINK_SHOT_FRAMES 0x0B) requires Firmware 1.80+",
                        )
                    return {"ok": True, "data": link.shot_frames()}

                if op == "get_sup_status":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for get_sup_status")
                    link = self._ensure_link_locked()
                    if not self._capabilities.supervised_oneshot_v174:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Supervised status (LINK_SUP_STATUS 0x08) requires Firmware 1.74+",
                        )
                    if (
                        self.leases.exclusive_lease is not None
                        and self.leases.exclusive_lease.kind == LeaseKind.OTA_UPDATE
                        and not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_BUSY", "Supervised status unavailable during foreign OTA_UPDATE lease")
                    st = link.sup_status()
                    return {
                        "ok": True,
                        "data": {
                            **st,
                            "observed_monotonic_ms": self._clock_ms(),
                            "fresh": True,
                        },
                    }

                if op == "sup_begin":
                    lease = self.leases.exclusive_lease
                    if (
                        lease is None
                        or lease.kind not in (LeaseKind.SHOT_SESSION, LeaseKind.SUPERVISED_CAL)
                        or not lease.owner.same_connection(peer)
                    ):
                        raise LeaseError(
                            "LEASE_REQUIRED",
                            "Caller must hold active SHOT_SESSION or SUPERVISED_CAL lease for sup_begin",
                        )
                    self.leases.authorize(peer, lease.kind)
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if (
                        self._live_once
                        or self._v174_sup_active
                        or self._v174_sup_dirty
                        or self.leases.shot_armed
                        or self.leases.armed_live
                        or self._supervised_live_dirty
                        or self._reconcile_latch_live_uncertain
                        or self._dry_beam_owned
                        or self.journal.unresolved_records()
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Idle, reconciled board required before 1.74 sup_begin")
                    link = self._ensure_link_locked()
                    if not self._capabilities.supervised_oneshot_v174:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Supervised one-shot control (LINK_SUP_CTL 0x09) requires Firmware 1.74+",
                        )
                    sup_kind = params.get("sup_kind")
                    if type(sup_kind) is not int or sup_kind not in (SUP_KIND_DRY_ONCE, SUP_KIND_LIVE_ONCE):
                        raise LeaseError("INVALID_PARAMS", "sup_kind must be 1 (DRY_ONCE) or 2 (LIVE_ONCE)")
                    req_trigger_mode = params.get("req_trigger_mode")
                    if type(req_trigger_mode) is not int or not (0 <= req_trigger_mode <= 3):
                        raise LeaseError("INVALID_PARAMS", "req_trigger_mode must be integer 0..3")
                    if req_trigger_mode == TRIG_MODE_MIC_ONLY and not self._capabilities.mic_only_beam_off:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Genuine beam-off MIC_ONLY requires Firmware 1.74+ CAP_F_MIC_ONLY_BEAM_OFF",
                        )
                    req_mic_pat = params.get("req_mic_pat", 0xFF)
                    if type(req_mic_pat) is not int or not ((0 <= req_mic_pat <= 6) or req_mic_pat == 0xFF):
                        raise LeaseError("INVALID_PARAMS", "req_mic_pat must be 0..6 or 255 (0xFF)")
                    req_flags = params.get("req_flags", 0)
                    if type(req_flags) is not int or req_flags != 0:
                        raise LeaseError("INVALID_PARAMS", "req_flags must be 0")
                    limits = self._capabilities.v174_limits or {}
                    lease_min = int(limits.get("lease_min_ms", 1000))
                    lease_max = int(limits.get("lease_max_ms", 15000))
                    cal_max = int(limits.get("cal_max_ms", 20000))
                    confirm_max = int(limits.get("confirm_max_ms", 30000))
                    ttl_max = int(limits.get("ttl_max_ms", 60000))
                    owner_lease_ms = params.get("owner_lease_ms", 5000)
                    if type(owner_lease_ms) is not int or not (lease_min <= owner_lease_ms <= lease_max):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"owner_lease_ms must be integer within {lease_min}..{lease_max}",
                        )
                    default_cal = 0 if sup_kind == SUP_KIND_DRY_ONCE else min(20000, cal_max)
                    cal_timeout_ms = params.get("cal_timeout_ms", default_cal)
                    if sup_kind == SUP_KIND_DRY_ONCE:
                        if type(cal_timeout_ms) is not int or cal_timeout_ms != 0:
                            raise LeaseError("INVALID_PARAMS", "DRY_ONCE requires cal_timeout_ms == 0")
                    elif type(cal_timeout_ms) is not int or not (2000 <= cal_timeout_ms <= cal_max):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"LIVE_ONCE cal_timeout_ms must be integer within 2000..{cal_max}",
                        )
                    confirm_timeout_ms = params.get("confirm_timeout_ms", 15000)
                    if type(confirm_timeout_ms) is not int or not (2000 <= confirm_timeout_ms <= confirm_max):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"confirm_timeout_ms must be integer within 2000..{confirm_max}",
                        )
                    session_ttl_ms = params.get("session_ttl_ms", 45000)
                    if (
                        type(session_ttl_ms) is not int
                        or not (2000 <= session_ttl_ms <= ttl_max)
                        or owner_lease_ms > session_ttl_ms
                    ):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            f"session_ttl_ms must be within max(owner_lease_ms, 2000)..{ttl_max}",
                        )
                    exp_boot = self._capabilities.boot_session_id
                    if exp_boot is None or exp_boot <= 0:
                        raise LeaseError("CAPABILITY_UNAVAILABLE", "Board boot_session_id missing from LINK_CAPS")
                    req_boot = params.get("boot_session_id", exp_boot)
                    if type(req_boot) is not int:
                        raise LeaseError("INVALID_PARAMS", "boot_session_id must be integer")
                    if req_boot != exp_boot:
                        raise LeaseError(
                            "BOOT_SESSION_MISMATCH",
                            f"Requested boot_session_id={req_boot} != current {exp_boot}",
                        )
                    self._v174_sup_dirty = True
                    self._write_reconcile_latch_locked(
                        f"Firmware 1.74 supervised session (kind={sup_kind}) pending",
                        live_uncertain=(sup_kind == SUP_KIND_LIVE_ONCE),
                    )
                    resp = link.sup_begin(
                        sup_kind,
                        req_trigger_mode,
                        exp_boot,
                        owner_lease_ms=owner_lease_ms,
                        cal_timeout_ms=cal_timeout_ms,
                        confirm_timeout_ms=confirm_timeout_ms,
                        session_ttl_ms=session_ttl_ms,
                        req_mic_pat=req_mic_pat,
                        req_flags=req_flags,
                    )
                    if int(resp["status"]) != 0:
                        if resp.get("safe_off_proven") is True and resp.get("sup_state_name") in ("IDLE", "TERMINAL"):
                            self._v174_sup_dirty = False
                            self._clear_v174_latch_if_clean_locked()
                        return {
                            "ok": False,
                            "error": resp["status_name"],
                            "message": f"SUP_OP_BEGIN refused: {resp['status_name']}",
                            "data": resp,
                        }
                    self._v174_sup_active = True
                    self._v174_sup_dirty = True
                    self._v174_sup_owner = peer
                    self._v174_sup_session_id = int(resp["sup_session_id"])
                    self._v174_sup_boot_id = int(resp["boot_session_id"])
                    self._v174_sup_kind = sup_kind
                    return {"ok": True, "data": resp}

                if op == "sup_cal_done":
                    link = self._ensure_link_locked()
                    if not self._capabilities.supervised_oneshot_v174:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "SUP_OP_CAL_DONE requires Firmware 1.74+",
                        )
                    if (
                        not self._v174_sup_active
                        or self._v174_sup_owner is None
                        or not self._v174_sup_owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Only active 1.74 supervised owner may call sup_cal_done")
                    b_id = params.get("boot_session_id", self._v174_sup_boot_id)
                    s_id = params.get("sup_session_id", self._v174_sup_session_id)
                    if type(b_id) is not int or type(s_id) is not int:
                        raise LeaseError("INVALID_PARAMS", "boot_session_id and sup_session_id must be integers")
                    if b_id != self._v174_sup_boot_id:
                        raise LeaseError("BOOT_SESSION_MISMATCH", "boot_session_id mismatch")
                    if s_id != self._v174_sup_session_id:
                        raise LeaseError("SUP_E_SESSION_MISMATCH", "sup_session_id mismatch")
                    resp = link.sup_cal_done(b_id, s_id)
                    if int(resp["status"]) != 0:
                        return {
                            "ok": False,
                            "error": resp["status_name"],
                            "message": f"SUP_OP_CAL_DONE refused: {resp['status_name']}",
                            "data": resp,
                        }
                    return {"ok": True, "data": resp}

                if op == "sup_confirm":
                    link = self._ensure_link_locked()
                    if not self._capabilities.supervised_oneshot_v174:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "SUP_OP_CONFIRM requires Firmware 1.74+",
                        )
                    if (
                        not self._v174_sup_active
                        or self._v174_sup_owner is None
                        or not self._v174_sup_owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Only active 1.74 supervised owner may call sup_confirm")
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if params.get("confirm_one_shot") is not True:
                        raise LeaseError("CONFIRMATION_REQUIRED", "confirm_one_shot=true required")
                    b_id = params.get("boot_session_id", self._v174_sup_boot_id)
                    s_id = params.get("sup_session_id", self._v174_sup_session_id)
                    req_live = params.get("req_live")
                    req_trigger_mode = params.get("req_trigger_mode")
                    auth_nonce = params.get("auth_nonce")
                    expected_beam_duty_pm = params.get("expected_beam_duty_pm")
                    req_pattern_mode = params.get("req_pattern_mode", 0xFF)
                    req_mic_pat = params.get("req_mic_pat", 0xFF)
                    if (
                        type(b_id) is not int
                        or type(s_id) is not int
                        or type(req_live) is not int
                        or req_live not in (0, 1)
                        or type(req_trigger_mode) is not int
                        or not (0 <= req_trigger_mode <= 3)
                        or type(auth_nonce) is not int
                        or auth_nonce <= 0
                        or type(expected_beam_duty_pm) is not int
                        or not (0 <= expected_beam_duty_pm <= 250)
                        or type(req_pattern_mode) is not int
                        or not ((0 <= req_pattern_mode <= 4) or req_pattern_mode == 0xFF)
                        or type(req_mic_pat) is not int
                        or not ((0 <= req_mic_pat <= 6) or req_mic_pat == 0xFF)
                    ):
                        raise LeaseError("INVALID_PARAMS", "Invalid sup_confirm parameters")
                    if b_id != self._v174_sup_boot_id:
                        raise LeaseError("BOOT_SESSION_MISMATCH", "boot_session_id mismatch")
                    if s_id != self._v174_sup_session_id:
                        raise LeaseError("SUP_E_SESSION_MISMATCH", "sup_session_id mismatch")
                    if req_trigger_mode == TRIG_MODE_MIC_ONLY and not self._capabilities.mic_only_beam_off:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Genuine beam-off MIC_ONLY requires Firmware 1.74+ CAP_F_MIC_ONLY_BEAM_OFF",
                        )
                    if req_trigger_mode == TRIG_MODE_MIC_ONLY and expected_beam_duty_pm != 0:
                        raise LeaseError("INVALID_PARAMS", "MIC_ONLY requires expected_beam_duty_pm == 0")
                    self._v174_sup_dirty = True
                    self._write_reconcile_latch_locked(
                        f"Firmware 1.74 SUP_OP_CONFIRM (req_live={req_live}) armed/pending",
                        live_uncertain=(req_live == 1),
                    )
                    resp = link.sup_confirm(
                        req_trigger_mode,
                        req_live,
                        b_id,
                        s_id,
                        auth_nonce,
                        expected_beam_duty_pm,
                        req_pattern_mode=req_pattern_mode,
                        req_mic_pat=req_mic_pat,
                    )
                    if int(resp["status"]) != 0:
                        if resp.get("sup_state_name") == "TERMINAL" and resp.get("safe_off_proven") is True:
                            self._v174_sup_active = False
                        return {
                            "ok": False,
                            "error": resp["status_name"],
                            "message": f"SUP_OP_CONFIRM refused: {resp['status_name']}",
                            "data": resp,
                        }
                    return {"ok": True, "data": resp}

                if op == "sup_heartbeat":
                    link = self._ensure_link_locked()
                    if not self._capabilities.supervised_oneshot_v174:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "SUP_OP_HEARTBEAT requires Firmware 1.74+",
                        )
                    if (
                        not self._v174_sup_active
                        or self._v174_sup_owner is None
                        or not self._v174_sup_owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Only active 1.74 supervised owner may send sup_heartbeat")
                    b_id = params.get("boot_session_id", self._v174_sup_boot_id)
                    s_id = params.get("sup_session_id", self._v174_sup_session_id)
                    if type(b_id) is not int or type(s_id) is not int:
                        raise LeaseError("INVALID_PARAMS", "boot_session_id and sup_session_id must be integers")
                    if b_id != self._v174_sup_boot_id:
                        raise LeaseError("BOOT_SESSION_MISMATCH", "boot_session_id mismatch")
                    if s_id != self._v174_sup_session_id:
                        raise LeaseError("SUP_E_SESSION_MISMATCH", "sup_session_id mismatch")
                    resp = link.sup_heartbeat(b_id, s_id)
                    if int(resp["status"]) != 0:
                        return {
                            "ok": False,
                            "error": resp["status_name"],
                            "message": f"SUP_OP_HEARTBEAT refused: {resp['status_name']}",
                            "data": resp,
                        }
                    return {"ok": True, "data": resp}

                if op == "sup_cancel":
                    if peer.role not in (PeerRole.CAM, PeerRole.WEB, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for sup_cancel")
                    b_id = params.get("boot_session_id", 0)
                    s_id = params.get("sup_session_id", 0)
                    if type(b_id) is not int or b_id < 0 or type(s_id) is not int or s_id < 0:
                        raise LeaseError("INVALID_PARAMS", "boot_session_id and sup_session_id must be non-negative integers")
                    if self._link is not None and not self._capabilities.supervised_oneshot_v174:
                        raise LeaseError(
                            "CAPABILITY_UNAVAILABLE",
                            "Supervised cancel (SUP_OP_CANCEL 0x09) requires Firmware 1.74+",
                        )
                    safe_ok, resp, latest = self._cancel_v174_sup_and_verify_locked(
                        boot_session_id=b_id,
                        sup_session_id=s_id,
                        wildcard=(b_id == 0 and s_id == 0),
                    )
                    if resp is None:
                        if self._link is not None and not self._capabilities.supervised_oneshot_v174:
                            raise LeaseError(
                                "CAPABILITY_UNAVAILABLE",
                                "Supervised cancel (SUP_OP_CANCEL 0x09) requires Firmware 1.74+",
                            )
                        raise LeaseError(
                            "BOARD_UNAVAILABLE",
                            self.leases.reconcile_reason or "SUP_OP_CANCEL failed",
                        )
                    return {
                        "ok": safe_ok,
                        **({} if safe_ok else {
                            "error": "SAFE_OFF_UNVERIFIED",
                            "message": "Firmware did not prove SAFE_OFF_PROVEN after SUP_OP_CANCEL",
                        }),
                        "data": {
                            **resp,
                            "safe_off_verified": safe_ok,
                            "final_status": latest,
                        },
                    }

                if op == "verify_live_readiness":
                    if run:
                        self._check_once_locked(run)
                        if run.phase != "approved" or not run.camera.owner.same_connection(peer):
                            raise LeaseError("HANDOVER_PENDING", "Only the confirmed one-shot owner may attest")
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
                    if st_fresh["stale"] or st_fresh["fault_code"] != 0 or st_fresh["power_state"] != "RUNNING":
                        self._invalidate_live_attestation_locked()
                        if run:
                            self._end_once_locked()
                        return {
                            "ok": True,
                            "data": {
                                "attested": False,
                                "reason": f"Board not ready ({st_fresh['power_state']}, stale={st_fresh['stale']}, fault={st_fresh['fault']})",
                                "status": st_fresh,
                            },
                        }
                    cli_res = self._run_ticketed_cli_locked("strobe live", intent="verify_live_readiness")
                    parsed = parse_strobe_live_status(cli_res["output"])
                    if _cli_result_ok_clean(cli_res):
                        self._record_strobe_cal_locked(parsed)
                    ok_live = (
                        _cli_result_ok_clean(cli_res)
                        and parsed["ready_for_live_shot"]
                    )
                    if run:
                        self._check_once_locked(run)
                        ok_live = ok_live and self._once_evidence_locked(run, cli_res)
                        if not ok_live:
                            self._end_once_locked()
                    if ok_live:
                        self._fresh_live_attestation_valid = True
                        self._live_attestation_epoch = self.leases.transport_epoch
                        self._live_attestation_ms = self._clock_ms()
                    else:
                        self._invalidate_live_attestation_locked()
                        self._live_applied_beam_duty_pct = None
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
                    lending = "live_once_id" in params
                    if lending:
                        if (not run or run.phase != "waiting" or kind != LeaseKind.SUPERVISED_CAL
                                or params["live_once_id"] != run.request_id or params.get("require_camera_release")
                                or self.leases.exclusive_lease is not run.camera):
                            raise LeaseError("HANDOVER_REFUSED", "No matching waiting camera session")
                        self._check_once_locked(run)
                    elif run and kind != LeaseKind.MONITOR:
                        raise LeaseError("LEASE_BUSY", "Stop the one-shot session before switching owners")
                    if kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE) and self._live_session_pending:
                        raise LeaseError("LEASE_BUSY", "Stop pending LIVE handover before acquiring maintenance lease")
                    prev_kind = self.leases.exclusive_lease.kind if self.leases.exclusive_lease else None
                    lease = self.leases.acquire(
                        peer,
                        kind,
                        disarm_and_verify_fn=self._retire_shot_session_locked,
                        stop_lm_and_release_cameras_fn=self._wait_for_camera_release_locked,
                        require_camera_release=bool(params.get("require_camera_release", False)),
                    )
                    if lease.kind == LeaseKind.SHOT_SESSION:
                        if self._live_session_pending:
                            # Only handover_live_session / reuse_live_session set this
                            # after explicit continuous confirmation. A persisted LIVE
                            # mode or a new lease alone cannot authorize calibration.
                            self._continuous_live_lease_id = lease.lease_id
                        self._cancel_live_session_timer_locked()
                    if lease.kind in (LeaseKind.SUPERVISED_CAL, LeaseKind.OTA_UPDATE) and prev_kind != lease.kind:
                        self._workflow_gate = self._workflow_load = None
                    if lending and run:
                        self._once_phase_locked(run, "calibrating", 45)
                    elif prev_kind == LeaseKind.SHOT_SESSION and lease.kind not in (LeaseKind.SHOT_SESSION, LeaseKind.MONITOR):
                        self._cameras_ready = False
                        self._cameras_ready_owner = None
                    return {
                        "ok": True,
                        "data": {
                            "lease_id": lease.lease_id,
                            "kind": lease.kind.value,
                            "acquired_monotonic_ms": lease.acquired_monotonic_ms,
                            "live_once": lending,
                        },
                    }

                if op == "release_lease":
                    lease_id = str(params.get("lease_id", ""))
                    current = self.leases.exclusive_lease
                    release_once = bool(run and current and current.lease_id == lease_id
                                        and current.owner.same_connection(peer))
                    if release_once:
                        verified_off = self._end_once_locked()
                        if self._return_ended_camera_locked(peer, verified_off=verified_off):
                            return {"ok": True, "data": {"released": lease_id}}
                    if (
                        (self._v174_sup_active or self._v174_sup_dirty)
                        and current is not None
                        and current.lease_id == lease_id
                        and current.owner.same_connection(peer)
                    ):
                        b_id = self._v174_sup_boot_id
                        s_id = self._v174_sup_session_id
                        safe_ok, _, _ = self._cancel_v174_sup_and_verify_locked(
                            boot_session_id=b_id,
                            sup_session_id=s_id,
                            wildcard=(b_id == 0 and s_id == 0),
                        )
                        if not safe_ok:
                            self.leases.flag_reconcile_required(
                                "1.74 supervised SAFE_OFF_PROVEN unverified on release_lease"
                            )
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
                    if release_once:
                        self._live_once = None
                    if releasing_shot or release_once:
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
                    if run:
                        self._check_once_locked(run)
                        if (run.phase != "approved" or not run.camera.owner.same_connection(peer)
                                or not live or params.get("beam_duty_pct") != run.duty):
                            raise LeaseError("ARM_BLOCKED", "Single-shot arm not authorized or already consumed")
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
                    if (not st_fresh["reachable"] or st_fresh["stale"] or st_fresh["fault_code"] != 0
                            or st_fresh["power_state"] != "RUNNING" or self.leases.reconcile_required):
                        self._invalidate_live_attestation_locked()
                        if run:
                            self._end_once_locked()
                        raise LeaseError(
                            "BOARD_NOT_READY",
                            f"Fresh fault-free RUNNING status required before arming ({st_fresh['power_state']}) "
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
                    mic_only_beam_off_dry = False
                    mic_only_requested = False
                    explicit_duty = "beam_duty_pct" in params and params["beam_duty_pct"] is not None
                    eff_duty_pct = self._beam_duty_pct
                    if explicit_duty:
                        raw_duty = params["beam_duty_pct"]
                        if type(raw_duty) is not int:
                            raise LeaseError(
                                "INVALID_PARAMS",
                                "beam_duty_pct must be an integer within 2..25 (or 0 in mic_putter mode)",
                            )
                        if raw_duty == 0:
                            if self._live_trigger_mode != "mic_putter":
                                raise LeaseError(
                                    "INVALID_PARAMS",
                                    "beam_duty_pct=0 is only valid in mic_putter trigger mode",
                                )
                            if not self._capabilities.mic_only_beam_off:
                                raise LeaseError(
                                    "CAPABILITY_UNAVAILABLE",
                                    "beam_duty_pct=0 requires FW 1.74+ CAP_F_MIC_ONLY_BEAM_OFF",
                                )
                            eff_duty_pct = 0
                            enable_beam_for_dry = False
                            mic_only_beam_off_dry = (not live)
                            mic_only_requested = True
                        elif not (2 <= raw_duty <= 25):
                            raise LeaseError(
                                "INVALID_PARAMS",
                                "beam_duty_pct must be an integer within 2..25 (CR-12 operating limit)",
                            )
                        else:
                            eff_duty_pct = raw_duty
                    elif self._live_trigger_mode == "mic_putter" and self._capabilities.mic_only_beam_off:
                        enable_beam_for_dry = False
                        mic_only_beam_off_dry = (not live)
                        mic_only_requested = True
                        eff_duty_pct = 0
                    if mic_only_requested:
                        # An optical LIVE arm lights the beam *before* its ack. Never rely
                        # solely on the cached mode (e.g. after a USB runtime change).
                        cfg_res = self._run_ticketed_cli_locked("shot cfg", intent="verify_putter_before_arm")
                        if not _cli_result_ok_clean(cfg_res) or not re.search(
                            r"^shot cfg\s*:.*\bmic=only\(putter,beam=off\)(?:\s|$)", cfg_res["output"], re.MULTILINE
                        ):
                            raise LeaseError("TRIGGER_MODE_UNVERIFIED", "Beam-off putter mode not confirmed before arm")
                    if enable_beam_for_dry and self._capabilities.mic_only_beam_off:
                        cfg_res = self._run_ticketed_cli_locked("shot cfg", intent="arm_shot_check_mic_mode")
                        cfg_out = str(cfg_res.get("output", ""))
                        if not _cli_result_ok_clean(cfg_res) or not re.search(r"^shot cfg\s*:", cfg_out, re.MULTILINE):
                            raise LeaseError(
                                "READBACK_FAILED",
                                cfg_out.strip() or str(cfg_res.get("why") or "Failed to read shot cfg before dry arm"),
                            )
                        if re.search(r"\bmic=only\(", cfg_out):
                            enable_beam_for_dry = False
                            mic_only_beam_off_dry = True
                    if live and not mic_only_requested:
                        # Firmware blocks `beam duty` while `strobe live` is armed (cli.c).
                        # Never claim or arm an inconsistent/unverified LIVE beam duty.
                        if (explicit_duty or eff_duty_pct != 25) and self._live_applied_beam_duty_pct != eff_duty_pct:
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
                    if run:
                        self._check_once_locked(run)
                        if self.leases.last_ticket_session != run.session:
                            self._end_once_locked()
                            raise LeaseError("HANDOVER_REFUSED", "Controller session changed")
                        self._once_phase_locked(run, "consumed", 60)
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
                    mic_only_live_ack = bool(
                        live
                        and self._capabilities.mic_only_beam_off
                        and _MIC_ONLY_LIVE_ACK_RE.search(out_text)
                    )
                    if live and mic_only_requested and _cli_result_ok_clean(cli_res) and not mic_only_live_ack:
                        # Fail closed if MCU unexpectedly armed optical beam when beam-off mic_putter was requested.
                        if not self._disarm_and_verify_mcu_locked(force_cli_disarm=True):
                            self.leases.flag_reconcile_required(
                                "mic_putter beam-off arm mismatch and disarm verification failed"
                            )
                        raise LeaseError(
                            "ARM_UNVERIFIED",
                            f"Expected beam-off mic_putter LIVE ack, got: {out_text.strip()!r}",
                        )
                    if run and (self._clock_ms() >= run.deadline_ms or not _cli_result_ok_clean(cli_res)
                                or cli_res["session"] != run.session
                                or not (
                                    mic_only_live_ack
                                    or re.search(rf"^shot SETTLING \(LIVE, .*gate level {run.solved_level},",
                                                 out_text, re.MULTILINE)
                                )):
                        self._end_once_locked()
                        raise LeaseError("ARM_UNVERIFIED", "Single-shot arm acknowledgement invalid; not retrying")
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
                    mic_only_active = mic_only_beam_off_dry or mic_only_live_ack
                    reported_duty = (
                        0
                        if mic_only_active
                        else (
                            self._live_applied_beam_duty_pct
                            if live
                            else (eff_duty_pct if enable_beam_for_dry else None)
                        )
                    )
                    duty_verified = (
                        True
                        if mic_only_active
                        else (
                            (self._live_applied_beam_duty_pct == eff_duty_pct)
                            if live
                            else bool(enable_beam_for_dry)
                        )
                    )
                    return {
                        "ok": True,
                        "data": {
                            "generation": self.leases.armed_generation,
                            "strobe_live": live,
                            "beam_duty_pct": reported_duty,
                            "requested_beam_duty_pct": eff_duty_pct,
                            "beam_duty_verified": duty_verified,
                            "mic_only_beam_off": mic_only_active,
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
                    if not ok or self.leases.reconcile_required or self._supervised_live_dirty or self.leases.shot_armed:
                        raise LeaseError("DISARM_VERIFY_FAILED", "Could not verify live strobe OFF and MCU idle for sleep")
                    return {"ok": True, "data": {"disarmed": True, "live_off": True, "verified": True}}

                if op == "rearm_live_from_sleep":
                    self.leases.authorize(peer, LeaseKind.SHOT_SESSION)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SHOT_SESSION
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "Caller must hold active SHOT_SESSION lease")
                    if run:
                        raise LeaseError("LEASE_BUSY", "Cannot warm-rearm continuous LIVE during LIVE once")
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if (
                        self.leases.shot_armed
                        or self.leases.armed_live
                        or self._supervised_live_dirty
                        or self._v174_sup_active
                        or self._v174_sup_dirty
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Idle, reconciled board required before rearm_live_from_sleep")
                    if not self._capabilities.live_strobe_attestation or not self._capabilities.ticketed_cli:
                        raise LeaseError("CAPABILITY_UNAVAILABLE", "Live warm re-arm requires Protocol 5 firmware 1.63+")

                    raw_target_a = params.get("target_amps")
                    if isinstance(raw_target_a, bool) or raw_target_a is None:
                        raise LeaseError("INVALID_PARAMS", "target_amps must be a finite number in [2.0, 9.0]")
                    try:
                        target_a = float(raw_target_a)
                    except (TypeError, ValueError) as exc:
                        raise LeaseError("INVALID_PARAMS", "target_amps must be a finite number in [2.0, 9.0]") from exc
                    if not math.isfinite(target_a) or not (2.0 <= target_a <= 9.0):
                        raise LeaseError("INVALID_PARAMS", "target_amps must be within [2.0, 9.0] A")
                    raw_duty = params.get("beam_duty_pct", self._beam_duty_pct)
                    if type(raw_duty) is not int or not (2 <= raw_duty <= 25):
                        raise LeaseError(
                            "INVALID_PARAMS",
                            "beam_duty_pct must be an integer within 2..25 (CR-12 operating limit)",
                        )
                    eff_duty_pct = raw_duty

                    status = self._poll_status_locked(force_fresh=True)
                    if (
                        not status.get("reachable")
                        or status.get("stale")
                        or status.get("power_state") != "RUNNING"
                        or status.get("fault_code", -1) != 0
                    ):
                        raise LeaseError("BOARD_NOT_READY", "Fresh, fault-free RUNNING board required for warm LIVE re-arm")
                    sup = status.get("sup_status") if isinstance(status.get("sup_status"), dict) else None
                    if sup is None or sup.get("safe_off_proven") is not True:
                        raise LeaseError("BOARD_NOT_READY", "safe_off_proven=true required before warm LIVE re-arm")
                    warm_ok, warm_reason = self._check_same_boot_warm_cal_locked(target_a, status, tol_a=0.1)
                    if not warm_ok:
                        raise LeaseError("WARM_CAL_UNAVAILABLE", f"Same-boot warm LIVE re-arm refused: {warm_reason}")
                    if self._continuous_live_lease_id != self.leases.exclusive_lease.lease_id:
                        raise LeaseError("CONFIRMATION_REQUIRED", "Start LM with continuous LIVE confirmation before wake re-arm")
                    target_a = float(f"{target_a:.1f}")

                    attempted_live_arm = False
                    try:
                        # 1. shot disarm
                        if not self._disarm_and_verify_mcu_locked(force_cli_disarm=True):
                            raise LeaseError("DISARM_VERIFY_FAILED", "Pre-rearm shot disarm verification failed")
                        # 2. beam off (verify affirmative "beam off")
                        r_beam = self._run_ticketed_cli_locked("beam off", intent="wake_rearm_beam_off")
                        if not _cli_result_ok_clean(r_beam) or r_beam["output"].strip().lower() != "beam off":
                            raise LeaseError(
                                "PRECHECK_FAILED",
                                f"beam off precheck failed: {r_beam['output'].strip()!r}",
                            )
                        # 3. adc 0 4096 quiescent baseline precheck
                        r_adc = self._run_ticketed_cli_locked("adc 0 4096", intent="wake_rearm_adc0")
                        adc_out = r_adc["output"].strip()
                        m_adc = re.fullmatch(
                            r"ch0 = ([0-9]{1,4})\s+\([0-9]+\.[0-9]+ V at pin, n=4096\)",
                            adc_out,
                        )
                        if not _cli_result_ok_clean(r_adc) or not m_adc or int(m_adc[1]) > 4095:
                            raise LeaseError(
                                "PRECHECK_FAILED",
                                f"adc 0 4096 baseline precheck failed: {adc_out!r}",
                            )
                        # Set operating beam duty BEFORE `strobe live on confirm` (cli.c locks `beam` once LIVE).
                        r_duty = self._run_ticketed_cli_locked(
                            f"beam duty {eff_duty_pct}",
                            intent="wake_rearm_beam_duty",
                        )
                        if not _cli_result_ok_clean(r_duty) or not re.fullmatch(
                            rf"duty <- {eff_duty_pct}\.00 %\s+\(level \d+ of \d+, on the pin\)",
                            r_duty["output"].strip(),
                        ):
                            raise LeaseError(
                                "PRECHECK_FAILED",
                                r_duty["output"].strip() or f"MCU refused 'beam duty {eff_duty_pct}'",
                            )
                        self._beam_duty_pct = eff_duty_pct
                        # 4. Durably record live obligation and mark attempted_live_arm BEFORE sending!
                        self._invalidate_live_attestation_locked()
                        self._write_reconcile_latch_locked(
                            "Wake warm LIVE re-arm attempted; live OFF not yet verified",
                            live_uncertain=True,
                        )
                        self._supervised_live_dirty = True
                        attempted_live_arm = True
                        r_arm = self._run_ticketed_cli_locked(
                            "strobe live on confirm",
                            intent="wake_rearm_live_on",
                        )
                        if (
                            not _cli_result_ok_clean(r_arm)
                            or not re.search(r"^LIVE: ARMED\. Gate 0;", r_arm["output"], re.MULTILINE)
                        ):
                            raise LeaseError(
                                "ARM_FAILED",
                                r_arm["output"].strip() or "strobe live on confirm refused",
                            )
                        # 5. strobe cal <target_amps:.1f> (FW 1.85 warm ramp ~2.4 s; FW 1.84 standard sweep)
                        r_cal = self._run_ticketed_cli_locked(
                            f"strobe cal {target_a:.1f}",
                            intent="wake_rearm_strobe_cal",
                        )
                        cal_out = r_cal["output"]
                        solved = re.search(r"^SOLVED: level (\d+) .* for (\d+\.\d+) A\.\s*$", cal_out, re.MULTILINE)
                        if (
                            not _cli_result_ok_clean(r_cal)
                            or not solved or float(solved[2]) != target_a
                            or "every pulse within 5 % -- PASS" not in cal_out
                            or any(
                                b in cal_out
                                for b in ("FAULT", "OVERCURRENT", "CLAMP", "REFUSED", "ERR:", "CAL FAILED", "do not trust")
                            )
                        ):
                            raise LeaseError("CAL_FAILED", cal_out.strip() or "strobe cal failed during wake re-arm")
                        # strobe_info() includes the 100 ms inter-pulse guard in
                        # "may fire". As on web handover, let confirmation settle.
                        self._sleep_fn(0.2)
                        # 6. Verify strobe live readback & attest fresh LIVE session state
                        r_live = self._run_ticketed_cli_locked("strobe live", intent="wake_rearm_verify_live")
                        if not _cli_result_ok_clean(r_live):
                            raise LeaseError("VERIFY_FAILED", r_live["output"].strip() or "strobe live readback failed")
                        parsed_live = parse_strobe_live_status(r_live["output"])
                        solved_level = parsed_live["cal_level"]
                        after = self._poll_status_locked(force_fresh=True)
                        actual = after.get("sup_status") or {}
                        if (
                            not parsed_live["ready_for_live_shot"]
                            or not parsed_live["confirm_ok"]
                            or type(solved_level) is not int
                            or not 0 < solved_level <= min(parsed_live["proven_level"], parsed_live["session_cap_level"])
                            or solved_level != int(solved[1])
                            or parsed_live["cal_target_a"] != target_a
                            or after["stale"] or after["fault_code"] != 0 or after["power_state"] != "RUNNING"
                            or actual.get("fault_code") != 0 or actual.get("boot_session_id") != sup["boot_session_id"]
                            or actual.get("strobe_gate_cmd") != solved_level or actual.get("strobe_gate_hw") != solved_level
                            or actual.get("beam_cfg_duty_pm") != 10 * eff_duty_pct
                            or self.leases.reconcile_required
                        ):
                            raise LeaseError(
                                "CAL_NOT_SOLVED",
                                "LIVE solve, gate, duty or same-boot readiness not verified",
                            )
                        recorded = self._record_strobe_cal_locked(parsed_live)
                        self._fresh_live_attestation_valid = True
                        self._live_attestation_epoch = self.leases.transport_epoch
                        self._live_attestation_ms = self._clock_ms()
                        self._live_applied_beam_duty_pct = eff_duty_pct
                        self._supervised_live_dirty = False
                        return {
                            "ok": True,
                            "data": {
                                "rearmed": True,
                                "beam_duty_pct": eff_duty_pct,
                                "baseline_adc0": adc_out,
                                "strobe_cal": recorded,
                            },
                        }
                    except Exception as exc:
                        if attempted_live_arm:
                            disarmed_ok = self._disarm_supervised_cal_and_verify_locked()
                            err_code = exc.code if isinstance(exc, LeaseError) else type(exc).__name__
                            err_msg = exc.message if isinstance(exc, LeaseError) else str(exc)
                            return {
                                "ok": False,
                                "error": err_code,
                                "message": err_msg,
                                "disarmed": bool(disarmed_ok and not self.leases.reconcile_required),
                            }
                        raise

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
                    if cur_after is not None:
                        raise LeaseError(
                            "LEASE_BUSY",
                            f"Cannot power off while {cur_after.kind.value} lease is active",
                        )
                    if self._capabilities.ticketed_cli:
                        ok_disarm = self._disarm_supervised_cal_and_verify_locked()
                        if (not ok_disarm or self.leases.reconcile_required
                                or self._supervised_live_dirty or self.leases.shot_armed):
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
                    if not ok or self.leases.reconcile_required or self._supervised_live_dirty:
                        self.leases.flag_reconcile_required("Explicit disarm_shot could not verify MCU idle")
                        raise LeaseError("DISARM_VERIFY_FAILED", "Could not verify MCU disarmed/idle")
                    return {"ok": True, "data": {"disarmed": True, "verified": True}}

                if op == "reconcile":
                    if peer.role not in (PeerRole.WEB, PeerRole.CAM, PeerRole.BOARD):
                        raise LeaseError("PERMISSION_DENIED", "Unauthorized peer for reconcile")
                    self._cancel_live_session_timer_locked()
                    link = self._ensure_link_locked()
                    if self._capabilities.ticketed_cli and self.journal.unresolved_records():
                        def _cancel_serial(session: int, ticket: int) -> Any:
                            try:
                                return link.cli_cancel(session, ticket)
                            except OSError as exc:
                                if isinstance(exc, (pitrac_link.LinkError, pitrac_link.WriteFailure)):
                                    raise
                                raise pitrac_link.LinkError(f"Serial error during cli_cancel: {exc}") from exc

                        with self._storage_io():
                            self.journal.reconcile_pending(_cancel_serial)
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
                    v174_ok = True
                    if self._capabilities.supervised_oneshot_v174:
                        v174_ok, _, _ = self._cancel_v174_sup_and_verify_locked(wildcard=True)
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
                    if not idle_ok or not v174_ok:
                        self.leases.flag_reconcile_required(
                            self.leases.reconcile_reason or "MCU disarm/idle verification failed"
                        )
                        self.leases.clear_reconcile(mcu_verified_idle=False, detail="reconcile RPC")
                    # Clear durable barriers BEFORE releasing the in-memory latch so a failed
                    # marker removal keeps reconcile_required raised.
                    if self.journal.corrupt_on_load:
                        with self._storage_io():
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

                if op == "read_idle_diagnostic":
                    return self._read_idle_diagnostic_locked(peer, params)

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

                if op in ("run_supervised_cli", "configure_optical_pilot", "configure_mic_only"):
                    self.leases.authorize(peer, LeaseKind.SUPERVISED_CAL)
                    if (
                        self.leases.exclusive_lease is None
                        or self.leases.exclusive_lease.kind != LeaseKind.SUPERVISED_CAL
                        or not self.leases.exclusive_lease.owner.same_connection(peer)
                    ):
                        raise LeaseError("LEASE_REQUIRED", "SUPERVISED_CAL lease required")
                    if op == "configure_optical_pilot":
                        return self._configure_optical_pilot_locked(params)
                    if op == "configure_mic_only":
                        return self._configure_mic_only_locked(params)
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
                        if run:
                            verified = self._end_once_locked(verify_hardware_if_ended=True)
                        else:
                            verified = (
                                self._disarm_supervised_cal_and_verify_locked()
                                and not self.leases.reconcile_required
                                and not self._supervised_live_dirty
                                and not self.leases.shot_armed
                            )
                        return {"ok": verified, "data": {"disarmed": verified},
                                **({} if verified else {"error": "DISARM_UNVERIFIED"})}
                    if self.leases.reconcile_required:
                        raise LeaseError("RECONCILE_REQUIRED", self.leases.reconcile_reason)
                    if run:
                        self._check_once_locked(run)
                        if run.phase != "calibrating" or run.solved_level:
                            raise LeaseError("HANDOVER_REFUSED", "One-shot calibration closed")
                    # Only the typed cockpit operations may cross the web/board boundary.
                    # Derive progression and load proof from MCU tickets, not caller telemetry.
                    gate = re.fullmatch(r"strobe gate ([0-9]{1,2})", cmd)
                    pulse = re.fullmatch(r"strobe pulse ([0-9]{1,2})", cmd)
                    solve = re.fullmatch(r"strobe cal ([2-9]\.[0-9])", cmd)
                    profile = re.fullmatch(r"strobe prof (?:driver|putter|(?:short|mixed) [0-9]{1,3}\.[0-9]|lut [0-9]{1,3}\.[0-9] (?:rh|lh))", cmd)
                    arm = cmd == "strobe live on confirm"
                    if run:
                        if not (arm or gate or solve or cmd in ("beam off", "adc 0 4096", "strobe pulse 20")):
                            raise LeaseError("FORBIDDEN_COMMAND", "Only one-shot calibration operations are allowed")
                        if arm:
                            if run.arm_attempted:
                                raise LeaseError("ARM_BLOCKED", "Calibration already attempted")
                            run.arm_attempted = True
                    if not (arm or gate or pulse or solve or profile or cmd in ALLOWED_DIAGNOSTIC_COMMANDS.values() or cmd == "beam off"):
                        raise LeaseError("FORBIDDEN_COMMAND", "Not a supported supervised workflow operation")
                    if gate:
                        level = int(gate[1])
                        if (self._workflow_gate is None or level > 42 or
                            not ((self._workflow_gate == -3 and level == 0) or
                                 (1 <= (level - self._workflow_gate) <= 3 and
                                  not (self._workflow_gate < 30 < level) and
                                  self._workflow_load is not None and
                                  (self._workflow_gate < 30 or self._workflow_load >= 0.1)))):
                            raise LeaseError("STAIRCASE_STOPPED", "A verified preceding step is required")
                    if pulse and (self._workflow_gate is None or self._workflow_gate < 0 or not 10 <= int(pulse[1]) <= 80 or
                                  (int(pulse[1]) != 20 and not 0.5 <= (self._workflow_load or 0) <= 6.0)):
                        raise LeaseError("STAIRCASE_STOPPED", "A verified gate and load are required")
                    if solve:
                        solve_a = float(solve[1])
                        warm_allowed = False
                        if params.get("warm_rearm") is True and not run and self._workflow_gate == -3:
                            warm_status = self._poll_status_locked(force_fresh=True)
                            warm_allowed, _ = self._check_same_boot_warm_cal_locked(solve_a, warm_status, tol_a=0.1)
                        if (not warm_allowed and (self._workflow_load or 0) < 0.1) or solve_a > 9.0:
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
                        # right before entering live mode at the configured operating duty.
                        duty_res = self._run_ticketed_cli_locked(
                            f"beam duty {self._beam_duty_pct}",
                            intent="supervised_pre_live_beam_duty",
                        )
                        if not _cli_result_ok_clean(duty_res):
                            raise LeaseError(
                                "BOARD_REFUSED",
                                duty_res["output"].strip() or f"MCU refused 'beam duty {self._beam_duty_pct}' before live arm",
                            )
                        if run and (duty_res["session"] != run.session or not re.search(
                                rf"^duty <- {run.duty}\.00 %\s+\(level \d+ of \d+, on the pin\)", duty_res["output"], re.MULTILINE)):
                            raise LeaseError("BEAM_DUTY_MISMATCH", "Missing supervised beam duty acknowledgement")
                    if not _is_readonly_cli_command(cmd):
                        self._invalidate_live_attestation_locked()
                    res = self._run_ticketed_cli_locked(cmd, intent=intent)
                    if cmd == "beam off" and not _cli_result_ok_clean(res):
                        raise LeaseError("DISARM_VERIFY_FAILED", res["why"] or "Beam OFF unverified")
                    if run:
                        self._check_once_locked(run)
                        if res["session"] != run.session or not _cli_result_ok_clean(res):
                            self._end_once_locked()
                            raise LeaseError("HANDOVER_REFUSED", "Incomplete or out-of-session calibration ticket")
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
                        elif solve and run:
                            output = res["output"]
                            solved = re.search(r"^SOLVED: level (\d+) .* for (\d+\.\d+) A\.$", output, re.MULTILINE)
                            mean = re.search(r"^\s*confirmation mean (\d+\.\d+) A .*over [1-9]\d* pulses: "
                                             r"every pulse within 5 % -- PASS", output, re.MULTILINE)
                            cap = re.search(r"^\s*Session cap: level (\d+) ", output, re.MULTILINE)
                            if (not solved or not cap or not mean or float(solved[2]) != float(solve[1])
                                    or not 0 < int(solved[1]) <= int(cap[1])
                                    or abs(float(mean[1]) - float(solve[1])) > 0.05 * float(solve[1])
                                    or f"Gate left at level {solved[1]}." not in output
                                    or "CAL FAILED" in output or "do not trust" in output):
                                self._end_once_locked()
                                raise LeaseError("CAL_NOT_SOLVED", "Missing affirmative solve, confirmation or cap")
                            run.solved_level, run.cap = int(solved[1]), int(cap[1])
                            run.target_amps, run.confirm_mean = float(solved[2]), float(mean[1])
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
            return {"ok": False, "error": type(exc).__name__, "message": str(exc)}
        except Exception as exc:
            return {"ok": False, "error": type(exc).__name__, "message": str(exc)}

    def on_client_disconnect(self, peer: PeerIdentity) -> None:
        with self._uart_lock:
            run = self._live_once
            current = self.leases.exclusive_lease
            if run and (run.camera.owner.same_connection(peer) or (current and current.owner.same_connection(peer))):
                verified_off = self._end_once_locked()
                if current and current.owner.same_connection(peer) and not self._return_ended_camera_locked(peer, verified_off=verified_off):
                    self._live_once = None
                    self._cameras_ready = False
                    self._cameras_ready_owner = None
            if self._cameras_ready_owner is not None and self._cameras_ready_owner.same_connection(peer):
                self._cameras_ready = False
                self._cameras_ready_owner = None
            if (self._v174_sup_active or self._v174_sup_dirty) and (
                (self._v174_sup_owner is not None and self._v174_sup_owner.same_connection(peer))
                or (current is not None and current.owner.same_connection(peer))
            ):
                b_id = self._v174_sup_boot_id
                s_id = self._v174_sup_session_id
                safe_ok, _, _ = self._cancel_v174_sup_and_verify_locked(
                    boot_session_id=b_id,
                    sup_session_id=s_id,
                    wildcard=(b_id == 0 and s_id == 0),
                )
                if not safe_ok:
                    self.leases.flag_reconcile_required(
                        f"1.74 supervised client conn={peer.conn_id} pid={peer.pid} died; SAFE_OFF_PROVEN unverified"
                    )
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

    roi_height = _read_roi_height_from_profile(profile_file)
    core = BoardDaemonCore(
        link_factory=lambda: pitrac_link.Link(pitrac_link.SerialPort(port_path)),
        state_dir=state_dir,
        allowed_ota_dirs=allowed_ota_dirs,
        stop_lm_fn=_stop_lm_and_verify_camera_release,
        poweroff_fn=pitrac_link.request_poweroff,
        read_system_ready_fn=_SystemReadyGpioReader().read,
        roi_height=roi_height,
    )
    try:
        startup = core.connect_and_reconcile()
        for field in ("piv_sync", "beam_path_sync"):
            sync = startup.get(field)
            if sync is not None and not sync.get("synced"):
                print(f"[pitrac-boardd] {field} unverified: {sync}", file=sys.stderr)
    except Exception as exc:
        print(f"[pitrac-boardd] startup reconciliation not verified: {exc}", file=sys.stderr)
    serve_unix_socket(core, socket_path=sock_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
