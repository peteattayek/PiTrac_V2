from __future__ import annotations

import logging
from abc import ABC, abstractmethod
from dataclasses import dataclass
from typing import Any, Awaitable, Callable, Dict, List, Optional, Tuple

from models import ShotData

logger = logging.getLogger(__name__)

StatusCallback = Callable[[], Awaitable[None]]

STATUS_OFF = "off"
STATUS_CONNECTING = "connecting"
STATUS_CONNECTED = "connected"
STATUS_ERROR = "error"

SEND_SENT = "sent"
SEND_NOT_SENT = "not_sent"
SEND_UNCERTAIN = "uncertain"


@dataclass(frozen=True)
class SendOutcome:
    """Explicit simulator send_shot outcome so unsent shots are never misclassified as SENT."""

    status: str  # SEND_SENT | SEND_NOT_SENT | SEND_UNCERTAIN
    detail: str = ""


class SimInterface(ABC):
    """Base for a single simulator output target.

    A sim holds its own connection and converts a ShotData into whatever its
    simulator expects. SimManager owns the collection and the status broadcast.
    """

    type = "sim"
    display_name = "Simulator"
    # Metrics that must be valid/non-null before send_shot() is invoked.
    REQUIRED_METRICS: Tuple[str, ...] = ("speed", "vla", "hla", "spin")
    # The settings form: [{key, label, type ("host" or "integer"), default, required, min, max, advanced}]
    FIELDS: List[Dict[str, object]] = []

    def __init__(self) -> None:
        self._status = STATUS_OFF
        self._detail = ""
        self._status_callback: Optional[StatusCallback] = None

    def set_status_callback(self, callback: StatusCallback) -> None:
        self._status_callback = callback

    @property
    def status(self) -> str:
        return self._status

    async def _set_status(self, status: str, detail: str = "") -> None:
        if status == self._status and detail == self._detail:
            return
        self._status = status
        self._detail = detail
        if self._status_callback is not None:
            try:
                await self._status_callback()
            except Exception as e:
                logger.warning(f"sim status callback failed: {e}")

    def info(self) -> Dict[str, str]:
        return {"status": self._status, "detail": self._detail}

    @abstractmethod
    async def connect(self) -> None:
        ...

    @abstractmethod
    async def disconnect(self) -> None:
        ...

    @abstractmethod
    async def send_shot(
        self,
        shot: ShotData,
        pre_send_check: Optional[Callable[[ShotData], Tuple[bool, str]]] = None,
    ) -> Any:
        ...

    async def on_ball_state(self, ball_detected: bool) -> None:
        pass

    def validate_shot(self, shot: ShotData) -> Tuple[bool, str]:
        """Validate whether `shot` is representable by this simulator connector."""
        return True, ""
