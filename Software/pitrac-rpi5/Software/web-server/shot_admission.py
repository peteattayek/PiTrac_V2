# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Persist-first shot payload parser, MetricValidity guard, and at-most-once admission (Rev 3.1 §7 D1).

Extracted so both FastAPI `server.py` (/api/internal/shot-result) and standalone
tests execute the exact same production parsing, atomic SQLite admission, and
per-connector simulator dispatch code.
"""

from __future__ import annotations

import asyncio
import uuid
from dataclasses import replace
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from constants import MPS_TO_MPH
from models import ShotData


def _parse_optional_float(body: Dict[str, Any], key: str, valid: bool) -> Optional[float]:
    if not valid:
        return None
    raw = body.get(key)
    if raw is None:
        return None
    return float(raw)


def _parse_optional_int(body: Dict[str, Any], key: str, valid: bool) -> Optional[int]:
    if not valid:
        return None
    raw = body.get(key)
    if raw is None:
        return None
    return int(round(float(raw)))


def parse_hit_payload(
    body: Dict[str, Any],
    result_type_str: str,
    *,
    now_iso: Optional[str] = None,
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

    raw_shot_id = body.get("shot_id")
    requested_shot_id: Optional[int] = int(raw_shot_id) if raw_shot_id is not None else None
    raw_event_key = body.get("event_key")
    if isinstance(raw_event_key, str) and raw_event_key.strip():
        event_key = raw_event_key.strip()
    elif requested_shot_id is not None:
        event_key = f"shot:{requested_shot_id}"
    else:
        event_key = f"anon:{uuid.uuid4().hex}"
    trigger_kind = str(body.get("trigger_kind") or "DETECTED").upper()
    strobe_mode = str(body.get("strobe_mode") or "LIVE").upper()
    reconstruction_mode = str(body.get("reconstruction_mode") or "LEGACY").upper()
    # Literal boolean required when publish_eligible is supplied; omit keeps legacy True default.
    publish_eligible = True if "publish_eligible" not in body else (body["publish_eligible"] is True)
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
        publish_eligible=publish_eligible,
        metric_validity=metric_validity,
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
) -> Dict[str, Any]:
    """Atomic persist-first admission + at-most-once simulator dispatch (Rev 3.1 §7 D1).

    Guarantees:
    1. Session selection + shot + shot_events + sim_delivery_ledger rows commit in ONE
       SQLite transaction BEFORE any simulator connector is invoked.
    2. Duplicate/retried HTTP POST with the same `event_key` returns `duplicate=True`
       without creating sessions or scheduling a second simulator swing.
    3. DRY/TEST/DARK/REPLAY/FAULT or UNAVAILABLE-metric events are persisted honestly
       and marked WITHHELD in the ledger (zero simulator swings).
    """
    display_shot, sim_shot, event_key = parse_hit_payload(body, result_type_str)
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
