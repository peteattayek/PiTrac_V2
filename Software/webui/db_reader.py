# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Strictly read-only SQLite reader for PiTrac's pitrac.db (WAL-safe, mode=ro)."""

from __future__ import annotations

import math
import sqlite3
from pathlib import Path
from typing import Any


def _finite_or_none(val: Any) -> float | None:
    if val is None or isinstance(val, bool):
        return None
    try:
        f = float(val)
    except (TypeError, ValueError):
        return None
    return f if math.isfinite(f) else None


def _int_or_none(val: Any) -> int | None:
    f = _finite_or_none(val)
    return int(round(f)) if f is not None else None


class ReadOnlyShotStore:
    """Queries pitrac.db via SQLite URI ?mode=ro without ever creating or writing to it."""

    def __init__(self, db_path: Path) -> None:
        self.db_path = Path(db_path)

    def _connect_ro(self) -> sqlite3.Connection | None:
        if not self.db_path.is_file():
            return None
        uri = f"{self.db_path.resolve().as_uri()}?mode=ro"
        conn = sqlite3.connect(uri, uri=True, timeout=2.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA query_only = ON")
        conn.execute("PRAGMA busy_timeout = 2000")
        return conn

    @staticmethod
    def _existing_tables(conn: sqlite3.Connection) -> set[str]:
        rows = conn.execute("SELECT name FROM sqlite_master WHERE type = 'table'").fetchall()
        return {str(r["name"]) for r in rows}

    def list_sessions(self, limit: int = 100) -> list[dict[str, Any]]:
        conn = self._connect_ro()
        if conn is None:
            return []
        try:
            tables = self._existing_tables(conn)
            if "sessions" not in tables:
                return []
            has_shots = "shots" in tables
            if has_shots:
                sql = (
                    "SELECT s.id, s.started_at, s.ended_at, s.label, "
                    "COUNT(sh.id) AS shot_count "
                    "FROM sessions s "
                    "LEFT JOIN shots sh ON sh.session_id = s.id "
                    "GROUP BY s.id "
                    "ORDER BY s.id DESC LIMIT ?"
                )
            else:
                sql = (
                    "SELECT id, started_at, ended_at, label, 0 AS shot_count "
                    "FROM sessions ORDER BY id DESC LIMIT ?"
                )
            rows = conn.execute(sql, (max(1, min(limit, 500)),)).fetchall()
            return [
                {
                    "id": int(r["id"]),
                    "started_at": r["started_at"],
                    "ended_at": r["ended_at"],
                    "label": r["label"] or f"Session #{r['id']}",
                    "shot_count": int(r["shot_count"] or 0),
                }
                for r in rows
            ]
        except sqlite3.Error:
            return []
        finally:
            conn.close()

    def _build_select_sql(self, tables: set[str]) -> str:
        has_events = "shot_events" in tables
        has_carry = has_events and ("shot_event_carry" in tables)
        has_sessions = "sessions" in tables

        cols = [
            "sh.id AS shot_id",
            "sh.session_id AS session_id",
            "sh.created_at AS created_at",
            "sh.result_type AS result_type",
            "sh.speed AS legacy_speed",
            "sh.carry AS legacy_carry",
            "sh.launch_angle AS legacy_vla",
            "sh.side_angle AS legacy_hla",
            "sh.back_spin AS legacy_back_spin",
            "sh.side_spin AS legacy_side_spin",
            "sh.message AS message",
        ]
        joins = ["FROM shots sh"]

        if has_sessions:
            cols.append("sess.label AS session_label")
            joins.append("LEFT JOIN sessions sess ON sess.id = sh.session_id")
        else:
            cols.append("NULL AS session_label")

        if has_events:
            cols.extend(
                [
                    "se.event_key AS event_key",
                    "se.trigger_kind AS trigger_kind",
                    "se.strobe_mode AS strobe_mode",
                    "se.reconstruction_mode AS reconstruction_mode",
                    "se.publish_eligible AS publish_eligible",
                    "se.speed_valid AS speed_valid",
                    "se.vla_valid AS vla_valid",
                    "se.hla_valid AS hla_valid",
                    "se.spin_valid AS spin_valid",
                    "se.speed_val AS speed_val",
                    "se.launch_angle_val AS vla_val",
                    "se.side_angle_val AS hla_val",
                    "se.back_spin_val AS back_spin_val",
                    "se.side_spin_val AS side_spin_val",
                ]
            )
            joins.append("LEFT JOIN shot_events se ON se.shot_id = sh.id")
        else:
            cols.extend(
                [
                    "NULL AS event_key",
                    "NULL AS trigger_kind",
                    "NULL AS strobe_mode",
                    "NULL AS reconstruction_mode",
                    "1 AS publish_eligible",
                    "NULL AS speed_valid",
                    "NULL AS vla_valid",
                    "NULL AS hla_valid",
                    "NULL AS spin_valid",
                    "NULL AS speed_val",
                    "NULL AS vla_val",
                    "NULL AS hla_val",
                    "NULL AS back_spin_val",
                    "NULL AS side_spin_val",
                ]
            )

        if has_carry:
            cols.extend(["sec.carry_valid AS carry_valid", "sec.carry_val AS carry_val"])
            joins.append("LEFT JOIN shot_event_carry sec ON sec.event_key = se.event_key")
        else:
            cols.extend(["NULL AS carry_valid", "NULL AS carry_val"])

        return f"SELECT {', '.join(cols)} {' '.join(joins)}"

    @staticmethod
    def _row_to_shot(row: sqlite3.Row, images: list[str]) -> dict[str, Any]:
        event_key = row["event_key"]
        has_v4 = event_key is not None

        if has_v4:
            speed_valid = bool(row["speed_valid"])
            vla_valid = bool(row["vla_valid"])
            hla_valid = bool(row["hla_valid"])
            spin_valid = bool(row["spin_valid"])
            speed_mph = _finite_or_none(row["speed_val"]) if speed_valid else None
            vla_deg = _finite_or_none(row["vla_val"]) if vla_valid else None
            hla_deg = _finite_or_none(row["hla_val"]) if hla_valid else None
            back_spin = _int_or_none(row["back_spin_val"]) if spin_valid else None
            side_spin = _int_or_none(row["side_spin_val"]) if spin_valid else None
            if row["carry_valid"] is not None:
                carry_yd = _finite_or_none(row["carry_val"]) if bool(row["carry_valid"]) else None
            else:
                # In Board v4, legacy shots.carry defaults to 0.0 when no carry is supplied.
                legacy_c = _finite_or_none(row["legacy_carry"])
                carry_yd = legacy_c if (legacy_c is not None and legacy_c > 0.0) else None
        else:
            speed_valid = True
            vla_valid = True
            hla_valid = True
            spin_valid = True
            speed_mph = _finite_or_none(row["legacy_speed"])
            carry_yd = _finite_or_none(row["legacy_carry"])
            vla_deg = _finite_or_none(row["legacy_vla"])
            hla_deg = _finite_or_none(row["legacy_hla"])
            back_spin = _int_or_none(row["legacy_back_spin"])
            side_spin = _int_or_none(row["legacy_side_spin"])

        return {
            "shot_id": int(row["shot_id"]),
            "session_id": int(row["session_id"]),
            "session_label": row["session_label"] or f"Session #{row['session_id']}",
            "created_at": str(row["created_at"] or ""),
            "result_type": str(row["result_type"] or "Hit"),
            "message": str(row["message"] or ""),
            "event_key": str(event_key) if event_key is not None else None,
            "trigger_kind": str(row["trigger_kind"] or "DETECTED"),
            "strobe_mode": str(row["strobe_mode"] or "LIVE"),
            "reconstruction_mode": str(row["reconstruction_mode"] or "LEGACY"),
            "publish_eligible": bool(row["publish_eligible"]) if row["publish_eligible"] is not None else True,
            "speed_mph": speed_mph,
            "carry_yd": carry_yd,
            "vla_deg": vla_deg,
            "hla_deg": hla_deg,
            "back_spin": back_spin,
            "side_spin": side_spin,
            "metric_validity": {
                "speed": speed_valid,
                "vla": vla_valid,
                "hla": hla_valid,
                "spin": spin_valid,
            },
            "images": images,
        }

    @staticmethod
    def _load_images_map(conn: sqlite3.Connection, tables: set[str], shot_ids: list[int]) -> dict[int, list[str]]:
        if "shot_images" not in tables or not shot_ids:
            return {}
        placeholders = ",".join("?" for _ in shot_ids)
        rows = conn.execute(
            f"SELECT shot_id, file_path FROM shot_images WHERE shot_id IN ({placeholders}) ORDER BY id ASC",
            shot_ids,
        ).fetchall()
        out: dict[int, list[str]] = {}
        for r in rows:
            sid = int(r["shot_id"])
            fp = str(r["file_path"] or "").strip()
            if fp:
                out.setdefault(sid, []).append(fp)
        return out

    def list_shots(
        self, *, limit: int = 100, session_id: int | None = None, before_id: int | None = None,
    ) -> list[dict[str, Any]]:
        conn = self._connect_ro()
        if conn is None:
            return []
        try:
            tables = self._existing_tables(conn)
            if "shots" not in tables:
                return []
            base_sql = self._build_select_sql(tables)
            params: list[Any] = []
            where = []
            if session_id is not None:
                where.append("sh.session_id = ?")
                params.append(int(session_id))
            if before_id is not None:
                where.append("sh.id < ?")
                params.append(before_id)
            where_sql = f" WHERE {' AND '.join(where)}" if where else ""
            params.append(max(1, min(int(limit), 5000)))
            rows = conn.execute(f"{base_sql}{where_sql} ORDER BY sh.id DESC LIMIT ?", params).fetchall()
            ids = [int(r["shot_id"]) for r in rows]
            img_map = self._load_images_map(conn, tables, ids)
            return [self._row_to_shot(r, img_map.get(int(r["shot_id"]), [])) for r in rows]
        except sqlite3.Error:
            return []
        finally:
            conn.close()

    def get_shot(self, shot_id: int) -> dict[str, Any] | None:
        conn = self._connect_ro()
        if conn is None:
            return None
        try:
            tables = self._existing_tables(conn)
            if "shots" not in tables:
                return None
            base_sql = self._build_select_sql(tables)
            row = conn.execute(f"{base_sql} WHERE sh.id = ? LIMIT 1", (int(shot_id),)).fetchone()
            if row is None:
                return None
            img_map = self._load_images_map(conn, tables, [int(shot_id)])
            return self._row_to_shot(row, img_map.get(int(shot_id), []))
        except sqlite3.Error:
            return None
        finally:
            conn.close()

    def get_latest_shot(self) -> dict[str, Any] | None:
        shots = self.list_shots(limit=1)
        return shots[0] if shots else None
