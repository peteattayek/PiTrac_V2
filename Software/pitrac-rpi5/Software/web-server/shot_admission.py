# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Persist-first shot payload parser, MetricValidity guard, and at-most-once admission (Rev 3.1 §7 D1).

Extracted so both FastAPI `server.py` (/api/internal/shot-result) and standalone
tests execute the exact same production parsing, atomic SQLite admission, and
per-connector simulator dispatch code.
"""

from __future__ import annotations

import asyncio
import math
import time
import uuid
from dataclasses import replace
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from constants import MPS_TO_MPH
from models import ShotData

MAX_SIM_SHOT_AGE_MS = 15000
_VALID_TRIGGER_KINDS = {"DETECTED", "TEST", "DARK", "REPLAY", "FAULT", "DUPLICATE"}
_VALID_STROBE_MODES = {"LIVE", "DRY"}
_VALID_BOARD_V4_RECON_MODES = {"STEREO", "MONO_ESTIMATE"}
_VALID_TRAJECTORY_MODELS = {
    "AIRBORNE_BALLISTIC",
    "MAT_ROLLING",
    "BOUNCE_OR_IMPULSE",
    "AMBIGUOUS_ROLL_VS_FLIGHT",
}
_VALID_MV_KEYS = {"speed", "vla", "hla", "spin", "carry"}


class InvalidShotPayloadError(ValueError):
    """Raised when a strict Board v4 hit payload violates schema, type, or finiteness rules."""


def _as_finite_float(raw: Any, key: str) -> float:
    if isinstance(raw, bool):
        raise InvalidShotPayloadError(f"Invalid boolean for numeric field '{key}'")
    try:
        val = float(raw)
    except (TypeError, ValueError) as exc:
        raise InvalidShotPayloadError(f"Invalid numeric value for '{key}'") from exc
    if not math.isfinite(val):
        raise InvalidShotPayloadError(f"Non-finite numeric value for '{key}'")
    return val


def _parse_vec3_list(raw: Any, key: str) -> Optional[List[float]]:
    if raw is None:
        return None
    if not isinstance(raw, list) or len(raw) != 3:
        raise InvalidShotPayloadError(f"'{key}' must be a 3-element numeric list or null")
    return [_as_finite_float(v, f"{key}[{i}]") for i, v in enumerate(raw)]


def validate_board_v4_hit_body(body: Any) -> None:
    """Strictly validate a Board v4 internal hit payload before database admission."""
    if not isinstance(body, dict):
        raise InvalidShotPayloadError("Shot payload must be a JSON object")
    if not (isinstance(body.get("event_key"), str) and body["event_key"].strip()):
        raise InvalidShotPayloadError("Board v4 hit requires non-empty event_key")

    if "trigger_kind" in body:
        tk = body["trigger_kind"]
        if not isinstance(tk, str) or tk.upper() not in _VALID_TRIGGER_KINDS:
            raise InvalidShotPayloadError(f"Unknown Board v4 trigger_kind: {tk!r}")
    if "strobe_mode" in body:
        sm = body["strobe_mode"]
        if not isinstance(sm, str) or sm.upper() not in _VALID_STROBE_MODES:
            raise InvalidShotPayloadError(f"Unknown Board v4 strobe_mode: {sm!r}")
    if "reconstruction_mode" not in body or not isinstance(body["reconstruction_mode"], str):
        raise InvalidShotPayloadError("Board v4 hit requires explicit reconstruction_mode ('STEREO' or 'MONO_ESTIMATE')")
    rm = body["reconstruction_mode"].strip().upper()
    if rm not in _VALID_BOARD_V4_RECON_MODES:
        raise InvalidShotPayloadError(f"Unknown Board v4 reconstruction_mode: {body['reconstruction_mode']!r}")
    if "trajectory_model" in body and body["trajectory_model"] not in (None, ""):
        tm = body["trajectory_model"]
        if not isinstance(tm, str) or tm.upper() not in _VALID_TRAJECTORY_MODELS:
            raise InvalidShotPayloadError(f"Unknown Board v4 trajectory_model: {tm!r}")

    for bkey in ("publish_eligible", "stale_for_sim"):
        if bkey in body and not isinstance(body[bkey], bool):
            raise InvalidShotPayloadError(f"'{bkey}' must be a literal boolean")

    if "metric_validity" in body:
        mv = body["metric_validity"]
        if not isinstance(mv, dict):
            raise InvalidShotPayloadError("'metric_validity' must be an object")
        for k, v in mv.items():
            if k in _VALID_MV_KEYS and not isinstance(v, bool):
                raise InvalidShotPayloadError(f"'metric_validity.{k}' must be a literal boolean")

    for num_key in (
        "speed_mps",
        "v_first_image_mps",
        "v_impact_mps",
        "putt_roll_spin_ratio",
        "carry",
        "launch_angle",
        "side_angle",
        "back_spin",
        "side_spin",
        "rifle_spin",
        "total_spin",
        "effective_2d_spin",
        "first_observed_pulse_slot",
        "first_observed_midpoint_us",
        "observed_span_us",
        "captured_unix_ms",
    ):
        if num_key in body and body[num_key] is not None:
            _as_finite_float(body[num_key], num_key)

    if "omega_world_rad_s" in body:
        _parse_vec3_list(body["omega_world_rad_s"], "omega_world_rad_s")
    if "p0_world_m" in body:
        _parse_vec3_list(body["p0_world_m"], "p0_world_m")

    if "shot_id" in body and body["shot_id"] is not None:
        raw_sid = body["shot_id"]
        if isinstance(raw_sid, bool):
            raise InvalidShotPayloadError("'shot_id' must be an integer, not boolean")
        if isinstance(raw_sid, int):
            pass
        elif isinstance(raw_sid, str) and raw_sid.strip() and (raw_sid.strip().isdigit() or (raw_sid.strip().startswith("-") and raw_sid.strip()[1:].isdigit())):
            pass
        else:
            raise InvalidShotPayloadError("'shot_id' must be an integer")

    if "images" in body and body["images"] is not None:
        imgs = body["images"]
        if not isinstance(imgs, list) or not all(isinstance(p, str) for p in imgs):
            raise InvalidShotPayloadError("'images' must be a list of strings")

    for skey in (
        "session_id",
        "captured_utc",
        "spin_projection_basis",
        "spin_source",
        "velocity_reference",
    ):
        if skey in body and body[skey] is not None and not isinstance(body[skey], str):
            raise InvalidShotPayloadError(f"'{skey}' must be a string or null")


def _parse_optional_float(body: Dict[str, Any], key: str, valid: bool) -> Optional[float]:
    if not valid:
        return None
    raw = body.get(key)
    if raw is None:
        return None
    return _as_finite_float(raw, key)


def _parse_optional_int(body: Dict[str, Any], key: str, valid: bool) -> Optional[int]:
    if not valid:
        return None
    raw = body.get(key)
    if raw is None:
        return None
    return int(round(_as_finite_float(raw, key)))


def parse_hit_payload(
    body: Dict[str, Any],
    result_type_str: str,
    *,
    now_iso: Optional[str] = None,
    strict_board_v4: bool = False,
) -> Tuple[ShotData, ShotData, str]:
    """Parse an internal shot-result body preserving MetricValidity BEFORE any numeric defaults.

    Returns (display_shot, sim_shot, event_key).
    Genuine measured 0.0 / 0 RPM stays 0.0 / 0; UNAVAILABLE stays None.
    """
    timestamp = now_iso or datetime.now().isoformat()
    message = str(body.get("message") or "")
    has_mv = "metric_validity" in body
    mv_obj = body.get("metric_validity")
    mv_malformed = has_mv and not isinstance(mv_obj, dict)
    raw_mv = mv_obj if isinstance(mv_obj, dict) else {}

    # Check MetricValidity BEFORE applying defaults (Rev 3.1 §7 D1).
    # Only literal Python booleans may assert validity; non-boolean supplied values
    # (e.g. "false", 1, None) fail closed as unavailable. Omitted legacy keys keep
    # documented presence-based compatibility.
    if mv_malformed:
        speed_valid = False
        carry_valid = False
        vla_valid = False
        hla_valid = False
        spin_valid = False
    else:
        speed_valid = (
            (raw_mv["speed"] is True if "speed" in raw_mv else True)
            and (body.get("speed_mps") is not None)
        )
        carry_valid = (
            (raw_mv["carry"] is True if "carry" in raw_mv else True)
            and (body.get("carry") is not None)
        )
        vla_valid = (
            (raw_mv["vla"] is True if "vla" in raw_mv else True)
            and (body.get("launch_angle") is not None)
        )
        hla_valid = (
            (raw_mv["hla"] is True if "hla" in raw_mv else True)
            and (body.get("side_angle") is not None)
        )
        spin_valid = (
            (raw_mv["spin"] is True if "spin" in raw_mv else True)
            and (body.get("back_spin") is not None and body.get("side_spin") is not None)
        )

    metric_validity = {
        "speed": speed_valid,
        "carry": carry_valid,
        "vla": vla_valid,
        "hla": hla_valid,
        "spin": spin_valid,
    }

    speed_mps = _parse_optional_float(body, "speed_mps", speed_valid)
    speed_mph = (speed_mps * MPS_TO_MPH) if speed_mps is not None else None
    carry = _parse_optional_float(body, "carry", carry_valid)
    launch_angle = _parse_optional_float(body, "launch_angle", vla_valid)
    side_angle = _parse_optional_float(body, "side_angle", hla_valid)
    back_spin = _parse_optional_int(body, "back_spin", spin_valid)
    side_spin = _parse_optional_int(body, "side_spin", spin_valid)
    rifle_spin = _parse_optional_int(body, "rifle_spin", spin_valid)
    total_spin = _parse_optional_float(body, "total_spin", spin_valid)
    effective_2d_spin = _parse_optional_float(body, "effective_2d_spin", spin_valid)
    omega_world_rad_s = _parse_vec3_list(body.get("omega_world_rad_s"), "omega_world_rad_s") if spin_valid else None

    first_slot = _parse_optional_int(body, "first_observed_pulse_slot", True)
    first_mid_us = _parse_optional_float(body, "first_observed_midpoint_us", True)
    observed_span_us = _parse_optional_float(body, "observed_span_us", True)
    p0_world_m = _parse_vec3_list(body.get("p0_world_m"), "p0_world_m")

    raw_shot_id = body.get("shot_id")
    if raw_shot_id is None:
        requested_shot_id: Optional[int] = None
    elif isinstance(raw_shot_id, bool):
        raise InvalidShotPayloadError("'shot_id' must be an integer, not boolean")
    elif isinstance(raw_shot_id, int):
        requested_shot_id = int(raw_shot_id)
    elif isinstance(raw_shot_id, str) and raw_shot_id.strip() and (
        raw_shot_id.strip().isdigit() or (raw_shot_id.strip().startswith("-") and raw_shot_id.strip()[1:].isdigit())
    ):
        requested_shot_id = int(raw_shot_id.strip())
    elif strict_board_v4:
        raise InvalidShotPayloadError("'shot_id' must be an integer")
    else:
        try:
            requested_shot_id = int(raw_shot_id)
        except (TypeError, ValueError) as exc:
            raise InvalidShotPayloadError("'shot_id' must be an integer") from exc
    raw_event_key = body.get("event_key")
    if isinstance(raw_event_key, str) and raw_event_key.strip():
        event_key = raw_event_key.strip()
    elif requested_shot_id is not None:
        event_key = f"shot:{requested_shot_id}"
    else:
        event_key = f"anon:{uuid.uuid4().hex}"
    trigger_kind = str(body.get("trigger_kind") or "DETECTED").upper()
    strobe_mode = str(body.get("strobe_mode") or "LIVE").upper()
    default_recon = "UNSPECIFIED" if strict_board_v4 else "LEGACY"
    reconstruction_mode = str(body.get("reconstruction_mode") or default_recon).upper()
    trajectory_model = str(body.get("trajectory_model") or "AIRBORNE_BALLISTIC").upper()
    # Only legacy hits can rely on inferred eligibility. Preserve display metrics
    # but never manufacture affirmative Option 1A evidence from numeric defaults.
    publish_eligible = body.get("publish_eligible", True) is True
    if trajectory_model == "MAT_ROLLING":
        publish_eligible = (
            body.get("publish_eligible") is True
            and bool(body.get("trigger_kind")) and trigger_kind == "DETECTED"
            and bool(body.get("strobe_mode")) and strobe_mode == "LIVE"
            and reconstruction_mode == "STEREO"
            and all(key in raw_mv for key in ("speed", "vla", "hla", "spin"))
        )
    stale_for_sim = body.get("stale_for_sim") is True
    session_id = str(body["session_id"]).strip() if isinstance(body.get("session_id"), str) and body["session_id"].strip() else None
    captured_unix_ms = _parse_optional_int(body, "captured_unix_ms", True)
    captured_utc = str(body["captured_utc"]) if isinstance(body.get("captured_utc"), str) else None
    images = list(body.get("images") or [])

    display_shot = ShotData(
        speed=round(speed_mph, 1) if speed_mph is not None else None,
        carry=carry,
        launch_angle=round(launch_angle, 1) if launch_angle is not None else None,
        side_angle=round(side_angle, 1) if side_angle is not None else None,
        back_spin=back_spin,
        side_spin=side_spin,
        result_type=result_type_str,
        message=message,
        timestamp=timestamp,
        shot_id=requested_shot_id,
        images=images,
        event_key=event_key,
        trigger_kind=trigger_kind,
        strobe_mode=strobe_mode,
        reconstruction_mode=reconstruction_mode,
        trajectory_model=trajectory_model,
        publish_eligible=publish_eligible,
        metric_validity=metric_validity,
        rifle_spin=rifle_spin,
        total_spin=total_spin,
        effective_2d_spin=effective_2d_spin,
        omega_world_rad_s=omega_world_rad_s,
        spin_projection_basis=str(body.get("spin_projection_basis") or ""),
        spin_source=str(body.get("spin_source") or ""),
        velocity_reference=str(body.get("velocity_reference") or ""),
        first_observed_pulse_slot=first_slot,
        first_observed_midpoint_us=first_mid_us,
        observed_span_us=observed_span_us,
        p0_world_m=p0_world_m,
        session_id=session_id,
        captured_unix_ms=captured_unix_ms,
        captured_utc=captured_utc,
        stale_for_sim=stale_for_sim,
    )
    sim_shot = replace(
        display_shot,
        speed=speed_mph,
        launch_angle=launch_angle,
        side_angle=side_angle,
    )
    return display_shot, sim_shot, event_key


async def admit_and_dispatch_hit(
    *,
    body: Dict[str, Any],
    result_type_str: str,
    session_repo: Any,
    shot_repo: Any,
    ledger_repo: Any,
    sim_manager: Any,
    session_timeout_minutes: int = 30,
    dispatch_inline: bool = False,
    background_scheduler: Any = None,
    strict_board_v4: bool = False,
    active_session_id: Optional[str] = None,
    now_unix_ms: Optional[int] = None,
    now_unix_ms_fn: Optional[Any] = None,
    session_validator: Optional[Any] = None,
    max_sim_age_ms: int = MAX_SIM_SHOT_AGE_MS,
) -> Dict[str, Any]:
    """Atomic persist-first admission + at-most-once simulator dispatch (Rev 3.1 §7 D1).

    Guarantees:
    1. Session selection + shot + shot_events + sim_delivery_ledger rows commit in ONE
       SQLite transaction BEFORE any simulator connector is invoked.
    2. Duplicate/retried HTTP POST with the same `event_key` returns `duplicate=True`
       without creating sessions or scheduling a second simulator swing.
    3. DRY/TEST/DARK/REPLAY/FAULT, UNAVAILABLE-metric, MONO_ESTIMATE, bounce/ambiguous-roll,
       non-publishable MAT_ROLLING, or stale/cross-session (> 15 s) events persist cleanly
       and record WITHHELD (0 swings).
    """
    if strict_board_v4:
        validate_board_v4_hit_body(body)

    display_shot, sim_shot, event_key = parse_hit_payload(
        body, result_type_str, strict_board_v4=strict_board_v4
    )

    clock_fn = (
        now_unix_ms_fn
        if now_unix_ms_fn is not None
        else ((lambda: int(now_unix_ms)) if now_unix_ms is not None else (lambda: int(time.time() * 1000)))
    )

    def _check_fresh_and_session(shot_obj: ShotData) -> Tuple[bool, str]:
        if shot_obj.stale_for_sim:
            return False, "STALE_FOR_SIM"
        if strict_board_v4:
            if shot_obj.captured_unix_ms is None or shot_obj.captured_unix_ms <= 0:
                return False, "MISSING_CAPTURE_TIMESTAMP"
            if not shot_obj.session_id:
                return False, "MISSING_SESSION_ID"
        if (
            shot_obj.captured_unix_ms is not None
            and max_sim_age_ms > 0
            and (int(clock_fn()) - shot_obj.captured_unix_ms) > max_sim_age_ms
        ):
            return False, "STALE_FOR_SIM"
        if (
            bool(active_session_id)
            and bool(shot_obj.session_id)
            and shot_obj.session_id != active_session_id
        ):
            return False, "CROSS_SESSION_WITHHELD"
        if session_validator is not None:
            v_ok, v_reason = session_validator(shot_obj)
            if not v_ok:
                return False, v_reason or "CROSS_SESSION_WITHHELD"
        return True, ""

    # Finding 14 server-side staleness & session-boundary firewall: persist stale retries
    # honestly in SQLite while withholding simulator dispatch.
    fresh_ok, stale_note = _check_fresh_and_session(display_shot)
    if not fresh_ok:
        updated_msg = f"{display_shot.message} [{stale_note}]".strip() if display_shot.message else stale_note
        display_shot = replace(display_shot, stale_for_sim=True, publish_eligible=False, message=updated_msg)
        sim_shot = replace(sim_shot, stale_for_sim=True, publish_eligible=False, message=updated_msg)

    images = [(Path(p).stem, p) for p in display_shot.images]
    targets = sim_manager.connected_targets_for_shot(sim_shot)

    def _persist_tx() -> Tuple[bool, List[str], Optional[int]]:
        return shot_repo.admit_hit_event_atomic(
            event_key=event_key,
            shot_id=display_shot.shot_id,
            session_repo=session_repo,
            session_timeout_minutes=session_timeout_minutes,
            shot=display_shot,
            images=images,
            target_sims=targets,
        )

    admitted, pending_sim_ids, assigned_shot_id = await asyncio.to_thread(_persist_tx)
    if not admitted:
        return {
            "admitted": False,
            "duplicate": True,
            "event_key": event_key,
            "shot_data": display_shot,
            "pending_sim_ids": [],
        }

    if assigned_shot_id is not None:
        display_shot = replace(display_shot, shot_id=assigned_shot_id)
        sim_shot = replace(sim_shot, shot_id=assigned_shot_id)

    if pending_sim_ids:
        try:
            coro = sim_manager.dispatch_admitted_shot(
                event_key,
                sim_shot,
                pending_sim_ids,
                ledger_repo,
                pre_send_check=_check_fresh_and_session,
            )
        except TypeError:
            coro = sim_manager.dispatch_admitted_shot(event_key, sim_shot, pending_sim_ids, ledger_repo)
        if dispatch_inline or background_scheduler is None:
            await coro
        else:
            background_scheduler(coro)

    return {
        "admitted": True,
        "duplicate": False,
        "event_key": event_key,
        "shot_data": display_shot,
        "pending_sim_ids": pending_sim_ids,
    }
