# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""UTF-8 CSV export with strict spreadsheet formula-injection neutralization."""

from __future__ import annotations

import csv
import io
import math
from typing import Any, Iterable

CSV_COLUMNS = (
    "shot_id",
    "event_key",
    "session_id",
    "created_at",
    "club",
    "speed_mph",
    "carry_yd",
    "vla_deg",
    "hla_deg",
    "back_spin",
    "side_spin",
    "total_spin",
    "rifle_spin",
    "spin_source",
    "detector",
    "e2e_ms",
    "detect_ms",
    "spin_ms",
    "dataset_tag",
    "exposure_mode",
    "trajectory_model",
    "matched_3d",
    "note",
    "ref_speed_mph",
    "ref_vla_deg",
    "ref_hla_deg",
    "ref_back_spin",
    "ref_side_spin",
    "ref_carry_yd",
)

_FORMULA_PREFIXES = ("=", "+", "-", "@", "\t", "\r", "\n")


def format_csv_cell(value: Any) -> str:
    """Format a cell safely: numeric values stay numeric, text neutralizes formula prefixes."""
    if value is None:
        return ""
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        if not math.isfinite(value):
            return ""
        return f"{value:.4f}".rstrip("0").rstrip(".")
    text = str(value).replace("\x00", "")
    stripped = text.lstrip()
    if text.startswith(_FORMULA_PREFIXES) or stripped.startswith(_FORMULA_PREFIXES):
        return "'" + text
    return text


def render_shots_csv(shots: Iterable[dict[str, Any]]) -> str:
    """Render an iterable of enriched shot dicts into a UTF-8 CSV string."""
    buf = io.StringIO()
    writer = csv.writer(buf, lineterminator="\r\n")
    writer.writerow(CSV_COLUMNS)
    for shot in shots:
        writer.writerow([format_csv_cell(shot.get(col)) for col in CSV_COLUMNS])
    return buf.getvalue()
