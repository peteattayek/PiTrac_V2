# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Least-privilege Board v4 native Mira220 camera & RAW12 calibration client.

Runs inside `pitrac-web` (which has ZERO video/i2c/gpio/sudo privileges).
All physical camera operations execute in `pitrac-camd` under `pitrac-cam`
over `/run/pitrac-camd/camd.sock` with kernel SO_PEERCRED and `/run/pitrac-camera/camera.lock`.
"""

from __future__ import annotations

import asyncio
import base64
from collections import deque
from contextlib import nullcontext
import datetime
import hashlib
import json
import math
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from pathlib import Path
from typing import Any, Callable, Deque, Dict, List, Optional, Sequence, Tuple

from guided_cal_coverage import GuidedStereoCoverageTracker
from v2_board_manager import _PULSE_GUARD_MARKERS, is_verified_disarm_response
from v2_calibration_importer import (
    CalibrationValidationError,
    _save_calibration_updates_atomic,
    _verify_stereo_mono_bindings,
    import_v2_stereo_through_config,
    is_v2_stereo_bound_to_active_mono,
    validate_v2_intrinsics_payload,
    validate_v2_stereo_payload,
)

DEFAULT_CAMD_SOCKET = "/run/pitrac-camd/camd.sock"
DEFAULT_CHARUCO_DIR = "/var/lib/pitrac/shots/charuco_v4"
DEFAULT_IMAGES_DIR = "/var/lib/pitrac/images"

_FRAME_INDEX_RE = re.compile(r"^frame_(\d+)\.raw12$")
DEFAULT_SHOTS_ROOT = "/var/lib/pitrac/shots"


def _sanitize_dataset_tag(raw: str, default: str = "sample") -> str:
    cleaned = re.sub(r"[^A-Za-z0-9_-]", "_", str(raw or ""))[:48]
    return cleaned or default


def _validate_safe_dataset_dir(
    dataset_dir: Optional[str],
    allowed_root: str = DEFAULT_SHOTS_ROOT,
    *,
    forbid_charuco: bool = False,
) -> Tuple[Optional[str], Optional[str]]:
    """Validate dataset_dir stays strictly under allowed_root with no traversal."""
    if dataset_dir is None or str(dataset_dir).strip() == "":
        return None, None
    norm_root = str(allowed_root).replace("\\", "/").rstrip("/")
    norm_dir = str(dataset_dir).strip().replace("\\", "/").rstrip("/")
    if not norm_dir.startswith(norm_root + "/"):
        return None, f"dataset_dir must be a safe subdirectory under {norm_root}/"
    rel = norm_dir[len(norm_root) + 1 :]
    parts = [p for p in rel.split("/") if p]
    if not parts or any(p in (".", "..") for p in parts):
        return None, f"dataset_dir contains invalid path traversal components: {dataset_dir}"
    if forbid_charuco and parts[0] == "charuco_v4":
        return None, "dataset_dir must not target the active ChArUco session directory (charuco_v4)"
    return norm_root + "/" + "/".join(parts), None


def _expected_shared_posix_gid(path: Path) -> Optional[int]:
    if os.name != "posix":
        return None
    try:
        import grp

        if str(path).startswith("/var/lib/pitrac/"):
            return grp.getgrnam("pitrac-web").gr_gid
    except (ImportError, KeyError):
        pass
    try:
        pst = path.parent.stat()
        if pst.st_mode & 0o2000:
            return pst.st_gid
    except OSError:
        pass
    return None


def _ensure_shared_posix_mode(path: Path, mode: int, *, is_dir: bool = False) -> None:
    """Apply and VERIFY shared-group POSIX permissions + group GID; raise PermissionError on mismatch."""
    if os.name != "posix":
        return
    exp_gid = _expected_shared_posix_gid(path)
    if exp_gid is not None:
        try:
            os.chown(path, -1, exp_gid)
        except PermissionError:
            pass
    try:
        os.chmod(path, mode)
    except PermissionError:
        # Allowed ONLY if owned by the peer service account AND already matches group + mode!
        pass
    st = path.stat()
    if exp_gid is not None and st.st_gid != exp_gid:
        raise PermissionError(
            f"Shared dataset path {path} belongs to gid={st.st_gid}, expected shared group gid={exp_gid}"
        )
    req_access = os.R_OK | os.W_OK | (os.X_OK if is_dir else 0)
    req_group_bits = 0o070 if is_dir else 0o060
    if not os.access(path, req_access) or (st.st_mode & req_group_bits) != req_group_bits:
        raise PermissionError(
            f"Shared dataset path {path} lacks required group-writable access "
            f"(mode={oct(st.st_mode & 0o7777)}, expected {'2775' if is_dir else '0664'})"
        )


def _validate_static_rig_snapshot(
    rig_snapshot: Optional[Dict[str, Any]],
) -> Tuple[Optional[Dict[str, Any]], Optional[str]]:
    """Validate cam0/cam1 mono intrinsics, stereo extrinsics, and stereo-to-mono revision bindings."""
    if not isinstance(rig_snapshot, dict):
        return None, "Active validated cam0/cam1/stereo rig calibration snapshot is required"
    raw_cam0 = rig_snapshot.get("cam0")
    raw_cam1 = rig_snapshot.get("cam1")
    raw_stereo = rig_snapshot.get("stereo")
    if not (isinstance(raw_cam0, dict) and isinstance(raw_cam1, dict) and isinstance(raw_stereo, dict)):
        return None, "Rig snapshot must contain validated cam0, cam1, and stereo calibration records"
    try:
        c0 = validate_v2_intrinsics_payload(raw_cam0, expected_camera_role="CAM0", preserve_revision=True)
        c1 = validate_v2_intrinsics_payload(raw_cam1, expected_camera_role="CAM1", preserve_revision=True)
        bindings = _verify_stereo_mono_bindings(raw_stereo, c0, c1, require_explicit_revisions=True)
        st = validate_v2_stereo_payload(raw_stereo)
        st.update(bindings)
        # Preserve stored imported_at so identical active calibrations hash deterministically
        # to one immutable rigs/rig_<sha256_16>.json rather than minting a new hash per shot.
        if isinstance(raw_stereo.get("imported_at"), str) and raw_stereo["imported_at"].strip():
            st["imported_at"] = raw_stereo["imported_at"]
        else:
            st["imported_at"] = ""
    except CalibrationValidationError as exc:
        return None, f"Rig snapshot failed calibration validation: {exc}"
    if not is_v2_stereo_bound_to_active_mono(c0, c1, st):
        return None, "Stereo calibration is not bound to both active validated mono revisions"
    if str(st.get("world_method") or "").strip().lower() == "cam0_pnp":
        return None, "Provisional cam0_pnp world registration is not eligible for static dataset admission"
    return {"schema_version": 1, "cam0": c0, "cam1": c1, "stereo": st}, None


def _verify_captured_camera_witnesses(
    validated_rig: Dict[str, Any],
    cam_data: Dict[str, Any],
) -> Optional[str]:
    """Verify captured CAM0/CAM1 physical i2c_bus and module_id match the calibrated witnesses."""
    for role in ("cam0", "cam1"):
        captured = cam_data.get(role)
        if not isinstance(captured, dict):
            return f"Missing captured {role} camera witness metadata from pitrac-camd"
        expected = (validated_rig.get(role) or {}).get("physical_witness") or {}
        exp_bus = expected.get("i2c_bus")
        exp_mod = str(expected.get("module_id") or "").strip()
        cap_bus = captured.get("i2c_bus")
        cap_mod = str(captured.get("module") or captured.get("module_id") or "").strip()
        if exp_bus is not None:
            if cap_bus is None or int(cap_bus) != int(exp_bus):
                return (
                    f"Captured {role} i2c_bus={cap_bus!r} does not match calibrated witness "
                    f"i2c_bus={exp_bus!r} (cameras swapped or altered)"
                )
        if exp_mod:
            if not cap_mod or cap_mod != exp_mod:
                return (
                    f"Captured {role} module={cap_mod!r} does not match calibrated witness "
                    f"module_id={exp_mod!r}"
                )
    return None


def _parse_server_flash_timing_calibration(
    cal: Optional[Dict[str, Any]],
) -> Tuple[Optional[Dict[str, Any]], Optional[str]]:
    """Validate server-configured measured optical timestamp calibration (NEVER caller-supplied).

    Required shape:
      {
        "verified": True,
        "driver_id": "<e.g. rp1-cfe+mira220-y12p>",
        "anchor": "exposure_start" | "exposure_end",
        "latency_min_ms": float >= 0.0,    # ts >= optical_anchor + latency_min_ms
        "latency_max_ms": float >= latency_min_ms,  # ts <= optical_anchor + latency_max_ms
      }
    """
    if not isinstance(cal, dict) or cal.get("verified") is not True:
        return None, (
            "Server-side measured flash_timing_calibration is not verified; run the two-exposure "
            "Step B0 sweep on the installed driver/mode and configure verified bounds before static admission"
        )
    anchor = str(cal.get("anchor") or "").strip().lower()
    if anchor not in ("exposure_start", "exposure_end"):
        return None, f"Invalid server flash_timing_calibration.anchor={anchor!r}"
    driver_id = str(cal.get("driver_id") or "").strip()
    if not driver_id:
        return None, "Server flash_timing_calibration requires non-empty driver_id"
    try:
        lat_min_ms = float(cal.get("latency_min_ms", 0.0))
        lat_max_ms = float(cal.get("latency_max_ms", 0.0))
    except (TypeError, ValueError):
        return None, "Server flash_timing_calibration latency bounds must be finite numbers"
    if (
        not math.isfinite(lat_min_ms)
        or not math.isfinite(lat_max_ms)
        or lat_min_ms < 0.0
        or lat_max_ms < lat_min_ms
        or lat_max_ms > 500.0
    ):
        return None, f"Invalid server flash_timing_calibration latency bounds [{lat_min_ms}, {lat_max_ms}] ms"
    return {
        "verified": True,
        "driver_id": driver_id,
        "anchor": anchor,
        "latency_min_ms": lat_min_ms,
        "latency_max_ms": lat_max_ms,
    }, None


def _verify_commanded_flash_window(
    flash_evidence: Dict[str, Any],
    cam_data: Dict[str, Any],
    exp_us: int,
    pulse_start_ns: int,
    pulse_end_ns: int,
    timing_cal: Optional[Dict[str, Any]],
) -> Tuple[bool, str, str, Dict[str, Any]]:
    """Verify the entire commanded pulse RPC bracket [pulse_start_ns, pulse_end_ns]
    lies strictly inside the CONSERVATIVE GUARANTEED-OPEN common optical exposure interval
    of BOTH cameras using ONLY server-side measured timing bounds.

    Let ts = optical_anchor + L, with measured L in [L_min, L_max]:
      - anchor == "exposure_end":
          SOE = ts - L - exp  in [ts - L_max - exp, ts - L_min - exp]
          EOE = ts - L        in [ts - L_max,       ts - L_min]
          Guaranteed-open inner interval = [ts - L_min - exp, ts - L_max]
      - anchor == "exposure_start":
          SOE = ts - L        in [ts - L_max,       ts - L_min]
          EOE = ts - L + exp  in [ts - L_max + exp, ts - L_min + exp]
          Guaranteed-open inner interval = [ts - L_min,       ts - L_max + exp]

    Fails closed (FLASH_TIMING_UNVERIFIED) whenever server timing_cal is unverified or
    the RPC bracket does not lie strictly inside [common_start, common_end].
    """
    if flash_evidence.get("ok") is not True:
        return (
            False,
            "FLASH_EVIDENCE_FAILED",
            f"Dual-camera flash illumination check failed: {flash_evidence}",
            flash_evidence,
        )

    cal_clean, cal_err = _parse_server_flash_timing_calibration(timing_cal)
    if cal_err is not None or cal_clean is None:
        return False, "FLASH_TIMING_UNVERIFIED", cal_err or "Unverified timing calibration", flash_evidence

    def _extract_ts(role: str) -> Optional[int]:
        raw = flash_evidence.get(f"{role}_timestamp_ns")
        if raw is None and isinstance(cam_data.get(role), dict):
            raw = cam_data[role].get("timestamp_ns")
        try:
            val = int(raw)
            return val if val > 0 else None
        except (TypeError, ValueError):
            return None

    ts0 = _extract_ts("cam0")
    ts1 = _extract_ts("cam1")
    if ts0 is None or ts1 is None:
        return (
            False,
            "FLASH_TIMING_UNVERIFIED",
            "Missing monotonic frame timestamps on CAM0/CAM1 flash frames",
            flash_evidence,
        )
    if pulse_start_ns <= 0 or pulse_end_ns < pulse_start_ns:
        return (
            False,
            "FLASH_TIMING_UNVERIFIED",
            "Missing or invalid commanded strobe pulse monotonic RPC bracket",
            flash_evidence,
        )

    exp_ns = int(exp_us) * 1000
    lat_min_ns = int(round(cal_clean["latency_min_ms"] * 1e6))
    lat_max_ns = int(round(cal_clean["latency_max_ms"] * 1e6))
    anchor = cal_clean["anchor"]

    if anchor == "exposure_start":
        exp0_start, exp0_end = ts0 - lat_min_ns, ts0 - lat_max_ns + exp_ns
        exp1_start, exp1_end = ts1 - lat_min_ns, ts1 - lat_max_ns + exp_ns
    else:  # "exposure_end"
        exp0_start, exp0_end = ts0 - lat_min_ns - exp_ns, ts0 - lat_max_ns
        exp1_start, exp1_end = ts1 - lat_min_ns - exp_ns, ts1 - lat_max_ns

    common_start = max(exp0_start, exp1_start)
    common_end = min(exp0_end, exp1_end)
    pair_skew_ns = abs(ts0 - ts1)
    if common_start >= common_end:
        return (
            False,
            "FLASH_TIMING_UNVERIFIED",
            f"CAM0/CAM1 guaranteed-open optical exposures do not overlap "
            f"(skew={pair_skew_ns / 1e6:.2f} ms, exposure={exp_us / 1000.0:.2f} ms, "
            f"latency_band=[{cal_clean['latency_min_ms']:.2f}, {cal_clean['latency_max_ms']:.2f}] ms)",
            flash_evidence,
        )

    # Strict guaranteed-open common-exposure containment: the ENTIRE commanded pulse RPC
    # bracket must lie inside [common_start, common_end].
    if not (common_start <= pulse_start_ns and pulse_end_ns <= common_end):
        return (
            False,
            "FLASH_TIMING_UNVERIFIED",
            "Commanded strobe pulse bracket does not fall inside the CAM0/CAM1 guaranteed-open optical exposure "
            f"(anchor={anchor}, driver={cal_clean['driver_id']}, "
            f"common_start_rel_ms={(common_start - pulse_start_ns) / 1e6:.2f}, "
            f"common_end_rel_ms={(common_end - pulse_end_ns) / 1e6:.2f}, "
            f"rpc_ms={(pulse_end_ns - pulse_start_ns) / 1e6:.2f})",
            flash_evidence,
        )

    enriched = dict(flash_evidence)
    enriched["timing_calibration"] = cal_clean
    enriched["cam0_timestamp_ns"] = ts0
    enriched["cam1_timestamp_ns"] = ts1
    enriched["pair_skew_ms"] = round(pair_skew_ns / 1e6, 3)
    enriched["common_exposure_start_ns"] = common_start
    enriched["common_exposure_end_ns"] = common_end
    enriched["pulse_window_start_ns"] = pulse_start_ns
    enriched["pulse_window_end_ns"] = pulse_end_ns
    enriched["commanded_pulse_bound"] = True
    return True, "", "", enriched


def _write_verified_immutable_rig_snapshot(
    dataset_root: Path,
    rig_snapshot: Dict[str, Any],
) -> Tuple[Optional[str], Optional[str], Optional[str]]:
    """Write or verify content-addressed <dataset_root>/rigs/rig_<sha256_16>.json.

    Returns (sha256, rel_path, error). Fails closed if an existing file at the
    target hash filename does not match the expected SHA-256!
    """
    if not isinstance(rig_snapshot, dict) or not rig_snapshot:
        return None, None, "Active calibrated rig snapshot is required to admit static dataset samples"
    payload = (json.dumps(rig_snapshot, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode("utf-8")
    digest = hashlib.sha256(payload).hexdigest()
    fname = f"rig_{digest[:16]}.json"
    dataset_root.mkdir(parents=True, exist_ok=True)
    _ensure_shared_posix_mode(dataset_root, 0o2775, is_dir=True)
    rigs_dir = dataset_root / "rigs"
    rigs_dir.mkdir(parents=True, exist_ok=True)
    _ensure_shared_posix_mode(rigs_dir, 0o2775, is_dir=True)
    dest = rigs_dir / fname
    if dest.exists():
        existing_hash = hashlib.sha256(dest.read_bytes()).hexdigest()
        if existing_hash != digest:
            return None, None, f"Existing rig snapshot SHA-256 mismatch (corrupted or tampered): {dest}"
        _ensure_shared_posix_mode(dest, 0o664, is_dir=False)
        return digest, f"../rigs/{fname}", None
    tmp = dest.with_suffix(".json.tmp")
    tmp.write_bytes(payload)
    _ensure_shared_posix_mode(tmp, 0o664, is_dir=False)
    os.replace(tmp, dest)
    _ensure_shared_posix_mode(dest, 0o664, is_dir=False)
    return digest, f"../rigs/{fname}", None


class CamDaemonUnavailableError(RuntimeError):
    """Raised when pitrac-camd cannot be reached or returns an invalid reply."""


def _parse_plateau_amps(text: str) -> Optional[float]:
    """Extract plateau/settled strobe current in amps — NEVER conflating peak with plateau."""
    # Firmware 1.63+ format: "  8.950 A plateau, peak 9.310 A, measured charge 0.120 mC"
    m_before = re.search(r"([0-9]+(?:\.[0-9]+)?)\s*A\s+(?:plateau|settled)\b", text, re.I)
    if m_before:
        return float(m_before.group(1))
    # Alternate "plateau: 8.95 A" or "plateau 8.95 A" (explicitly forbid crossing "peak")
    m_after = re.search(r"\b(?:plateau|settled)\s*(?:=|:)?\s*([0-9]+(?:\.[0-9]+)?)\s*A\b", text, re.I)
    if m_after:
        return float(m_after.group(1))
    if "no current pulse" in text.lower():
        return 0.0
    return None


def _parse_peak_amps(text: str) -> Optional[float]:
    m_pk = re.search(r"\bpeak\s*(?:=|:)?\s*([0-9]+(?:\.[0-9]+)?)\s*A\b", text, re.I)
    if m_pk:
        return float(m_pk.group(1))
    m_before = re.search(r"([0-9]+(?:\.[0-9]+)?)\s*A\s+peak\b", text, re.I)
    if m_before:
        return float(m_before.group(1))
    if "no current pulse" in text.lower():
        return 0.0
    return None


def _parse_measured_charge_mc(text: str) -> Optional[float]:
    """Extract measured charge in mC from firmware strobe pulse output when present."""
    m = re.search(r"measured\s+charge\s*(?:=|:)?\s*([0-9]+(?:\.[0-9]+)?)\s*mC\b", text, re.I)
    if m:
        val = float(m.group(1))
        if math.isfinite(val) and val >= 0.0:
            return val
    return None


GUIDED_STROBE_MAX_DURATION_S = 45.0
GUIDED_AMBIENT_MAX_DURATION_S = 60.0
GUIDED_MAX_FRAMES_CAP = 60
GUIDED_MIN_FRAMES_CAP = 10
GUIDED_DEFAULT_MAX_CELL_HITS = 4
GUIDED_MIN_CELL_HITS = 2
GUIDED_MAX_CELL_HITS = 8
GUIDED_ROLLING_CHARGE_WINDOW_S = 10.0
GUIDED_ROLLING_CHARGE_SOFT_CAP_MC = 24.0
GUIDED_ROLLING_CHARGE_HARD_CAP_MC = 30.0
# strobe_plan.c:strobe_burst_charge_mc books at the design current, NOT the
# measured plateau. Every guided width is below the hardware width clamp.
GUIDED_BOOKING_AMPS = 9.0
GUIDED_WS_DISCONNECT_GRACE_S = 3.0


def _guarded_staircase_target_reached(amps: float, target_amps: float) -> bool:
    """Stop on an already verified <= 6.0 A plateau, before risking another fine step."""
    # cli.c rounds % to 1024 DAC levels: 34->35% is 10 levels, 35->36% is
    # 11. Extrapolating just the last step can miss a >6 A pulse even at a
    # 5.5 A target. Reserve 0.60 A for Board 5's ~0.54 A longer fine step.
    return (amps >= target_amps or amps >= 6.0 - 0.60
            or (target_amps >= 5.6 and amps >= target_amps - 0.35))


def _next_guarded_staircase_pct(
    pct: int,
    last_amps: float,
    target_amps: float,
    fine_mode: bool,
) -> Tuple[int, bool]:
    """Advance +3% coarse until close to target_amps, then +1% fine (never skipping 30%)."""
    # Stay coarse (+3%) while below LED conduction threshold (< 0.1 A) so open-load stops cleanly at 30%.
    fine_threshold = max(0.1, target_amps - 1.8)
    now_fine = fine_mode or (last_amps >= fine_threshold)
    step = 1 if now_fine else 3
    next_pct = pct + step
    if pct < 30 < next_pct:
        next_pct = 30
    return next_pct, now_fine


class _GuidedStop(RuntimeError):
    """Admission refused before the next hardware operation."""


class _UnixGuidedCamdStream:
    """Persistent AF_UNIX newline-JSON stream client for pitrac-camd `guided_cal_stream`."""

    def __init__(self, socket_path: str, open_req: Dict[str, Any], timeout_sec: float = 15.0,
                 on_connected: Optional[Callable[["_UnixGuidedCamdStream"], None]] = None) -> None:
        if not hasattr(socket, "AF_UNIX"):
            raise CamDaemonUnavailableError("AF_UNIX socket unsupported on this host")
        if not Path(socket_path).exists():
            raise CamDaemonUnavailableError(f"pitrac-camd socket not found at {socket_path}")
        self._sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._sock.settimeout(timeout_sec)
        self._fp = None
        self._closed = False
        try:
            self._sock.connect(socket_path)
            if on_connected is not None:
                on_connected(self)
            self._sock.sendall((json.dumps(open_req) + "\n").encode("utf-8"))
            self._fp = self._sock.makefile("r", encoding="utf-8")
            ready_line = self._fp.readline()
            if not ready_line:
                raise CamDaemonUnavailableError("pitrac-camd closed before stream_ready")
            ready_obj = json.loads(ready_line)
            if not isinstance(ready_obj, dict) or ready_obj.get("event") != "stream_ready":
                msg = (
                    str(ready_obj.get("message") or ready_obj.get("error") or ready_obj)
                    if isinstance(ready_obj, dict)
                    else str(ready_obj)
                )
                code = str(ready_obj.get("error") or "STREAM_START_FAILED") if isinstance(ready_obj, dict) else "STREAM_START_FAILED"
                raise CamDaemonUnavailableError(f"{code}: {msg}")
            self.ready_event: Dict[str, Any] = ready_obj
        except Exception:
            self.close()
            raise

    def send_cmd(self, cmd: Dict[str, Any]) -> Dict[str, Any]:
        if self._closed or self._fp is None:
            raise CamDaemonUnavailableError("guided_cal_stream is closed")
        try:
            self._sock.sendall((json.dumps(cmd) + "\n").encode("utf-8"))
            line = self._fp.readline()
            if not line:
                raise CamDaemonUnavailableError("pitrac-camd closed guided_cal_stream unexpectedly")
            obj = json.loads(line)
            if not isinstance(obj, dict):
                raise CamDaemonUnavailableError("Invalid non-object JSON from pitrac-camd")
            return obj
        except (OSError, json.JSONDecodeError) as exc:
            raise CamDaemonUnavailableError(f"guided_cal_stream IPC error: {exc}") from exc

    def cancel(self) -> None:
        # Interrupt a blocked read without racing the owner's close()/readline().
        try:
            self._sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            self._sock.settimeout(1.5)
            self._sock.sendall(b'{"cmd":"stop"}\n')
            if self._fp is not None:
                self._fp.readline()
        except Exception:
            pass
        finally:
            try:
                if self._fp is not None:
                    self._fp.close()
            except Exception:
                pass
            try:
                self._sock.close()
            except Exception:
                pass


class GuidedRaw12CalSession:
    """Persistent 6-8 fps strobe-synced (or 8-10 fps ambient) guided ChArUco capture session.

    Safety invariants:
    - Single `SUPERVISED_CAL` lease + single coarse(+3%)/fine(+1%) staircase (<= 6.0 A, >= 30% open-load stop).
    - Rolling 10 s software charge budget guard stopping cleanly before 24.0 mC (FW hard cap 30.0 mC).
    - Hard caps: max 45 s in strobe mode (60 s ambient), max 60 accepted keyframes, pulse_us 10..40.
    - Unconditional `finally` teardown: closes `v4_camd` stream, executes and verifies `strobe live off`,
      releases `SUPERVISED_CAL` lease, and closes `boardd` socket on Stop, completion, timeout,
      exception, or WebSocket disconnect.
    """

    def __init__(
        self,
        manager: "V2CameraManager",
        board_manager: Any,
        *,
        use_strobe: bool,
        target_amps: float,
        pulse_us: int,
        fps: float,
        exposure_us: int,
        digital_gain: int,
        max_frames: int,
        max_cell_hits: int = GUIDED_DEFAULT_MAX_CELL_HITS,
        max_duration_s: float,
        resume: bool,
        ws_id: Optional[str] = None,
        step_pause_sec: float = 0.10,
        ws_disconnect_grace_s: float = GUIDED_WS_DISCONNECT_GRACE_S,
        clock_fn: Optional[Callable[[], float]] = None,
    ) -> None:
        self.session_id = f"gcal_{uuid.uuid4().hex[:12]}"
        self._manager = manager
        self._board_manager = board_manager
        self.use_strobe = bool(use_strobe)
        self.target_amps = float(target_amps)
        self.pulse_us = int(pulse_us)
        self.fps = float(fps)
        self.exposure_us = int(exposure_us)
        self.digital_gain = int(digital_gain)
        self.max_frames = int(max_frames)
        if isinstance(max_cell_hits, bool):
            raise ValueError("max_cell_hits must be an integer, not bool")
        self.max_cell_hits = max(GUIDED_MIN_CELL_HITS, min(GUIDED_MAX_CELL_HITS, int(max_cell_hits)))
        self.max_duration_s = float(max_duration_s)
        self.resume = bool(resume)
        self.ws_id = ws_id
        self._step_pause_sec = max(0.0, min(0.25, float(step_pause_sec)))
        self._ws_disconnect_grace_s = max(0.0, float(ws_disconnect_grace_s))
        self._clock = clock_fn or time.monotonic

        self.tracker = GuidedStereoCoverageTracker(max_cell_hits=self.max_cell_hits)
        self._charge_window = manager._guided_charge_window
        self._charge_lock = manager._guided_charge_lock
        self._charge_high_water: Dict[int, float] = {}
        self._next_flash_at = 0.0
        self._lock = threading.Lock()
        self._cleanup_lock = threading.Lock()
        self._cleaned_up = False
        self._stop_event = threading.Event()
        self._done_event = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._deadline_timer: Optional[threading.Timer] = None

        self._board_sock: Any = None
        self._lease_id: Optional[str] = None
        self._attempted_live_arm = False
        self._reached_gate: Optional[int] = None
        self._staircase: List[Dict[str, Any]] = []
        self._camd_stream: Any = None

        # Reserved before publication under _guided_lock, including startup.
        self._active = True
        self._started_monotonic = self._clock()
        self._stopped_monotonic: Optional[float] = None
        self._stop_reason: str = ""
        self._error: Optional[str] = None
        self._disarmed: bool = not self.use_strobe
        self._disarm_error: str = ""
        self._total_grabs: int = 0
        self._strobe_pulses_fired: int = 0
        self._total_charge_mc: float = 0.0
        self._next_frame_index: int = 1
        self._committed_frames = 0
        self._last_telemetry: Optional[Dict[str, Any]] = None

        self._tag_world_event = threading.Event()
        self._tag_world_done = threading.Event()
        self._tag_world_result: Optional[Dict[str, Any]] = None

        self._ws_subs: Dict[str, Tuple[asyncio.AbstractEventLoop, asyncio.Queue]] = {}
        self._ws_had_subscriber = False
        self._last_ws_disconnect_ts: Optional[float] = None

    def _prune_and_sum_charge_locked(self, now: float) -> float:
        cutoff = now - GUIDED_ROLLING_CHARGE_WINDOW_S
        while self._charge_window and self._charge_window[0][0] < cutoff:
            self._charge_window.popleft()
        return sum(q for _, q in self._charge_window)

    def _record_charge_locked(self, now: float, charge_mc: float) -> float:
        q = max(0.0, float(charge_mc))
        self._charge_window.append((now, q))
        self._total_charge_mc += q
        return self._prune_and_sum_charge_locked(now)

    def _rolling_charge_mc(self) -> float:
        return self._manager._rolling_guided_charge_mc()

    def _check_running(self) -> None:
        now = self._clock()
        if self._stop_event.is_set():
            raise _GuidedStop(self._stop_reason or "USER_STOP")
        if now - self._started_monotonic >= self.max_duration_s:
            raise _GuidedStop("MAX_DURATION_REACHED")
        if self._ws_disconnect_expired(now):
            raise _GuidedStop("WS_DISCONNECTED")

    def _pulse(self, width_us: int, intent: str) -> Dict[str, Any]:
        # One hardware owner; count even an uncertain ticket through 10 s
        # after its reply/error. Stop/start and reset must not clear this ledger.
        booked = GUIDED_BOOKING_AMPS * width_us / 1000.0
        estimate = max(booked, self._charge_high_water.get(width_us, 0.0))
        if self._rolling_charge_mc() + estimate > GUIDED_ROLLING_CHARGE_SOFT_CAP_MC:
            raise _GuidedStop("CHARGE_BUDGET_GUARD")
        self._check_running()
        charge = booked
        try:
            reply = self._board_manager._call_on_socket(
                self._board_sock, "run_supervised_cli",
                {"command": f"strobe pulse {width_us}", "intent": intent},
            )
            out = str((reply.get("data") or {}).get("output", ""))
            charge = max(booked, _parse_measured_charge_mc(out) or 0.0)
            self._charge_high_water[width_us] = max(estimate, charge)
        finally:
            # The last staircase probe is also a firing. In particular a short
            # warmup must not let the first video pulse race the FW 100 ms gate.
            self._next_flash_at = time.monotonic() + 0.100
            with self._charge_lock:
                rolling = self._record_charge_locked(self._clock(), charge)
        if rolling >= GUIDED_ROLLING_CHARGE_SOFT_CAP_MC:
            raise _GuidedStop("CHARGE_BUDGET_GUARD")
        return reply

    def _connected(self, stream: _UnixGuidedCamdStream) -> None:
        self._camd_stream = stream
        self._check_running()

    def register_ws_subscriber(
        self,
        loop: asyncio.AbstractEventLoop,
        queue: asyncio.Queue,
    ) -> str:
        sub_id = uuid.uuid4().hex[:12]
        with self._lock:
            self._ws_subs[sub_id] = (loop, queue)
            self._ws_had_subscriber = True
            self._last_ws_disconnect_ts = None
        return sub_id

    def unregister_ws_subscriber(self, sub_id: str) -> None:
        with self._lock:
            self._ws_subs.pop(sub_id, None)
            if self._ws_had_subscriber and not self._ws_subs:
                self._last_ws_disconnect_ts = self._clock()
                if self.use_strobe and self._ws_disconnect_grace_s <= 0.0:
                    if not self._stop_reason:
                        self._stop_reason = "WS_DISCONNECTED"
                    self._stop_event.set()

    def _broadcast(self, payload: Dict[str, Any]) -> None:
        with self._lock:
            local_subs = list(self._ws_subs.values())
        self._manager._broadcast_guided_ws(payload, extra_subs=local_subs)

    def _ws_disconnect_expired(self, now: float) -> bool:
        if self.ws_id is not None:
            with self._manager._guided_ws_lock:
                return self.ws_id not in self._manager._guided_ws_subs
        with self._lock:
            local_count = len(self._ws_subs)
            local_had = self._ws_had_subscriber
            local_disc = self._last_ws_disconnect_ts
        mgr_count, mgr_had, mgr_disc = self._manager._guided_ws_state()
        total_active = local_count + mgr_count
        if total_active > 0:
            return False
        if not (local_had or mgr_had):
            return False
        disc_ts = max(
            (t for t in (local_disc, mgr_disc) if t is not None),
            default=None,
        )
        if disc_ts is None:
            return False
        return (now - disc_ts) >= self._ws_disconnect_grace_s

    def _prepare_capture(self) -> None:
        self._manager.charuco_dir.mkdir(parents=True, exist_ok=True)
        with self._manager._capture_lock:
            self._check_running()
            if self.resume:
                self.tracker.load_existing_session(self._manager.charuco_dir)
                self._next_frame_index = self._manager._next_raw12_frame_index_locked()
                if self._next_frame_index > GUIDED_MAX_FRAMES_CAP:
                    raise _GuidedStop("FRAME_LIMIT_REACHED")
            else:
                w0 = self._manager.charuco_dir / "world" / "cam0" / "frame_0000.raw12"
                w1 = self._manager.charuco_dir / "world" / "cam1" / "frame_0000.raw12"
                self.tracker.set_world_pose_captured(w0.is_file() and w1.is_file())

    def start(self) -> Dict[str, Any]:
        """Startup owns teardown until the worker has actually started."""
        startup_err: Optional[Dict[str, Any]] = None
        handed_off = False
        try:
            self._deadline_timer = threading.Timer(self.max_duration_s, self.request_stop, ("MAX_DURATION_REACHED",))
            self._deadline_timer.daemon = True
            self._deadline_timer.start()
            self._prepare_capture()
            self._check_running()
            if self.use_strobe:
                startup_err = self._arm_and_walk_staircase_once()
            if startup_err is None:
                self._check_running()
                stage_dir = str(self._manager.images_dir / "v4_guided_cal")
                open_req = {
                    "op": "guided_cal_stream",
                    "exposure_us": self.exposure_us,
                    "digital_gain": self.digital_gain,
                    "swap_cameras": self._manager._swap_cameras(),
                    "strobe_mode": self.use_strobe,
                    "stage_dir": stage_dir,
                    "max_duration_s": int(math.ceil(self.max_duration_s - (self._clock() - self._started_monotonic))),
                }
                try:
                    self._camd_stream = self._manager._open_guided_stream(open_req, self._connected)
                except CamDaemonUnavailableError as exc:
                    err_txt = str(exc)
                    code = "CAMERA_BUSY" if "CAMERA_BUSY" in err_txt else "CAMD_UNAVAILABLE"
                    startup_err = {"ok": False, "error": code, "message": err_txt}
                except Exception as exc:
                    startup_err = {"ok": False, "error": type(exc).__name__, "message": str(exc)}
            if startup_err is None:
                self._check_running()
                self._thread = threading.Thread(
                    target=self._run_worker,
                    name=f"pitrac-guided-cal-{self.session_id}",
                    daemon=True,
                )
                self._thread.start()
                handed_off = True
        except _GuidedStop as exc:
            startup_err = {"ok": False, "error": str(exc)}
        except Exception as exc:
            startup_err = {"ok": False, "error": type(exc).__name__, "message": str(exc)}
        finally:
            if not handed_off:
                startup_err = startup_err or {"ok": False, "error": "START_FAILED"}
                self._stop_reason = self._stop_reason or str(startup_err.get("error") or "START_FAILED")
                self._error = str(startup_err.get("message") or self._stop_reason)
                self._cleanup_hardware()
                self._active = False
                self._stopped_monotonic = self._clock()
                self._done_event.set()
        if startup_err is not None:
            startup_err["disarmed"] = bool(self._disarmed)
            if self._disarm_error:
                startup_err["disarm_error"] = self._disarm_error
            if self._staircase:
                startup_err["staircase"] = list(self._staircase)
            return startup_err
        return {"ok": True, "session_id": self.session_id, "data": self.get_status_snapshot()}

    def _arm_and_walk_staircase_once(self) -> Optional[Dict[str, Any]]:
        bm = self._board_manager
        self._board_sock = bm._open_session_socket()
        lease_resp = bm._call_on_socket(self._board_sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
        if not lease_resp.get("ok"):
            return dict(lease_resp)
        self._lease_id = lease_resp["data"]["lease_id"]

        # Mark BEFORE arm RPC so any timeout/error guarantees mandatory `strobe live off`!
        self._check_running()
        self._attempted_live_arm = True
        r_arm = bm._call_on_socket(
            self._board_sock,
            "run_supervised_cli",
            {"command": "strobe live on confirm", "intent": "web_guided_cal_arm"},
        )
        arm_data = r_arm.get("data") if isinstance(r_arm, dict) else {}
        arm_out = str((arm_data or {}).get("output", ""))
        if (
            not r_arm.get("ok")
            or (arm_data or {}).get("status", 1) != 0
            or (arm_data or {}).get("outcome") != "done"
            or (arm_data or {}).get("complete") is not True
            or "REFUSED" in arm_out
            or "ERR:" in arm_out
        ):
            return {"ok": False, "error": "ARM_FAILED", "message": arm_out.strip() or str(r_arm)}

        last_amps = 0.0
        prev_pct = -1
        pct = 0
        fine_mode = False
        while pct <= 42:
            self._check_running()
            params: Dict[str, Any] = {"command": f"strobe gate {pct}", "intent": "web_guided_cal_staircase"}
            if prev_pct >= 30:
                params["gate_percent"] = float(prev_pct)
                params["measured_peak_amps"] = last_amps
            r_g = bm._call_on_socket(self._board_sock, "run_supervised_cli", params)
            g_data = r_g.get("data") if isinstance(r_g, dict) else {}
            out_g = str((g_data or {}).get("output", str(r_g)))
            if (
                not r_g.get("ok")
                or (g_data or {}).get("status", 1) != 0
                or (g_data or {}).get("outcome") != "done"
                or (g_data or {}).get("complete") is not True
                or "REFUSED" in out_g
                or "ERR:" in out_g
            ):
                return {"ok": False, "error": "STAIRCASE_STOPPED", "message": out_g.strip()}
            if self._step_pause_sec > 0:
                self._stop_event.wait(self._step_pause_sec)

            r_p = self._pulse(20, "web_guided_cal_staircase_pulse")
            p_data = r_p.get("data") if isinstance(r_p, dict) else {}
            out_p = str((p_data or {}).get("output", str(r_p)))
            amps = _parse_plateau_amps(out_p)
            peak = _parse_peak_amps(out_p)
            self._staircase.append({"gate_percent": pct, "amps": amps, "peak_amps": peak})

            if (
                not r_p.get("ok")
                or (p_data or {}).get("status", 1) != 0
                or (p_data or {}).get("outcome") != "done"
                or (p_data or {}).get("complete") is not True
                or any(b in out_p for b in _PULSE_GUARD_MARKERS)
                or amps is None
            ):
                return {"ok": False, "error": "FIRMWARE_GUARD", "message": out_p.strip()}
            if pct >= 30 and amps < 0.1:
                return {
                    "ok": False,
                    "error": "OPEN_LOAD_STOP",
                    "message": f"STOPPED at {pct}% gate: ADC0 plateau < 0.1 A (open/unconnected LED bank?).",
                }
            if amps > 6.0:
                return {
                    "ok": False,
                    "error": "FLASH_CURRENT_CAP",
                    "message": "Measured plateau exceeds 6.0 A guarded flash cap; refusing guided strobe sweep.",
                }
            if _guarded_staircase_target_reached(amps, self.target_amps):
                self._reached_gate = pct
                return None

            last_amps = amps
            prev_pct = pct
            pct, fine_mode = _next_guarded_staircase_pct(pct, last_amps, self.target_amps, fine_mode)

        return {
            "ok": False,
            "error": "TARGET_NOT_REACHED",
            "message": f"Did not reach {self.target_amps:.1f} A within safe 42% gate ceiling.",
        }

    def _decode_preview(self, cam_meta: Dict[str, Any]) -> Tuple[Optional[Any], str]:
        """Load preview JPEG from disk (or mocked base64) -> (gray ndarray, base64 jpeg str)."""
        import cv2
        import numpy as np

        b64_in = cam_meta.get("preview_b64")
        raw_bytes: Optional[bytes] = None
        if isinstance(b64_in, str) and b64_in:
            try:
                raw_bytes = base64.b64decode(b64_in)
            except Exception:
                raw_bytes = None
        if raw_bytes is None:
            pp = cam_meta.get("preview_path")
            if isinstance(pp, str) and pp:
                try:
                    raw_bytes = Path(pp).read_bytes()
                except OSError:
                    raw_bytes = None
        if not raw_bytes:
            return None, ""
        arr = np.frombuffer(raw_bytes, dtype=np.uint8)
        gray = cv2.imdecode(arr, cv2.IMREAD_GRAYSCALE)
        b64_out = b64_in if isinstance(b64_in, str) and b64_in else base64.b64encode(raw_bytes).decode("ascii")
        return gray, b64_out

    def _commit_pair_to_disk(
        self,
        *,
        dest_base: Path,
        frame_index: int,
        roles: Sequence[str],
    ) -> Tuple[bool, str]:
        """Request `commit_last` from pitrac-camd into isolated staging and publish atomically."""
        staging_dir = self._manager.charuco_dir / f".guided_stage_{uuid.uuid4().hex}"
        staging_dir.mkdir(mode=0o770, parents=True, exist_ok=True)
        if os.name == "posix":
            staging_dir.chmod(0o770)
        for role in ("cam0", "cam1"):
            child = staging_dir / role
            child.mkdir(exist_ok=True)
            if os.name == "posix":
                child.chmod(0o770)
        try:
            fname = f"frame_{frame_index:04d}.raw12"
            pgm_name = f"frame_{frame_index:04d}_grey8.pgm"
            cmd: Dict[str, Any] = {"cmd": "commit_last"}
            if "cam0" in roles:
                cmd["cam0_raw12"] = str(staging_dir / "cam0" / fname)
                cmd["cam0_grey8"] = str(staging_dir / "cam0" / pgm_name)
            if "cam1" in roles:
                cmd["cam1_raw12"] = str(staging_dir / "cam1" / fname)
                cmd["cam1_grey8"] = str(staging_dir / "cam1" / pgm_name)

            resp = self._camd_stream.send_cmd(cmd)
            if resp.get("ok") is not True or resp.get("committed") is not True:
                return False, str(resp.get("message") or resp.get("error") or "commit_last failed")

            with self._manager._capture_lock:
                for role in roles:
                    src_raw = staging_dir / role / fname
                    if not (src_raw.is_file() and src_raw.stat().st_size == 1600 * 1400 * 3 // 2):
                        return False, f"commit_last missing or truncated {role} {fname}"
                    if not (staging_dir / role / pgm_name).is_file():
                        return False, f"commit_last missing {role} {pgm_name}"

                if set(roles) == {"cam0", "cam1"}:
                    self._manager._publish_raw12_staging_atomic(
                        staging_dir=staging_dir,
                        dest_base=dest_base,
                        frame_index=frame_index,
                    )
                else:
                    role = roles[0]
                    role_dir = dest_base / role
                    role_dir.mkdir(parents=True, exist_ok=True)
                    os.replace(staging_dir / role / fname, role_dir / fname)
                if frame_index != 0:
                    try:
                        for role in roles:
                            os.replace(staging_dir / role / pgm_name, dest_base / role / pgm_name)
                    except OSError:
                        # Non-world indices are fresh. An auxiliary publication
                        # failure must not leave uncounted RAWs for the solver.
                        for role in roles:
                            for name in (fname, pgm_name):
                                (dest_base / role / name).unlink(missing_ok=True)
                        raise
            return True, ""
        except Exception as exc:
            return False, str(exc)
        finally:
            shutil.rmtree(staging_dir, ignore_errors=True)

    def _run_worker(self) -> None:
        frame_interval = 1.0 / max(1.0, self.fps)
        grab_id = 0
        consecutive_errors = 0
        try:
            self._check_running()
            if not self.resume:
                # Never destroy the previous sweep on lease/camera/thread startup failure.
                with self._manager._capture_lock:
                    self._check_running()
                    for role in ("cam0", "cam1"):
                        for pattern in ("*.raw12", "*_grey8.pgm"):
                            for f in (self._manager.charuco_dir / role).glob(pattern):
                                f.unlink(missing_ok=True)
            while not self._stop_event.is_set():
                iter_start = self._clock()
                self._check_running()
                if (self._committed_frames >= self.max_frames
                        or self._next_frame_index > GUIDED_MAX_FRAMES_CAP):
                    self._stop_reason = "TARGET_FRAMES_REACHED"
                    break

                pulse_amps: Optional[float] = None
                if self.use_strobe:
                    self._stop_event.wait(max(0.0, self._next_flash_at - time.monotonic()))
                    self._check_running()
                    # A free-running V4L2 queue can hold 16 frames. Drain BEFORE
                    # firing, not after it, and never fire at a closed stream.
                    ready = self._camd_stream.send_cmd({"cmd": "prepare_strobe"})
                    if ready.get("ok") is not True or ready.get("ready") is not True:
                        raise _GuidedStop("CAMD_NOT_READY")
                    r_pulse = self._pulse(self.pulse_us, "web_guided_cal_pulse")
                    p_data = r_pulse.get("data") if isinstance(r_pulse, dict) else {}
                    p_out = str((p_data or {}).get("output", ""))
                    measured_plateau = _parse_plateau_amps(p_out)
                    guard_hit = any(b in p_out for b in _PULSE_GUARD_MARKERS)
                    pulse_clean = (
                        isinstance(r_pulse, dict)
                        and r_pulse.get("ok") is True
                        and (p_data or {}).get("status", 1) == 0
                        and (p_data or {}).get("outcome") == "done"
                        and (p_data or {}).get("complete") is True
                        and not guard_hit
                        and measured_plateau is not None
                        and 0.1 <= measured_plateau <= 6.0
                    )
                    if not pulse_clean:
                        self._stop_reason = "FIRMWARE_GUARD" if guard_hit else "PULSE_FAILED"
                        self._error = f"Strobe pulse aborted: {p_out.strip() or r_pulse}"
                        break

                    pulse_amps = measured_plateau
                    self._strobe_pulses_fired += 1

                self._check_running()
                grab_id += 1
                grab_resp = self._camd_stream.send_cmd(
                    {"cmd": "grab", "id": grab_id, "after_strobe": self.use_strobe}
                )
                self._check_running()
                if grab_resp.get("id") != grab_id:
                    raise _GuidedStop("CAMD_INVALID_GRAB")
                if grab_resp.get("ok") is not True:
                    consecutive_errors += 1
                    if consecutive_errors >= 5:
                        self._stop_reason = "CAMD_ERROR"
                        self._error = str(grab_resp.get("message") or grab_resp.get("error") or "grab failed")
                        break
                    self._stop_event.wait(frame_interval)
                    continue

                consecutive_errors = 0
                self._total_grabs += 1
                c0_meta = grab_resp.get("cam0") if isinstance(grab_resp.get("cam0"), dict) else {}
                c1_meta = grab_resp.get("cam1") if isinstance(grab_resp.get("cam1"), dict) else {}
                img0, b64_0 = self._decode_preview(c0_meta)
                img1, b64_1 = self._decode_preview(c1_meta)

                strobe_detected = grab_resp.get("strobe_detected") is True
                ev = self.tracker.evaluate_pair(
                    img0,
                    img1,
                    c0_meta,
                    c1_meta,
                    strobe_expected=self.use_strobe,
                    strobe_detected=strobe_detected,
                    auto_commit=False,
                )

                world_tagged = False
                committed_frame_index: Optional[int] = None

                self._check_running()
                if self._tag_world_event.is_set() and ev.get("world_candidate_ok"):
                    ev.update(accepted=False, accept_kind=None, reason="WORLD_TAG")
                    ok_w, w_err = self._commit_pair_to_disk(
                        dest_base=self._manager.charuco_dir / "world",
                        frame_index=0,
                        roles=("cam0", "cam1"),
                    )
                    if ok_w:
                        self._committed_frames += 1
                        self.tracker.set_world_pose_captured(True)
                        world_tagged = True
                        ev["state"] = self.tracker.get_state()
                        self._tag_world_result = {
                            "ok": True,
                            "common_stereo_corners": ev["common_stereo_corners"],
                            "state": ev["state"],
                        }
                    else:
                        self._tag_world_result = {"ok": False, "error": "COMMIT_FAILED", "message": w_err}
                    self._tag_world_event.clear()
                    self._tag_world_done.set()
                elif ev.get("accepted"):
                    kind = ev.get("accept_kind")
                    roles: Tuple[str, ...] = (
                        ("cam0", "cam1")
                        if kind == "stereo"
                        else (("cam0",) if kind == "mono_edge_cam0" else ("cam1",))
                    )
                    idx = self._next_frame_index
                    ok_c, c_err = self._commit_pair_to_disk(
                        dest_base=self._manager.charuco_dir,
                        frame_index=idx,
                        roles=roles,
                    )
                    if ok_c:
                        self._committed_frames += 1
                        self.tracker.commit_evaluation(ev)
                        self._next_frame_index += 1
                        committed_frame_index = idx
                    else:
                        ev["accepted"] = False
                        ev["accept_kind"] = None
                        ev["reason"] = "COMMIT_FAILED"
                        ev["commit_error"] = c_err
                        self._error = c_err
                        raise _GuidedStop("COMMIT_FAILED")

                now_ts = self._clock()
                elapsed_now = max(0.0, now_ts - self._started_monotonic)
                # Ambient frames update the same gauge as REST and stopped
                # snapshots; switching modes does not clear earlier bookings.
                rolling_mc = self._rolling_charge_mc()

                telemetry = {
                    "event": "frame",
                    "session_id": self.session_id,
                    "active": True,
                    "use_strobe": self.use_strobe,
                    "grab_id": grab_id,
                    "strobe_detected": strobe_detected,
                    "accepted": bool(ev.get("accepted")),
                    "accept_kind": ev.get("accept_kind"),
                    "committed_frame_index": committed_frame_index,
                    "world_tagged": world_tagged,
                    "world_tag_pending": self._tag_world_event.is_set(),
                    "reason": ev.get("reason"),
                    "common_stereo_corners": ev.get("common_stereo_corners", 0),
                    "world_candidate_ok": bool(ev.get("world_candidate_ok")),
                    "cam0": ev.get("cam0"),
                    "cam1": ev.get("cam1"),
                    "cam0_jpeg_b64": b64_0,
                    "cam1_jpeg_b64": b64_1,
                    "state": ev.get("state"),
                    "safety": {
                        "rolling_charge_mc": round(rolling_mc, 3),
                        "charge_soft_cap_mc": GUIDED_ROLLING_CHARGE_SOFT_CAP_MC,
                        "charge_hard_cap_mc": GUIDED_ROLLING_CHARGE_HARD_CAP_MC,
                        "total_charge_mc": round(self._total_charge_mc, 3),
                        "strobe_pulses_fired": self._strobe_pulses_fired,
                        "gate_percent": self._reached_gate,
                        "pulse_amps": pulse_amps,
                        "pulse_us": self.pulse_us if self.use_strobe else 0,
                        "elapsed_s": round(elapsed_now, 2),
                        "max_duration_s": self.max_duration_s,
                        "remaining_s": round(max(0.0, self.max_duration_s - elapsed_now), 2),
                        "max_frames": self.max_frames,
                        "max_cell_hits": self.max_cell_hits,
                    },
                }
                with self._lock:
                    self._last_telemetry = telemetry
                self._broadcast(telemetry)

                if (self._committed_frames >= self.max_frames
                        or self._next_frame_index > GUIDED_MAX_FRAMES_CAP):
                    self._stop_reason = "TARGET_FRAMES_REACHED"
                    break

                rem = frame_interval - (self._clock() - iter_start)
                if rem > 0.0:
                    self._stop_event.wait(rem)
        except _GuidedStop as exc:
            self._stop_reason = self._stop_reason or str(exc)
        except Exception as exc:
            self._stop_reason = self._stop_reason or "WORKER_EXCEPTION"
            self._error = str(exc)
        finally:
            if not self._stop_reason:
                self._stop_reason = "USER_STOP" if self._stop_event.is_set() else "STOPPED"
            self._cleanup_hardware()
            self._active = False
            self._stopped_monotonic = self._clock()
            if self._tag_world_event.is_set():
                self._tag_world_event.clear()
                self._tag_world_result = {
                    "ok": False,
                    "error": "SESSION_STOPPED",
                    "message": f"Guided session stopped before a steady World Pose frame was tagged ({self._stop_reason}).",
                }
                self._tag_world_done.set()
            self._done_event.set()
            self._broadcast(
                {
                    "event": "session_stopped",
                    "session_id": self.session_id,
                    "status": self.get_status_snapshot(),
                }
            )

    def _cleanup_hardware(self) -> None:
        """Idempotent guaranteed teardown: close camd stream + verified `strobe live off` + release lease."""
        with self._cleanup_lock:
            if self._cleaned_up:
                return
            self._cleaned_up = True
            if self._deadline_timer is not None:
                self._deadline_timer.cancel()

            # Do not wait on a camera socket before requesting verified OFF.
            bm = self._board_manager
            bsock = self._board_sock
            lease_id = self._lease_id
            self._board_sock = None
            self._lease_id = None
            can_call = bm is not None and (bsock is not None or getattr(bm, "_rpc_fn", None) is not None)

            if self._attempted_live_arm:
                disarmed_ok = False
                detail = ""
                if can_call:
                    try:
                        r_off = bm._call_on_socket(
                            bsock,
                            "run_supervised_cli",
                            {"command": "strobe live off", "intent": "mandatory_guided_cal_disarm"},
                        )
                        disarmed_ok = is_verified_disarm_response(r_off)
                        if not disarmed_ok:
                            detail = str((r_off.get("data") or {}).get("output") or r_off.get("message") or r_off)
                    except Exception as exc:
                        disarmed_ok = False
                        detail = str(exc)
                else:
                    detail = "boardd socket unavailable for mandatory disarm"
                self._disarmed = bool(disarmed_ok)
                self._disarm_error = detail.strip() if not disarmed_ok else ""
            else:
                self._disarmed = True

            if lease_id is not None and can_call:
                try:
                    bm._call_on_socket(bsock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass

            if bsock is not None:
                try:
                    bsock.close()
                except Exception:
                    pass

            stream = self._camd_stream
            self._camd_stream = None
            if stream is not None:
                try:
                    stream.close()
                except Exception:
                    pass

    def request_stop(self, reason: str) -> None:
        with self._lock:
            if not self._stop_reason:
                self._stop_reason = reason
        self._stop_event.set()
        stream = self._camd_stream
        if isinstance(stream, _UnixGuidedCamdStream):
            stream.cancel()

    def stop(self, *, reason: str = "USER_STOP", wait_timeout_s: float = 10.0) -> Dict[str, Any]:
        self.request_stop(reason)
        # Only the owner of the boardd socket may send OFF/read its reply.
        # Never mark cleanup complete before startup has acquired its resources.
        if threading.current_thread() is not self._thread:
            self._done_event.wait(timeout=max(0.0, float(wait_timeout_s)))
        return self.get_status_snapshot()

    def request_tag_world(self, *, timeout_s: float = 5.0) -> Dict[str, Any]:
        if not self._active:
            return {
                "ok": False,
                "error": "NO_ACTIVE_SESSION",
                "message": "No active guided sweep to tag; use Capture World Pose instead.",
            }
        self._tag_world_result = None
        self._tag_world_done.clear()
        self._tag_world_event.set()
        if not self._tag_world_done.wait(timeout=max(0.2, float(timeout_s))):
            self._tag_world_event.clear()
            return {
                "ok": False,
                "error": "WORLD_TAG_TIMEOUT",
                "message": "Timed out waiting for a clean, steady dual-camera ChArUco frame to tag as World Pose.",
            }
        return dict(self._tag_world_result or {"ok": False, "error": "WORLD_TAG_FAILED"})

    def get_status_snapshot(self) -> Dict[str, Any]:
        now = self._clock()
        end_t = self._stopped_monotonic if self._stopped_monotonic is not None else now
        elapsed = max(0.0, end_t - self._started_monotonic)
        rolling_mc = self._rolling_charge_mc()
        return {
            "session_id": self.session_id,
            "active": bool(self._active and not self._done_event.is_set()),
            "use_strobe": self.use_strobe,
            "target_amps": self.target_amps,
            "pulse_us": self.pulse_us,
            "fps": self.fps,
            "exposure_us": self.exposure_us,
            "digital_gain": self.digital_gain,
            "max_frames": self.max_frames,
            "max_cell_hits": self.max_cell_hits,
            "max_duration_s": self.max_duration_s,
            "resume": self.resume,
            "reached_gate_percent": self._reached_gate,
            "staircase_steps": len(self._staircase),
            "total_grabs": self._total_grabs,
            "committed_frames": self._committed_frames,
            "strobe_pulses_fired": self._strobe_pulses_fired,
            "rolling_charge_mc": round(rolling_mc, 3),
            "charge_soft_cap_mc": GUIDED_ROLLING_CHARGE_SOFT_CAP_MC,
            "charge_hard_cap_mc": GUIDED_ROLLING_CHARGE_HARD_CAP_MC,
            "total_charge_mc": round(self._total_charge_mc, 3),
            "elapsed_s": round(elapsed, 2),
            "remaining_s": round(max(0.0, self.max_duration_s - elapsed), 2),
            "stop_reason": self._stop_reason or None,
            "error": self._error,
            "disarmed": bool(self._disarmed),
            "disarm_error": self._disarm_error or None,
            "state": self.tracker.get_state(),
        }


def _compute_y12p_max12(raw_path: Path) -> Optional[int]:
    """Compute exact 12-bit peak pixel value from a tight MIPI Y12P .raw12 file."""
    try:
        raw = raw_path.read_bytes()
        if len(raw) < 3 or (len(raw) % 3) != 0:
            return None
        try:
            import numpy as np
            arr = np.frombuffer(raw, dtype=np.uint8).reshape(-1, 3)
            p0 = (arr[:, 0].astype(np.uint16) << 4) | (arr[:, 2].astype(np.uint16) & 0x0F)
            p1 = (arr[:, 1].astype(np.uint16) << 4) | ((arr[:, 2].astype(np.uint16) >> 4) & 0x0F)
            return int(max(int(p0.max()), int(p1.max())))
        except ImportError:
            return int(max(max(raw[0::3]), max(raw[1::3]))) << 4
    except OSError:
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
        flash_capture_fn: Optional[Callable[[Callable[[], Dict[str, Any]], Dict[str, Any]], Dict[str, Any]]] = None,
        timeout_sec: float = 20.0,
        calibrator_script: Optional[Path | str] = None,
        calibrator_timeout_sec: float = 120.0,
        swap_cameras_fn: Optional[Callable[[], bool]] = None,
        shots_root: str = DEFAULT_SHOTS_ROOT,
        flash_timing_calibration_fn: Optional[Callable[[], Optional[Dict[str, Any]]]] = None,
        guided_stream_factory: Optional[Callable[[Dict[str, Any]], Any]] = None,
    ) -> None:
        self.socket_path = socket_path or os.environ.get("PITRAC_CAMD_SOCKET") or DEFAULT_CAMD_SOCKET
        self.charuco_dir = Path(charuco_dir or os.environ.get("PITRAC_CHARUCO_DIR") or DEFAULT_CHARUCO_DIR)
        self.images_dir = Path(images_dir or os.environ.get("PITRAC_IMAGES_DIR") or DEFAULT_IMAGES_DIR)
        self.shots_root = str(shots_root or DEFAULT_SHOTS_ROOT)
        self._flash_timing_calibration_fn = flash_timing_calibration_fn
        self._rpc_fn = rpc_fn
        self._flash_capture_fn = flash_capture_fn
        self._guided_stream_factory = guided_stream_factory
        self.timeout_sec = timeout_sec
        self._calibrator_script = Path(calibrator_script) if calibrator_script is not None else None
        self.calibrator_timeout_sec = float(calibrator_timeout_sec)
        self._swap_cameras_fn = swap_cameras_fn
        self._capture_lock = threading.RLock()
        self._guided_lock = threading.Lock()
        self._guided_session: Optional[GuidedRaw12CalSession] = None
        self._guided_charge_lock = threading.Lock()
        self._guided_charge_window: Deque[Tuple[float, float]] = deque()
        self._guided_charge_clock: Callable[[], float] = time.monotonic
        self._guided_ws_lock = threading.Lock()
        self._guided_ws_subs: Dict[str, Tuple[asyncio.AbstractEventLoop, asyncio.Queue]] = {}
        self._guided_ws_had_subscriber: bool = False
        self._guided_ws_last_disconnect_ts: Optional[float] = None

    def _swap_cameras(self) -> bool:
        return bool(self._swap_cameras_fn()) if self._swap_cameras_fn is not None else False

    def _call(self, req: Dict[str, Any]) -> Dict[str, Any]:
        payload = dict(req)
        payload.setdefault("swap_cameras", self._swap_cameras())
        if self._rpc_fn is not None:
            return self._rpc_fn(payload)
        if not hasattr(socket, "AF_UNIX"):
            raise CamDaemonUnavailableError("AF_UNIX socket unsupported on this host")
        if not Path(self.socket_path).exists():
            raise CamDaemonUnavailableError(f"pitrac-camd socket not found at {self.socket_path}")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(self.timeout_sec)
        try:
            sock.connect(self.socket_path)
            sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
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

    @staticmethod
    def _with_camera_roi(data: Dict[str, Any]) -> Dict[str, Any]:
        """Keep per-camera and flat capture offsets consistent, including legacy replies."""
        result = dict(data)
        for role in ("cam0", "cam1"):
            if isinstance(data.get(role), dict):
                camera = dict(data[role])
                y = camera.get("roi_y")
                if y is None:
                    y = data.get(f"{role}_roi_y") or 0
                camera["roi_y"] = result[f"{role}_roi_y"] = int(y)
                result[role] = camera
        return result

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
        data = self._with_camera_roi(resp.get("data", {}))
        data["reachable"] = True
        data.setdefault("swap_cameras", self._swap_cameras())
        data.setdefault("cam0_roi_y", 0)
        data.setdefault("cam1_roi_y", 0)
        return data

    def capture_snapshot(
        self,
        *,
        camera: str = "both",
        exposure_us: int = 25000,
        yolo: bool = False,
        quality: int = 82,
        full_frame: bool = False,
    ) -> Dict[str, Any]:
        if camera not in ("cam0", "cam1", "both"):
            return {"ok": False, "error": "INVALID_CAMERA", "message": "camera must be cam0, cam1, or both"}
        exp = max(50, min(250000, int(exposure_us)))
        out_prefix = str(self.images_dir / "v4_preview")
        req: Dict[str, Any] = {
            "op": "snapshot",
            "camera": camera,
            "exposure_us": exp,
            "yolo": bool(yolo),
            "quality": max(40, min(98, int(quality))),
            "out_prefix": out_prefix,
        }
        if full_frame:
            req["full_frame"] = True
        try:
            resp = self._call(req)
        except CamDaemonUnavailableError as exc:
            return {"ok": False, "error": "CAMD_UNAVAILABLE", "message": str(exc)}
        if not resp.get("ok"):
            return resp
        ts = int(time.time() * 1000)
        data = self._with_camera_roi(resp.get("data", {}))
        for role in ("cam0", "cam1"):
            if isinstance(data.get(role), dict) and "path" in data[role]:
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
        for role, cam in (("cam0", c0), ("cam1", c1)):
            health[f"{role}_roi_y"] = cam.get("roi_y", 0)
            health[role] = {
                "mean": cam.get("mean", 0.0),
                "max": cam.get("max", 0.0),
                "sharpness": cam.get("sharpness", 0.0),
                "image_url": cam.get("image_url"),
                "width": cam.get("width", 1600),
                "height": cam.get("height", 1400),
                "roi_y": health[f"{role}_roi_y"],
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
        step_pause_sec: float = 0.12,
        raw12: bool = False,
        digital_gain: int = 4,
        dataset_dir: Optional[str] = None,
        dataset_tag: str = "",
        rig_snapshot: Optional[Dict[str, Any]] = None,
    ) -> Dict[str, Any]:
        """Guarded single-flash dual-Mira220 snapshot via pitrac-boardd + pitrac-camd.

        Strictly enforces:
        - Strict literal boolean operator confirmation (`confirm_live_flash is True`).
        - Safe current cap (target_amps <= 6.0 A, pulse_us <= 80 us).
        - Coarse(+3%)/fine(+1%) staircase with ADC0 plateau readback and 30% open-load stop checked AFTER pulsing 30%.
        - Completed clean board pulse ticket AND dual-camera flash evidence before admitting a dataset sample.
        - Mandatory `strobe live off` in `finally:` even if `strobe live on confirm` timed out;
          never reports `disarmed=True` without an affirmative verified OFF response.
        - Staged lossless 12-bit archival: `pitrac-camd` writes only to `<dataset_dir>/_staging/<subdir>`,
          and `pitrac-web` promotes the sample (binding immutable `rigs/rig_<sha256_16>.json` + `admission.json`)
          STRICTLY AFTER pulse, dual-camera flash evidence, and disarm are all verified. Any failure deletes
          the staged directory so zero unverified samples remain in `dataset_dir`.
        """
        if confirm_live_flash is not True:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "Explicit literal confirm_live_flash=true required (verify garage clear, eyes clear, heatsink verified).",
                "disarmed": False,
            }
        try:
            target_a = float(target_amps)
        except (TypeError, ValueError):
            target_a = float("nan")
        if isinstance(target_amps, bool) or not math.isfinite(target_a):
            return {"ok": False, "error": "INVALID_TARGET_AMPS", "disarmed": False}
        target_a = max(0.5, min(6.0, target_a))
        p_us = max(10, min(80, int(pulse_us)))
        exp_us = max(20000, min(200000, int(exposure_us)))
        dgain = max(1, min(16, int(digital_gain)))

        clean_ds_dir, ds_err = _validate_safe_dataset_dir(
            dataset_dir, allowed_root=self.shots_root, forbid_charuco=True
        )
        if ds_err is not None:
            return {
                "ok": False,
                "error": "INVALID_DATASET_DIR",
                "message": ds_err,
                "disarmed": False,
            }
        validated_rig: Optional[Dict[str, Any]] = None
        server_timing_cal: Optional[Dict[str, Any]] = None
        if clean_ds_dir:
            validated_rig, rig_val_err = _validate_static_rig_snapshot(rig_snapshot)
            if rig_val_err is not None or validated_rig is None:
                return {
                    "ok": False,
                    "error": "RIG_SNAPSHOT_INVALID",
                    "message": rig_val_err or "Invalid rig calibration snapshot",
                    "disarmed": False,
                }
            raw_timing_cal = (
                self._flash_timing_calibration_fn()
                if self._flash_timing_calibration_fn is not None
                else None
            )
            server_timing_cal, timing_pre_err = _parse_server_flash_timing_calibration(raw_timing_cal)
            if timing_pre_err is not None or server_timing_cal is None:
                return {
                    "ok": False,
                    "error": "FLASH_TIMING_UNVERIFIED",
                    "message": timing_pre_err or "Server flash timing calibration is not verified",
                    "disarmed": False,
                }

        if self._flash_capture_fn is None:
            if not hasattr(socket, "AF_UNIX") or not Path(self.socket_path).exists():
                return {
                    "ok": False,
                    "error": "CAMD_UNAVAILABLE",
                    "message": f"pitrac-camd socket missing at {self.socket_path}",
                    "disarmed": False,
                }

        board_sock = board_manager._open_session_socket()
        lease_id: Optional[str] = None
        attempted_live_arm = False
        staircase: List[Dict[str, Any]] = []
        result: Optional[Dict[str, Any]] = None
        staged_path: Optional[Path] = None
        staged_subdir: str = ""
        flash_evidence: Dict[str, Any] = {}
        try:
            lease_resp = board_manager._call_on_socket(board_sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                return lease_resp
            lease_id = lease_resp["data"]["lease_id"]

            # Mark BEFORE sending so even a timeout/ambiguous arm triggers mandatory disarm!
            attempted_live_arm = True
            r_arm = board_manager._call_on_socket(
                board_sock,
                "run_supervised_cli",
                {"command": "strobe live on confirm", "intent": "web_guarded_flash_arm"},
            )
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
                # Safe coarse(+3%)/fine(+1%) staircase up to target_a (hard stop at >= 30% open-load < 0.1 A or 42% cap)
                reached_gate: Optional[int] = None
                last_amps = 0.0
                prev_pct = -1
                pct = 0
                fine_mode = False
                aborted = False
                while pct <= 42:
                    params: Dict[str, Any] = {"command": f"strobe gate {pct}", "intent": "web_flash_staircase"}
                    if prev_pct >= 30:
                        params["gate_percent"] = float(prev_pct)
                        params["measured_peak_amps"] = last_amps
                    r_g = board_manager._call_on_socket(board_sock, "run_supervised_cli", params)
                    g_data = r_g.get("data") if isinstance(r_g, dict) else {}
                    out_g = str((g_data or {}).get("output", str(r_g)))
                    if (
                        not r_g.get("ok")
                        or (g_data or {}).get("status", 1) != 0
                        or (g_data or {}).get("outcome", "done") != "done"
                        or "REFUSED" in out_g
                        or "ERR:" in out_g
                    ):
                        result = {"ok": False, "error": "STAIRCASE_STOPPED", "message": out_g.strip(), "staircase": staircase}
                        aborted = True
                        break
                    if step_pause_sec > 0:
                        time.sleep(min(step_pause_sec, 0.25))
                    r_p = board_manager._call_on_socket(
                        board_sock,
                        "run_supervised_cli",
                        {"command": "strobe pulse 20", "intent": "web_flash_staircase_pulse"},
                    )
                    p_data = r_p.get("data") if isinstance(r_p, dict) else {}
                    out_p = str((p_data or {}).get("output", str(r_p)))
                    amps = _parse_plateau_amps(out_p)
                    peak = _parse_peak_amps(out_p)
                    staircase.append({"gate_percent": pct, "amps": amps, "peak_amps": peak})
                    if (
                        not r_p.get("ok")
                        or (p_data or {}).get("status", 1) != 0
                        or (p_data or {}).get("outcome", "done") != "done"
                        or any(b in out_p for b in _PULSE_GUARD_MARKERS)
                    ):
                        result = {"ok": False, "error": "FIRMWARE_GUARD", "message": out_p.strip(), "staircase": staircase}
                        aborted = True
                        break
                    if pct >= 30 and (amps is None or amps < 0.1):
                        result = {
                            "ok": False,
                            "error": "OPEN_LOAD_STOP",
                            "message": f"Hard 30% open-load stop triggered at {pct}% ({amps} A < 0.1 A).",
                            "staircase": staircase,
                        }
                        aborted = True
                        break
                    if amps is not None and amps > 6.0:
                        result = {"ok": False, "error": "FLASH_CURRENT_CAP",
                                  "message": "Measured plateau exceeds the flash current cap; not issuing capture pulse.",
                                  "staircase": staircase}
                        aborted = True
                        break
                    if amps is not None and _guarded_staircase_target_reached(amps, target_a):
                        reached_gate = pct
                        break
                    if amps is not None:
                        last_amps = amps
                    prev_pct = pct
                    pct, fine_mode = _next_guarded_staircase_pct(pct, last_amps, target_a, fine_mode)

                if not aborted and reached_gate is None:
                    result = {
                        "ok": False,
                        "error": "TARGET_NOT_REACHED",
                        "message": f"Did not reach {target_a:.1f} A within safe 42% gate ceiling.",
                        "staircase": staircase,
                    }
                    aborted = True

                if not aborted:
                    req = {
                        "op": "flash_capture",
                        "exposure_us": exp_us,
                        "nframes": 8,
                        "yolo": bool(yolo),
                        "out_prefix": str(self.images_dir / "v4_flash"),
                        "swap_cameras": self._swap_cameras(),
                    }
                    if raw12:
                        req["raw12"] = True
                        req["digital_gain"] = dgain
                    if clean_ds_dir:
                        req["dataset_dir"] = clean_ds_dir
                        if dataset_tag:
                            req["dataset_tag"] = str(dataset_tag)[:48]
                    r_flash_holder: Dict[str, Any] = {}
                    pulse_timing: Dict[str, int] = {}

                    def _fire_board_pulse() -> Dict[str, Any]:
                        pulse_timing["start_ns"] = time.monotonic_ns()
                        r_fl = board_manager._call_on_socket(
                            board_sock,
                            "run_supervised_cli",
                            {"command": f"strobe pulse {p_us}", "intent": "web_guarded_flash_pulse"},
                        )
                        pulse_timing["end_ns"] = time.monotonic_ns()
                        r_flash_holder["resp"] = r_fl
                        return r_fl

                    if self._flash_capture_fn is not None:
                        cam_resp = self._flash_capture_fn(_fire_board_pulse, req)
                    else:
                        cam_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                        cam_sock.settimeout(self.timeout_sec)
                        try:
                            cam_sock.connect(self.socket_path)
                            cam_sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
                            fp = cam_sock.makefile("r", encoding="utf-8")
                            ready_line = fp.readline()
                            if not ready_line:
                                cam_resp = {"ok": False, "error": "CAMD_EOF", "message": "pitrac-camd closed before cameras_ready"}
                            else:
                                ready_obj = json.loads(ready_line)
                                if ready_obj.get("event") != "cameras_ready":
                                    cam_resp = ready_obj
                                else:
                                    time.sleep(0.18)
                                    _fire_board_pulse()
                                    final_line = fp.readline()
                                    if not final_line:
                                        cam_resp = {"ok": False, "error": "CAMD_EOF", "message": "pitrac-camd closed before final result"}
                                    else:
                                        cam_resp = json.loads(final_line)
                        finally:
                            cam_sock.close()

                    r_flash = r_flash_holder.get("resp")
                    if not isinstance(r_flash, dict):
                        result = {
                            "ok": False,
                            "error": "FLASH_PULSE_FAILED",
                            "message": "Board strobe pulse was not executed during flash capture.",
                            "staircase": staircase,
                        }
                    else:
                        cam_data = cam_resp.get("data") if isinstance(cam_resp.get("data"), dict) else {}
                        if clean_ds_dir and cam_data.get("staging_dir"):
                            staged_path = Path(str(cam_data["staging_dir"]))
                            staged_subdir = str(cam_data.get("shot_subdir") or staged_path.name)
                        if isinstance(cam_data.get("flash_evidence"), dict):
                            flash_evidence = dict(cam_data["flash_evidence"])

                        flash_data = r_flash.get("data") if isinstance(r_flash.get("data"), dict) else {}
                        flash_output = str(flash_data.get("output", ""))
                        measured_plateau = _parse_plateau_amps(flash_output)
                        measured_peak = _parse_peak_amps(flash_output)
                        pulse_clean = (
                            r_flash.get("ok") is True
                            and flash_data.get("complete") is True
                            and flash_data.get("outcome") == "done"
                            and flash_data.get("status") == 0
                            and not any(b in flash_output for b in _PULSE_GUARD_MARKERS)
                            and measured_plateau is not None
                            and 0.0 < measured_plateau <= 6.0
                        )
                        evidence_ok = True
                        evidence_err_code = "FLASH_EVIDENCE_FAILED"
                        evidence_err = ""
                        witness_err: Optional[str] = None
                        if clean_ds_dir:
                            evidence_ok, evidence_err_code, evidence_err, flash_evidence = (
                                _verify_commanded_flash_window(
                                    flash_evidence,
                                    cam_data,
                                    exp_us,
                                    int(pulse_timing.get("start_ns", 0)),
                                    int(pulse_timing.get("end_ns", 0)),
                                    timing_cal=server_timing_cal,
                                )
                            )
                            if evidence_ok and validated_rig is not None:
                                witness_err = _verify_captured_camera_witnesses(validated_rig, cam_data)
                        if not pulse_clean:
                            result = {
                                "ok": False,
                                "error": "FLASH_PULSE_FAILED",
                                "message": (
                                    "Board strobe pulse did not complete cleanly: "
                                    f"{flash_output.strip() or r_flash.get('message') or r_flash}"
                                ),
                                "staircase": staircase,
                                "flash": {
                                    "gate_percent": reached_gate,
                                    "pulse_us": p_us,
                                    "measured_amps": measured_plateau,
                                    "peak_amps": measured_peak,
                                    "raw_readback": flash_output.strip(),
                                },
                            }
                        elif not cam_resp.get("ok"):
                            result = cam_resp
                        elif not evidence_ok:
                            result = {
                                "ok": False,
                                "error": evidence_err_code,
                                "message": evidence_err,
                                "staircase": staircase,
                                "flash_evidence": flash_evidence,
                            }
                        elif witness_err is not None:
                            result = {
                                "ok": False,
                                "error": "RIG_WITNESS_MISMATCH",
                                "message": witness_err,
                                "staircase": staircase,
                            }
                        else:
                            ts = int(time.time() * 1000)
                            data = self._with_camera_roi(cam_resp.get("data", {}))
                            for role in ("cam0", "cam1"):
                                if isinstance(data.get(role), dict) and "path" in data[role]:
                                    fname = Path(data[role]["path"]).name
                                    data[role]["image_url"] = f"/images/{fname}?t={ts}"
                            data["flash"] = {
                                "gate_percent": reached_gate,
                                "pulse_us": p_us,
                                "measured_amps": measured_plateau,
                                "peak_amps": measured_peak,
                                "raw_readback": flash_output.strip(),
                                "staircase": staircase,
                                "pulse_window_start_ns": int(pulse_timing.get("start_ns", 0)),
                                "pulse_window_end_ns": int(pulse_timing.get("end_ns", 0)),
                            }
                            result = {"ok": True, "data": data}
        except Exception as exc:
            result = {
                "ok": False,
                "error": type(exc).__name__,
                "message": str(exc),
                "staircase": staircase,
            }
        finally:
            can_call = board_sock is not None or getattr(board_manager, "_rpc_fn", None) is not None
            disarmed_verified = False
            disarm_detail = ""
            if attempted_live_arm and can_call:
                try:
                    r_off = board_manager._call_on_socket(
                        board_sock,
                        "run_supervised_cli",
                        {"command": "strobe live off", "intent": "mandatory_disarm"},
                    )
                    disarmed_verified = is_verified_disarm_response(r_off)
                    if not disarmed_verified:
                        disarm_detail = str((r_off.get("data") or {}).get("output") or r_off.get("message") or r_off)
                except Exception as exc:
                    disarmed_verified = False
                    disarm_detail = str(exc)
            if lease_id is not None and can_call:
                try:
                    board_manager._call_on_socket(board_sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
            if board_sock is not None:
                board_sock.close()

            if result is not None:
                if attempted_live_arm and not disarmed_verified:
                    if result.get("ok"):
                        prev_data = dict(result.get("data") or {})
                        prev_data["disarmed"] = False
                        result = {
                            "ok": False,
                            "error": "DISARM_UNVERIFIED",
                            "message": (
                                "Flash capture finished but strobe disarm to DRY could NOT be verified "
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

            # Staged dataset admission gate: promote <dataset_dir>/_staging/<subdir> ONLY
            # after pulse, commanded-pulse flash evidence, physical witnesses, AND strobe
            # disarm are ALL verified! Missing stage or promotion I/O failure returns an
            # explicit ARCHIVE_PROMOTION_FAILED error and deletes any leftover staging dir.
            if clean_ds_dir:
                admitted_ok = (
                    result is not None
                    and result.get("ok") is True
                    and disarmed_verified is True
                )
                if admitted_ok:
                    if staged_path is None or not staged_path.is_dir():
                        result = {
                            "ok": False,
                            "error": "ARCHIVE_PROMOTION_FAILED",
                            "message": f"Staged static flash directory missing before promotion: {staged_path}",
                            "disarmed": bool(disarmed_verified),
                        }
                    else:
                        try:
                            ds_root_path = Path(clean_ds_dir)
                            rig_sha, rig_rel, rig_err = _write_verified_immutable_rig_snapshot(
                                ds_root_path, validated_rig or {}
                            )
                            if rig_err is not None or not rig_sha or not rig_rel:
                                shutil.rmtree(staged_path, ignore_errors=True)
                                result = {
                                    "ok": False,
                                    "error": "RIG_SNAPSHOT_FAILED",
                                    "message": rig_err or "Failed binding immutable rig snapshot",
                                    "disarmed": bool(disarmed_verified),
                                }
                            else:
                                flash_info = (result.get("data") or {}).get("flash", {})
                                admission = {
                                    "schema_version": 1,
                                    "admitted": True,
                                    "admitted_utc": datetime.datetime.now(datetime.timezone.utc).strftime(
                                        "%Y-%m-%dT%H:%M:%S.%f"
                                    )[:-3] + "Z",
                                    "rig_sha256": rig_sha,
                                    "rig_file": rig_rel,
                                    "disarmed_verified": True,
                                    "pulse_clean": True,
                                    "flash": flash_info,
                                    "flash_evidence": flash_evidence,
                                }
                                adm_tmp = staged_path / "admission.json.tmp"
                                adm_dst = staged_path / "admission.json"
                                adm_tmp.write_text(
                                    json.dumps(admission, sort_keys=True, indent=2) + "\n", encoding="utf-8"
                                )
                                _ensure_shared_posix_mode(adm_tmp, 0o664, is_dir=False)
                                os.replace(adm_tmp, adm_dst)
                                _ensure_shared_posix_mode(adm_dst, 0o664, is_dir=False)
                                # Verify staged directory shared-group permissions BEFORE publishing
                                # so os.replace(staged_path, dest_dir) is strictly the FINAL filesystem op!
                                _ensure_shared_posix_mode(staged_path, 0o2775, is_dir=True)

                                dest_name = staged_subdir or staged_path.name
                                dest_dir = ds_root_path / dest_name
                                suffix = 1
                                while dest_dir.exists():
                                    dest_dir = ds_root_path / f"{dest_name}_{suffix}"
                                    suffix += 1
                                os.replace(staged_path, dest_dir)
                                result["data"].pop("staging_dir", None)
                                result["data"]["archive_dir"] = str(dest_dir)
                                result["data"]["rig_sha256"] = rig_sha
                                result["data"]["rig_file"] = rig_rel
                                result["data"]["admitted"] = True
                        except PermissionError as exc:
                            shutil.rmtree(staged_path, ignore_errors=True)
                            result = {
                                "ok": False,
                                "error": "ARCHIVE_PROVISIONING_ERROR",
                                "message": str(exc),
                                "disarmed": bool(disarmed_verified),
                            }
                        except OSError as exc:
                            shutil.rmtree(staged_path, ignore_errors=True)
                            result = {
                                "ok": False,
                                "error": "ARCHIVE_PROMOTION_FAILED",
                                "message": f"Failed promoting staged static sample: {exc}",
                                "disarmed": bool(disarmed_verified),
                            }
                elif staged_path is not None:
                    shutil.rmtree(staged_path, ignore_errors=True)
                    if result is not None and isinstance(result.get("data"), dict):
                        result["data"].pop("staging_dir", None)
                        result["data"]["admitted"] = False
        assert result is not None
        return result

    def capture_ambient_raw12_pair(
        self,
        *,
        dataset_dir: str,
        dataset_tag: str = "dark",
        exposure_us: int = 25000,
    ) -> Dict[str, Any]:
        """Capture a lossless dark/ambient RAW12 stereo pair into a dedicated dataset destination.

        Strictly forbids writing into the active ChArUco calibration directory (`charuco_v4`).
        """
        clean_ds_dir, ds_err = _validate_safe_dataset_dir(
            dataset_dir, allowed_root=self.shots_root, forbid_charuco=True
        )
        if ds_err is not None or not clean_ds_dir:
            return {
                "ok": False,
                "error": "INVALID_DATASET_DIR",
                "message": ds_err or "dataset_dir is required under /var/lib/pitrac/shots/",
            }
        exp_us = max(100, min(250000, int(exposure_us)))
        now_utc = datetime.datetime.now(datetime.timezone.utc)
        compact = now_utc.strftime("%Y%m%dT%H%M%S") + f"_{now_utc.microsecond // 1000:03d}Z"
        safe_tag = _sanitize_dataset_tag(dataset_tag, default="dark")
        base_sample_dir = f"{clean_ds_dir}/{compact}_{safe_tag}"
        sample_dir = base_sample_dir
        suffix = 1
        while Path(sample_dir).exists():
            sample_dir = f"{base_sample_dir}_{suffix}"
            suffix += 1
        with self._capture_lock:
            resp = self._call(
                {
                    "op": "capture_raw12",
                    "session_dir": sample_dir,
                    "frame_index": 0,
                    "exposure_us": exp_us,
                }
            )
        if not resp.get("ok"):
            return resp
        meta = {
            "schema_version": 1,
            "capture_source": "pitrac-camd:capture_raw12_ambient",
            "tag": safe_tag,
            "captured_utc": now_utc.strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z",
            "exposure_us": exp_us,
            "bit_depth": 12,
            "is_linear": True,
            "raw_pixel_format": "Y12P",
            "cam0_raw12": "cam0/frame_0000.raw12",
            "cam1_raw12": "cam1/frame_0000.raw12",
        }
        sample_path = Path(sample_dir)
        if sample_path.is_dir():
            tmp = sample_path / "meta.json.tmp"
            tmp.write_text(json.dumps(meta, sort_keys=True, indent=2) + "\n", encoding="utf-8")
            os.replace(tmp, sample_path / "meta.json")
        data = dict(resp.get("data") or {})
        data["archive_dir"] = sample_dir
        data["meta"] = meta
        return {"ok": True, "data": data}

    # ------------------------------------------------------------------
    # Interactive M5a RAW12 (Y12P) ChArUco Calibration Workflow
    # ------------------------------------------------------------------

    def _next_raw12_frame_index_locked(self) -> int:
        max_idx = 0
        for role in ("cam0", "cam1"):
            d = self.charuco_dir / role
            if not d.exists():
                continue
            for p in d.glob("*.raw12"):
                m = _FRAME_INDEX_RE.match(p.name)
                if m:
                    idx = int(m.group(1))
                    if idx > max_idx:
                        max_idx = idx
        return max_idx + 1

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

    def _publish_raw12_staging_atomic(
        self,
        *,
        staging_dir: Path,
        dest_base: Path,
        frame_index: int,
    ) -> Tuple[Path, Path]:
        """Atomically publish validated cam0/cam1 RAW12 files from staging_dir into dest_base."""
        fname = f"frame_{frame_index:04d}.raw12"
        src0 = staging_dir / "cam0" / fname
        src1 = staging_dir / "cam1" / fname
        dst0, dst1 = (dest_base / cam / fname for cam in ("cam0", "cam1"))
        if frame_index == 0:
            # Rename whole synchronized directory generations. Never expose
            # CAM0 from one generation with CAM1 from another. Keep the old
            # generation on publish failure; readers use the capture lock.
            if sys.platform.startswith("linux") and dest_base.exists():
                # Linux ext4: exchange the two nonempty directory entries in
                # one filesystem operation; no mixed or missing pair even on crash.
                import ctypes
                libc = ctypes.CDLL(None, use_errno=True)
                exchange = getattr(libc, "renameat2", None)
                if exchange is None or exchange(-100, os.fsencode(staging_dir), -100, os.fsencode(dest_base), 2):
                    raise OSError(ctypes.get_errno(), "Atomic world pose exchange unavailable")
            else:
                # Portable offline-host fallback. Restore the old generation
                # if the second rename fails; leave it intact on initial failure.
                prior = self.charuco_dir / ".world_previous"
                if prior.exists():
                    if dest_base.exists():
                        shutil.rmtree(prior)
                    else:
                        os.replace(prior, dest_base)
                if dest_base.exists():
                    os.replace(dest_base, prior)
                try:
                    os.replace(staging_dir, dest_base)
                except OSError:
                    if prior.exists():
                        os.replace(prior, dest_base)
                    raise
                shutil.rmtree(prior, ignore_errors=True)
        else:
            for path in (dst0, dst1):
                path.parent.mkdir(parents=True, exist_ok=True)
            os.replace(src0, dst0)
            try:
                os.replace(src1, dst1)
            except OSError:
                dst0.unlink(missing_ok=True)
                raise
        return dst0, dst1

    def _capture_raw12_pair_atomic(
        self,
        *,
        dest_base: Path,
        frame_index: int,
        exposure_us: int,
    ) -> Dict[str, Any]:
        """Stage RAW12 pair into an isolated temp subdir and atomically replace into dest_base."""
        self.charuco_dir.mkdir(parents=True, exist_ok=True)
        staging_dir = self.charuco_dir / f".staging_{uuid.uuid4().hex}"
        staging_dir.mkdir(mode=0o770)
        if os.name == "posix":
            staging_dir.chmod(0o770)
        # camd is a separate UID with supplementary group pitrac-web. Both
        # role dirs must remain web-owned so publication and cleanup work.
        for role in ("cam0", "cam1"):
            child = staging_dir / role
            child.mkdir()
            if os.name == "posix":
                child.chmod(0o770)
        try:
            try:
                resp = self._call(
                    {
                        "op": "capture_raw12",
                        "exposure_us": max(100, min(250000, int(exposure_us))),
                        "session_dir": str(staging_dir),
                        "frame_index": frame_index,
                    }
                )
            except CamDaemonUnavailableError as exc:
                return {"ok": False, "error": "CAMD_UNAVAILABLE", "message": str(exc)}
            if not resp.get("ok"):
                return resp

            fname = f"frame_{frame_index:04d}.raw12"
            src0 = staging_dir / "cam0" / fname
            src1 = staging_dir / "cam1" / fname
            if not (src0.is_file() and src0.stat().st_size > 0 and src1.is_file() and src1.stat().st_size > 0):
                return {
                    "ok": False,
                    "error": "INCOMPLETE_RAW12_PAIR",
                    "message": "RAW12 capture did not produce both non-empty CAM0 and CAM1 frames; existing files preserved.",
                }

            dst0, dst1 = self._publish_raw12_staging_atomic(
                staging_dir=staging_dir, dest_base=dest_base, frame_index=frame_index
            )

            ts = int(time.time() * 1000)
            data = dict(resp.get("data", {}))
            for role, final_path in (("cam0", dst0), ("cam1", dst1)):
                if role in data and isinstance(data[role], dict):
                    data[role] = dict(data[role])
                    data[role]["raw12_path"] = str(final_path)
                    if "preview_path" in data[role]:
                        pp = data[role]["preview_path"]
                        data[role]["image_url"] = f"/images/{Path(pp).name}?t={ts}"
                        data[role]["charuco"] = _count_charuco_corners_in_jpeg(pp)
            data["frame_index"] = frame_index
            data["session"] = self.get_charuco_session_status()
            return {"ok": True, "data": data}
        except OSError as exc:
            return {"ok": False, "error": "PAIR_PUBLISH_FAILED", "message": str(exc)}
        finally:
            shutil.rmtree(staging_dir, ignore_errors=True)

    def _capture_raw12_flash_pair_atomic(
        self,
        board_manager: Any,
        *,
        dest_base: Path,
        frame_index: int,
        confirm_live_flash: bool = False,
        target_amps: float = 4.0,
        pulse_us: int = 70,
        exposure_us: int = 120000,
        digital_gain: int = 2,
        step_pause_sec: float = 0.10,
    ) -> Dict[str, Any]:
        """Guarded single-flash RAW12 ChArUco capture with mandatory verified strobe disarm.

        Enforces the exact same hardware safety caps as `capture_guarded_flash_snapshot`
        (strict literal `confirm_live_flash is True`, target_amps <= 6.0 A, pulse_us <= 80 us,
        coarse(+3%)/fine(+1%) staircase with >= 30% open-load stop, verified `strobe live off` in finally)
        and only publishes into `charuco_v4/` after verifying pulse completion, dual-camera
        flash evidence, and verified disarm.
        """
        if board_manager is None:
            return {
                "ok": False,
                "error": "BOARD_UNAVAILABLE",
                "message": "Board manager unavailable for strobe-lit ChArUco capture.",
                "disarmed": False,
            }
        if confirm_live_flash is not True:
            return {
                "ok": False,
                "error": "CONFIRMATION_REQUIRED",
                "message": "Explicit literal confirm_live_flash=true required (verify garage clear, eyes clear, heatsink verified).",
                "disarmed": False,
            }
        try:
            target_a = float(target_amps)
        except (TypeError, ValueError):
            target_a = float("nan")
        if isinstance(target_amps, bool) or not math.isfinite(target_a):
            return {"ok": False, "error": "INVALID_TARGET_AMPS", "disarmed": False}
        target_a = max(0.5, min(6.0, target_a))
        p_us = max(10, min(80, int(pulse_us)))
        exp_us = max(40000, min(200000, int(exposure_us)))
        dgain = max(1, min(16, int(digital_gain)))

        if self._flash_capture_fn is None:
            if not hasattr(socket, "AF_UNIX") or not Path(self.socket_path).exists():
                return {
                    "ok": False,
                    "error": "CAMD_UNAVAILABLE",
                    "message": f"pitrac-camd socket missing at {self.socket_path}",
                    "disarmed": False,
                }

        self.charuco_dir.mkdir(parents=True, exist_ok=True)
        flash_stage_root = self.charuco_dir / f"_flash_stage_{uuid.uuid4().hex}"
        publish_staging_dir = self.charuco_dir / f".staging_{uuid.uuid4().hex}"
        flash_stage_root.mkdir(mode=0o770)
        publish_staging_dir.mkdir(mode=0o770)
        if os.name == "posix":
            flash_stage_root.chmod(0o770)
            publish_staging_dir.chmod(0o770)
        for role in ("cam0", "cam1"):
            child = publish_staging_dir / role
            child.mkdir()
            if os.name == "posix":
                child.chmod(0o770)

        board_sock = board_manager._open_session_socket()
        lease_id: Optional[str] = None
        attempted_live_arm = False
        staircase: List[Dict[str, Any]] = []
        result: Optional[Dict[str, Any]] = None
        staged_path: Optional[Path] = None
        flash_evidence: Dict[str, Any] = {}
        cam_resp: Dict[str, Any] = {}
        flash_meta: Dict[str, Any] = {}
        pulse_clean = False
        disarmed_verified = False
        disarm_detail = ""

        try:
            lease_resp = board_manager._call_on_socket(board_sock, "acquire_lease", {"kind": "SUPERVISED_CAL"})
            if not lease_resp.get("ok"):
                result = dict(lease_resp)
                result.setdefault("disarmed", True)
            else:
                lease_id = lease_resp["data"]["lease_id"]
                attempted_live_arm = True
                r_arm = board_manager._call_on_socket(
                    board_sock,
                    "run_supervised_cli",
                    {"command": "strobe live on confirm", "intent": "web_charuco_flash_arm"},
                )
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
                    reached_gate: Optional[int] = None
                    last_amps = 0.0
                    prev_pct = -1
                    pct = 0
                    fine_mode = False
                    aborted = False
                    while pct <= 42:
                        params: Dict[str, Any] = {"command": f"strobe gate {pct}", "intent": "web_charuco_staircase"}
                        if prev_pct >= 30:
                            params["gate_percent"] = float(prev_pct)
                            params["measured_peak_amps"] = last_amps
                        r_g = board_manager._call_on_socket(board_sock, "run_supervised_cli", params)
                        g_data = r_g.get("data") if isinstance(r_g, dict) else {}
                        out_g = str((g_data or {}).get("output", str(r_g)))
                        if (
                            not r_g.get("ok")
                            or (g_data or {}).get("status", 1) != 0
                            or (g_data or {}).get("outcome", "done") != "done"
                            or "REFUSED" in out_g
                            or "ERR:" in out_g
                        ):
                            result = {"ok": False, "error": "STAIRCASE_STOPPED", "message": out_g.strip(), "staircase": staircase}
                            aborted = True
                            break
                        if step_pause_sec > 0:
                            time.sleep(min(step_pause_sec, 0.25))
                        r_p = board_manager._call_on_socket(
                            board_sock,
                            "run_supervised_cli",
                            {"command": "strobe pulse 20", "intent": "web_charuco_staircase_pulse"},
                        )
                        p_data = r_p.get("data") if isinstance(r_p, dict) else {}
                        out_p = str((p_data or {}).get("output", str(r_p)))
                        amps = _parse_plateau_amps(out_p)
                        peak = _parse_peak_amps(out_p)
                        staircase.append({"gate_percent": pct, "amps": amps, "peak_amps": peak})
                        if (
                            not r_p.get("ok")
                            or (p_data or {}).get("status", 1) != 0
                            or (p_data or {}).get("outcome", "done") != "done"
                            or any(b in out_p for b in _PULSE_GUARD_MARKERS)
                        ):
                            result = {"ok": False, "error": "FIRMWARE_GUARD", "message": out_p.strip(), "staircase": staircase}
                            aborted = True
                            break
                        if pct >= 30 and (amps is None or amps < 0.1):
                            result = {
                                "ok": False,
                                "error": "OPEN_LOAD_STOP",
                                "message": f"STOPPED at {pct}% gate: ADC0 plateau < 0.1 A (open/unconnected LED bank?).",
                                "staircase": staircase,
                            }
                            aborted = True
                            break
                        if amps is not None and amps > 6.0:
                            result = {
                                "ok": False,
                                "error": "FLASH_CURRENT_CAP",
                                "message": "Measured plateau exceeds 6.0 A guarded flash cap; not issuing ChArUco pulse.",
                                "staircase": staircase,
                            }
                            aborted = True
                            break
                        if amps is not None and _guarded_staircase_target_reached(amps, target_a):
                            reached_gate = pct
                            break
                        if amps is not None:
                            last_amps = amps
                        prev_pct = pct
                        pct, fine_mode = _next_guarded_staircase_pct(pct, last_amps, target_a, fine_mode)

                    if not aborted and reached_gate is None:
                        result = {
                            "ok": False,
                            "error": "TARGET_NOT_REACHED",
                            "message": f"Did not reach {target_a:.1f} A within safe 42% gate ceiling.",
                            "staircase": staircase,
                        }
                        aborted = True

                    if not aborted:
                        req = {
                            "op": "flash_capture",
                            "exposure_us": exp_us,
                            "nframes": 8,
                            "yolo": False,
                            "raw12": True,
                            "full_frame": True,
                            "digital_gain": dgain,
                            "out_prefix": str(self.images_dir / "v4_cal"),
                            "dataset_dir": str(flash_stage_root),
                            "dataset_tag": "charuco",
                            "swap_cameras": self._swap_cameras(),
                        }
                        r_flash_holder: Dict[str, Any] = {}

                        def _fire_board_pulse() -> Dict[str, Any]:
                            r_fl = board_manager._call_on_socket(
                                board_sock,
                                "run_supervised_cli",
                                {"command": f"strobe pulse {p_us}", "intent": "web_charuco_flash_pulse"},
                            )
                            r_flash_holder["resp"] = r_fl
                            return r_fl

                        if self._flash_capture_fn is not None:
                            cam_resp = self._flash_capture_fn(_fire_board_pulse, req)
                        else:
                            cam_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                            cam_sock.settimeout(self.timeout_sec)
                            try:
                                cam_sock.connect(self.socket_path)
                                cam_sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
                                fp = cam_sock.makefile("r", encoding="utf-8")
                                ready_line = fp.readline()
                                if not ready_line:
                                    cam_resp = {"ok": False, "error": "CAMD_EOF", "message": "pitrac-camd closed before cameras_ready"}
                                else:
                                    ready_obj = json.loads(ready_line)
                                    if ready_obj.get("event") != "cameras_ready":
                                        cam_resp = ready_obj
                                    else:
                                        time.sleep(0.18)
                                        _fire_board_pulse()
                                        final_line = fp.readline()
                                        if not final_line:
                                            cam_resp = {"ok": False, "error": "CAMD_EOF", "message": "pitrac-camd closed before final result"}
                                        else:
                                            cam_resp = json.loads(final_line)
                            finally:
                                cam_sock.close()

                        r_flash = r_flash_holder.get("resp")
                        if not isinstance(r_flash, dict):
                            result = {
                                "ok": False,
                                "error": "FLASH_PULSE_FAILED",
                                "message": "Board strobe pulse was not executed during ChArUco flash capture.",
                                "staircase": staircase,
                            }
                        else:
                            cam_data = cam_resp.get("data") if isinstance(cam_resp.get("data"), dict) else {}
                            if cam_data.get("staging_dir"):
                                staged_path = Path(str(cam_data["staging_dir"]))
                            if isinstance(cam_data.get("flash_evidence"), dict):
                                flash_evidence = dict(cam_data["flash_evidence"])

                            flash_data = r_flash.get("data") if isinstance(r_flash.get("data"), dict) else {}
                            flash_output = str(flash_data.get("output", ""))
                            measured_plateau = _parse_plateau_amps(flash_output)
                            measured_peak = _parse_peak_amps(flash_output)
                            flash_meta = {
                                "gate_percent": reached_gate,
                                "pulse_us": p_us,
                                "measured_amps": measured_plateau,
                                "peak_amps": measured_peak,
                                "raw_readback": flash_output.strip(),
                            }
                            pulse_clean = (
                                r_flash.get("ok") is True
                                and flash_data.get("complete") is True
                                and flash_data.get("outcome") == "done"
                                and flash_data.get("status") == 0
                                and not any(b in flash_output for b in _PULSE_GUARD_MARKERS)
                                and measured_plateau is not None
                                and 0.0 < measured_plateau <= 6.0
                            )
                            if not pulse_clean:
                                result = {
                                    "ok": False,
                                    "error": "FLASH_PULSE_FAILED",
                                    "message": (
                                        "Board strobe pulse did not complete cleanly: "
                                        f"{flash_output.strip() or r_flash.get('message') or r_flash}"
                                    ),
                                    "flash": flash_meta,
                                    "staircase": staircase,
                                }
                            elif not cam_resp.get("ok"):
                                result = dict(cam_resp)
                            else:
                                # Dual-camera flash illumination check: accept camd's strict `ok`,
                                # or genuine frame-wide 12-bit mean jump on BOTH cameras with overlapping
                                # exposures (handles a single static saturated background window pixel).
                                skew = flash_evidence.get("pair_skew_ms")
                                max_skew = flash_evidence.get("max_pair_skew_ms")
                                dm0 = flash_evidence.get("cam0_delta_mean")
                                dm1 = flash_evidence.get("cam1_delta_mean")
                                overlap_ok = (
                                    isinstance(skew, (int, float))
                                    and isinstance(max_skew, (int, float))
                                    and math.isfinite(float(skew))
                                    and math.isfinite(float(max_skew))
                                    and float(skew) < float(max_skew)
                                )
                                mean_jump_ok = (
                                    isinstance(dm0, (int, float))
                                    and isinstance(dm1, (int, float))
                                    and float(dm0) >= 3.0
                                    and float(dm1) >= 3.0
                                )
                                if not (flash_evidence.get("ok") is True or (overlap_ok and mean_jump_ok)):
                                    result = {
                                        "ok": False,
                                        "error": "FLASH_EVIDENCE_FAILED",
                                        "message": (
                                            "Both cameras did not clearly see the strobe flash "
                                            f"(dmean0={dm0}, dmean1={dm1}, skew={skew}ms); frame not saved — retry."
                                        ),
                                        "flash": flash_meta,
                                        "flash_evidence": flash_evidence,
                                    }
        except Exception as exc:
            result = {
                "ok": False,
                "error": type(exc).__name__,
                "message": str(exc),
                "staircase": staircase,
            }
        finally:
            can_call = board_sock is not None or getattr(board_manager, "_rpc_fn", None) is not None
            if attempted_live_arm and can_call:
                try:
                    r_off = board_manager._call_on_socket(
                        board_sock,
                        "run_supervised_cli",
                        {"command": "strobe live off", "intent": "mandatory_charuco_disarm"},
                    )
                    disarmed_verified = is_verified_disarm_response(r_off)
                    if not disarmed_verified:
                        disarm_detail = str((r_off.get("data") or {}).get("output") or r_off.get("message") or r_off)
                except Exception as exc:
                    disarmed_verified = False
                    disarm_detail = str(exc)
            if lease_id is not None and can_call:
                try:
                    board_manager._call_on_socket(board_sock, "release_lease", {"lease_id": lease_id})
                except Exception:
                    pass
            if board_sock is not None:
                board_sock.close()

        # Publish into charuco_v4 ONLY AFTER clean pulse, dual-camera flash evidence, AND verified disarm!
        try:
            if result is None:
                if not disarmed_verified:
                    result = {
                        "ok": False,
                        "error": "DISARM_UNVERIFIED",
                        "message": (
                            "Strobe disarm could not be affirmatively verified; ChArUco pair withheld "
                            f"(run Reconcile immediately). Detail: {disarm_detail}"
                        ),
                        "disarmed": False,
                        "flash": flash_meta,
                    }
                elif staged_path is None:
                    result = {
                        "ok": False,
                        "error": "INCOMPLETE_RAW12_PAIR",
                        "message": "pitrac-camd did not return a RAW12 staging directory for flash capture.",
                        "disarmed": True,
                        "flash": flash_meta,
                    }
                else:
                    raw0_src = staged_path / "cam0.raw12"
                    raw1_src = staged_path / "cam1.raw12"
                    if not (raw0_src.is_file() and raw0_src.stat().st_size > 0 and raw1_src.is_file() and raw1_src.stat().st_size > 0):
                        result = {
                            "ok": False,
                            "error": "INCOMPLETE_RAW12_PAIR",
                            "message": "Flash RAW12 capture did not produce both non-empty cam0.raw12 and cam1.raw12 files.",
                            "disarmed": True,
                            "flash": flash_meta,
                        }
                    else:
                        fname = f"frame_{frame_index:04d}.raw12"
                        max12_0 = _compute_y12p_max12(raw0_src)
                        max12_1 = _compute_y12p_max12(raw1_src)
                        size0 = raw0_src.stat().st_size
                        size1 = raw1_src.stat().st_size
                        os.replace(raw0_src, publish_staging_dir / "cam0" / fname)
                        os.replace(raw1_src, publish_staging_dir / "cam1" / fname)
                        dst0, dst1 = self._publish_raw12_staging_atomic(
                            staging_dir=publish_staging_dir, dest_base=dest_base, frame_index=frame_index
                        )
                        ts = int(time.time() * 1000)
                        cam_data = cam_resp.get("data") if isinstance(cam_resp.get("data"), dict) else {}
                        out_data: Dict[str, Any] = {
                            "exposure_us": exp_us,
                            "frame_index": frame_index,
                            "strobe_lit": True,
                            "disarmed": True,
                            "flash": flash_meta,
                            "flash_evidence": flash_evidence,
                        }
                        for role, final_path, fsize, m12 in (
                            ("cam0", dst0, size0, max12_0),
                            ("cam1", dst1, size1, max12_1),
                        ):
                            c_in = cam_data.get(role) if isinstance(cam_data.get(role), dict) else {}
                            c_out = dict(c_in)
                            w = int(c_out.get("width") or 1600)
                            c_out["raw12_path"] = str(final_path)
                            c_out["bytes_used"] = int(fsize)
                            c_out["bytes_per_line"] = (w * 3) // 2
                            if m12 is not None:
                                c_out["max12"] = m12
                            pp = c_out.get("path") or c_out.get("preview_path")
                            if pp:
                                c_out["preview_path"] = str(pp)
                                c_out["image_url"] = f"/images/{Path(str(pp)).name}?t={ts}"
                                c_out["charuco"] = _count_charuco_corners_in_jpeg(str(pp))
                            out_data[role] = c_out
                        out_data["session"] = self.get_charuco_session_status()
                        result = {"ok": True, "disarmed": True, "data": out_data}
            else:
                result["disarmed"] = bool(disarmed_verified) if attempted_live_arm else True
                if attempted_live_arm and not disarmed_verified:
                    result["disarm_error"] = disarm_detail or "strobe live off was not affirmatively verified"
        except OSError as exc:
            result = {
                "ok": False,
                "error": "PAIR_PUBLISH_FAILED",
                "message": str(exc),
                "disarmed": bool(disarmed_verified) if attempted_live_arm else True,
            }
        finally:
            shutil.rmtree(flash_stage_root, ignore_errors=True)
            shutil.rmtree(publish_staging_dir, ignore_errors=True)

        assert result is not None
        return result

    def capture_charuco_raw12_pair(
        self,
        *,
        exposure_us: int = 25000,
        use_strobe: bool = False,
        board_manager: Any = None,
        confirm_live_flash: bool = False,
        target_amps: float = 4.0,
        pulse_us: int = 70,
    ) -> Dict[str, Any]:
        if self.is_guided_session_active():
            return {
                "ok": False,
                "error": "GUIDED_SESSION_ACTIVE",
                "message": "Stop the active guided sweep before manual RAW12 capture.",
            }
        with self._capture_lock:
            if self.is_guided_session_active():
                return {"ok": False, "error": "GUIDED_SESSION_ACTIVE"}
            next_idx = self._next_raw12_frame_index_locked()
            if use_strobe:
                return self._capture_raw12_flash_pair_atomic(
                    board_manager,
                    dest_base=self.charuco_dir,
                    frame_index=next_idx,
                    confirm_live_flash=confirm_live_flash,
                    target_amps=target_amps,
                    pulse_us=pulse_us,
                    exposure_us=exposure_us,
                )
            return self._capture_raw12_pair_atomic(
                dest_base=self.charuco_dir,
                frame_index=next_idx,
                exposure_us=exposure_us,
            )

    def capture_world_pose_raw12_pair(
        self,
        *,
        exposure_us: int = 25000,
        use_strobe: bool = False,
        board_manager: Any = None,
        confirm_live_flash: bool = False,
        target_amps: float = 4.0,
        pulse_us: int = 70,
    ) -> Dict[str, Any]:
        """Atomically capture and replace one synchronized RAW12 ChArUco pair for world-axis registration (M6)."""
        if self.is_guided_session_active():
            return {
                "ok": False,
                "error": "GUIDED_SESSION_ACTIVE",
                "message": "Use Tag Live Frame as World or stop the active guided sweep first.",
            }
        with self._capture_lock:
            if self.is_guided_session_active():
                return {"ok": False, "error": "GUIDED_SESSION_ACTIVE"}
            if use_strobe:
                return self._capture_raw12_flash_pair_atomic(
                    board_manager,
                    dest_base=self.charuco_dir / "world",
                    frame_index=0,
                    confirm_live_flash=confirm_live_flash,
                    target_amps=target_amps,
                    pulse_us=pulse_us,
                    exposure_us=exposure_us,
                )
            return self._capture_raw12_pair_atomic(
                dest_base=self.charuco_dir / "world",
                frame_index=0,
                exposure_us=exposure_us,
            )

    def reset_charuco_session(self) -> Dict[str, Any]:
        if self.is_guided_session_active():
            return {
                "ok": False,
                "error": "GUIDED_SESSION_ACTIVE",
                "message": "Stop the active guided sweep before resetting the ChArUco session.",
            }
        with self._capture_lock:
            with self._guided_lock:
                if self._guided_session is not None and not self._guided_session._done_event.is_set():
                    return {"ok": False, "error": "GUIDED_SESSION_ACTIVE"}
                self._guided_session = None
            if self.charuco_dir.exists():
                for base in (self.charuco_dir, self.charuco_dir / "world"):
                    for sub in ("cam0", "cam1"):
                        p = base / sub
                        if p.exists():
                            for f in p.glob("*.raw12"):
                                f.unlink(missing_ok=True)
                            for f in p.glob("*_grey8.pgm"):
                                f.unlink(missing_ok=True)
            return {"ok": True, "session": self.get_charuco_session_status()}

    def _resolve_calibrator_script(self) -> Optional[Path]:
        """Locate the standalone GPL-3.0-or-later calibrator CLI without importing it in-process."""
        candidates: List[Path] = []
        if self._calibrator_script is not None:
            candidates.append(self._calibrator_script)
        else:
            candidates.append(Path("/usr/lib/pitrac/ImageProcessing/CameraTools/raw12_charuco_calibrator.py"))
            candidates.append(
                Path(__file__).resolve().parent.parent
                / "LMSourceCode"
                / "ImageProcessing"
                / "CameraTools"
                / "raw12_charuco_calibrator.py"
            )
        for cand in candidates:
            if cand.is_file():
                return cand
        return None

    def _run_calibrator_subprocess(
        self,
        script_path: Path,
        args: List[str],
        *,
        output_path: Path,
    ) -> Tuple[Optional[Dict[str, Any]], Optional[str]]:
        """Invoke the standalone calibrator worker over its CLI/JSON boundary (process separation)."""
        cmd = [sys.executable, "-B", str(script_path), *args]
        try:
            proc = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                timeout=self.calibrator_timeout_sec,
                check=False,
            )
        except subprocess.TimeoutExpired:
            return None, f"Calibrator worker timed out after {self.calibrator_timeout_sec:.0f}s"
        except OSError as exc:
            return None, f"Failed to launch calibrator worker: {exc}"

        if proc.returncode not in (0, 2):
            detail = (proc.stderr or proc.stdout or f"exit code {proc.returncode}").strip()
            return None, detail

        if not output_path.is_file():
            detail = (proc.stderr or proc.stdout or "calibrator produced no result JSON").strip()
            return None, detail
        try:
            data = json.loads(output_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            return None, f"Failed to parse calibrator JSON output: {exc}"
        if not isinstance(data, dict):
            return None, "Calibrator output JSON must be an object"
        expected_status = "validated" if proc.returncode == 0 else "fitted"
        if data.get("status") != expected_status:
            return None, f"Worker exit {proc.returncode} disagrees with result status {data.get('status')!r}"
        return data, None

    def solve_and_import_raw12(
        self,
        config_manager: Any,
        *,
        lens_id: str = "mira220-stock",
        focus_mark: str = "",
    ) -> Dict[str, Any]:
        """Run standalone raw12_charuco_calibrator.py subprocess on captured CAM0/CAM1 frames and import if validated."""
        if self.is_guided_session_active():
            return {
                "ok": False,
                "error": "GUIDED_SESSION_ACTIVE",
                "message": "Stop & disarm the active guided sweep before solving calibration.",
                "session": self.get_charuco_session_status(),
            }
        from v2_calibration_importer import CalibrationValidationError, import_v2_intrinsics_through_config, normalize_physical_witness

        cam_status = self.get_status()
        if not (cam_status.get("reachable") is True and cam_status.get("discovered") is True):
            return {
                "ok": False,
                "error": "PHYSICAL_WITNESS_UNAVAILABLE",
                "message": (
                    "Cannot import calibration without verified physical camera discovery from pitrac-camd "
                    f"(reachable={cam_status.get('reachable')}, discovered={cam_status.get('discovered')})."
                ),
                "session": self.get_charuco_session_status(),
            }

        script_path = self._resolve_calibrator_script()
        if script_path is None:
            return {
                "ok": False,
                "error": "CALIBRATOR_UNAVAILABLE",
                "message": "Standalone raw12_charuco_calibrator.py CLI not found",
                "session": self.get_charuco_session_status(),
            }

        results: Dict[str, Any] = {}
        all_ok = True
        for role in ("cam0", "cam1"):
            cam_info = cam_status.get(role)
            if not isinstance(cam_info, dict):
                results[role] = {
                    "ok": False,
                    "error": "PHYSICAL_WITNESS_UNAVAILABLE",
                    "message": f"pitrac-camd discovery missing physical witness metadata for {role.upper()}; refusing to fabricate defaults.",
                }
                all_ok = False
                continue
            try:
                witness = normalize_physical_witness({
                    "i2c_bus": cam_info.get("i2c_bus"), "module_id": cam_info.get("module"),
                    "lens_id": lens_id, "focus_mark": focus_mark,
                }, role.upper())
            except CalibrationValidationError as exc:
                results[role] = {"ok": False, "error": "PHYSICAL_WITNESS_UNAVAILABLE", "message": str(exc)}
                all_ok = False
                continue

            with tempfile.TemporaryDirectory(prefix=f"pitrac_cal_{role}_") as td:
                td_path = Path(td)
                stage_dir = td_path / "frames"
                stage_dir.mkdir()
                with self._capture_lock:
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
                    for src in raw_files:
                        shutil.copy2(src, stage_dir / src.name)

                out_json = td_path / f"{role}_result.json"
                solved, err = self._run_calibrator_subprocess(
                    script_path,
                    [
                        "--input-dir",
                        str(stage_dir),
                        "--camera-role",
                        role.upper(),
                        "--i2c-bus",
                        str(witness["i2c_bus"]),
                        "--module-id",
                        witness["module_id"],
                        "--lens-id",
                        witness["lens_id"],
                        "--focus-mark",
                        witness["focus_mark"],
                        "--output",
                        str(out_json),
                    ],
                    output_path=out_json,
                )
            if solved is None:
                results[role] = {"ok": False, "error": "SOLVE_FAILED", "message": err or "Calibrator failed"}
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
        """Solve M6 joint stereo extrinsics (R_10, t_10) + world registration via standalone worker subprocess."""
        if self.is_guided_session_active():
            return {
                "ok": False,
                "error": "GUIDED_SESSION_ACTIVE",
                "message": "Stop & disarm the active guided sweep before solving stereo calibration.",
                "session": self.get_charuco_session_status(),
            }
        from v2_calibration_importer import CalibrationValidationError, import_v2_stereo_through_config

        c0_intr = config_manager.get_config("gs_config.board_v4.calibration.cam0.intrinsics")
        c1_intr = config_manager.get_config("gs_config.board_v4.calibration.cam1.intrinsics")
        if not (isinstance(c0_intr, dict) and c0_intr.get("status") == "validated" and isinstance(c1_intr, dict) and c1_intr.get("status") == "validated"):
            return {
                "ok": False,
                "error": "INTRINSICS_REQUIRED",
                "message": "Solve & import validated CAM0 and CAM1 intrinsics first before solving stereo extrinsics.",
            }

        script_path = self._resolve_calibrator_script()
        if script_path is None:
            return {
                "ok": False,
                "error": "CALIBRATOR_UNAVAILABLE",
                "message": "Standalone raw12_charuco_calibrator.py CLI not found",
            }

        with tempfile.TemporaryDirectory(prefix="pitrac_cal_stereo_") as td:
            td_path = Path(td)
            stage_c0 = td_path / "cam0"
            stage_c1 = td_path / "cam1"
            stage_c0.mkdir()
            stage_c1.mkdir()
            staged_w0 = td_path / "world_cam0.raw12"
            staged_w1 = td_path / "world_cam1.raw12"
            has_w1 = False

            with self._capture_lock:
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

                for name in common_names:
                    shutil.copy2(cam0_map[name], stage_c0 / name)
                    shutil.copy2(cam1_map[name], stage_c1 / name)
                shutil.copy2(w0_path, staged_w0)
                if w1_path.exists():
                    shutil.copy2(w1_path, staged_w1)
                    has_w1 = True

            c0_intr_path = td_path / "cam0_intrinsics.json"
            c1_intr_path = td_path / "cam1_intrinsics.json"
            c0_intr_path.write_text(json.dumps(c0_intr), encoding="utf-8")
            c1_intr_path.write_text(json.dumps(c1_intr), encoding="utf-8")

            out_json = td_path / "stereo_result.json"
            cli_args = [
                "--stereo",
                "--cam0-dir",
                str(stage_c0),
                "--cam1-dir",
                str(stage_c1),
                "--world-cam0",
                str(staged_w0),
                "--cam0-intrinsics",
                str(c0_intr_path),
                "--cam1-intrinsics",
                str(c1_intr_path),
                "--board-placement",
                str(board_placement),
                "--output",
                str(out_json),
            ]
            if has_w1:
                cli_args.extend(["--world-cam1", str(staged_w1)])

            solved, err = self._run_calibrator_subprocess(script_path, cli_args, output_path=out_json)

        if solved is None:
            return {"ok": False, "error": "STEREO_SOLVE_FAILED", "message": err or "Calibrator failed"}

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

    def solve_and_import_world_only(
        self,
        config_manager: Any,
        *,
        board_placement: str = "vertical_facing_lm",
    ) -> Dict[str, Any]:
        """Re-solve ONLY world registration while preserving validated rigid (R_10, t_10) via standalone subprocess."""
        if self.is_guided_session_active():
            return {
                "ok": False,
                "error": "GUIDED_SESSION_ACTIVE",
                "message": "Stop & disarm the active guided sweep before solving world registration.",
                "session": self.get_charuco_session_status(),
            }
        from v2_calibration_importer import (
            CalibrationValidationError,
            import_v2_stereo_through_config,
            is_v2_stereo_bound_to_active_mono,
        )

        c0_intr = config_manager.get_config("gs_config.board_v4.calibration.cam0.intrinsics")
        c1_intr = config_manager.get_config("gs_config.board_v4.calibration.cam1.intrinsics")
        cur_stereo = config_manager.get_config("gs_config.board_v4.calibration.stereo")
        if not is_v2_stereo_bound_to_active_mono(c0_intr, c1_intr, cur_stereo):
            return {
                "ok": False,
                "error": "STEREO_REQUIRED",
                "message": "World-Only re-registration requires an active validated stereo calibration bound to CAM0/CAM1 intrinsics.",
            }

        script_path = self._resolve_calibrator_script()
        if script_path is None:
            return {
                "ok": False,
                "error": "CALIBRATOR_UNAVAILABLE",
                "message": "Standalone raw12_charuco_calibrator.py CLI not found",
            }

        with tempfile.TemporaryDirectory(prefix="pitrac_cal_world_") as td:
            td_path = Path(td)
            staged_w0 = td_path / "world_cam0.raw12"
            staged_w1 = td_path / "world_cam1.raw12"
            with self._capture_lock:
                w0_path = self.charuco_dir / "world" / "cam0" / "frame_0000.raw12"
                w1_path = self.charuco_dir / "world" / "cam1" / "frame_0000.raw12"
                if not w0_path.exists() or not w1_path.exists():
                    return {
                        "ok": False,
                        "error": "WORLD_STEREO_POSE_REQUIRED",
                        "message": "Capture a synchronized CAM0+CAM1 World-Reference Pose first before solving World-Only.",
                    }
                shutil.copy2(w0_path, staged_w0)
                shutil.copy2(w1_path, staged_w1)

            c0_intr_path = td_path / "cam0_intrinsics.json"
            c1_intr_path = td_path / "cam1_intrinsics.json"
            existing_st_path = td_path / "existing_stereo.json"
            c0_intr_path.write_text(json.dumps(c0_intr), encoding="utf-8")
            c1_intr_path.write_text(json.dumps(c1_intr), encoding="utf-8")
            existing_st_path.write_text(json.dumps(cur_stereo), encoding="utf-8")

            out_json = td_path / "world_only_result.json"
            cli_args = [
                "--world-only",
                "--existing-stereo",
                str(existing_st_path),
                "--world-cam0",
                str(staged_w0),
                "--world-cam1",
                str(staged_w1),
                "--cam0-intrinsics",
                str(c0_intr_path),
                "--cam1-intrinsics",
                str(c1_intr_path),
                "--board-placement",
                str(board_placement),
                "--output",
                str(out_json),
            ]
            solved, err = self._run_calibrator_subprocess(script_path, cli_args, output_path=out_json)

        if solved is None:
            return {"ok": False, "error": "WORLD_SOLVE_FAILED", "message": err or "World-only calibrator failed"}

        try:
            imported = import_v2_stereo_through_config(config_manager, solved, expected_stereo=cur_stereo)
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

    # ------------------------------------------------------------------
    # Guided 6-8 fps Video Calibration Session & Unified Solve-All
    # ------------------------------------------------------------------

    def _open_guided_stream(self, open_req: Dict[str, Any],
                            on_connected: Callable[[_UnixGuidedCamdStream], None]) -> Any:
        if self._guided_stream_factory is not None:
            return self._guided_stream_factory(open_req)
        return _UnixGuidedCamdStream(self.socket_path, open_req, timeout_sec=self.timeout_sec,
                                     on_connected=on_connected)

    def is_guided_session_active(self) -> bool:
        with self._guided_lock:
            sess = self._guided_session
            return bool(sess is not None and not sess._done_event.is_set())

    def register_guided_ws_subscriber(
        self,
        loop: asyncio.AbstractEventLoop,
        queue: asyncio.Queue,
    ) -> str:
        sub_id = uuid.uuid4().hex[:12]
        with self._guided_ws_lock:
            self._guided_ws_subs[sub_id] = (loop, queue)
            self._guided_ws_had_subscriber = True
            self._guided_ws_last_disconnect_ts = None
        return sub_id

    def unregister_guided_ws_subscriber(self, sub_id: str) -> None:
        with self._guided_ws_lock:
            self._guided_ws_subs.pop(sub_id, None)
            if self._guided_ws_had_subscriber and not self._guided_ws_subs:
                self._guided_ws_last_disconnect_ts = time.monotonic()
        with self._guided_lock:
            sess = self._guided_session
        if sess is not None and sess.ws_id == sub_id:
            sess.request_stop("WS_DISCONNECTED")
        elif (
            sess is not None
            and sess.use_strobe
            and sess._ws_disconnect_grace_s <= 0.0
            and sess._ws_disconnect_expired(sess._clock())
        ):
            with sess._lock:
                if not sess._stop_reason:
                    sess._stop_reason = "WS_DISCONNECTED"
            sess._stop_event.set()

    def _guided_ws_state(self) -> Tuple[int, bool, Optional[float]]:
        with self._guided_ws_lock:
            return (
                len(self._guided_ws_subs),
                self._guided_ws_had_subscriber,
                self._guided_ws_last_disconnect_ts,
            )

    def _broadcast_guided_ws(
        self,
        payload: Dict[str, Any],
        *,
        extra_subs: Sequence[Tuple[asyncio.AbstractEventLoop, asyncio.Queue]] = (),
    ) -> None:
        with self._guided_ws_lock:
            subs = list(self._guided_ws_subs.values())
        if extra_subs:
            subs.extend(extra_subs)
        for loop, q in subs:
            def _enqueue(queue_ref: asyncio.Queue = q, msg: Dict[str, Any] = payload) -> None:
                try:
                    if queue_ref.full():
                        try:
                            queue_ref.get_nowait()
                        except asyncio.QueueEmpty:
                            pass
                    queue_ref.put_nowait(msg)
                except Exception:
                    pass
            try:
                if not loop.is_closed():
                    loop.call_soon_threadsafe(_enqueue)
            except RuntimeError:
                pass

    def start_guided_cal_session(
        self,
        board_manager: Any = None,
        *,
        use_strobe: bool = False,
        confirm_live_flash: bool = False,
        target_amps: float = 5.5,
        pulse_us: int = 20,
        fps: Optional[float] = None,
        exposure_us: Optional[int] = None,
        digital_gain: int = 4,
        max_frames: int = 40,
        max_cell_hits: int = GUIDED_DEFAULT_MAX_CELL_HITS,
        max_duration_s: float = 45.0,
        resume: bool = False,
        ws_id: Optional[str] = None,
        step_pause_sec: float = 0.10,
        ws_disconnect_grace_s: float = GUIDED_WS_DISCONNECT_GRACE_S,
        clock_fn: Optional[Callable[[], float]] = None,
    ) -> Dict[str, Any]:
        """Start singleton guided video ChArUco capture session (strobe 6-8 fps or ambient 8-10 fps)."""
        strobe = bool(use_strobe)
        if strobe:
            if confirm_live_flash is not True:
                return {
                    "ok": False,
                    "error": "CONFIRMATION_REQUIRED",
                    "message": "Explicit literal confirm_live_flash=true required for strobe video calibration.",
                    "disarmed": True,
                }
            if board_manager is None:
                return {
                    "ok": False,
                    "error": "BOARD_UNAVAILABLE",
                    "message": "Board manager unavailable for strobe-synced guided calibration.",
                    "disarmed": True,
                }

        def _finite_float(val: Any, name: str) -> Tuple[Optional[float], Optional[str]]:
            if isinstance(val, bool):
                return None, f"{name} must be a number, not bool"
            try:
                f = float(val)
            except (TypeError, ValueError):
                return None, f"Invalid {name}: {val!r}"
            if not math.isfinite(f):
                return None, f"{name} must be finite"
            return f, None

        t_amps, err = _finite_float(target_amps, "target_amps")
        if err is not None or t_amps is None:
            return {"ok": False, "error": "INVALID_PARAMETER", "message": err or "invalid target_amps", "disarmed": True}
        t_amps = max(0.5, min(6.0, t_amps))

        raw_fps = (7.0 if strobe else 8.0) if fps is None else fps
        fps_val, err = _finite_float(raw_fps, "fps")
        if err is not None or fps_val is None:
            return {"ok": False, "error": "INVALID_PARAMETER", "message": err or "invalid fps", "disarmed": True}
        fps_val = max(2.0, min(8.0 if strobe else 10.0, fps_val))

        dur_val, err = _finite_float(max_duration_s, "max_duration_s")
        if err is not None or dur_val is None:
            return {"ok": False, "error": "INVALID_PARAMETER", "message": err or "invalid max_duration_s", "disarmed": True}
        dur_ceiling = GUIDED_STROBE_MAX_DURATION_S if strobe else GUIDED_AMBIENT_MAX_DURATION_S
        dur_val = max(5.0, min(dur_ceiling, dur_val))

        if (
            isinstance(pulse_us, bool)
            or isinstance(digital_gain, bool)
            or isinstance(max_frames, bool)
            or isinstance(max_cell_hits, bool)
        ):
            return {"ok": False, "error": "INVALID_PARAMETER", "message": "Numeric integer parameters cannot be bool", "disarmed": True}
        try:
            p_us = max(10, min(40, int(pulse_us)))
            exp_default = 110000 if strobe else 25000
            exp_raw = exp_default if exposure_us is None else exposure_us
            if isinstance(exp_raw, bool):
                raise ValueError("exposure_us cannot be bool")
            exp_val = max(10000, min(200000, int(exp_raw)))
            dgain = max(1, min(16, int(digital_gain)))
            m_frames = max(GUIDED_MIN_FRAMES_CAP, min(GUIDED_MAX_FRAMES_CAP, int(max_frames)))
            if isinstance(max_cell_hits, float) and (not math.isfinite(max_cell_hits) or not max_cell_hits.is_integer()):
                raise ValueError("max_cell_hits must be an integer")
            m_cell_hits = max(GUIDED_MIN_CELL_HITS, min(GUIDED_MAX_CELL_HITS, int(max_cell_hits)))
        except (TypeError, ValueError, OverflowError) as exc:
            return {"ok": False, "error": "INVALID_PARAMETER", "message": str(exc), "disarmed": True}

        with self._guided_lock:
            existing = self._guided_session
            if existing is not None and not existing._done_event.is_set():
                return {
                    "ok": False,
                    "error": "SESSION_ALREADY_ACTIVE",
                    "message": f"Guided calibration session '{existing.session_id}' is already running.",
                    "session_id": existing.session_id,
                    "disarmed": bool(existing._disarmed),
                }
            with self._guided_ws_lock:
                if ws_id is not None and ws_id not in self._guided_ws_subs:
                    return {"ok": False, "error": "WS_DISCONNECTED"}
                if not self._guided_ws_subs:
                    self._guided_ws_had_subscriber = False
                    self._guided_ws_last_disconnect_ts = None
                else:
                    self._guided_ws_had_subscriber = True
                    self._guided_ws_last_disconnect_ts = None

            sess = GuidedRaw12CalSession(
                self,
                board_manager if strobe else None,
                use_strobe=strobe,
                target_amps=t_amps,
                pulse_us=p_us,
                fps=fps_val,
                exposure_us=exp_val,
                digital_gain=dgain,
                max_frames=m_frames,
                max_cell_hits=m_cell_hits,
                max_duration_s=dur_val,
                resume=bool(resume),
                ws_id=ws_id,
                step_pause_sec=step_pause_sec,
                ws_disconnect_grace_s=ws_disconnect_grace_s,
                clock_fn=clock_fn,
            )
            if strobe:
                self._guided_charge_clock = sess._clock
            self._guided_session = sess

        return sess.start()

    def stop_guided_cal_session(
        self,
        *,
        reason: str = "USER_STOP",
        wait_timeout_s: float = 10.0,
    ) -> Dict[str, Any]:
        with self._guided_lock:
            sess = self._guided_session
        if sess is None:
            return {
                "ok": True,
                "active": False,
                "disarmed": True,
                "message": "No guided calibration session active.",
                "session": self.get_charuco_session_status(),
            }
        snap = sess.stop(reason=reason, wait_timeout_s=wait_timeout_s)
        if not sess._done_event.is_set() or snap["active"] or not snap["disarmed"]:
            return {
                "ok": False,
                "error": "STOP_PENDING" if snap["active"] else "DISARM_UNVERIFIED",
                "disarmed": False,
                "data": snap,
            }
        return {
            "ok": True,
            "disarmed": bool(snap.get("disarmed", True)),
            "data": snap,
            "session": self.get_charuco_session_status(),
        }

    def tag_current_frame_as_world(self, *, timeout_s: float = 5.0) -> Dict[str, Any]:
        """Commit the next steady valid dual-camera frame from an active guided stream as `world/`."""
        with self._guided_lock:
            sess = self._guided_session
        if sess is None or not (sess._active and not sess._done_event.is_set()):
            return {
                "ok": False,
                "error": "NO_ACTIVE_SESSION",
                "message": "No active guided sweep; use Capture World Pose to capture a standalone World Pose.",
            }
        res = sess.request_tag_world(timeout_s=timeout_s)
        if res.get("ok"):
            res["session"] = self.get_charuco_session_status()
        return res

    def _rolling_guided_charge_mc(self, now: Optional[float] = None) -> float:
        ts = self._guided_charge_clock() if now is None else float(now)
        cutoff = ts - GUIDED_ROLLING_CHARGE_WINDOW_S
        with self._guided_charge_lock:
            while self._guided_charge_window and self._guided_charge_window[0][0] < cutoff:
                self._guided_charge_window.popleft()
            return sum(q for _, q in self._guided_charge_window)

    def get_guided_cal_status(self) -> Dict[str, Any]:
        with self._guided_lock:
            sess = self._guided_session
        charuco_sess = self.get_charuco_session_status()
        if sess is None:
            tracker = GuidedStereoCoverageTracker()
            if self.charuco_dir.exists():
                tracker.load_existing_session(self.charuco_dir)
            else:
                tracker.set_world_pose_captured(bool(charuco_sess.get("has_world_pose")))
            return {
                "ok": True,
                "active": False,
                "disarmed": True,
                "session_id": None,
                "use_strobe": False,
                "rolling_charge_mc": round(self._rolling_guided_charge_mc(), 3),
                "charge_soft_cap_mc": GUIDED_ROLLING_CHARGE_SOFT_CAP_MC,
                "charge_hard_cap_mc": GUIDED_ROLLING_CHARGE_HARD_CAP_MC,
                "elapsed_s": 0.0,
                "max_duration_s": GUIDED_STROBE_MAX_DURATION_S,
                "remaining_s": GUIDED_STROBE_MAX_DURATION_S,
                "max_cell_hits": tracker.max_cell_hits,
                "state": tracker.get_state(),
                "session": charuco_sess,
            }
        snap = sess.get_status_snapshot()
        if not snap["active"]:
            sess.tracker.set_world_pose_captured(bool(charuco_sess["has_world_pose"]))
            snap["state"] = sess.tracker.get_state()
        snap["ok"] = True
        snap["session"] = charuco_sess
        return snap

    def solve_and_import_all_raw12(
        self,
        config_manager: Any,
        *,
        board_placement: str = "vertical_facing_lm",
        origin_offset_world_m: Sequence[float] = (0.0, 0.0, 0.0),
        keep_intrinsics: bool = False,
        lens_id: str = "mira220-stock",
        focus_mark: str = "",
    ) -> Dict[str, Any]:
        """Run unified `--mode solve-all` subprocess and atomically import CAM0+CAM1+Stereo+World (all-or-nothing)."""
        from v2_calibration_importer import normalize_physical_witness

        if self.is_guided_session_active():
            return {
                "ok": False,
                "all_validated": False,
                "error": "GUIDED_SESSION_ACTIVE",
                "message": "Stop & disarm the active guided sweep before running Solve All.",
                "session": self.get_charuco_session_status(),
            }

        try:
            origin_vals = [float(v) for v in origin_offset_world_m]
            if len(origin_vals) != 3 or not all(math.isfinite(v) for v in origin_vals):
                raise ValueError("origin_offset_world_m must have 3 finite floats")
        except (TypeError, ValueError) as exc:
            return {
                "ok": False,
                "all_validated": False,
                "error": "INVALID_ORIGIN_OFFSET",
                "message": str(exc),
                "session": self.get_charuco_session_status(),
            }

        script_path = self._resolve_calibrator_script()
        if script_path is None:
            return {
                "ok": False,
                "all_validated": False,
                "error": "CALIBRATOR_UNAVAILABLE",
                "message": "Standalone raw12_charuco_calibrator.py CLI not found",
                "session": self.get_charuco_session_status(),
            }

        c0_witness: Optional[Dict[str, Any]] = None
        c1_witness: Optional[Dict[str, Any]] = None
        c0_locked: Optional[Dict[str, Any]] = None
        c1_locked: Optional[Dict[str, Any]] = None

        if keep_intrinsics:
            c0_locked = config_manager.get_config("gs_config.board_v4.calibration.cam0.intrinsics")
            c1_locked = config_manager.get_config("gs_config.board_v4.calibration.cam1.intrinsics")
            if not (
                isinstance(c0_locked, dict)
                and c0_locked.get("status") == "validated"
                and isinstance(c1_locked, dict)
                and c1_locked.get("status") == "validated"
            ):
                return {
                    "ok": False,
                    "all_validated": False,
                    "failed_stage": "locked_intrinsics",
                    "error": "INTRINSICS_REQUIRED",
                    "message": "Keep locked intrinsics requires active validated CAM0 and CAM1 intrinsics.",
                    "session": self.get_charuco_session_status(),
                }
        else:
            cam_status = self.get_status()
            if not (cam_status.get("reachable") is True and cam_status.get("discovered") is True):
                return {
                    "ok": False,
                    "all_validated": False,
                    "failed_stage": "physical_witness",
                    "error": "PHYSICAL_WITNESS_UNAVAILABLE",
                    "message": (
                        "Cannot solve & import intrinsics without verified physical camera discovery from pitrac-camd "
                        f"(reachable={cam_status.get('reachable')}, discovered={cam_status.get('discovered')})."
                    ),
                    "session": self.get_charuco_session_status(),
                }
            try:
                c0_info = cam_status.get("cam0")
                c1_info = cam_status.get("cam1")
                if not isinstance(c0_info, dict) or not isinstance(c1_info, dict):
                    raise CalibrationValidationError("pitrac-camd missing CAM0/CAM1 witness metadata")
                c0_witness = normalize_physical_witness(
                    {
                        "i2c_bus": c0_info.get("i2c_bus"),
                        "module_id": c0_info.get("module"),
                        "lens_id": lens_id,
                        "focus_mark": focus_mark,
                    },
                    "CAM0",
                )
                c1_witness = normalize_physical_witness(
                    {
                        "i2c_bus": c1_info.get("i2c_bus"),
                        "module_id": c1_info.get("module"),
                        "lens_id": lens_id,
                        "focus_mark": focus_mark,
                    },
                    "CAM1",
                )
            except CalibrationValidationError as exc:
                return {
                    "ok": False,
                    "all_validated": False,
                    "failed_stage": "physical_witness",
                    "error": "PHYSICAL_WITNESS_UNAVAILABLE",
                    "message": str(exc),
                    "session": self.get_charuco_session_status(),
                }

        with tempfile.TemporaryDirectory(prefix="pitrac_cal_all_") as td:
            td_path = Path(td)
            stage_c0 = td_path / "cam0"
            stage_c1 = td_path / "cam1"
            stage_c0.mkdir()
            stage_c1.mkdir()
            staged_w0 = td_path / "world_cam0.raw12"
            staged_w1 = td_path / "world_cam1.raw12"
            has_w1 = False

            with self._capture_lock:
                w0_path = self.charuco_dir / "world" / "cam0" / "frame_0000.raw12"
                w1_path = self.charuco_dir / "world" / "cam1" / "frame_0000.raw12"
                if not w0_path.is_file():
                    return {
                        "ok": False,
                        "all_validated": False,
                        "failed_stage": "world_registration",
                        "error": "WORLD_POSE_REQUIRED",
                        "message": "Capture or tag a synchronized World-Reference Pose first before Solve All.",
                        "weak_regions": ["Capture World Pose (Step 1)"],
                        "session": self.get_charuco_session_status(),
                    }
                cam0_dir = self.charuco_dir / "cam0"
                cam1_dir = self.charuco_dir / "cam1"
                c0_files = sorted(cam0_dir.glob("*.raw12")) if cam0_dir.exists() else []
                c1_files = sorted(cam1_dir.glob("*.raw12")) if cam1_dir.exists() else []
                common_names = sorted({p.name for p in c0_files} & {p.name for p in c1_files})
                if len(common_names) < 9:
                    return {
                        "ok": False,
                        "all_validated": False,
                        "failed_stage": "stereo_world",
                        "error": "INSUFFICIENT_STEREO_PAIRS",
                        "message": f"Found {len(common_names)} stereo RAW12 pairs (minimum 9 required; >= 20 recommended).",
                        "weak_regions": [f"Capture more stereo pairs ({len(common_names)}/20)"],
                        "session": self.get_charuco_session_status(),
                    }
                for p in c0_files:
                    shutil.copy2(p, stage_c0 / p.name)
                for p in c1_files:
                    shutil.copy2(p, stage_c1 / p.name)
                shutil.copy2(w0_path, staged_w0)
                if w1_path.is_file():
                    shutil.copy2(w1_path, staged_w1)
                    has_w1 = True

            out_json = td_path / "solve_all_result.json"
            cli_args = [
                "--mode",
                "solve-all",
                "--cam0-dir",
                str(stage_c0),
                "--cam1-dir",
                str(stage_c1),
                "--world-cam0",
                str(staged_w0),
                "--board-placement",
                str(board_placement),
                f"--origin-offset-world-m={origin_vals[0]},{origin_vals[1]},{origin_vals[2]}",
                "--output",
                str(out_json),
            ]
            if has_w1:
                cli_args.extend(["--world-cam1", str(staged_w1)])

            if keep_intrinsics:
                c0_intr_path = td_path / "cam0_intrinsics.json"
                c1_intr_path = td_path / "cam1_intrinsics.json"
                c0_intr_path.write_text(json.dumps(c0_locked), encoding="utf-8")
                c1_intr_path.write_text(json.dumps(c1_locked), encoding="utf-8")
                cli_args.extend([
                    "--keep-intrinsics",
                    "--cam0-intrinsics",
                    str(c0_intr_path),
                    "--cam1-intrinsics",
                    str(c1_intr_path),
                ])
            else:
                assert c0_witness is not None and c1_witness is not None
                cli_args.extend([
                    "--cam0-i2c-bus",
                    str(c0_witness["i2c_bus"]),
                    "--cam0-module-id",
                    c0_witness["module_id"],
                    "--cam1-i2c-bus",
                    str(c1_witness["i2c_bus"]),
                    "--cam1-module-id",
                    c1_witness["module_id"],
                    "--lens-id",
                    c0_witness["lens_id"],
                    "--focus-mark",
                    c0_witness["focus_mark"],
                ])

            solved, err = self._run_calibrator_subprocess(script_path, cli_args, output_path=out_json)

        if solved is None:
            return {
                "ok": False,
                "all_validated": False,
                "failed_stage": "calibrator",
                "error": "SOLVE_ALL_FAILED",
                "message": err or "Unified calibrator subprocess failed",
                "session": self.get_charuco_session_status(),
            }

        if solved.get("all_validated") is not True or solved.get("status") != "validated":
            return {
                "ok": False,
                "all_validated": False,
                "failed_stage": solved.get("failed_stage") or "validation",
                "error": "VALIDATION_FAILED",
                "message": solved.get("error") or "One or more calibration stages failed validation; nothing was imported.",
                "weak_regions": list(solved.get("weak_regions") or []),
                "summary": solved.get("summary") or {},
                "solve": solved,
                "session": self.get_charuco_session_status(),
            }

        # Atomic all-or-nothing import: validate ALL payloads before writing a single config key!
        try:
            if not callable(getattr(config_manager, "set_calibration_batch", None)):
                raise CalibrationValidationError("Atomic calibration batch storage is required")
            if not isinstance(solved.get("stereo_world"), dict):
                raise CalibrationValidationError("Missing stereo + world result")
            if keep_intrinsics:
                imported_st = import_v2_stereo_through_config(config_manager, solved["stereo_world"])
                imported: Dict[str, Any] = {
                    "cam0": c0_locked,
                    "cam1": c1_locked,
                    "stereo": imported_st,
                }
            else:
                with getattr(config_manager, "_lock", nullcontext()):
                    if not all(isinstance(solved.get(key), dict) for key in ("cam0_mono", "cam1_mono")):
                        raise CalibrationValidationError("Missing mono result")
                    c0_val = validate_v2_intrinsics_payload(
                        solved["cam0_mono"], expected_camera_role="CAM0", preserve_revision=False
                    )
                    c1_val = validate_v2_intrinsics_payload(
                        solved["cam1_mono"], expected_camera_role="CAM1", preserve_revision=False
                    )
                    if c0_val["physical_witness"] != c0_witness or c1_val["physical_witness"] != c1_witness:
                        raise CalibrationValidationError("Solver camera witnesses differ from camera discovery")
                    st_val = validate_v2_stereo_payload(solved["stereo_world"])
                    bindings = _verify_stereo_mono_bindings(
                        solved["stereo_world"], c0_val, c1_val, require_explicit_revisions=False
                    )
                    st_val.update(bindings)

                    updates: Dict[str, Any] = {}
                    for active_k, prev_k, new_val in (
                        (
                            "gs_config.board_v4.calibration.cam0.intrinsics",
                            "gs_config.board_v4.calibration.cam0.intrinsics_previous",
                            c0_val,
                        ),
                        (
                            "gs_config.board_v4.calibration.cam1.intrinsics",
                            "gs_config.board_v4.calibration.cam1.intrinsics_previous",
                            c1_val,
                        ),
                        (
                            "gs_config.board_v4.calibration.stereo",
                            "gs_config.board_v4.calibration.stereo_previous",
                            st_val,
                        ),
                    ):
                        prev = config_manager.get_config(active_k)
                        if prev is not None:
                            updates[prev_k] = prev
                        updates[active_k] = new_val
                    _save_calibration_updates_atomic(config_manager, updates)
                    imported = {"cam0": c0_val, "cam1": c1_val, "stereo": st_val}
        except CalibrationValidationError as exc:
            return {
                "ok": False,
                "all_validated": False,
                "failed_stage": "import",
                "error": "VALIDATION_REJECTED",
                "message": f"Atomic calibration import rejected (previous active calibration preserved): {exc}",
                "weak_regions": list(solved.get("weak_regions") or []),
                "summary": solved.get("summary") or {},
                "solve": solved,
                "session": self.get_charuco_session_status(),
            }

        return {
            "ok": True,
            "all_validated": True,
            "keep_intrinsics": bool(keep_intrinsics),
            "summary": solved.get("summary") or {},
            "solve": solved,
            "imported": imported,
            "session": self.get_charuco_session_status(),
        }
