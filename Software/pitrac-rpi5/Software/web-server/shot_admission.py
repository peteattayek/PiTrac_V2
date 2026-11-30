# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Persist-first shot payload parser, MetricValidity guard, and at-most-once admission (Rev 3.1 §7 D1).

Extracted so both FastAPI `server.py` (/api/internal/shot-result) and standalone
tests execute the exact same production parsing, atomic SQLite admission, and
per-connector simulator dispatch code.
"""

from __future__ import annotations

import asyncio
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
    raw_mv = body.get("metric_validity") if isinstance(body.get("metric_validity"), dict) else {}

    # Check MetricValidity BEFORE applying defaults (Rev 3.1 §7 D1).
    # For legacy C++ payloads that omit metric_validity, treat present fields as valid.
    speed_valid = bool(raw_mv["speed"]) if "speed" in raw_mv else (body.get("speed_mps") is not None)
    vla_valid = bool(raw_mv["vla"]) if "vla" in raw_mv else (body.get("launch_angle") is not None)
    hla_valid = bool(raw_mv["hla"]) if "hla" in raw_mv else (body.get("side_angle") is not None)
    spin_valid = (
        bool(raw_mv["spin"])
        if "spin" in raw_mv
        else (body.get("back_spin") is not None and body.get("side_spin") is not None)
    )

    metric_validity = {
        "speed": speed_valid,
        "vla": vla_valid,
        "hla": hla_valid,
        "spin": spin_valid,
    }

    speed_mps = _parse_optional_float(body, "speed_mps", speed_valid)
    speed_mph = (speed_mps * MPS_TO_MPH) if speed_mps is not None else None
    carry = float(body["carry"]) if body.get("carry") is not None else (0.0 if speed_valid else None)
    launch_angle = _parse_optional_float(body, "launch_angle", vla_valid)
    side_angle = _parse_optional_float(body, "side_angle", hla_valid)
    back_spin = _parse_optional_int(body, "back_spin", spin_valid)
    side_spin = _parse_optional_int(body, "side_spin", spin_valid)

    shot_id = int(body.get("shot_id") or int(datetime.now().timestamp() * 1000))
    event_key = str(body.get("event_key") or f"shot:{shot_id}")
    trigger_kind = str(body.get("trigger_kind") or "DETECTED").upper()
    strobe_mode = str(body.get("strobe_mode") or "LIVE").upper()
    reconstruction_mode = str(body.get("reconstruction_mode") or "LEGACY").upper()
    publish_eligible = bool(body.get("publish_eligible", True))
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
        shot_id=shot_id,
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
    1. Shot + shot_events + sim_delivery_ledger rows commit in SQLite BEFORE any
       simulator connector is invoked.
    2. Duplicate/retried HTTP POST with the same `event_key` returns `duplicate=True`
       without scheduling a second simulator swing.
    3. DRY/TEST/DARK/REPLAY/FAULT or UNAVAILABLE-metric events are persisted honestly
       and marked WITHHELD in the ledger (zero simulator swings).
    """
    display_shot, sim_shot, event_key = parse_hit_payload(body, result_type_str)
    images = [(Path(p).stem, p) for p in display_shot.images]
    targets = sim_manager.connected_targets_for_shot(sim_shot)

    def _persist_tx() -> Tuple[bool, List[str]]:
        session_id = session_repo.ensure_open(display_shot.timestamp, session_timeout_minutes)
        return shot_repo.admit_hit_event_atomic(
            event_key=event_key,
            shot_id=display_shot.shot_id,
            session_id=session_id,
            shot=display_shot,
            images=images,
            target_sims=targets,
        )

    admitted, pending_sim_ids = await asyncio.to_thread(_persist_tx)
    if not admitted:
        return {
            "admitted": False,
            "duplicate": True,
            "event_key": event_key,
            "shot_data": display_shot,
            "pending_sim_ids": [],
        }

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
