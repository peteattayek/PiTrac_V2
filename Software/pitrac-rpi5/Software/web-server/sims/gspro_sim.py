from __future__ import annotations

import itertools
import json
import logging
import math
from typing import Callable, Dict, Optional, Tuple

from models import ShotData
from sim_interface import SEND_NOT_SENT, SEND_SENT, SendOutcome
from sims.tcp_sim import HOST_FIELD, TcpSim, port_field, round1

logger = logging.getLogger(__name__)

_MAX_SPEED_MPH = 200.0
# Process-wide, so numbers survive reconnects and sim rebuilds
_shot_numbers = itertools.count(1)
_ZERO_CLUB_DATA = {
    key: 0.0
    for key in (
        "Speed",
        "AngleOfAttack",
        "FaceToTarget",
        "Lie",
        "Loft",
        "Path",
        "SpeedAtImpact",
        "VerticalFaceImpact",
        "HorizontalFaceImpact",
        "ClosureRate",
    )
}


def _spin_axis(back: float, side: float) -> float:
    # Same formula as GsResults::GetSpinAxis, so a negative back spin keeps the C++ sign
    if abs(side) <= 0.0001:
        return 0.0
    if back == 0:
        return math.copysign(90.0, side)
    return math.degrees(math.atan(side / back + 0.00001))


def _message(shot_number: int, ball: Dict[str, float], heartbeat: bool, ball_detected: bool) -> Dict[str, object]:
    return {
        "DeviceID": "PiTrac LM 0.1",
        "Units": "Yards",
        "ShotNumber": shot_number,
        "APIversion": "1",
        "BallData": {key: round1(value) for key, value in ball.items()},
        "ClubData": _ZERO_CLUB_DATA,
        "ShotDataOptions": {
            "ContainsBallData": not heartbeat,
            "ContainsClubData": False,
            "LaunchMonitorIsReady": True,
            "LaunchMonitorBallDetected": ball_detected,
            "IsHeartBeat": heartbeat,
        },
    }


def validate_shot_for_gspro(shot: ShotData) -> Tuple[bool, str]:
    """Enforce finite metrics and strict range bounds for Board v4 STEREO shots (no silent clamping)."""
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
            return False, f"GSPro requires finite non-null {name}"
        try:
            val = float(raw)
        except (TypeError, ValueError):
            return False, f"GSPro invalid numeric {name}"
        if not math.isfinite(val):
            return False, f"GSPro non-finite {name}"
        nums[name] = val

    recon = str(getattr(shot, "reconstruction_mode", "LEGACY") or "LEGACY").upper()
    if recon == "STEREO":
        if nums["speed"] <= 0.0 or nums["speed"] > _MAX_SPEED_MPH:
            return False, f"GSPro STEREO speed={nums['speed']:.2f} mph out of range (0, {_MAX_SPEED_MPH}]"
        if nums["launch_angle"] < -20.0 or nums["launch_angle"] > 85.0:
            return False, f"GSPro STEREO launch_angle={nums['launch_angle']:.2f} out of range [-20, 85]"
        if abs(nums["side_angle"]) > 75.0:
            return False, f"GSPro STEREO side_angle={nums['side_angle']:.2f} out of range [-75, 75]"
        if abs(nums["back_spin"]) > 20000.0:
            return False, f"GSPro STEREO back_spin={nums['back_spin']:.0f} out of range [-20000, 20000]"
        if abs(nums["side_spin"]) > 15000.0:
            return False, f"GSPro STEREO side_spin={nums['side_spin']:.0f} out of range [-15000, 15000]"
    return True, ""


def build_shot_payload(shot: ShotData, shot_number: int) -> Dict[str, object]:
    back = float(shot.back_spin)
    side = float(shot.side_spin)
    ball = {
        "Speed": min(float(shot.speed), _MAX_SPEED_MPH),
        "SpinAxis": _spin_axis(back, side),
        "TotalSpin": math.hypot(back, side),
        "BackSpin": back,
        "SideSpin": side,
        "HLA": float(shot.side_angle),
        "VLA": float(shot.launch_angle),
    }
    return _message(shot_number, ball, heartbeat=False, ball_detected=True)


def build_heartbeat(ball_detected: bool) -> Dict[str, object]:
    ball = dict.fromkeys(("Speed", "SpinAxis", "TotalSpin", "BackSpin", "SideSpin", "HLA", "VLA"), 0.0)
    return _message(0, ball, heartbeat=True, ball_detected=ball_detected)


class GSProSim(TcpSim):
    type = "gspro"
    display_name = "GSPro"
    REQUIRED_METRICS = ("speed", "vla", "hla", "spin")
    FIELDS = [HOST_FIELD, port_field(921)]
    READS = True

    def __init__(
        self,
        host: str,
        port: int = 921,
        on_club: Optional[Callable[[str], None]] = None,
        ball_state: Callable[[], bool] = lambda: False,
    ) -> None:
        super().__init__(host, port)
        self._on_club = on_club
        self._ball_state = ball_state

    def _encode(self, obj: Dict[str, object]) -> bytes:
        # The layout boost's write_json gave the C++ sender
        return (json.dumps(obj, indent=4) + "\n").encode("utf-8")

    async def _on_connected(self) -> None:
        await self._send_obj(build_heartbeat(self._ball_state()))

    async def on_ball_state(self, ball_detected: bool) -> None:
        if self._writer is None:
            return
        try:
            await self._send_or_reconnect(build_heartbeat(ball_detected))
        except Exception:
            pass

    def validate_shot(self, shot: ShotData) -> Tuple[bool, str]:
        return validate_shot_for_gspro(shot)

    async def send_shot(
        self,
        shot: ShotData,
        pre_send_check: Optional[Callable[[ShotData], Tuple[bool, str]]] = None,
    ) -> SendOutcome:
        if self._writer is None:
            raise ConnectionError("GSPro not connected")
        ok, reason = self.validate_shot(shot)
        if not ok:
            logger.warning(f"GSPro withheld shot {getattr(shot, 'event_key', '')}: {reason}")
            return SendOutcome(SEND_NOT_SENT, reason)
        if pre_send_check is not None:
            fresh_ok, fresh_reason = pre_send_check(shot)
            if not fresh_ok:
                logger.warning(f"GSPro withheld shot {getattr(shot, 'event_key', '')} before send: {fresh_reason}")
                return SendOutcome(SEND_NOT_SENT, fresh_reason or "withheld before send")
        await self._send_or_reconnect(build_shot_payload(shot, next(_shot_numbers)))
        return SendOutcome(SEND_SENT)

    async def _on_message(self, obj: object, raw: str = "") -> None:
        if not isinstance(obj, dict):
            logger.warning(f"GSPro sent an unexpected message: {obj!r}")
            return
        message = obj.get("Message", "")
        try:
            code = int(obj.get("Code", 0))
        except (TypeError, ValueError):
            logger.warning(f"GSPro sent a message with no usable Code: {obj!r}")
            return
        if code == 201:
            player = obj.get("Player") or {}
            # Any club but PT counts as the driver
            club = "putter" if player.get("Club") == "PT" else "driver"
            logger.info(f"GSPro player info: club {player.get('Club')!r}, handed {player.get('Handed')!r}")
            if self._on_club is not None:
                self._on_club(club)
        elif code == 200:
            logger.info(f"GSPro: {message}")
        else:
            logger.warning(f"GSPro returned {code}: {message}")
            await self._set_status(self.status, f"{self.host}:{self.port} GSPro {code}: {message}")
