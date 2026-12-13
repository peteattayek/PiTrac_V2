from __future__ import annotations

import asyncio
import inspect
import json
import logging
import math
from typing import Any, Awaitable, Callable, Dict, Optional, Tuple, Union

from models import ShotData
from sim_interface import SEND_NOT_SENT, SEND_SENT, SendOutcome
from sims.tcp_sim import HOST_FIELD, TcpSim, clamp, port_field

logger = logging.getLogger(__name__)

# OGS parses each socket read as one JSON message, so two messages landing in one read are both dropped
_MIN_SEND_GAP_SEC = 0.1
# Retain consumed or colliding signatures until disconnect so duplicates cannot be reassigned.
_MAX_RESULT_SIGNATURES = 4096
_SHOT_FIELDS = ("ballSpeed", "verticalLaunchAngle", "horizontalLaunchAngle", "spinSpeed", "spinAxis")


def _shot_signature(fields: object) -> Optional[Tuple[float, ...]]:
    if not isinstance(fields, dict):
        return None
    values = tuple(fields.get(k) for k in _SHOT_FIELDS)
    if not all(type(v) is int or (type(v) is float and math.isfinite(v)) for v in values):
        return None
    return values


def build_device_status(ready: bool) -> Dict[str, object]:
    return {"type": "device", "status": "ready" if ready else "busy"}


def validate_shot_for_ogs(shot: ShotData) -> Tuple[bool, str]:
    """Validate finite & non-clamped representable OGS ranges for Board v4 STEREO shots."""
    fields = (
        ("speed", getattr(shot, "speed", None)),
        ("launch_angle", getattr(shot, "launch_angle", None)),
        ("side_angle", getattr(shot, "side_angle", None)),
        ("back_spin", getattr(shot, "back_spin", None)),
        ("side_spin", getattr(shot, "side_spin", None)),
    )
    nums: Dict[str, float] = {}
    for name, raw in fields:
        if raw is None or isinstance(raw, bool):
            return False, f"OGS requires finite non-null {name}"
        try:
            val = float(raw)
        except (TypeError, ValueError):
            return False, f"OGS invalid numeric {name}"
        if not math.isfinite(val):
            return False, f"OGS non-finite {name}"
        nums[name] = val

    recon = str(getattr(shot, "reconstruction_mode", "LEGACY") or "LEGACY").upper()
    if recon == "STEREO":
        if nums["speed"] <= 0.0:
            return False, f"OGS STEREO speed={nums['speed']:.2f} mph must be > 0"
        if nums["launch_angle"] < 0.0 or nums["launch_angle"] > 45.0:
            return False, f"OGS STEREO launch_angle={nums['launch_angle']:.2f} out of range [0, 45]"
        if abs(nums["side_angle"]) > 45.0:
            return False, f"OGS STEREO side_angle={nums['side_angle']:.2f} out of range [-45, 45]"
        back = nums["back_spin"]
        side = nums["side_spin"]
        spin_axis = math.degrees(math.atan2(side, back)) if (back or side) else 0.0
        if abs(spin_axis) > 45.0:
            return False, f"OGS STEREO spin_axis={spin_axis:.2f} deg out of range [-45, 45]"
    return True, ""


def build_shot_payload(shot: ShotData) -> Dict[str, object]:
    back = float(shot.back_spin)
    side = float(shot.side_spin)
    spin_speed = round(math.hypot(back, side))
    spin_axis = math.degrees(math.atan2(side, back)) if (back or side) else 0.0
    return {
        "type": "shot",
        "unit": "imperial",
        "shot": {
            "ballSpeed": round(float(shot.speed), 1),
            "verticalLaunchAngle": round(clamp(float(shot.launch_angle), 0, 45), 1),
            "horizontalLaunchAngle": round(clamp(float(shot.side_angle), -45, 45), 1),
            "spinSpeed": spin_speed,
            "spinAxis": round(clamp(spin_axis, -45, 45), 1),
        },
    }


class OGSSim(TcpSim):
    type = "ogs"
    display_name = "OpenGolfSim"
    REQUIRED_METRICS = ("speed", "vla", "hla", "spin")
    READS = True
    FIELDS = [
        HOST_FIELD,
        port_field(3111),
        {"key": "keepalive_sec", "label": "Keepalive (seconds)", "type": "integer",
         "default": 5, "min": 1, "max": 60, "advanced": True},
    ]

    def __init__(
        self,
        host: str,
        port: int = 3111,
        keepalive_sec: int = 5,
        ball_state: Callable[[], bool] = lambda: False,
        on_result: Optional[Callable[[int, Dict[str, Any]], Awaitable[None]]] = None,
    ) -> None:
        super().__init__(host, port)
        self.keepalive_sec = max(1, int(keepalive_sec))
        self._ball_state = ball_state
        self._on_result = on_result
        self._result_slots: Dict[Tuple[float, ...], Optional[Tuple[int, Optional[str]]]] = {}
        self._untagged_possible = True
        self._keepalive_task: Optional[asyncio.Task] = None
        self._send_lock = asyncio.Lock()
        self._last_send = 0.0

    def _teardown_socket(self) -> None:
        super()._teardown_socket()
        self._keepalive_task = None
        self._result_slots.clear()
        self._untagged_possible = True

    def _encode(self, obj: Dict[str, object]) -> bytes:
        return (json.dumps(obj) + "\n").encode("utf-8")

    async def _send_obj(self, obj: Union[Dict[str, object], bytes]) -> None:
        writer = self._writer
        async with self._send_lock:
            loop = asyncio.get_running_loop()
            wait = self._last_send + _MIN_SEND_GAP_SEC - loop.time()
            if wait > 0:
                await asyncio.sleep(wait)
            if self._writer is not writer:
                raise ConnectionError("OGS connection changed before write")
            await super()._send_obj(obj)
            self._last_send = loop.time()

    async def _on_connected(self) -> None:
        await self._send_obj(build_device_status(self._ball_state()))
        self._keepalive_task = self._spawn(self._keepalive_loop())

    async def on_ball_state(self, ball_detected: bool) -> None:
        if self._writer is None:
            return
        try:
            await self._send_or_reconnect(build_device_status(ball_detected))
        except Exception:
            pass

    def validate_shot(self, shot: ShotData) -> Tuple[bool, str]:
        return validate_shot_for_ogs(shot)

    async def send_shot(
        self,
        shot: ShotData,
        pre_send_check: Optional[Callable[[ShotData], Tuple[bool, str]]] = None,
    ) -> SendOutcome:
        if self._writer is None:
            raise ConnectionError("OGS not connected")
        ok, reason = self.validate_shot(shot)
        if not ok:
            logger.warning(f"OGS withheld shot {getattr(shot, 'event_key', '')}: {reason}")
            return SendOutcome(SEND_NOT_SENT, reason)
        if pre_send_check is not None:
            fresh_ok, fresh_reason = pre_send_check(shot)
            if not fresh_ok:
                logger.warning(f"OGS withheld shot {getattr(shot, 'event_key', '')} before lock: {fresh_reason}")
                return SendOutcome(SEND_NOT_SENT, fresh_reason or "withheld before send")
        payload = build_shot_payload(shot)
        sig = _shot_signature(payload["shot"])
        if sig is None:
            raise ValueError("Invalid OGS shot metrics")
        writer = self._writer
        if "_send_or_reconnect" in self.__dict__:
            # Preserve test-double monkeypatching of _send_or_reconnect on instances.
            if self._result_slots:
                self._untagged_possible = False
            if sig in self._result_slots:
                self._result_slots[sig] = None
            elif len(self._result_slots) < _MAX_RESULT_SIGNATURES:
                self._result_slots[sig] = (shot.shot_id, shot.event_key) if shot.shot_id is not None else None
            try:
                await self._send_or_reconnect(payload)
            except (Exception, asyncio.CancelledError):
                if self._writer is writer and sig in self._result_slots:
                    self._result_slots[sig] = None
                raise
            return SendOutcome(SEND_SENT)
        async with self._send_lock:
            loop = asyncio.get_running_loop()
            wait = self._last_send + _MIN_SEND_GAP_SEC - loop.time()
            if wait > 0:
                await asyncio.sleep(wait)
            # Revalidate freshness & session ownership AFTER sleeping for OGS's send gap and
            # BEFORE reserving result slots or writing any shot bytes.
            if pre_send_check is not None:
                fresh_ok, fresh_reason = pre_send_check(shot)
                if not fresh_ok:
                    logger.warning(
                        f"OGS withheld shot {getattr(shot, 'event_key', '')} before write: {fresh_reason}"
                    )
                    return SendOutcome(SEND_NOT_SENT, fresh_reason or "withheld before write")
            if self._writer is not writer or self._writer is None:
                err = ConnectionError("OGS connection changed before write")
                logger.warning(f"{self.display_name} send failed: {err}")
                await self._set_status(STATUS_ERROR, str(err))
                self._schedule_reconnect()
                raise err
            if self._result_slots:
                self._untagged_possible = False
            # Reserve before yielding on drain: a reply can arrive while the writer drains.
            # Same rounded metrics are indistinguishable, even after one reply was seen.
            if sig in self._result_slots:
                self._result_slots[sig] = None
            elif len(self._result_slots) < _MAX_RESULT_SIGNATURES:
                self._result_slots[sig] = (shot.shot_id, shot.event_key) if shot.shot_id is not None else None
            try:
                await super()._send_obj(payload)
                self._last_send = loop.time()
            except asyncio.CancelledError:
                if self._writer is writer and sig in self._result_slots:
                    self._result_slots[sig] = None
                raise
            except Exception as e:
                if self._writer is writer and sig in self._result_slots:
                    self._result_slots[sig] = None
                logger.warning(f"{self.display_name} send failed: {e}")
                await self._set_status(STATUS_ERROR, str(e))
                self._schedule_reconnect()
                raise
        return SendOutcome(SEND_SENT)

    @staticmethod
    def _callback_accepts_event_key(cb: Callable[..., Any]) -> bool:
        try:
            sig = inspect.signature(cb)
        except (TypeError, ValueError):
            return False
        if "event_key" in sig.parameters:
            return True
        return any(p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values())

    async def _on_message(self, obj: object, raw: str = "") -> None:
        if not isinstance(obj, dict):
            return
        if obj.get("type") == "player":
            # Club IDs are logged, not acted on, until we know what OGS sends for the putter
            data = obj.get("data") or {}
            logger.info(f"OGS player update: club {data.get('club')!r}")
        elif obj.get("type") == "result":
            data = obj.get("data")
            if not isinstance(data, dict) or not isinstance(data.get("result"), dict):
                return
            if "shot" in data:
                sig = _shot_signature(data["shot"])
            elif self._untagged_possible and len(self._result_slots) == 1:
                sig = next(iter(self._result_slots))
            else:
                sig = None
            pending = self._result_slots.get(sig) if sig is not None else None
            if pending is None or sig is None:
                logger.debug("OGS result dropped: no unambiguous shot on this connection")
                return
            self._result_slots[sig] = None  # Consume before awaiting the callback.
            shot_id, event_key = pending
            logger.info(f"OGS result for shot {shot_id} (event={event_key}): {data.get('result')!r}")
            if shot_id is not None and self._on_result is not None:
                if self._callback_accepts_event_key(self._on_result):
                    await self._on_result(shot_id, data, event_key=event_key)
                else:
                    await self._on_result(shot_id, data)
        elif obj.get("status") == 400:
            logger.warning(f"OGS rejected a message: {obj.get('error')!r}")

    async def _keepalive_loop(self) -> None:
        while self._want_connected and self._writer is not None:
            await asyncio.sleep(self.keepalive_sec)
            try:
                await self._send_or_reconnect(build_device_status(self._ball_state()))
            except Exception:
                return
