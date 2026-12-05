-- SPDX-License-Identifier: GPL-2.0-only
-- Copyright (C) 2026 PiTrac contributors
-- Upgrade databases that already applied the cascading v5 foreign key. Keep
-- delivery rows while rebuilding their parent; the table swap is transactional.
PRAGMA foreign_keys=OFF;
BEGIN IMMEDIATE;
CREATE TABLE shot_events_v6 (
    event_key TEXT PRIMARY KEY,
    shot_id INTEGER REFERENCES shots(id) ON DELETE SET NULL,
    trigger_kind TEXT NOT NULL DEFAULT 'DETECTED',
    strobe_mode TEXT NOT NULL DEFAULT 'LIVE',
    reconstruction_mode TEXT NOT NULL DEFAULT 'LEGACY',
    publish_eligible INTEGER NOT NULL DEFAULT 1,
    speed_valid INTEGER NOT NULL DEFAULT 1,
    vla_valid INTEGER NOT NULL DEFAULT 1,
    hla_valid INTEGER NOT NULL DEFAULT 1,
    spin_valid INTEGER NOT NULL DEFAULT 1,
    speed_val REAL,
    launch_angle_val REAL,
    side_angle_val REAL,
    back_spin_val INTEGER,
    side_spin_val INTEGER,
    created_at TEXT NOT NULL
);
INSERT INTO shot_events_v6 SELECT * FROM shot_events;
DROP TABLE shot_events;
ALTER TABLE shot_events_v6 RENAME TO shot_events;
CREATE INDEX IF NOT EXISTS idx_shot_events_shot_id ON shot_events(shot_id);

PRAGMA user_version=6;
COMMIT;
PRAGMA foreign_keys=ON;
