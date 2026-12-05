-- SPDX-License-Identifier: GPL-2.0-only
-- Copyright (C) 2026 PiTrac contributors
-- Preserve explicit carry validity/value per shot event so missing carry stays
-- NULL while genuine measured 0.0 stays 0.0 (compatible with schema 6 crash recovery).
CREATE TABLE IF NOT EXISTS shot_event_carry (
    event_key TEXT PRIMARY KEY REFERENCES shot_events(event_key) ON DELETE CASCADE,
    carry_valid INTEGER NOT NULL DEFAULT 0,
    carry_val REAL
);
