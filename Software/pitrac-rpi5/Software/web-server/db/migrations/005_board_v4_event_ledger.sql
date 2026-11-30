-- SPDX-License-Identifier: GPL-2.0-only
-- Copyright (C) 2026 PiTrac contributors
-- Board v4 persist-first shot event admission, MetricValidity, and per-connector
-- at-most-once simulator delivery ledger (Rev 3.1 §7 D1).

CREATE TABLE IF NOT EXISTS shot_events (
    event_key TEXT PRIMARY KEY,
    shot_id INTEGER NOT NULL REFERENCES shots(id) ON DELETE CASCADE,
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
CREATE INDEX IF NOT EXISTS idx_shot_events_shot_id ON shot_events(shot_id);

CREATE TABLE IF NOT EXISTS sim_delivery_ledger (
    event_key TEXT NOT NULL REFERENCES shot_events(event_key) ON DELETE CASCADE,
    simulator_id TEXT NOT NULL,
    shot_id INTEGER NOT NULL,
    state TEXT NOT NULL CHECK(state IN ('PENDING', 'DISPATCHING', 'SENT', 'UNKNOWN', 'WITHHELD')),
    attempts INTEGER NOT NULL DEFAULT 0,
    last_error TEXT NOT NULL DEFAULT '',
    updated_at TEXT NOT NULL,
    PRIMARY KEY (event_key, simulator_id)
);
CREATE INDEX IF NOT EXISTS idx_sim_delivery_state ON sim_delivery_ledger(state);
