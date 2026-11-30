import json
import uuid
from datetime import datetime, timedelta
from typing import Any, Dict, Iterable, List, Optional, Tuple

from db.database import Database
from models import ShotData


class SessionRepository:
    def __init__(self, db: Database):
        self.db = db

    def ensure_open(self, now_iso: str, timeout_minutes: int) -> int:
        rows = self.db.query(
            "SELECT id, started_at FROM sessions WHERE ended_at IS NULL ORDER BY id DESC LIMIT 1"
        )
        if rows:
            session_id = rows[0]["id"]
            last = self.db.query(
                "SELECT MAX(created_at) AS t FROM shots WHERE session_id = ?", (session_id,)
            )[0]["t"] or rows[0]["started_at"]
            cutoff = datetime.fromisoformat(now_iso) - timedelta(minutes=timeout_minutes)
            if datetime.fromisoformat(last) >= cutoff:
                return session_id
            self.db.execute("UPDATE sessions SET ended_at = ? WHERE id = ?", (now_iso, session_id))
        return self.db.execute("INSERT INTO sessions (started_at) VALUES (?)", (now_iso,))

    def close_open(self, now_iso: str) -> None:
        self.db.execute("UPDATE sessions SET ended_at = ? WHERE ended_at IS NULL", (now_iso,))

    def get(self, session_id: int) -> Optional[Dict[str, Any]]:
        rows = self.db.query("SELECT * FROM sessions WHERE id = ?", (session_id,))
        return dict(rows[0]) if rows else None

    def list(self, limit: int = 50, offset: int = 0) -> List[Dict[str, Any]]:
        rows = self.db.query(
            """SELECT s.*, COUNT(sh.id) AS shot_count
               FROM sessions s LEFT JOIN shots sh ON sh.session_id = s.id
               GROUP BY s.id ORDER BY s.id DESC LIMIT ? OFFSET ?""",
            (limit, offset),
        )
        return [dict(r) for r in rows]

    def oldest_prunable(self) -> Optional[Dict[str, Any]]:
        # oldest ended session that still has image rows — keeps the prune loop advancing
        rows = self.db.query(
            """SELECT * FROM sessions WHERE ended_at IS NOT NULL
               AND EXISTS (SELECT 1 FROM shot_images si JOIN shots s ON s.id = si.shot_id
                           WHERE s.session_id = sessions.id)
               ORDER BY id ASC LIMIT 1"""
        )
        return dict(rows[0]) if rows else None

    def delete(self, session_id: int) -> None:
        self.db.execute("DELETE FROM sessions WHERE id = ?", (session_id,))


class ShotRepository:
    def __init__(self, db: Database):
        self.db = db

    def add(self, shot_id: int, session_id: int, shot: ShotData,
            images: List[Tuple[str, str]]) -> None:
        self.db.execute(
            """INSERT OR IGNORE INTO shots
               (id, session_id, created_at, result_type, speed, carry,
                launch_angle, side_angle, back_spin, side_spin, message)
               VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
            (shot_id, session_id, shot.timestamp, shot.result_type, shot.speed,
             shot.carry, shot.launch_angle, shot.side_angle, shot.back_spin,
             shot.side_spin, shot.message),
        )
        # first writer wins: a re-post with different images keeps the originals,
        # but a shot that arrived imageless can pick them up later
        existing = self.db.query("SELECT COUNT(*) FROM shot_images WHERE shot_id = ?", (shot_id,))
        if existing[0][0] == 0 and images:
            self.db.executemany(
                "INSERT INTO shot_images (shot_id, kind, file_path) VALUES (?, ?, ?)",
                [(shot_id, kind, path) for kind, path in images],
            )

    def add_sim_result(self, shot_id: int, simulator_id: str, data: Dict[str, Any], received_at: str) -> None:
        result = data.get("result") or {}
        club = data.get("club") or {}
        self.db.execute(
            """INSERT OR REPLACE INTO shot_sim_results
               (shot_id, simulator_id, carry, total, roll, height, lateral, club_id, club_name, received_at)
               VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
            (shot_id, simulator_id, result.get("carry"), result.get("total"), result.get("roll"),
             result.get("height"), result.get("lateral"), club.get("id"), club.get("name"), received_at),
        )

    def _attach_images(self, shot_row: Dict[str, Any]) -> Dict[str, Any]:
        imgs = self.db.query(
            "SELECT kind, file_path FROM shot_images WHERE shot_id = ? ORDER BY id",
            (shot_row["id"],),
        )
        shot_row["images"] = [dict(i) for i in imgs]
        return shot_row

    def get(self, shot_id: int) -> Optional[Dict[str, Any]]:
        rows = self.db.query("SELECT * FROM shots WHERE id = ?", (shot_id,))
        if not rows:
            return None
        shot = self._attach_images(dict(rows[0]))
        results = self.db.query(
            "SELECT * FROM shot_sim_results WHERE shot_id = ? ORDER BY received_at", (shot_id,)
        )
        shot["sim_results"] = [{k: r[k] for k in r.keys() if k != "shot_id"} for r in results]
        return shot

    def list_for_session(self, session_id: int) -> List[Dict[str, Any]]:
        rows = self.db.query(
            "SELECT * FROM shots WHERE session_id = ? ORDER BY id DESC", (session_id,)
        )
        return [dict(r) for r in rows]

    def delete_images_for_session(self, session_id: int) -> None:
        self.db.execute(
            "DELETE FROM shot_images WHERE shot_id IN (SELECT id FROM shots WHERE session_id = ?)",
            (session_id,),
        )

    def oldest_shot_with_images_excluding_latest(self) -> Optional[int]:
        rows = self.db.query(
            """SELECT MIN(shot_id) AS id FROM shot_images
               WHERE shot_id != (SELECT MAX(id) FROM shots)"""
        )
        return rows[0]["id"]

    def delete_images_for_shot(self, shot_id: int) -> None:
        self.db.execute("DELETE FROM shot_images WHERE shot_id = ?", (shot_id,))

    def shot_ids_with_images(self) -> set:
        """Set of shot ids that have at least one shot_images row."""
        rows = self.db.query("SELECT DISTINCT shot_id FROM shot_images")
        return {r["shot_id"] for r in rows}

    def shot_ids_for_session(self, session_id: int) -> list:
        rows = self.db.query("SELECT id FROM shots WHERE session_id = ?", (session_id,))
        return [r["id"] for r in rows]

    def admit_hit_event_atomic(
        self,
        *,
        event_key: str,
        shot_id: int,
        session_id: int,
        shot: ShotData,
        images: List[Tuple[str, str]],
        target_sims: List[Tuple[str, bool, str]],
    ) -> Tuple[bool, List[str]]:
        """Persist-first atomic admission keyed by UNIQUE(event_key) (Rev 3.1 §7 D1).

        In ONE SQLite transaction:
        1. Checks whether `event_key` was already admitted -> returns (False, []) immediately
           so duplicate/retried HTTP POSTs NEVER schedule a second simulator swing.
        2. Persists `shots`, `shot_images`, and `shot_events` (preserving nullable
           values and explicit MetricValidity flags distinct from genuine 0.0).
        3. Inserts per-connector `sim_delivery_ledger` rows (`PENDING` or `WITHHELD`).
        """
        now = shot.timestamp or datetime.now().isoformat()
        mv = shot.metric_validity or {}
        speed_valid = bool(mv.get("speed", shot.speed is not None))
        vla_valid = bool(mv.get("vla", shot.launch_angle is not None))
        hla_valid = bool(mv.get("hla", shot.side_angle is not None))
        spin_valid = bool(mv.get("spin", shot.back_spin is not None and shot.side_spin is not None))

        with self.db.transaction() as conn:
            dup = conn.execute("SELECT 1 FROM shot_events WHERE event_key = ?", (event_key,)).fetchone()
            if dup is not None:
                return False, []

            # Legacy shots columns are NOT NULL; store 0.0/0 there while shot_events holds exact NULL vs 0.0.
            conn.execute(
                """INSERT OR IGNORE INTO shots
                   (id, session_id, created_at, result_type, speed, carry,
                    launch_angle, side_angle, back_spin, side_spin, message)
                   VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                (
                    shot_id,
                    session_id,
                    now,
                    shot.result_type,
                    0.0 if shot.speed is None else float(shot.speed),
                    0.0 if shot.carry is None else float(shot.carry),
                    0.0 if shot.launch_angle is None else float(shot.launch_angle),
                    0.0 if shot.side_angle is None else float(shot.side_angle),
                    0 if shot.back_spin is None else int(shot.back_spin),
                    0 if shot.side_spin is None else int(shot.side_spin),
                    shot.message,
                ),
            )
            existing_imgs = conn.execute(
                "SELECT COUNT(*) FROM shot_images WHERE shot_id = ?", (shot_id,)
            ).fetchone()[0]
            if existing_imgs == 0 and images:
                conn.executemany(
                    "INSERT INTO shot_images (shot_id, kind, file_path) VALUES (?, ?, ?)",
                    [(shot_id, kind, path) for kind, path in images],
                )

            conn.execute(
                """INSERT INTO shot_events
                   (event_key, shot_id, trigger_kind, strobe_mode, reconstruction_mode,
                    publish_eligible, speed_valid, vla_valid, hla_valid, spin_valid,
                    speed_val, launch_angle_val, side_angle_val, back_spin_val, side_spin_val,
                    created_at)
                   VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                (
                    event_key,
                    shot_id,
                    shot.trigger_kind,
                    shot.strobe_mode,
                    shot.reconstruction_mode,
                    int(bool(shot.publish_eligible)),
                    int(speed_valid),
                    int(vla_valid),
                    int(hla_valid),
                    int(spin_valid),
                    shot.speed if speed_valid else None,
                    shot.launch_angle if vla_valid else None,
                    shot.side_angle if hla_valid else None,
                    shot.back_spin if spin_valid else None,
                    shot.side_spin if spin_valid else None,
                    now,
                ),
            )

            pending_sim_ids: List[str] = []
            for sim_id, eligible, reason in target_sims:
                state = "PENDING" if eligible else "WITHHELD"
                conn.execute(
                    """INSERT INTO sim_delivery_ledger
                       (event_key, simulator_id, shot_id, state, attempts, last_error, updated_at)
                       VALUES (?, ?, ?, ?, 0, ?, ?)""",
                    (event_key, sim_id, shot_id, state, "" if eligible else reason, now),
                )
                if eligible:
                    pending_sim_ids.append(sim_id)

            return True, pending_sim_ids

    def get_event(self, event_key: str) -> Optional[Dict[str, Any]]:
        rows = self.db.query("SELECT * FROM shot_events WHERE event_key = ?", (event_key,))
        return dict(rows[0]) if rows else None


class SimDeliveryLedgerRepository:
    """At-most-once per-connector simulator delivery state machine (Rev 3.1 §7 D1)."""

    def __init__(self, db: Database):
        self.db = db

    def claim_for_dispatch(self, event_key: str, simulator_id: str) -> bool:
        """Atomically transition PENDING -> DISPATCHING. Returns False for any other state."""
        now = datetime.now().isoformat()
        with self.db.transaction() as conn:
            cur = conn.execute(
                """UPDATE sim_delivery_ledger
                   SET state = 'DISPATCHING', attempts = attempts + 1, updated_at = ?
                   WHERE event_key = ? AND simulator_id = ? AND state = 'PENDING'""",
                (now, event_key, simulator_id),
            )
            return cur.rowcount == 1

    def mark_sent(self, event_key: str, simulator_id: str) -> None:
        now = datetime.now().isoformat()
        self.db.execute(
            """UPDATE sim_delivery_ledger
               SET state = 'SENT', last_error = '', updated_at = ?
               WHERE event_key = ? AND simulator_id = ? AND state = 'DISPATCHING'""",
            (now, event_key, simulator_id),
        )

    def mark_unknown(self, event_key: str, simulator_id: str, error: str) -> None:
        """Mark ambiguous send outcome as UNKNOWN — NEVER auto-resent on retry or restart."""
        now = datetime.now().isoformat()
        self.db.execute(
            """UPDATE sim_delivery_ledger
               SET state = 'UNKNOWN', last_error = ?, updated_at = ?
               WHERE event_key = ? AND simulator_id = ? AND state IN ('PENDING', 'DISPATCHING')""",
            (error, now, event_key, simulator_id),
        )

    def mark_inflight_unknown_on_startup(self) -> int:
        """On server restart, convert any crashed DISPATCHING rows to UNKNOWN (never resend)."""
        now = datetime.now().isoformat()
        with self.db.transaction() as conn:
            cur = conn.execute(
                """UPDATE sim_delivery_ledger
                   SET state = 'UNKNOWN',
                       last_error = 'process restarted during DISPATCHING; auto-resend blocked',
                       updated_at = ?
                   WHERE state = 'DISPATCHING'""",
                (now,),
            )
            return cur.rowcount

    def list_for_event(self, event_key: str) -> List[Dict[str, Any]]:
        rows = self.db.query(
            "SELECT * FROM sim_delivery_ledger WHERE event_key = ? ORDER BY simulator_id",
            (event_key,),
        )
        return [dict(r) for r in rows]


class KeyValueRepository:
    def __init__(self, db: Database, table: str):
        if table not in ("settings", "calibration"):
            raise ValueError(f"Unknown key-value table: {table}")
        self.db = db
        self.table = table

    def load(self) -> Dict[str, Any]:
        rows = self.db.query(f"SELECT key, value FROM {self.table}")
        return {r["key"]: json.loads(r["value"]) for r in rows}

    def replace_all(self, flat: Dict[str, Any], touched: Iterable[str] = ()) -> None:
        with self.db.transaction() as conn:
            self.replace_all_in(conn, flat, touched)

    def updated_at(self, key: str) -> Optional[str]:
        rows = self.db.query(f"SELECT updated_at FROM {self.table} WHERE key = ?", (key,))
        return rows[0]["updated_at"] if rows else None

    def replace_all_in(self, conn, flat: Dict[str, Any], touched: Iterable[str] = ()) -> None:
        # A row keeps its updated_at while its value is unchanged unless it is in touched (a calibration that
        # ran again), so the timestamp says when that key was last changed or recalibrated
        now = datetime.now().isoformat()
        touched = set(touched)
        old = {r["key"]: (r["value"], r["updated_at"]) for r in conn.execute(f"SELECT key, value, updated_at FROM {self.table}")}
        rows = []
        for key, value in flat.items():
            encoded = json.dumps(value)
            prev_value, prev_updated = old.get(key, (None, None))
            rows.append((key, encoded, prev_updated if prev_value == encoded and key not in touched else now))
        conn.execute(f"DELETE FROM {self.table}")
        conn.executemany(f"INSERT INTO {self.table} (key, value, updated_at) VALUES (?, ?, ?)", rows)


class SimulatorRepository:
    def __init__(self, db: Database):
        self.db = db

    @staticmethod
    def _row(row) -> Dict[str, Any]:
        return {
            "id": row["id"],
            "type": row["type"],
            "name": row["name"],
            "on": bool(row["enabled"]),
            "settings": json.loads(row["settings"]),
            "created_at": row["created_at"],
            "updated_at": row["updated_at"],
        }

    def list(self) -> List[Dict[str, Any]]:
        return [self._row(r) for r in self.db.query("SELECT * FROM simulators ORDER BY rowid")]

    def get(self, sim_id: str) -> Optional[Dict[str, Any]]:
        rows = self.db.query("SELECT * FROM simulators WHERE id = ?", (sim_id,))
        return self._row(rows[0]) if rows else None

    def add(self, sim_type: str, name: str, on: bool, settings: Dict[str, Any]) -> Dict[str, Any]:
        with self.db.transaction() as conn:
            sim_id = self.add_in(conn, sim_type, name, on, settings)
        return self.get(sim_id)

    def add_in(self, conn, sim_type: str, name: str, on: bool, settings: Dict[str, Any]) -> str:
        sim_id = uuid.uuid4().hex
        now = datetime.now().isoformat()
        conn.execute(
            """INSERT INTO simulators (id, type, name, enabled, settings, created_at, updated_at)
               VALUES (?, ?, ?, ?, ?, ?, ?)""",
            (sim_id, sim_type, name, int(on), json.dumps(settings), now, now),
        )
        return sim_id

    def update(self, sim_id: str, name: str, on: bool, settings: Dict[str, Any]) -> Optional[Dict[str, Any]]:
        self.db.execute(
            "UPDATE simulators SET name = ?, enabled = ?, settings = ?, updated_at = ? WHERE id = ?",
            (name, int(on), json.dumps(settings), datetime.now().isoformat(), sim_id),
        )
        return self.get(sim_id)

    def delete(self, sim_id: str) -> bool:
        with self.db.transaction() as conn:
            return conn.execute("DELETE FROM simulators WHERE id = ?", (sim_id,)).rowcount > 0
