import sqlite3
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))

from db.database import Database


@pytest.mark.unit
class TestDatabase:
    @pytest.fixture
    def db(self, tmp_path):
        instance = Database(tmp_path / "test.db")
        yield instance
        instance.close()

    def test_migrations_apply_on_fresh_db(self, db):
        tables = {
            row["name"]
            for row in db.query("SELECT name FROM sqlite_master WHERE type='table'")
        }
        assert {
            "sessions",
            "shots",
            "shot_images",
            "settings",
            "calibration",
            "simulators",
            "shot_sim_results",
            "shot_events",
            "shot_event_carry",
            "shot_id_sequence",
            "sim_delivery_ledger",
        } <= tables

    def test_user_version_matches_latest_migration(self, db):
        version = db.query("PRAGMA user_version")[0][0]
        assert version == 8

    def test_reopening_is_idempotent(self, tmp_path):
        Database(tmp_path / "test.db").close()
        again = Database(tmp_path / "test.db")
        assert again.query("PRAGMA user_version")[0][0] == 8
        again.close()

    def test_wal_mode_enabled(self, db):
        assert db.query("PRAGMA journal_mode")[0][0] == "wal"

    def test_execute_returns_lastrowid(self, db):
        rowid = db.execute(
            "INSERT INTO sessions (started_at) VALUES (?)", ("2026-06-01T10:00:00",)
        )
        assert rowid == 1

    def test_crash_recovery(self, tmp_path):
        # First open runs migrations
        db1 = Database(tmp_path / "test.db")
        db1.close()

        # Simulate a mid-migration crash by resetting user_version to 0
        conn = sqlite3.connect(tmp_path / "test.db")
        conn.execute("PRAGMA user_version = 0")
        conn.commit()
        conn.close()

        # Re-opening should re-run migrations without raising
        db2 = Database(tmp_path / "test.db")
        version = db2.query("PRAGMA user_version")[0][0]
        db2.close()

        assert version == 8

    def test_migration_4_to_5_preserves_existing_data_and_adds_event_ledger(self, tmp_path):
        from db.database import MIGRATIONS_DIR

        db_path = tmp_path / "upgrade_4_to_5.db"
        conn = sqlite3.connect(db_path)
        conn.execute("PRAGMA foreign_keys=ON")
        for script in sorted(MIGRATIONS_DIR.glob("*.sql"), key=lambda p: int(p.name.split("_")[0])):
            ver = int(script.name.split("_")[0])
            if ver <= 4:
                conn.executescript(script.read_text())
                conn.execute(f"PRAGMA user_version = {ver}")
        conn.execute("INSERT INTO sessions (id, started_at) VALUES (1, '2026-06-01T10:00:00')")
        conn.execute(
            "INSERT INTO shots (id, session_id, created_at, result_type, speed) VALUES (101, 1, '2026-06-01T10:01:00', 'Hit', 142.5)"
        )
        conn.commit()
        conn.close()

        upgraded = Database(db_path)
        try:
            assert upgraded.query("PRAGMA user_version")[0][0] == 8
            tables = {r["name"] for r in upgraded.query("SELECT name FROM sqlite_master WHERE type='table'")}
            assert {"shot_events", "shot_event_carry", "shot_id_sequence", "sim_delivery_ledger"} <= tables
            # Existing schema-4 rows survive intact
            shots = upgraded.query("SELECT id, speed FROM shots")
            assert len(shots) == 1 and shots[0]["id"] == 101 and shots[0]["speed"] == 142.5
            # Deleting a session preserves shot_events tombstone (ON DELETE SET NULL)
            upgraded.execute(
                "INSERT INTO shot_events (event_key, shot_id, created_at) VALUES ('evt-keep-tombstone', 101, '2026-06-01T10:01:00')"
            )
            upgraded.execute("DELETE FROM sessions WHERE id = 1")
            ev = upgraded.query("SELECT event_key, shot_id FROM shot_events WHERE event_key = 'evt-keep-tombstone'")
            assert len(ev) == 1 and ev[0]["shot_id"] is None
        finally:
            upgraded.close()

    def test_fk_enforcement(self, db):
        # Inserting a shot with a session_id that doesn't exist must fail
        with pytest.raises(sqlite3.IntegrityError):
            db.execute(
                "INSERT INTO shots (id, session_id, created_at, result_type) VALUES (?, ?, ?, ?)",
                (1699999999000, 999, "2026-06-01T10:00:00", "Normal"),
            )

    def test_transaction_rolls_back_on_exception(self, db):
        with pytest.raises(RuntimeError):
            with db.transaction() as conn:
                conn.execute("INSERT INTO sessions (started_at) VALUES (?)", ("2026-06-01T10:00:00",))
                raise RuntimeError("boom")
        assert db.query("SELECT COUNT(*) FROM sessions")[0][0] == 0


def test_upgrade_populated_schema_five_keeps_receipts(tmp_path):
    from db.database import MIGRATIONS_DIR
    path = tmp_path / "shipped-v5.db"
    with sqlite3.connect(path) as old:
        for script in sorted(MIGRATIONS_DIR.glob("00[1-5]_*.sql")):
            old.executescript(script.read_text())
        assert old.execute("PRAGMA foreign_key_list(shot_events)").fetchone()[6] == "CASCADE"
        old.executescript("""PRAGMA user_version=5;
            INSERT INTO sessions(id,started_at) VALUES(1,'2026-01-01');
            INSERT INTO shots(id,session_id,created_at,result_type) VALUES(2,1,'2026-01-01','Hit');
            INSERT INTO shot_events(event_key,shot_id,created_at) VALUES('s:1',2,'2026-01-01');
            INSERT INTO sim_delivery_ledger(event_key,simulator_id,shot_id,state,updated_at)
               VALUES('s:1','sim',2,'SENT','2026-01-01');""")
    old.close()
    db = Database(path)
    try:
        db.execute("DELETE FROM sessions WHERE id=1")
        assert db.query("SELECT shot_id FROM shot_events WHERE event_key='s:1'")[0][0] is None
        assert db.query("SELECT state FROM sim_delivery_ledger")[0][0] == "SENT"
        assert not db.query("PRAGMA foreign_key_check")
    finally:
        db.close()
