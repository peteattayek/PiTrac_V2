-- SPDX-License-Identifier: GPL-2.0-only
-- Copyright (C) 2026 PiTrac contributors
-- Track highest allocated shot id so deleted shots are never reused by
-- surrogate allocation or repeated client ids across session deletions.
CREATE TABLE IF NOT EXISTS shot_id_sequence (
    id INTEGER PRIMARY KEY CHECK (id = 1),
    last_id INTEGER NOT NULL DEFAULT 0
);
INSERT OR IGNORE INTO shot_id_sequence (id, last_id)
VALUES (
    1,
    COALESCE(
        (SELECT MAX(v) FROM (
            SELECT MAX(id) AS v FROM shots
            UNION ALL
            SELECT MAX(shot_id) AS v FROM shot_events
            UNION ALL
            SELECT MAX(shot_id) AS v FROM sim_delivery_ledger
        )),
        0
    )
);
