from __future__ import annotations

import asyncio
import logging
import math
from typing import Callable, Dict, Optional, Tuple

from models import ShotData
from sim_interface import (
    SEND_NOT_SENT,
    SEND_SENT,
    SEND_UNCERTAIN,
    STATUS_CONNECTED,
    STATUS_CONNECTING,
    STATUS_ERROR,
    SendOutcome,
)
from sims import e6_auth
from sims.tcp_sim import HOST_FIELD, TcpSim, clamp, port_field, round1

logger = logging.getLogger(__name__)

_CLUBS = {"Putter": "putter", "Driver": "driver"}
_ZERO_CLUB_DATA = dict.fromkeys(("ClubHeadSpeed", "ClubAngleFace", "ClubAnglePath", "ClubHeadSpeedMPH"), 0.0)


def validate_shot_for_e6(shot: ShotData) -> Tuple[bool, str]:
    """Validate finite & non-clamped representable E6 ranges for Board v4 STEREO shots."""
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
            return False, f"E6 requires finite non-null {name}"
        try:
            val = float(raw)
        except (TypeError, ValueError):
            return False, f"E6 invalid numeric {name}"
        if not math.isfinite(val):
            return False, f"E6 non-finite {name}"
        nums[name] = val

    recon = str(getattr(shot, "reconstruction_mode", "LEGACY") or "LEGACY").upper()
    if recon == "STEREO":
        if nums["speed"] < 0.09 or nums["speed"] > 249.9:
            return False, f"E6 STEREO speed={nums['speed']:.2f} mph out of range [0.09, 249.9]"
        if nums["back_spin"] < -999.0 or nums["back_spin"] > 19999.0:
            return False, f"E6 STEREO back_spin={nums['back_spin']:.0f} out of range [-999, 19999]"
        if nums["side_spin"] < -5999.0 or nums["side_spin"] > 5999.0:
            return False, f"E6 STEREO side_spin={nums['side_spin']:.0f} out of range [-5999, 5999]"
        if nums["launch_angle"] < -20.0 or nums["launch_angle"] > 85.0:
            return False, f"E6 STEREO launch_angle={nums['launch_angle']:.2f} out of range [-20, 85]"
        if abs(nums["side_angle"]) > 75.0:
            return False, f"E6 STEREO side_angle={nums['side_angle']:.2f} out of range [-75, 75]"
    return True, ""


def build_ball_data(shot: ShotData) -> Dict[str, object]:
    # The ranges E6 enforces
    ball = {
        "BackSpin": clamp(float(shot.back_spin), -999, 19999),
        "BallSpeed": clamp(float(shot.speed), 0.09, 249.9),
        "LaunchAngle": float(shot.launch_angle),
        "LaunchDirection": float(shot.side_angle),
        "SideSpin": clamp(float(shot.side_spin), -5999, 5999),
    }
    return {"Type": "SetBallData", "BallData": {key: round1(value) for key, value in ball.items()}}


class E6Sim(TcpSim):
    type = "e6"
    display_name = "E6 Connect"
    REQUIRED_METRICS = ("speed", "vla", "hla", "spin")
    FIELDS = [
        HOST_FIELD,
        port_field(2483),
        {"key": "inter_message_delay_ms", "label": "Delay between shot messages (ms)", "type": "integer",
         "default": 50, "min": 0, "max": 500, "advanced": True},
    ]
    READS = True
    CONNECTED_ON_OPEN = False
    AUTH_TIMEOUT_SEC = 10

    def __init__(
        self,
        host: str,
        port: int = 2483,
        inter_message_delay_ms: int = 50,
        on_club: Optional[Callable[[str], None]] = None,
        auth: Callable[[str], str] = e6_auth.challenge_response,
    ) -> None:
        super().__init__(host, port)
        self.inter_message_delay_ms = max(0, int(inter_message_delay_ms))
        self.armed = False
        self._sending = False
        self._on_club = on_club
        self._auth = auth

    def _teardown_socket(self) -> None:
        super()._teardown_socket()
        self.armed = False

    async def _on_connected(self) -> None:
        await self._send_obj({"Type": "Handshake"})
        self._spawn(self._auth_deadline())

    async def _auth_deadline(self) -> None:
        await asyncio.sleep(self.AUTH_TIMEOUT_SEC)
        if self.status == STATUS_CONNECTING:
            await self._set_status(STATUS_ERROR, "E6 did not authenticate")
            self._schedule_reconnect()

    async def disconnect(self) -> None:
        if self._writer is not None:
            try:
                await asyncio.wait_for(self._send_obj({"Type": "Disconnect"}), self.DISCONNECT_TIMEOUT_SEC)
            except Exception as e:
                logger.warning(f"E6 disconnect message failed: {e}")
        await super().disconnect()

    async def _set_armed(self, armed: bool) -> None:
        self.armed = armed
        await self._set_status(self.status, f"{self.host}:{self.port}" + (" armed" if armed else ""))

    async def _give_up(self, detail: str) -> None:
        # Reconnecting cannot fix authentication, so stay down until the user connects again
        logger.warning(f"E6: {detail}")
        self._want_connected = False
        await self._set_status(STATUS_ERROR, detail)
        self._teardown_socket()

    def validate_shot(self, shot: ShotData) -> Tuple[bool, str]:
        return validate_shot_for_e6(shot)

    async def send_shot(
        self,
        shot: ShotData,
        pre_send_check: Optional[Callable[[ShotData], Tuple[bool, str]]] = None,
    ) -> SendOutcome:
        if not self.armed:
            logger.warning("E6 shot not sent: E6 is not armed")
            return SendOutcome(SEND_NOT_SENT, "E6 is not armed")
        if self._writer is None:
            return SendOutcome(SEND_NOT_SENT, "E6 not connected")
        if self._sending:
            return SendOutcome(SEND_NOT_SENT, "Another E6 shot is in progress")
        ok, reason = self.validate_shot(shot)
        if not ok:
            logger.warning(f"E6 withheld shot {getattr(shot, 'event_key', '')}: {reason}")
            return SendOutcome(SEND_NOT_SENT, reason)
        if pre_send_check is not None:
            fresh_ok, fresh_reason = pre_send_check(shot)
            if not fresh_ok:
                logger.warning(
                    f"E6 withheld shot {getattr(shot, 'event_key', '')} before SetBallData: {fresh_reason}"
                )
                return SendOutcome(SEND_NOT_SENT, fresh_reason or "withheld before SetBallData")
        self._sending = True
        writer = self._writer
        delay = self.inter_message_delay_ms / 1000
        try:
            await self._send_or_reconnect(build_ball_data(shot))
            for message in ({"Type": "SetClubData", "ClubData": _ZERO_CLUB_DATA}, {"Type": "SendShot"}):
                await asyncio.sleep(delay)
                if self._writer is not writer or not self.armed:
                    return SendOutcome(SEND_NOT_SENT, "E6 lost connection/arm before SendShot")
                if pre_send_check is not None:
                    fresh_ok, fresh_reason = pre_send_check(shot)
                    if not fresh_ok:
                        logger.warning(
                            f"E6 withheld shot {getattr(shot, 'event_key', '')} before {message['Type']}: {fresh_reason}"
                        )
                        return SendOutcome(SEND_NOT_SENT, fresh_reason or f"withheld before {message['Type']}")
                await self._send_or_reconnect(message)
            await self._set_armed(False)
            return SendOutcome(SEND_SENT)
        except Exception as exc:
            return SendOutcome(SEND_UNCERTAIN, f"E6 send interrupted: {exc}")
        finally:
            self._sending = False

    async def _on_message(self, obj: object, raw: str = "") -> None:
        if not isinstance(obj, dict):
            logger.warning(f"E6 sent an unexpected message: {obj!r}")
            return
        msg_type = obj.get("Type")
        if e6_auth.is_challenge(raw):
            # The exact text both ways: the object's reply is not always valid JSON, and the C++ sent it as is
            try:
                reply = self._auth(raw)
                if not reply:
                    raise e6_auth.E6AuthError("no reply to the challenge")
            except e6_auth.E6AuthError as e:
                await self._give_up(f"E6 authentication failed: {e}")
                return
            await self._send_or_reconnect(reply.encode())
        elif msg_type == "Authentication":
            if obj.get("Success") in ("true", True):
                logger.info("E6 authenticated")
                await self._set_status(STATUS_CONNECTED, f"{self.host}:{self.port}")
            else:
                await self._give_up(f"E6 authentication failed: {obj.get('Message') or obj}")
        elif msg_type == "SimCommand":
            await self._on_command(obj.get("SubType"), obj.get("Details"))
        elif msg_type == "ACK":
            logger.debug(f"E6 ACK: {obj.get('SubType')}")
        elif msg_type in ("Warning", "ShotError"):
            logger.warning(f"E6 {msg_type}: {obj}")
        else:
            logger.info(f"E6 sent {obj}")

    async def _on_command(self, sub_type: object, details: object) -> None:
        if sub_type == "Ping":
            await self._send_or_reconnect({"Type": "Pong"})
        elif sub_type == "Arm":
            await self._set_armed(True)
        elif sub_type == "Disarm":
            await self._set_armed(False)
        elif sub_type == "PlayerDataModified":
            club_type = details.get("ClubType") if isinstance(details, dict) else None
            club = _CLUBS.get(club_type)
            logger.info(f"E6 player data: club {club_type!r}" + ("" if club else ", ignored"))
            if club and self._on_club is not None:
                self._on_club(club)
        elif sub_type == "ShotComplete":
            logger.info(f"E6 shot complete: {details}")
        else:
            logger.info(f"E6 sim command {sub_type!r}: {details}")
