# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Owned WAL SQLite sidecar store (webui_notes.db) for per-shot club, notes, and 1E ref LM data."""

from __future__ import annotations

import math
import sqlite3
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Iterable

REF_NUMERIC_FIELDS = (
    "ref_speed_mph",
    "ref_vla_deg",
    "ref_hla_deg",
    "ref_back_spin",
    "ref_side_spin",
    "ref_carry_yd",
)


def _clean_text(value: Any, max_len: int) -> str:
    if value is None:
        return ""
    if not isinstance(value, str):
        raise ValueError("Expected string value")
    cleaned = value.replace("\x00", "").strip()
    if len(cleaned) > max_len:
        raise ValueError(f"Text exceeds maximum length of {max_len} characters")
    return cleaned


def _clean_optional_float(value: Any, field_name: str) -> float | None:
    if value is None or value == "":
        return None
    if isinstance(value, bool):
        raise ValueError(f"Invalid boolean for numeric field {field_name}")
    try:
        num = float(value)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"Invalid numeric value for {field_name}") from exc
    if not math.isfinite(num):
        raise ValueError(f"Non-finite numeric value for {field_name}")
    return num


def _clean_shot_key(key: str) -> str:
    if not isinstance(key, str):
        raise ValueError("Shot key must be a string")
    cleaned = key.strip()
    if not cleaned or len(cleaned) > 160:
        raise ValueError("Shot key must be 1..160 characters")
    if any(ord(ch) < 32 or ch == "\x7f" for ch in cleaned):
        raise ValueError("Shot key contains invalid control characters")
    return cleaned


class SidecarNotesDB:
    """SQLite WAL sidecar database exclusively owned by Software/webui/."""

    def __init__(self, db_path: Path) -> None:
        self.db_path = Path(db_path).resolve()
        self._initialized = False

    def _connect(self) -> sqlite3.Connection:
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        conn = sqlite3.connect(str(self.db_path), timeout=3.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA journal_mode = WAL")
        conn.execute("PRAGMA synchronous = NORMAL")
        conn.execute("PRAGMA busy_timeout = 3000")
        # Importing app.py must not write the default Pi path. Initialize on
        # first use, including when the bridge runs outside FastAPI's lifespan.
        if not self._initialized:
            try:
                self._init_schema(conn)
                self._initialized = True
            except sqlite3.Error:
                conn.close()
                raise
        return conn

    @staticmethod
    def _init_schema(conn: sqlite3.Connection) -> None:
        with conn:
            conn.execute(
                """
                CREATE TABLE IF NOT EXISTS shot_annotations (
                    shot_key TEXT PRIMARY KEY,
                    club TEXT NOT NULL DEFAULT '',
                    note TEXT NOT NULL DEFAULT '',
                    ref_speed_mph REAL,
                    ref_vla_deg REAL,
                    ref_hla_deg REAL,
                    ref_back_spin REAL,
                    ref_side_spin REAL,
                    ref_carry_yd REAL,
                    updated_at TEXT NOT NULL
                )
                """
            )
            conn.execute(
                "CREATE INDEX IF NOT EXISTS idx_shot_annotations_club ON shot_annotations(club)"
            )

    @staticmethod
    def _row_to_dict(row: sqlite3.Row) -> dict[str, Any]:
        return {
            "shot_key": str(row["shot_key"]),
            "club": str(row["club"] or ""),
            "note": str(row["note"] or ""),
            "ref_speed_mph": row["ref_speed_mph"],
            "ref_vla_deg": row["ref_vla_deg"],
            "ref_hla_deg": row["ref_hla_deg"],
            "ref_back_spin": row["ref_back_spin"],
            "ref_side_spin": row["ref_side_spin"],
            "ref_carry_yd": row["ref_carry_yd"],
            "updated_at": str(row["updated_at"]),
        }

    def upsert(self, shot_key: str, payload: dict[str, Any]) -> dict[str, Any]:
        key = _clean_shot_key(shot_key)
        if not isinstance(payload, dict):
            raise ValueError("Annotation payload must be a JSON object")

        club = _clean_text(payload.get("club", ""), 64)
        note = _clean_text(payload.get("note", ""), 2000)
        refs = {f: _clean_optional_float(payload.get(f), f) for f in REF_NUMERIC_FIELDS}
        now_iso = datetime.now(timezone.utc).isoformat(timespec="seconds")

        conn = self._connect()
        try:
            conn.execute(
                """
                INSERT INTO shot_annotations (
                    shot_key, club, note,
                    ref_speed_mph, ref_vla_deg, ref_hla_deg,
                    ref_back_spin, ref_side_spin, ref_carry_yd,
                    updated_at
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(shot_key) DO UPDATE SET
                    club = excluded.club,
                    note = excluded.note,
                    ref_speed_mph = excluded.ref_speed_mph,
                    ref_vla_deg = excluded.ref_vla_deg,
                    ref_hla_deg = excluded.ref_hla_deg,
                    ref_back_spin = excluded.ref_back_spin,
                    ref_side_spin = excluded.ref_side_spin,
                    ref_carry_yd = excluded.ref_carry_yd,
                    updated_at = excluded.updated_at
                """,
                (
                    key,
                    club,
                    note,
                    refs["ref_speed_mph"],
                    refs["ref_vla_deg"],
                    refs["ref_hla_deg"],
                    refs["ref_back_spin"],
                    refs["ref_side_spin"],
                    refs["ref_carry_yd"],
                    now_iso,
                ),
            )
            conn.commit()
            row = conn.execute(
                "SELECT * FROM shot_annotations WHERE shot_key = ?", (key,)
            ).fetchone()
            return self._row_to_dict(row)
        finally:
            conn.close()

    def get_for_keys(self, keys: Iterable[str]) -> dict[str, dict[str, Any]]:
        unique = [k for k in dict.fromkeys(keys) if k]
        if not unique:
            return {}
        conn = self._connect()
        try:
            placeholders = ",".join("?" for _ in unique)
            rows = conn.execute(
                f"SELECT * FROM shot_annotations WHERE shot_key IN ({placeholders})",
                unique,
            ).fetchall()
            return {str(r["shot_key"]): self._row_to_dict(r) for r in rows}
        finally:
            conn.close()

    def list_distinct_clubs(self) -> list[str]:
        conn = self._connect()
        try:
            rows = conn.execute(
                "SELECT DISTINCT club FROM shot_annotations WHERE club != '' ORDER BY club ASC"
            ).fetchall()
            return [str(r["club"]) for r in rows]
        finally:
            conn.close()


def apply_annotation(shot: dict[str, Any], annotations_by_key: dict[str, dict[str, Any]]) -> dict[str, Any]:
    """Attach sidecar club, note, and 1E ref_* columns onto a shot dict (preferring event_key)."""
    ann: dict[str, Any] | None = None
    event_key = shot.get("event_key")
    shot_id = shot.get("shot_id")
    if event_key and str(event_key) in annotations_by_key:
        ann = annotations_by_key[str(event_key)]
    elif shot_id is not None and str(shot_id) in annotations_by_key:
        ann = annotations_by_key[str(shot_id)]

    shot["club"] = ann["club"] if ann else ""
    shot["note"] = ann["note"] if ann else ""
    for f in REF_NUMERIC_FIELDS:
        shot[f] = ann[f] if ann else None
    shot["annotation_key"] = str(event_key) if event_key else (str(shot_id) if shot_id is not None else "")
    return shot
