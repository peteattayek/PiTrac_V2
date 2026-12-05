import json
import uuid
from datetime import datetime, timedelta
from typing import Any, Dict, Iterable, List, Optional, Tuple

from db.database import Database
from models import ShotData


class SessionRepository:
    def __init__(self, db: Database):
        self.db = db

    def ensure_open_in(self, conn, now_iso: str, timeout_minutes: int) -> int:
        """Select or rotate the active session inside an existing SQLite transaction."""
        row = conn.execute(
            "SELECT id, started_at FROM sessions WHERE ended_at IS NULL ORDER BY id DESC LIMIT 1"
        ).fetchone()
        if row is not None:
            session_id = row["id"]
            last = conn.execute(
                "SELECT MAX(created_at) AS t FROM shots WHERE session_id = ?", (session_id,)
            ).fetchone()["t"] or row["started_at"]
            cutoff = datetime.fromisoformat(now_iso) - timedelta(minutes=timeout_minutes)
            if datetime.fromisoformat(last) >= cutoff:
                return session_id
            conn.execute("UPDATE sessions SET ended_at = ? WHERE id = ?", (now_iso, session_id))
        cur = conn.execute("INSERT INTO sessions (started_at) VALUES (?)", (now_iso,))
        return int(cur.lastrowid)

    def ensure_open(self, now_iso: str, timeout_minutes: int) -> int:
        with self.db.transaction() as conn:
            return self.ensure_open_in(conn, now_iso, timeout_minutes)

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

    def add_sim_result(
        self,
        shot_id: int,
        simulator_id: str,
        data: Dict[str, Any],
        received_at: str,
        *,
        event_key: Optional[str] = None,
    ) -> bool:
        """Store simulator result, verifying surviving event_key and eligible dispatch ledger atomically."""
        result = data.get("result") or {}
        club = data.get("club") or {}
        with self.db.transaction() as conn:
            if event_key is not None:
                ev_row = conn.execute(
                    "SELECT shot_id FROM shot_events WHERE event_key = ?",
                    (event_key,),
                ).fetchone()
                if ev_row is None or ev_row["shot_id"] is None or int(ev_row["shot_id"]) != int(shot_id):
                    return False
                led_row = conn.execute(
                    "SELECT state FROM sim_delivery_ledger WHERE event_key = ? AND simulator_id = ? AND shot_id = ?",
                    (event_key, simulator_id, shot_id),
                ).fetchone()
                if led_row is None or led_row["state"] not in ("DISPATCHING", "SENT", "UNKNOWN"):
                    return False
            else:
                # Only pre-ledger shots support the legacy numeric-only callback. Never
                # infer an admitted event's identity or eligibility from a missing key.
                if conn.execute("SELECT 1 FROM shot_events WHERE shot_id = ?", (shot_id,)).fetchone():
                    return False
            conn.execute(
                """INSERT OR REPLACE INTO shot_sim_results
                   (shot_id, simulator_id, carry, total, roll, height, lateral, club_id, club_name, received_at)
                   VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                (shot_id, simulator_id, result.get("carry"), result.get("total"), result.get("roll"),
                 result.get("height"), result.get("lateral"), club.get("id"), club.get("name"), received_at),
            )
            return True

    def _attach_images(self, shot_row: Dict[str, Any]) -> Dict[str, Any]:
        imgs = self.db.query(
            "SELECT kind, file_path FROM shot_images WHERE shot_id = ? ORDER BY id",
            (shot_row["id"],),
        )
        shot_row["images"] = [dict(i) for i in imgs]
        return shot_row

    @staticmethod
    def _project_shot_row(row) -> Dict[str, Any]:
        """Project joined shots + shot_events row, preserving NULL for UNAVAILABLE metrics."""
        d = dict(row)
        event_key = d.pop("se_event_key", None)
        trigger_kind = d.pop("se_trigger_kind", None)
        strobe_mode = d.pop("se_strobe_mode", None)
        reconstruction_mode = d.pop("se_reconstruction_mode", None)
        publish_eligible = d.pop("se_publish_eligible", None)
        speed_valid = d.pop("se_speed_valid", None)
        vla_valid = d.pop("se_vla_valid", None)
        hla_valid = d.pop("se_hla_valid", None)
        spin_valid = d.pop("se_spin_valid", None)
        speed_val = d.pop("se_speed_val", None)
        launch_angle_val = d.pop("se_launch_angle_val", None)
        side_angle_val = d.pop("se_side_angle_val", None)
        back_spin_val = d.pop("se_back_spin_val", None)
        side_spin_val = d.pop("se_side_spin_val", None)
        carry_valid = d.pop("sec_carry_valid", None)
        carry_val = d.pop("sec_carry_val", None)

        if event_key is not None:
            sv = bool(speed_valid)
            vv = bool(vla_valid)
            hv = bool(hla_valid)
            spv = bool(spin_valid)
            d["speed"] = speed_val if sv else None
            d["launch_angle"] = launch_angle_val if vv else None
            d["side_angle"] = side_angle_val if hv else None
            d["back_spin"] = back_spin_val if spv else None
            d["side_spin"] = side_spin_val if spv else None
            if carry_valid is not None:
                cv = bool(carry_valid)
                d["carry"] = carry_val if cv else None
            else:
                raw_carry = d.get("carry")
                cv = raw_carry is not None and float(raw_carry) != 0.0
                d["carry"] = float(raw_carry) if cv else None
            d["event_key"] = event_key
            d["trigger_kind"] = trigger_kind
            d["strobe_mode"] = strobe_mode
            d["reconstruction_mode"] = reconstruction_mode
            d["publish_eligible"] = bool(publish_eligible)
            d["metric_validity"] = {
                "speed": sv,
                "carry": cv,
                "vla": vv,
                "hla": hv,
                "spin": spv,
            }
        return d

    _SHOT_JOIN_SELECT = """
        SELECT sh.*,
               se.event_key AS se_event_key,
               se.trigger_kind AS se_trigger_kind,
               se.strobe_mode AS se_strobe_mode,
               se.reconstruction_mode AS se_reconstruction_mode,
               se.publish_eligible AS se_publish_eligible,
               se.speed_valid AS se_speed_valid,
               se.vla_valid AS se_vla_valid,
               se.hla_valid AS se_hla_valid,
               se.spin_valid AS se_spin_valid,
               se.speed_val AS se_speed_val,
               se.launch_angle_val AS se_launch_angle_val,
               se.side_angle_val AS se_side_angle_val,
               se.back_spin_val AS se_back_spin_val,
               se.side_spin_val AS se_side_spin_val,
               sec.carry_valid AS sec_carry_valid,
               sec.carry_val AS sec_carry_val
        FROM shots sh
        LEFT JOIN shot_events se ON se.shot_id = sh.id
        LEFT JOIN shot_event_carry sec ON sec.event_key = se.event_key
    """

    def get(self, shot_id: int) -> Optional[Dict[str, Any]]:
        rows = self.db.query(f"{self._SHOT_JOIN_SELECT} WHERE sh.id = ?", (shot_id,))
        if not rows:
            return None
        shot = self._attach_images(self._project_shot_row(rows[0]))
        results = self.db.query(
            "SELECT * FROM shot_sim_results WHERE shot_id = ? ORDER BY received_at", (shot_id,)
        )
        shot["sim_results"] = [{k: r[k] for k in r.keys() if k != "shot_id"} for r in results]
        return shot

    def list_for_session(self, session_id: int) -> List[Dict[str, Any]]:
        rows = self.db.query(
            f"{self._SHOT_JOIN_SELECT} WHERE sh.session_id = ? ORDER BY sh.id DESC", (session_id,)
        )
        return [self._project_shot_row(r) for r in rows]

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
        shot_id: Optional[int],
        session_id: Optional[int] = None,
        session_repo: Optional[SessionRepository] = None,
        session_timeout_minutes: int = 30,
        shot: ShotData,
        images: List[Tuple[str, str]],
        target_sims: List[Tuple[str, bool, str]],
    ) -> Tuple[bool, List[str], Optional[int]]:
        """Persist-first atomic admission keyed by UNIQUE(event_key) (Rev 3.1 §7 D1).

        In ONE SQLite transaction:
        1. Checks whether `event_key` was already admitted (including tombstones whose
           session was later deleted) -> returns (False, [], None) immediately without
           creating/rotating sessions or scheduling a second simulator swing.
        2. Selects/opens the session inside the same transaction via `session_repo.ensure_open_in`.
        3. Inserts `shots` WITHOUT `INSERT OR IGNORE`: preserves an unused client-supplied
           `shot_id` when available, or allocates a fresh unique SQLite surrogate `id` so
           distinct events can NEVER collide or alias rows.
        4. Persists `shot_images`, `shot_events`, and per-connector `sim_delivery_ledger`.
        """
        now = shot.timestamp or datetime.now().isoformat()
        raw_mv = shot.metric_validity
        mv = raw_mv if isinstance(raw_mv, dict) else {}
        mv_bad = not isinstance(raw_mv, dict)
        speed_valid = (not mv_bad) and (mv.get("speed", True) is True) and shot.speed is not None
        carry_valid = (not mv_bad) and (mv.get("carry", True) is True) and shot.carry is not None
        vla_valid = (not mv_bad) and (mv.get("vla", True) is True) and shot.launch_angle is not None
        hla_valid = (not mv_bad) and (mv.get("hla", True) is True) and shot.side_angle is not None
        spin_valid = (
            (not mv_bad)
            and (mv.get("spin", True) is True)
            and shot.back_spin is not None
            and shot.side_spin is not None
        )

        with self.db.transaction() as conn:
            dup = conn.execute("SELECT 1 FROM shot_events WHERE event_key = ?", (event_key,)).fetchone()
            if dup is not None:
                return False, [], None

            resolved_session_id = session_id
            if resolved_session_id is None:
                if session_repo is None:
                    raise ValueError("Either session_id or session_repo must be provided")
                resolved_session_id = session_repo.ensure_open_in(conn, now, session_timeout_minutes)

            # Allocate strictly monotonic shot IDs so deleted shots can never be reused by
            # SQLite surrogate allocation or repeated client IDs.
            row_seq = conn.execute("SELECT last_id FROM shot_id_sequence WHERE id = 1").fetchone()
            seq_last = int(row_seq["last_id"]) if row_seq is not None else 0
            max_live = conn.execute(
                """SELECT COALESCE(MAX(v), 0) AS m FROM (
                       SELECT MAX(id) AS v FROM shots
                       UNION ALL
                       SELECT MAX(shot_id) AS v FROM shot_events
                       UNION ALL
                       SELECT MAX(shot_id) AS v FROM sim_delivery_ledger
                   )"""
            ).fetchone()
            floor_id = max(seq_last, int(max_live["m"]) if max_live is not None else 0)
            if shot_id is not None and int(shot_id) > floor_id:
                assigned_shot_id = int(shot_id)
            else:
                assigned_shot_id = floor_id + 1

            conn.execute(
                """INSERT INTO shot_id_sequence (id, last_id) VALUES (1, ?)
                   ON CONFLICT(id) DO UPDATE SET last_id = MAX(last_id, excluded.last_id)""",
                (assigned_shot_id,),
            )

            # Legacy shots columns are NOT NULL; store 0.0/0 there while shot_events holds exact NULL vs 0.0.
            shot_values = (
                resolved_session_id,
                now,
                shot.result_type,
                0.0 if shot.speed is None else float(shot.speed),
                0.0 if shot.carry is None else float(shot.carry),
                0.0 if shot.launch_angle is None else float(shot.launch_angle),
                0.0 if shot.side_angle is None else float(shot.side_angle),
                0 if shot.back_spin is None else int(shot.back_spin),
                0 if shot.side_spin is None else int(shot.side_spin),
                shot.message,
            )
            conn.execute(
                """INSERT INTO shots
                   (id, session_id, created_at, result_type, speed, carry,
                    launch_angle, side_angle, back_spin, side_spin, message)
                   VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                (assigned_shot_id, *shot_values),
            )

            if images:
                conn.executemany(
                    "INSERT INTO shot_images (shot_id, kind, file_path) VALUES (?, ?, ?)",
                    [(assigned_shot_id, kind, path) for kind, path in images],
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
                    assigned_shot_id,
                    shot.trigger_kind,
                    shot.strobe_mode,
                    shot.reconstruction_mode,
                    int(shot.publish_eligible is True),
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
            conn.execute(
                """INSERT INTO shot_event_carry (event_key, carry_valid, carry_val)
                   VALUES (?, ?, ?)""",
                (event_key, int(carry_valid), float(shot.carry) if carry_valid else None),
            )

            pending_sim_ids: List[str] = []
            for sim_id, eligible, reason in target_sims:
                state = "PENDING" if eligible else "WITHHELD"
                conn.execute(
                    """INSERT INTO sim_delivery_ledger
                       (event_key, simulator_id, shot_id, state, attempts, last_error, updated_at)
                       VALUES (?, ?, ?, ?, 0, ?, ?)""",
                    (event_key, sim_id, assigned_shot_id, state, "" if eligible else reason, now),
                )
                if eligible:
                    pending_sim_ids.append(sim_id)

            return True, pending_sim_ids, assigned_shot_id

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

    def mark_withheld(self, event_key: str, simulator_id: str, reason: str) -> None:
        """Mark a definitively-unsent delivery (e.g. unarmed E6) as WITHHELD, never SENT."""
        now = datetime.now().isoformat()
        self.db.execute(
            """UPDATE sim_delivery_ledger
               SET state = 'WITHHELD', last_error = ?, updated_at = ?
               WHERE event_key = ? AND simulator_id = ? AND state IN ('PENDING', 'DISPATCHING')""",
            (reason, now, event_key, simulator_id),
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

    def recover_stranded_on_startup(self) -> Dict[str, int]:
        """Recover both DISPATCHING (-> UNKNOWN) and stranded pre-crash PENDING (-> WITHHELD) rows."""
        now = datetime.now().isoformat()
        with self.db.transaction() as conn:
            cur_disp = conn.execute(
                """UPDATE sim_delivery_ledger
                   SET state = 'UNKNOWN',
                       last_error = 'process restarted during DISPATCHING; auto-resend blocked',
                       updated_at = ?
                   WHERE state = 'DISPATCHING'""",
                (now,),
            )
            cur_pend = conn.execute(
                """UPDATE sim_delivery_ledger
                   SET state = 'WITHHELD',
                       last_error = 'process restarted before dispatch started; stale pre-crash shot not auto-sent',
                       updated_at = ?
                   WHERE state = 'PENDING'""",
                (now,),
            )
            return {"dispatching_to_unknown": cur_disp.rowcount, "pending_to_withheld": cur_pend.rowcount}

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
