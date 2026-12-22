# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Authoritative runtime hardware-profile loader and fail-closed cross-check (Rev 3.1 §2.1).

Must be called before ANY hardware access (spidev, /dev/gpiomem0, lgpio, Pico CDC,
or rpicam/libcamera). A missing/corrupt profile on a Board v4 host or a mismatch
against runtime config fails closed rather than falling back to legacy GPIO/SPI.
"""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Optional

DEFAULT_PROFILE_PATH = Path("/etc/pitrac/hardware-profile.conf")
DEFAULT_V4_MARKER_PATH = Path("/etc/pitrac/v4-provisioned")
_V4_ROI_KEYS = ("PITRAC_V4_ROI_HEIGHT", "PITRAC_V4_CAM0_ROI_Y", "PITRAC_V4_CAM1_ROI_Y")


class HardwareProfileError(RuntimeError):
    """Raised when hardware profile resolution fails closed."""


@dataclass(frozen=True)
class HardwareProfile:
    name: str  # "legacy" | "board_v4"
    board_version: int  # 1, 2, 3, or 4
    source_path: Optional[Path]
    v2_power_contract: bool
    roi_height: int = 1400

    @property
    def is_board_v4(self) -> bool:
        return self.name == "board_v4" and self.board_version == 4


def _parse_profile_file(path: Path) -> HardwareProfile:
    raw_lines = path.read_text(encoding="utf-8").splitlines()
    parsed: dict[str, str] = {}
    for lineno, raw in enumerate(raw_lines, start=1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise HardwareProfileError(f"Malformed line {lineno} in {path}: {line!r}")
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if key in _V4_ROI_KEYS:
            if len(val) >= 2 and val[0] == val[-1] == '"':
                val = val[1:-1].strip()
            if key in parsed or not val.isascii() or not val.isdecimal():
                raise HardwareProfileError(f"Invalid or duplicate {key} at line {lineno} in {path}")
            val = val.lstrip("0") or "0"
            if len(val) > 4:
                raise HardwareProfileError(f"Out-of-range {key} in {path}")
        elif key not in ("HARDWARE_PROFILE", "BOARD_VERSION", "PROVISIONED_AT", "PROVISIONED_BY", "V2_POWER_CONTRACT"):
            raise HardwareProfileError(f"Unknown key {key!r} at line {lineno} in {path}")
        else:
            val = val.strip('"')
        if key in parsed and parsed[key] != val:
            raise HardwareProfileError(f"Conflicting values for {key} in {path}")
        parsed[key] = val

    name = parsed.get("HARDWARE_PROFILE", "")
    ver_str = parsed.get("BOARD_VERSION", "")
    # The shared profile is also consumed by LM and camd. Validate it here,
    # but use camd's actual capture metadata (including overrides) for display.
    height = 1400
    if any(key in parsed for key in _V4_ROI_KEYS):
        height = int(parsed.get("PITRAC_V4_ROI_HEIGHT", "1400"))
        if name != "board_v4" or not 64 <= height <= 1400 or height % 4:
            raise HardwareProfileError(f"Invalid Board v4 vertical ROI in {path}")
        for key in _V4_ROI_KEYS[1:]:
            y = int(parsed.get(key, "0"))
            if y % 2 or y + height > 1400:
                raise HardwareProfileError(f"Invalid {key} for height {height} in {path}")
    if name == "board_v4":
        ver = int(ver_str) if ver_str else 4
        if ver != 4:
            raise HardwareProfileError(f"Inconsistent {path}: HARDWARE_PROFILE=board_v4 with BOARD_VERSION={ver}")
        return HardwareProfile(
            name="board_v4",
            board_version=4,
            source_path=path,
            v2_power_contract=(parsed.get("V2_POWER_CONTRACT", "1") == "1"),
            roi_height=height,
        )
    if name == "legacy":
        ver = int(ver_str) if ver_str else 3
        if ver not in (1, 2, 3):
            raise HardwareProfileError(f"Inconsistent {path}: HARDWARE_PROFILE=legacy with BOARD_VERSION={ver}")
        return HardwareProfile(
            name="legacy",
            board_version=ver,
            source_path=path,
            v2_power_contract=False,
        )
    raise HardwareProfileError(f"Invalid HARDWARE_PROFILE={name!r} in {path}")


BOARD_VERSION_CONFIG_ALIASES = (
    "gs_config.strobing.kConnectionBoardVersion",
    "gs_config.modes.kConnectionBoardVersion",
    "gs_config.board_v4.board_version",
)


def _extract_config_board_version(config_manager: Any) -> Optional[int]:
    if config_manager is None:
        return None
    observed: dict[str, int] = {}
    for key in BOARD_VERSION_CONFIG_ALIASES:
        val = config_manager.get_config(key)
        if val is not None and str(val).strip() != "":
            if isinstance(val, bool):
                raise HardwareProfileError(f"Invalid boolean {key}={val!r} in config")
            try:
                parsed = int(str(val).strip())
            except (TypeError, ValueError) as exc:
                raise HardwareProfileError(f"Invalid {key}={val!r} in config") from exc
            if parsed not in (1, 2, 3, 4):
                raise HardwareProfileError(f"Unsupported board version {key}={parsed} in config")
            observed[key] = parsed
    if not observed:
        return None
    unique_versions = set(observed.values())
    if len(unique_versions) > 1:
        raise HardwareProfileError(
            f"FAIL-CLOSED: contradictory board version across config aliases: {observed}"
        )
    return next(iter(unique_versions))


def resolve_runtime_hardware_profile(
    config_manager: Any = None,
    *,
    profile_path: Optional[Path] = None,
    v4_marker_path: Optional[Path] = None,
) -> HardwareProfile:
    """Resolve and cross-check runtime hardware profile with fail-closed semantics."""
    p_path = Path(
        profile_path
        or os.environ.get("PITRAC_HARDWARE_PROFILE_FILE")
        or DEFAULT_PROFILE_PATH
    )
    m_path = Path(
        v4_marker_path
        or os.environ.get("PITRAC_V4_MARKER_FILE")
        or DEFAULT_V4_MARKER_PATH
    )
    cfg_ver = _extract_config_board_version(config_manager)
    marker_exists = m_path.exists()

    if p_path.exists():
        profile = _parse_profile_file(p_path)
        if marker_exists and not profile.is_board_v4:
            raise HardwareProfileError(
                f"FAIL-CLOSED: {m_path} marks a Board v4 host, contradicting {p_path} ({profile.name}, "
                f"BOARD_VERSION={profile.board_version}). Refusing startup to prevent legacy GPIO/SPI access."
            )
        if profile.is_board_v4 and cfg_ver is not None and cfg_ver != 4:
            raise HardwareProfileError(
                f"FAIL-CLOSED: {p_path} specifies board_v4 but runtime config sets kConnectionBoardVersion={cfg_ver}. "
                "Refusing startup to prevent legacy GPIO/SPI access on a Board v4 host."
            )
        if not profile.is_board_v4 and cfg_ver is not None and cfg_ver != profile.board_version:
            raise HardwareProfileError(
                f"FAIL-CLOSED: {p_path} specifies legacy version {profile.board_version} but runtime config sets kConnectionBoardVersion={cfg_ver}."
            )
        return profile

    # Profile file missing: fail closed if ANY Board v4 evidence exists!
    if marker_exists or cfg_ver == 4:
        raise HardwareProfileError(
            f"FAIL-CLOSED: {p_path} is missing on a Board v4 host "
            f"(marker_exists={marker_exists}, config_board_version={cfg_ver}). "
            "Refusing silent fallback to legacy GPIO/SPI."
        )

    return HardwareProfile(
        name="legacy",
        board_version=cfg_ver if cfg_ver in (1, 2, 3) else 3,
        source_path=None,
        v2_power_contract=False,
    )
