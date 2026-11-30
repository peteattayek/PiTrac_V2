from dataclasses import dataclass, asdict, field
from enum import Enum
from typing import Any, Dict, List, Optional


class ResultType(Enum):
    UNKNOWN = 0
    INITIALIZING = 1
    WAITING_FOR_BALL = 2
    WAITING_FOR_SIMULATOR = 3
    PAUSING_FOR_STABILIZATION = 4
    MULTIPLE_BALLS = 5
    BALL_READY = 6
    HIT = 7
    ERROR = 8
    CALIBRATION = 9


@dataclass
class ShotData:
    speed: Optional[float] = 0.0
    carry: Optional[float] = 0.0
    launch_angle: Optional[float] = 0.0
    side_angle: Optional[float] = 0.0
    back_spin: Optional[int] = 0
    side_spin: Optional[int] = 0
    result_type: str = "Waiting for ball..."
    message: str = ""
    timestamp: Optional[str] = None
    shot_id: Optional[int] = None
    images: List[str] = field(default_factory=list)
    # Board v4 / Rev 3.1 event identity, eligibility & MetricValidity (backward compatible)
    event_key: Optional[str] = None
    trigger_kind: str = "DETECTED"          # DETECTED | TEST | DARK | REPLAY | FAULT | DUPLICATE
    strobe_mode: str = "LIVE"               # LIVE | DRY
    reconstruction_mode: str = "LEGACY"     # LEGACY | MONO_ESTIMATE | STEREO
    publish_eligible: bool = True
    metric_validity: Dict[str, bool] = field(
        default_factory=lambda: {"speed": True, "vla": True, "hla": True, "spin": True}
    )

    def to_dict(self) -> Dict[str, Any]:
        return asdict(self)

    @classmethod
    def from_dict(cls, data: Dict[str, Any]) -> "ShotData":
        known = {f for f in cls.__dataclass_fields__}
        filtered = {k: v for k, v in data.items() if k in known}
        return cls(**filtered)
