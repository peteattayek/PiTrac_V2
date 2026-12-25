# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Offline pytest suite for Software/webui/ backend API, read-only SQLite, enrichment, WS, and proxy."""

from __future__ import annotations

import asyncio
import ast
import csv
import io
import json
import sqlite3
import sys
from dataclasses import replace
from pathlib import Path
from typing import Any

import httpx
import pytest
from fastapi.testclient import TestClient

WEBUI_DIR = Path(__file__).resolve().parent.parent
if str(WEBUI_DIR) not in sys.path:
    sys.path.insert(0, str(WEBUI_DIR))

from app import create_app  # noqa: E402
import legacy_bridge  # noqa: E402
from config import Settings, read_active_dataset  # noqa: E402
from db_reader import ReadOnlyShotStore  # noqa: E402
from enrichment import BundleEnricher, sanitize_event_key  # noqa: E402

SAME_ORIGIN_HEADERS = {
    "Origin": "http://testserver",
    "Content-Type": "application/json",
}


def _create_pitrac_db(db_path: Path) -> None:
    conn = sqlite3.connect(str(db_path))
    conn.execute("PRAGMA journal_mode = WAL")
    conn.executescript(
        """
        CREATE TABLE sessions (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            started_at TEXT NOT NULL,
            ended_at TEXT,
            label TEXT
        );
        CREATE TABLE shots (
            id INTEGER PRIMARY KEY,
            session_id INTEGER NOT NULL REFERENCES sessions(id),
            created_at TEXT NOT NULL,
            result_type TEXT NOT NULL,
            speed REAL NOT NULL DEFAULT 0,
            carry REAL NOT NULL DEFAULT 0,
            launch_angle REAL NOT NULL DEFAULT 0,
            side_angle REAL NOT NULL DEFAULT 0,
            back_spin INTEGER NOT NULL DEFAULT 0,
            side_spin INTEGER NOT NULL DEFAULT 0,
            message TEXT NOT NULL DEFAULT ''
        );
        CREATE TABLE shot_images (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            shot_id INTEGER NOT NULL REFERENCES shots(id),
            kind TEXT NOT NULL,
            file_path TEXT NOT NULL
        );
        CREATE TABLE shot_events (
            event_key TEXT PRIMARY KEY,
            shot_id INTEGER NOT NULL REFERENCES shots(id),
            trigger_kind TEXT NOT NULL DEFAULT 'DETECTED',
            strobe_mode TEXT NOT NULL DEFAULT 'LIVE',
            reconstruction_mode TEXT NOT NULL DEFAULT 'STEREO',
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
        CREATE TABLE shot_event_carry (
            event_key TEXT PRIMARY KEY REFERENCES shot_events(event_key),
            carry_valid INTEGER NOT NULL DEFAULT 0,
            carry_val REAL
        );
        """
    )
    conn.execute(
        "INSERT INTO sessions (id, started_at, label) VALUES (1, '2026-12-24T12:00:00Z', 'Garage v1.87')"
    )
    conn.execute(
        """
        INSERT INTO shots (id, session_id, created_at, result_type, speed, carry, launch_angle, side_angle, back_spin, side_spin, message)
        VALUES (1001, 1, '2026-12-24T12:05:00Z', 'Hit', 148.2, 0.0, 12.4, -2.4, 5400, -350, 'STEREO_SOLVED')
        """
    )
    conn.execute(
        """
        INSERT INTO shot_events (
            event_key, shot_id, trigger_kind, strobe_mode, reconstruction_mode,
            publish_eligible, speed_valid, vla_valid, hla_valid, spin_valid,
            speed_val, launch_angle_val, side_angle_val, back_spin_val, side_spin_val, created_at
        ) VALUES (
            'b4:1523910319:12:3', 1001, 'DETECTED', 'LIVE', 'STEREO',
            1, 1, 1, 1, 1, 148.2, 12.4, -2.4, 5400, -350, '2026-12-24T12:05:00Z'
        )
        """
    )
    conn.execute(
        "INSERT INTO shot_event_carry (event_key, carry_valid, carry_val) VALUES ('b4:1523910319:12:3', 0, NULL)"
    )
    # Second shot with spin_valid=0 to prove NULL metric validity is preserved!
    conn.execute(
        """
        INSERT INTO shots (id, session_id, created_at, result_type, speed, carry, launch_angle, side_angle, back_spin, side_spin, message)
        VALUES (1002, 1, '2026-12-24T12:06:00Z', 'Hit', 92.5, 0.0, 26.1, 1.2, 0, 0, 'STEREO_NO_SPIN')
        """
    )
    conn.execute(
        """
        INSERT INTO shot_events (
            event_key, shot_id, trigger_kind, strobe_mode, reconstruction_mode,
            publish_eligible, speed_valid, vla_valid, hla_valid, spin_valid,
            speed_val, launch_angle_val, side_angle_val, back_spin_val, side_spin_val, created_at
        ) VALUES (
            'b4:1523910319:13:4', 1002, 'DETECTED', 'LIVE', 'STEREO',
            1, 1, 1, 1, 0, 92.5, 26.1, 1.2, NULL, NULL, '2026-12-24T12:06:00Z'
        )
        """
    )
    conn.execute(
        "INSERT INTO shot_images (shot_id, kind, file_path) VALUES (1002, 'strobe', 'shot1002_cam0.jpg')"
    )
    conn.commit()
    conn.close()


def _write_p5_pgm(path: Path, width: int = 32, height: int = 24) -> None:
    pixels = bytes(((x * 7 + y * 5) & 0xFF) for y in range(height) for x in range(width))
    header = f"P5\n# synthetic test frame\n{width} {height}\n255\n".encode("ascii")
    path.write_bytes(header + pixels)


def _create_archived_bundle(shots_dir: Path, event_key: str = "b4:1523910319:12:3") -> Path:
    ds_dir = shots_dir / "dataset_midb200_187_roi1000_v1"
    safe = sanitize_event_key(event_key)
    bdir = ds_dir / f"20261224T120500Z_{safe}"
    bdir.mkdir(parents=True, exist_ok=True)
    _write_p5_pgm(bdir / "cam0_grey8.pgm")
    _write_p5_pgm(bdir / "cam1_grey8.pgm")
    meta = {
        "schema_version": 1,
        "event_key": event_key,
        "tag": "midb200_187_roi1000",
        "captured_utc": "2026-12-24T12:05:01Z",
        "pipeline_config": {
            "detector_mode": "hybrid",
            "spin_backend": "zero_ml",
        },
        "timing": {
            "e2e_ms": 87.4,
            "detect_ms": 14.2,
            "spin_ms": 22.5,
        },
        "shot_frames": {
            "frame_count": 3,
            "strobe_frames": 2,
            "hold0_us": 1400,
            "hold_rest_us": 120,
            "frames": [
                {"frame_index": 0, "cam0_grey8": "cam0_grey8.pgm", "cam1_grey8": "cam1_grey8.pgm"}
            ],
        },
        "frames": {
            "cam0": {"present": True, "grey8_file": "cam0_grey8.pgm"},
            "cam1": {"present": True, "grey8_file": "cam1_grey8.pgm"},
        },
        "pipeline_result": {
            "admissible": True,
            "publish_eligible": True,
            "trajectory_model": "AIRBORNE_BALLISTIC",
            "matched_stereo_points": 5,
            "detector": "classical_strobe_bg",
            "back_spin_rpm": 5400,
            "side_spin_rpm": -350,
            "rifle_spin_rpm": 120,
            "total_spin_rpm": 5412.7,
            "spin_source": "ZERO_ML_RELIEF_STEREO",
            "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
        },
    }
    (bdir / "meta.json").write_text(json.dumps(meta), encoding="utf-8")
    return bdir


@pytest.fixture()
def env_fixture(tmp_path: Path):
    db_path = tmp_path / "pitrac.db"
    shots_dir = tmp_path / "shots"
    images_dir = tmp_path / "images"
    sidecar_path = tmp_path / "webui_notes.db"
    dataset_conf = tmp_path / "dataset.conf"
    shots_dir.mkdir()
    images_dir.mkdir()

    _create_pitrac_db(db_path)
    _create_archived_bundle(shots_dir)
    # Create a tiny valid JPEG-like byte file in images_dir for shot 1002
    (images_dir / "shot1002_cam0.jpg").write_bytes(b"\xff\xd8\xff\xe0TESTJPEG\xff\xd9")
    dataset_conf.write_text(
        '[Service]\n'
        'Environment="PITRAC_V4_DATASET_DIR=/var/lib/pitrac/shots/dataset_midb200_187_roi1000_v1"\n'
        'Environment="PITRAC_V4_DATASET_TAG=midb200_187_roi1000"\n',
        encoding="utf-8",
    )

    recorded_requests: list[dict[str, Any]] = []

    def mock_handler(request: httpx.Request) -> httpx.Response:
        recorded_requests.append(
            {
                "method": request.method,
                "url": str(request.url),
                "path": request.url.path,
                "headers": dict(request.headers),
                "body": request.content.decode("utf-8", errors="replace"),
            }
        )
        if request.url.path == "/api/v2/board/status":
            return httpx.Response(
                200,
                json={
                    "reachable": True,
                    "stale": False,
                    "power_state": "RUNNING",
                    "fault_code": 0,
                    "sleep_state": "awake",
                    "wake_needs_live_rearm": False,
                    "play_mode": "auto",
                    "effective_mode": "full_swing",
                    "exposure_mode": "outdoor",
                    "outdoor_hold_us": 120,
                    "supports_outdoor_shutter": True,
                    "capabilities": {"fw_version_str": "1.86"},
                    "gates": {"can_arm_dry": True, "can_arm_live": True, "reconcile_required": False},
                },
            )
        if request.url.path == "/api/pitrac/status":
            return httpx.Response(200, json={"is_running": True, "pid": 4242})
        if request.url.path in {
            "/api/pitrac/start",
            "/api/pitrac/stop",
            "/api/v2/board/play-mode",
            "/api/v2/board/exposure-mode",
        }:
            return httpx.Response(200, json={"ok": True, "proxied_path": request.url.path})
        return httpx.Response(404, json={"ok": False, "error": "NOT_FOUND"})

    transport = httpx.MockTransport(mock_handler)
    http_client = httpx.AsyncClient(transport=transport)

    settings = Settings(
        host="127.0.0.1",
        port=8081,
        legacy_url="http://127.0.0.1:8080",
        db_path=db_path,
        shots_dir=shots_dir,
        images_dir=images_dir,
        sidecar_db_path=sidecar_path,
        dataset_conf_path=dataset_conf,
        status_poll_interval_s=2.0,
        enable_background_bridge=False,
    )
    app = create_app(settings, http_client=http_client)
    return {
        "app": app,
        "settings": settings,
        "recorded_requests": recorded_requests,
        "tmp_path": tmp_path,
        "http_client": http_client,
    }


def test_health_and_zero_cdn_pwa_shell(env_fixture):
    with TestClient(env_fixture["app"]) as client:
        r = client.get("/health")
        assert r.status_code == 200
        assert r.json() == {"ok": True, "app": "pitrac-webui", "version": "0.1.0"}

        for path in ("/", "/history", "/manifest.json", "/sw.js"):
            resp = client.get(path)
            assert resp.status_code == 200
            body = resp.text.lower()
            for banned in ("cdn.jsdelivr", "unpkg.com", "cdnjs.cloudflare", "fonts.googleapis", "tailwindcss"):
                assert banned not in body, f"Unexpected CDN ref {banned} in {path}"

        sw = client.get("/sw.js")
        assert sw.headers.get("service-worker-allowed") == "/"
        assets = ast.literal_eval(sw.text.split("SHELL_ASSETS = ", 1)[1].split(";", 1)[0])
        assert "/" in assets and "/history" in assets
        for asset in assets:
            assert asset.startswith("/") and client.get(asset).status_code == 200

        live_js = (WEBUI_DIR / "static" / "js" / "live.js").read_text(encoding="utf-8")
        assert "setInterval" not in live_js, "live.js must not run browser HTTP polling timers"


def test_readonly_pitrac_db_mode_ro_wal_and_missing_file(tmp_path: Path):
    # Missing DB must never be created.
    missing = tmp_path / "does_not_exist.db"
    store_missing = ReadOnlyShotStore(missing)
    assert store_missing.list_shots() == []
    assert store_missing.list_sessions() == []
    assert not missing.exists()

    # Existing WAL DB opens strictly read-only (?mode=ro + PRAGMA query_only=ON).
    db_path = tmp_path / "ro_test.db"
    _create_pitrac_db(db_path)
    store = ReadOnlyShotStore(db_path)
    conn = store._connect_ro()
    assert conn is not None
    try:
        with pytest.raises(sqlite3.OperationalError):
            conn.execute("INSERT INTO sessions (started_at, label) VALUES ('2026-12-24', 'illegal')")
    finally:
        conn.close()

    # WAL live visibility: external writer commits a new shot -> read-only reader sees it immediately.
    writer = sqlite3.connect(str(db_path))
    writer.execute(
        "INSERT INTO shots (id, session_id, created_at, result_type, speed) VALUES (1003, 1, '2026-12-24T12:10:00Z', 'Hit', 110.0)"
    )
    writer.commit()
    try:
        assert Path(f"{db_path}-wal").stat().st_size > 0
        shots = store.list_shots(limit=10)
        assert [s["shot_id"] for s in shots] == [1003, 1002, 1001]
    finally:
        writer.close()


def test_sidecar_cannot_create_or_modify_shot_db(env_fixture):
    cfg = env_fixture["settings"]
    original = cfg.db_path.read_bytes()
    missing = cfg.db_path.with_name("missing.db")
    alias = cfg.db_path.with_name("alias.db")
    alias.hardlink_to(cfg.db_path)
    for source, target in ((missing, missing), (cfg.db_path, alias), (cfg.db_path, Path(f"{cfg.db_path}-wal"))):
        with pytest.raises(ValueError, match="Sidecar"):
            create_app(replace(cfg, db_path=source, sidecar_db_path=target))
    assert not missing.exists()
    assert cfg.db_path.read_bytes() == original


def test_shots_api_enrichment_metric_validity_and_thumbnails(env_fixture):
    with TestClient(env_fixture["app"]) as client:
        # Empty query params (matching ?limit=100&session_id=&dataset_tag=&club=) must succeed (no 422).
        r = client.get("/api/shots?limit=100&session_id=&dataset_tag=&club=")
        assert r.status_code == 200
        payload = r.json()
        shots = payload["shots"]
        assert len(shots) == 2

        by_id = {s["shot_id"]: s for s in shots}
        s1 = by_id[1001]
        # D002: bundle captured_utc is the archive write, one second later.
        assert s1["created_at"] == "2026-12-24T12:05:00Z"
        assert s1["speed_mph"] == pytest.approx(148.2)
        assert s1["vla_deg"] == pytest.approx(12.4)
        assert s1["hla_deg"] == pytest.approx(-2.4)
        assert s1["back_spin"] == 5400
        assert s1["side_spin"] == -350
        assert s1["carry_yd"] is None  # shot_event_carry carry_valid=0 -> NULL preserved
        # meta.json enrichment fields
        assert s1["total_spin"] == pytest.approx(5412.7)
        assert s1["rifle_spin"] == 120
        assert s1["spin_source"] == "ZERO_ML_RELIEF_STEREO"
        assert s1["detector"] == "classical_strobe_bg"
        assert s1["e2e_ms"] == pytest.approx(87.4)
        assert s1["detect_ms"] == pytest.approx(14.2)
        assert s1["spin_ms"] == pytest.approx(22.5)
        assert s1["dataset_tag"] == "midb200_187_roi1000"
        assert s1["exposure_mode"] == "outdoor"
        assert s1["trajectory_model"] == "AIRBORNE_BALLISTIC"
        assert s1["matched_3d"] == 5
        assert s1["cam0_image_url"] == "/api/shots/bundle-image/b4_1523910319_12_3/cam0"
        assert s1["cam1_image_url"] == "/api/shots/bundle-image/b4_1523910319_12_3/cam1"

        # Archived PGM on-the-fly conversion works and returns JPEG or PNG bytes.
        img_resp = client.get(s1["cam0_image_url"])
        assert img_resp.status_code == 200
        assert img_resp.headers["content-type"] in ("image/jpeg", "image/png")
        assert len(img_resp.content) > 50

        # Shot 1002 has spin_valid=0 -> spin metrics MUST remain None; legacy JPEG served from images_dir.
        s2 = by_id[1002]
        assert s2["back_spin"] is None
        assert s2["side_spin"] is None
        assert s2["total_spin"] is None
        assert s2["cam0_image_url"] == "/api/images/shot1002_cam0.jpg"
        jpg_resp = client.get(s2["cam0_image_url"])
        assert jpg_resp.status_code == 200
        assert jpg_resp.content.startswith(b"\xff\xd8")

        # Single-shot detail route
        d = client.get("/api/shots/1001")
        assert d.status_code == 200
        assert d.json()["shot"]["spin_source"] == "ZERO_ML_RELIEF_STEREO"
        assert d.json()["shot"]["created_at"] == s1["created_at"]
        assert client.get("/api/shots/999999").status_code == 404


def test_path_traversal_rejected_fail_closed(env_fixture):
    tmp_path = env_fixture["tmp_path"]
    shots_dir = env_fixture["settings"].shots_dir
    images_dir = env_fixture["settings"].images_dir
    # Place secret files outside shots_dir and images_dir
    outside_secret = tmp_path / "secret.jpg"
    outside_secret.write_bytes(b"TOP_SECRET")
    outside_pgm = tmp_path / "outside.pgm"
    _write_p5_pgm(outside_pgm)

    # Plant a malicious meta.json pointing grey8_file outside shots_dir
    evil_dir = shots_dir / "dataset_evil" / "20261224T120000Z_evil_key_1"
    evil_dir.mkdir(parents=True)
    (evil_dir / "meta.json").write_text(
        json.dumps(
            {
                "event_key": "evil:key:1",
                "frames": {"cam0": {"present": True, "grey8_file": "../../../outside.pgm"}},
            }
        ),
        encoding="utf-8",
    )

    enricher = BundleEnricher(shots_dir, images_dir)
    assert enricher.get_enrichment("../../etc/passwd") == {}
    assert enricher.get_enrichment("..\\secret") == {}
    assert enricher.resolve_legacy_image_path("../secret.jpg") is None
    assert enricher.resolve_legacy_image_path("..\\secret.jpg") is None
    assert enricher.render_bundle_image("evil_key_1", "cam0") is None
    assert enricher.render_bundle_image("../outside", "cam0") is None
    assert enricher.render_bundle_image("b4_1523910319_12_3", "cam2") is None

    with TestClient(env_fixture["app"]) as client:
        assert client.get("/api/images/..%2Fsecret.jpg").status_code in (400, 404)
        assert client.get("/api/shots/bundle-image/evil_key_1/cam0").status_code == 404
        assert client.get("/api/shots/bundle-image/..%2Foutside/cam0").status_code in (400, 404)


def test_sidecar_annotations_csrf_and_csv_formula_safety(env_fixture):
    with TestClient(env_fixture["app"]) as client:
        # Missing Origin/Referer must be blocked by CSRF check.
        bad_csrf = client.put(
            "/api/shots/b4:1523910319:12:3/annotation",
            headers={"Content-Type": "application/json"},
            json={"club": "7i"},
        )
        assert bad_csrf.status_code == 403

        # Cross-origin blocked.
        bad_origin = client.put(
            "/api/shots/b4:1523910319:12:3/annotation",
            headers={"Origin": "http://evil.example:8081", "Content-Type": "application/json"},
            json={"club": "7i"},
        )
        assert bad_origin.status_code == 403

        # Save annotation with formula-injection payload in note + 1E ref readings.
        ok_save = client.put(
            "/api/shots/b4:1523910319:12:3/annotation",
            headers=SAME_ORIGIN_HEADERS,
            json={
                "club": "7i",
                "note": "=CMD|' /C calc'!A0",
                "ref_speed_mph": 148.5,
                "ref_vla_deg": 12.3,
                "ref_hla_deg": -2.2,
                "ref_back_spin": 5420,
                "ref_side_spin": -340,
                "ref_carry_yd": 244.0,
            },
        )
        assert ok_save.status_code == 200
        saved = ok_save.json()["annotation"]
        assert saved["club"] == "7i"
        assert saved["ref_speed_mph"] == pytest.approx(148.5)

        # Non-finite float rejected cleanly.
        bad_nan = client.put(
            "/api/shots/b4:1523910319:12:3/annotation",
            headers=SAME_ORIGIN_HEADERS,
            json={"club": "7i", "ref_speed_mph": "NaN"},
        )
        assert bad_nan.status_code == 400

        # Filter by club works.
        filtered = client.get("/api/shots?club=7i").json()["shots"]
        assert len(filtered) == 1
        assert filtered[0]["shot_id"] == 1001
        assert filtered[0]["ref_carry_yd"] == pytest.approx(244.0)

        # CSV export includes PiTrac + ref_* columns, escapes formulas, keeps negative numbers numeric.
        csv_resp = client.get("/api/export/csv?club=7i")
        assert csv_resp.status_code == 200
        assert "text/csv" in csv_resp.headers["content-type"]
        rows = list(csv.DictReader(io.StringIO(csv_resp.text)))
        assert len(rows) == 1
        row = rows[0]
        assert row["created_at"] == "2026-12-24T12:05:00Z"
        assert row["club"] == "7i"
        assert row["speed_mph"] == "148.2"
        assert row["hla_deg"] == "-2.4"  # negative numeric MUST stay unquoted numeric!
        assert row["side_spin"] == "-350"
        assert row["total_spin"] == "5412.7"
        assert row["rifle_spin"] == "120"
        assert row["spin_source"] == "ZERO_ML_RELIEF_STEREO"
        assert row["detector"] == "classical_strobe_bg"
        assert row["e2e_ms"] == "87.4"
        assert row["dataset_tag"] == "midb200_187_roi1000"
        assert row["exposure_mode"] == "outdoor"
        assert row["ref_speed_mph"] == "148.5"
        assert row["ref_hla_deg"] == "-2.2"
        assert row["note"].startswith("'="), "Formula-like text cell must be neutralized with leading quote"


def test_csv_and_annotation_filters_reach_older_shots(env_fixture):
    db = sqlite3.connect(env_fixture["settings"].db_path)
    try:
        db.executemany(
            "INSERT INTO shots(id,session_id,created_at,result_type) VALUES(?,1,'2026-12-24','Hit')",
            [(i,) for i in range(1003, 2004)],
        )
        db.commit()
    finally:
        db.close()
    with TestClient(env_fixture["app"]) as client:
        assert client.put("/api/shots/1001/annotation", headers=SAME_ORIGIN_HEADERS,
                          json={"club": "7i", "note": "référence"}).status_code == 200
        assert [s["shot_id"] for s in client.get("/api/shots?limit=1&club=7i").json()["shots"]] == [1001]
        csv_rows = list(csv.DictReader(io.StringIO(client.get("/api/export/csv").text)))
        assert [int(r["shot_id"]) for r in csv_rows] == list(range(2003, 1000, -1))
        selected = client.get("/api/export/csv", params={"search": "référence"})
        assert list(csv.DictReader(io.StringIO(selected.text))) == [csv_rows[-1]]


def test_unified_websocket_broadcast_enrichment_and_status_diff(env_fixture):
    app = env_fixture["app"]
    bridge = app.state.bridge

    with TestClient(app) as client:
        with client.websocket_connect("/ws") as ws:
            # Initial handshake immediately pushes board_status + initial latest shot.
            m1 = ws.receive_json()
            assert m1["type"] == "board_status"
            assert m1["status"]["dataset_tag"] == "midb200_187_roi1000"
            m2 = ws.receive_json()
            assert m2["type"] == "shot"
            assert m2["initial"] is True
            assert m2["shot"]["shot_id"] == 1002

            # First status poll detects change and broadcasts board_status; identical second poll sends nothing.
            asyncio.run(bridge.poll_once())
            m3 = ws.receive_json()
            assert m3["type"] == "board_status"
            assert m3["status"]["fw_version"] == "1.86"
            assert m3["status"]["lm_running"] is True
            assert m3["status"]["exposure_mode"] == "outdoor"

            changed_again = asyncio.run(bridge._publish_status_if_changed())
            assert changed_again is False

            # Upstream flat ShotData Hit arrives -> enriched from meta.json & broadcast as structured shot.
            asyncio.run(
                bridge.handle_upstream_message(
                    {
                        "result_type": "Hit",
                        "shot_id": 2001,
                        "timestamp": "2026-12-24T12:05:00Z",
                        "event_key": "b4:1523910319:12:3",
                        "speed": 148.2,
                        "launch_angle": 12.4,
                        "side_angle": -2.4,
                        "back_spin": 5400,
                        "side_spin": -350,
                        "metric_validity": {"speed": True, "vla": True, "hla": True, "spin": True},
                    }
                )
            )
            m4 = ws.receive_json()
            assert m4["type"] == "shot"
            assert m4["shot"]["shot_id"] == 2001
            assert m4["shot"]["created_at"] == "2026-12-24T12:05:00Z"
            assert m4["shot"]["spin_source"] == "ZERO_ML_RELIEF_STEREO"
            assert m4["shot"]["detector"] == "classical_strobe_bg"
            assert m4["shot"]["e2e_ms"] == pytest.approx(87.4)

            # Upstream image_ready event broadcasts cleanly.
            asyncio.run(bridge.handle_upstream_message({"type": "image_ready", "filename": "shot1002_cam0.jpg"}))
            m5 = ws.receive_json()
            assert m5 == {"type": "image_ready", "filename": "shot1002_cam0.jpg"}
            assert bridge.latest_shot["cam0_image_url"] == m4["shot"]["cam0_image_url"]


def test_live_archive_after_jpegs_and_no_camera_or_spin_substitution(env_fixture, monkeypatch):
    cfg = env_fixture["settings"]
    bridge = env_fixture["app"].state.bridge
    key = "s1523910319:q54:g8"
    images = [f"v4_shot_s1523910319_q54_g8_cam0_f{i}.jpg" for i in (0, 1)]
    waits = []

    async def fake_wait(seconds):
        waits.append(seconds)
        if len(waits) == 2:
            bundle = _create_archived_bundle(cfg.shots_dir, key)
            # Stock v1.87 archive: no timing object, configured detector only.
            path = bundle / "meta.json"
            obj = json.loads(path.read_text(encoding="utf-8"))
            del obj["timing"], obj["pipeline_result"]["detector"]
            obj["shot_frames"]["hold0_us"] = 2500
            path.write_text(json.dumps(obj), encoding="utf-8")

    async def scenario():
        await bridge.handle_upstream_message({
            "result_type": "Hit", "event_key": key, "images": images,
            "timestamp": "2026-12-24T12:05:00Z", "back_spin": 5400, "side_spin": -350,
        })
        assert bridge.latest_shot["total_spin"] is None
        for name in images:
            (cfg.images_dir / name).touch()
        await bridge.handle_upstream_message({"type": "image_ready", "filename": images[0]})
        assert bridge.latest_shot["cam0_image_url"] == f"/api/images/{images[0]}"
        assert bridge.latest_shot["cam1_image_url"] is None
        with monkeypatch.context() as patch:
            patch.setattr(asyncio, "sleep", fake_wait)
            await bridge._delayed_meta_recheck(key)
        assert len(waits) == 2
        shot = bridge.latest_shot
        assert shot["cam1_image_url"] == "/api/shots/bundle-image/s1523910319_q54_g8/cam1"
        assert shot["created_at"] == "2026-12-24T12:05:00Z"
        assert shot["total_spin"] == pytest.approx(5412.7)
        assert shot["detector"] == "hybrid (configured)"
        assert shot["exposure_mode"] == "outdoor"
        assert shot["e2e_ms"] is shot["detect_ms"] is shot["spin_ms"] is None

    with TestClient(env_fixture["app"]):
        asyncio.run(scenario())


def test_unavailable_status_and_http_200_control_refusal(env_fixture):
    def handler(request: httpx.Request):
        if request.method == "POST":
            return httpx.Response(200, json={"status": "error", "message": "LIVE OFF not verified", "disarmed": False})
        if request.url.path == "/api/v2/board/status":
            return httpx.Response(200, json={"reachable": True, "stale": True, "fault_code": 0})
        return httpx.Response(503)

    app = create_app(env_fixture["settings"], http_client=httpx.AsyncClient(transport=httpx.MockTransport(handler)))
    with TestClient(app) as client:
        bridge = app.state.bridge
        bridge._ready_state = "Ball Ready"
        status = asyncio.run(bridge.poll_once())
        assert status["fault_code"] is None and status["lm_running"] is None
        assert not status["ready_state"] and not status["sleep_state"]
        resp = client.post("/api/control/lm/stop", headers={**SAME_ORIGIN_HEADERS, "X-PiTrac-Token": "test"}, json={})
        assert resp.status_code == 409
        assert resp.json()["ok"] is False and resp.json()["message"] == "LIVE OFF not verified"


def test_upstream_reconnect_recovers_missed_hit_when_handshake_is_status(env_fixture, monkeypatch):
    bridge = env_fixture["app"].state.bridge
    attempts = []
    sent = []

    class FakeFeed:
        @staticmethod
        def connect(url, **kwargs):
            attempts.append((url, asyncio.get_running_loop().time()))
            if len(attempts) == 1:
                raise OSError("feed offline")
            return FakeFeed()

        async def __aenter__(self):
            return self

        async def __aexit__(self, *args):
            pass

        async def __aiter__(self):
            yield json.dumps({"result_type": "Ball Placed"})
            bridge._stop_event.set()

    async def record(msg):
        sent.append(msg)

    async def exercise():
        await bridge.start()
        try:
            assert bridge.latest_shot["shot_id"] == 1002
            conn = sqlite3.connect(env_fixture["settings"].db_path)
            try:
                conn.execute("INSERT INTO shots(id,session_id,created_at,result_type) VALUES(1003,1,'2026-12-24','Hit')")
                conn.commit()
            finally:
                conn.close()
            await bridge.poll_once()
            await asyncio.wait_for(bridge._upstream_ws_loop(), timeout=5.0)
        finally:
            await bridge.stop()

    monkeypatch.setattr(legacy_bridge, "websockets", FakeFeed)
    monkeypatch.setattr(bridge.hub, "broadcast_json", record)
    asyncio.run(exercise())
    assert [url for url, _ in attempts] == ["ws://127.0.0.1:8080/ws"] * 2
    assert attempts[1][1] - attempts[0][1] >= 0.95
    shots = [m for m in sent if m["type"] == "shot"]
    assert len(shots) == 1 and shots[0]["initial"] and shots[0]["shot"]["shot_id"] == 1003
    assert any(m.get("status", {}).get("ready_state") == "Ball Placed" for m in sent)
    assert not bridge.current_status["upstream_ws_connected"]
    assert not bridge.current_status["ready_state"]


def test_control_proxy_headers_token_forwarding_and_zero_disk_token_reads(env_fixture):
    recorded = env_fixture["recorded_requests"]
    with TestClient(env_fixture["app"]) as client:
        # Missing X-PiTrac-Token -> 401 and ZERO upstream calls.
        r_no_tok = client.post(
            "/api/control/lm/start",
            headers=SAME_ORIGIN_HEADERS,
            json={},
        )
        assert r_no_tok.status_code == 401
        assert len(recorded) == 0

        # Missing Origin -> 403 even with token.
        r_no_origin = client.post(
            "/api/control/lm/start",
            headers={"Content-Type": "application/json", "X-PiTrac-Token": "browser-session-tok"},
            json={},
        )
        assert r_no_origin.status_code == 403
        assert len(recorded) == 0

        # Invalid play_mode / exposure_mode -> 400 and ZERO upstream calls.
        auth_headers = {**SAME_ORIGIN_HEADERS, "X-PiTrac-Token": "browser-session-tok-123"}
        for overrides, code in (({"Origin": "http://testserver:8080"}, 403), ({"Content-Type": "text/plain"}, 415)):
            assert client.post("/api/control/lm/start", headers={**auth_headers, **overrides}, json={}).status_code == code
        assert client.post("/api/control/lm/start", headers=auth_headers, content="not JSON").status_code == 400
        for hold in (109, 501):
            assert client.post("/api/control/exposure-mode", headers=auth_headers,
                               json={"exposure_mode": "outdoor", "outdoor_hold_us": hold}).status_code == 400
        assert client.post("/api/control/play-mode", headers=auth_headers, json={"play_mode": "chip"}).status_code == 400
        assert client.post("/api/control/exposure-mode", headers=auth_headers, json={"exposure_mode": "night"}).status_code == 400
        assert len(recorded) == 0

        # Valid control calls forward exact client X-PiTrac-Token + Origin: http://127.0.0.1:8080 + JSON Content-Type.
        r_start = client.post("/api/control/lm/start", headers=auth_headers, json={})
        assert r_start.status_code == 200
        r_stop = client.post("/api/control/lm/stop", headers=auth_headers, json={})
        assert r_stop.status_code == 200
        r_pm = client.post("/api/control/play-mode", headers=auth_headers, json={"play_mode": "putt"})
        assert r_pm.status_code == 200
        r_exp = client.post(
            "/api/control/exposure-mode",
            headers=auth_headers,
            json={"exposure_mode": "outdoor", "outdoor_hold_us": 120},
        )
        assert r_exp.status_code == 200

        assert [req["path"] for req in recorded] == [
            "/api/pitrac/start",
            "/api/pitrac/stop",
            "/api/v2/board/play-mode",
            "/api/v2/board/exposure-mode",
        ]
        for req in recorded:
            hdrs = {k.lower(): v for k, v in req["headers"].items()}
            assert hdrs["x-pitrac-token"] == "browser-session-tok-123"
            assert hdrs["origin"] == "http://127.0.0.1:8080"
            assert hdrs["content-type"].startswith("application/json")
        assert json.loads(recorded[2]["body"]) == {"play_mode": "putt"}
        assert json.loads(recorded[3]["body"]) == {"exposure_mode": "outdoor", "outdoor_hold_us": 120}

    # Security invariant audit: zero Python source files in Software/webui/ read operator.token or AF_UNIX sockets.
    for py_file in WEBUI_DIR.glob("*.py"):
        src = py_file.read_text(encoding="utf-8")
        assert "operator.token" not in src, f"Forbidden operator.token reference in {py_file.name}"
        assert "AF_UNIX" not in src and "board.sock" not in src and "camd.sock" not in src


def test_active_dataset_fallback_infers_newest_dir(tmp_path: Path):
    shots_dir = tmp_path / "shots"
    shots_dir.mkdir()
    _create_archived_bundle(shots_dir, event_key="b4:1:1:1")
    (shots_dir / "charuco_v4").mkdir()
    tag, ddir = read_active_dataset(tmp_path / "missing_dataset.conf", shots_dir)
    assert tag == "midb200_187_roi1000"
    assert ddir.endswith("dataset_midb200_187_roi1000_v1")


def test_control_does_not_retarget_client_token(env_fixture):
    cfg = replace(env_fixture["settings"], legacy_url="http://localhost:8081")
    with TestClient(create_app(cfg, http_client=env_fixture["http_client"])) as client:
        resp = client.post("/api/control/lm/start", headers={**SAME_ORIGIN_HEADERS, "X-PiTrac-Token": "test"}, json={})
        assert resp.status_code == 503
        resp = client.post("/api/control/live-arm", headers={**SAME_ORIGIN_HEADERS, "X-PiTrac-Token": "test"},
                           json={"confirm_live_cal": True, "confirm_continuous_live": True})
        assert resp.status_code == 503
        assert not env_fixture["recorded_requests"]


def test_merged_status_forwards_strobe_cal_when_fresh_and_nulls_when_stale():
    cal_payload = {
        "valid": True,
        "confirm_ok": True,
        "live_armed": True,
        "ready_for_live_shot": True,
        "target_a": 9.0,
        "confirm_mean_a": 9.02,
        "level": 14,
        "boot_session_id": 1523910319,
    }
    fresh_status = legacy_bridge._build_merged_status(
        legacy_reachable=True,
        upstream_ws_connected=True,
        board_data={
            "reachable": True,
            "stale": False,
            "power_state": "RUNNING",
            "fault_code": 0,
            "strobe_cal": cal_payload,
        },
        lm_data={"is_running": False, "pid": None},
        ready_state="",
        ready_message="",
        dataset_tag="midb200",
        dataset_dir="/tmp/midb200",
    )
    assert fresh_status["strobe_cal"] == cal_payload

    # Stale board status MUST hide/null strobe_cal even if present in payload.
    stale_status = legacy_bridge._build_merged_status(
        legacy_reachable=True,
        upstream_ws_connected=True,
        board_data={
            "reachable": True,
            "stale": True,
            "power_state": "RUNNING",
            "fault_code": 0,
            "strobe_cal": cal_payload,
        },
        lm_data={"is_running": False, "pid": None},
        ready_state="",
        ready_message="",
        dataset_tag="midb200",
        dataset_dir="/tmp/midb200",
    )
    assert stale_status["strobe_cal"] is None

    # Unreachable board or missing strobe_cal also yields None.
    uncal_status = legacy_bridge._build_merged_status(
        legacy_reachable=True,
        upstream_ws_connected=True,
        board_data={"reachable": True, "stale": False, "power_state": "RUNNING", "fault_code": 0, "strobe_cal": None},
        lm_data={"is_running": False, "pid": None},
        ready_state="",
        ready_message="",
        dataset_tag="",
        dataset_dir="",
    )
    assert uncal_status["strobe_cal"] is None

    malformed = legacy_bridge._build_merged_status(
        legacy_reachable=True, upstream_ws_connected=True, lm_data=None, ready_state="",
        ready_message="", dataset_tag="", dataset_dir="",
        board_data={"reachable": True, "stale": False, "strobe_cal": {
            "valid": "false", "confirm_ok": 1, "ready_for_live_shot": "false",
        }},
    )["strobe_cal"]
    assert not malformed["valid"] and not malformed["confirm_ok"] and not malformed["ready_for_live_shot"]
    assert malformed["live_armed"] is None  # not evidence of disarm


def test_older_poll_cannot_undo_post_arm_refresh(env_fixture):
    async def scenario():
        waiting, release = asyncio.Event(), asyncio.Event()

        async def handler(request):
            running = waiting.is_set()
            if request.url.path == "/api/pitrac/status":
                if not running:
                    waiting.set()
                    await release.wait()
                return httpx.Response(200, json={"is_running": running})
            return httpx.Response(200, json={
                "reachable": True, "stale": False, "fault_code": 0,
                "strobe_cal": {"live_armed": running, "ready_for_live_shot": running},
            })

        async with httpx.AsyncClient(transport=httpx.MockTransport(handler)) as http:
            bridge = create_app(env_fixture["settings"], http_client=http).state.bridge
            background = asyncio.create_task(bridge.poll_once())
            await waiting.wait()
            await bridge.poll_once()
            release.set()
            await background
            assert bridge.current_status["lm_running"] is True
            assert bridge.current_status["strobe_cal"]["live_armed"] is True

    asyncio.run(asyncio.wait_for(scenario(), timeout=3))


def test_control_live_arm_validation_timeout_forwarding_and_ws_refresh(env_fixture, monkeypatch):
    state = {"armed": False, "mode": "ok"}
    recorded: list[dict[str, Any]] = []

    def handler(request: httpx.Request) -> httpx.Response:
        recorded.append(
            {
                "method": request.method,
                "path": request.url.path,
                "headers": dict(request.headers),
                "body": request.content.decode("utf-8", errors="replace"),
                "timeout": request.extensions.get("timeout"),
            }
        )
        if request.url.path == "/api/v2/board/live-session/arm":
            if state["mode"] == "http200_refusal":
                return httpx.Response(200, json={"ok": False, "error": "OPEN_LOAD", "message": "Strobe open load detected"})
            if state["mode"] == "unavailable":
                return httpx.Response(503, json={"ok": False, "error": "BOARD_UNAVAILABLE", "message": "boardd offline"})
            if state["mode"] == "off_unknown":
                return httpx.Response(502, json={"ok": False, "error": "DISARM_UNVERIFIED"})
            if state["mode"] == "start_failed":
                return httpx.Response(500, json={"ok": False, "error": "LM_START_FAILED", "disarmed": False})
            state["armed"] = True
            return httpx.Response(
                200,
                json={
                    "ok": True,
                    "data": {
                        "cal_reused": False,
                        "warm_rearm": not json.loads(request.content)["force_recalibrate"],
                        "disarmed": False,  # intentional handover inside the successful :8080 data
                        "target_a": 9.0,
                        "effective_fps": 119.8,
                        "lm_started": True,
                    },
                },
            )
        if request.url.path == "/api/v2/board/status":
            return httpx.Response(
                200,
                json={
                    "reachable": True,
                    "stale": False,
                    "power_state": "RUNNING",
                    "fault_code": 0,
                    "sleep_state": "awake",
                    "wake_needs_live_rearm": False,
                    "capabilities": {"fw_version_str": "1.86"},
                    "gates": {"can_arm_dry": True, "can_arm_live": state["armed"], "reconcile_required": False},
                    "strobe_cal": (
                        {
                            "valid": True,
                            "confirm_ok": True,
                            "live_armed": True,
                            "ready_for_live_shot": True,
                            "target_a": 9.0,
                            "confirm_mean_a": 9.02,
                            "level": 14,
                            "boot_session_id": 1523910319,
                        }
                        if state["armed"]
                        else None
                    ),
                },
            )
        if request.url.path == "/api/pitrac/status":
            return httpx.Response(200, json={"is_running": state["armed"], "pid": 5150 if state["armed"] else None})
        return httpx.Response(404, json={"ok": False, "error": "NOT_FOUND"})

    client_http = httpx.AsyncClient(transport=httpx.MockTransport(handler))
    seen_timeouts: list[Any] = []
    orig_post = client_http.post

    async def spy_post(*args, **kwargs):
        seen_timeouts.append(kwargs.get("timeout"))
        return await orig_post(*args, **kwargs)

    monkeypatch.setattr(client_http, "post", spy_post)
    app = create_app(env_fixture["settings"], http_client=client_http)
    auth_headers = {**SAME_ORIGIN_HEADERS, "X-PiTrac-Token": "live-arm-tok-99"}

    with TestClient(app) as client:
        # 1) Missing token -> 401; bad CSRF -> 403 / 415; zero upstream calls.
        assert client.post(
            "/api/control/live-arm",
            headers=SAME_ORIGIN_HEADERS,
            json={"confirm_live_cal": True, "confirm_continuous_live": True},
        ).status_code == 401
        assert client.post(
            "/api/control/live-arm",
            headers={"Content-Type": "application/json", "X-PiTrac-Token": "live-arm-tok-99"},
            json={"confirm_live_cal": True, "confirm_continuous_live": True},
        ).status_code == 403
        assert client.post(
            "/api/control/live-arm",
            headers={**auth_headers, "Origin": "http://evil.example:8081"},
            json={"confirm_live_cal": True, "confirm_continuous_live": True},
        ).status_code == 403
        assert client.post(
            "/api/control/live-arm",
            headers={**auth_headers, "Content-Type": "text/plain"},
            content="{}",
        ).status_code == 415

        # 2) Missing, false, or non-bool confirmations / force_recalibrate -> 400; zero upstream calls.
        for bad_body in (
            {},
            {"confirm_live_cal": True},
            {"confirm_continuous_live": True},
            {"confirm_live_cal": True, "confirm_continuous_live": False},
            {"confirm_live_cal": "true", "confirm_continuous_live": True},
            {"confirm_live_cal": True, "confirm_continuous_live": True, "force_recalibrate": "yes"},
            {"confirm_live_cal": True, "confirm_continuous_live": True, "force_recalibrate": 1},
        ):
            r_bad = client.post("/api/control/live-arm", headers=auth_headers, json=bad_body)
            assert r_bad.status_code == 400, f"Expected 400 for {bad_body}, got {r_bad.status_code}"
        assert len(recorded) == 0

        # 3) Upstream HTTP-200 {ok: false} maps cleanly to 409.
        state["mode"] = "http200_refusal"
        r_refuse = client.post(
            "/api/control/live-arm",
            headers=auth_headers,
            json={"confirm_live_cal": True, "confirm_continuous_live": True},
        )
        assert r_refuse.status_code == 409
        assert r_refuse.json()["ok"] is False
        assert r_refuse.json()["error"] == "OPEN_LOAD"
        assert seen_timeouts == [65.0]
        assert json.loads(recorded[0]["body"])["force_recalibrate"] is False

        # 4) These failures can occur after LM stop. Preserve the refusal and refresh immediately.
        for mode, code, error in (
            ("unavailable", 503, "BOARD_UNAVAILABLE"),
            ("off_unknown", 502, "DISARM_UNVERIFIED"),
            ("start_failed", 500, "LM_START_FAILED"),
        ):
            state["mode"] = mode
            recorded.clear()
            failure = client.post(
                "/api/control/live-arm", headers=auth_headers,
                json={"confirm_live_cal": True, "confirm_continuous_live": True},
            )
            assert failure.status_code == code and failure.json()["error"] == error
            if mode == "start_failed":
                assert failure.json()["disarmed"] is False
            assert [r["path"] for r in recorded] == [
                "/api/v2/board/live-session/arm", "/api/v2/board/status", "/api/pitrac/status",
            ]

        # 5) Success on 200 forwards token + Origin + payload with timeout >= 60s and immediately refreshes /ws clients.
        recorded.clear()
        seen_timeouts.clear()
        state["mode"] = "ok"
        with client.websocket_connect("/ws") as ws:
            _init_status = ws.receive_json()
            _init_shot = ws.receive_json()

            r_ok = client.post(
                "/api/control/live-arm",
                headers=auth_headers,
                json={"confirm_live_cal": True, "confirm_continuous_live": True, "force_recalibrate": True},
            )
            assert r_ok.status_code == 200
            assert r_ok.json() == {
                "ok": True,
                "cal_reused": False,
                "warm_rearm": False,
                "target_a": 9.0,
                "effective_fps": 119.8,
                "lm_started": True,
            }
            assert seen_timeouts == [65.0]

            arm_reqs = [req for req in recorded if req["path"] == "/api/v2/board/live-session/arm"]
            assert len(arm_reqs) == 1
            hdrs = {k.lower(): v for k, v in arm_reqs[0]["headers"].items()}
            assert hdrs["x-pitrac-token"] == "live-arm-tok-99"
            assert hdrs["origin"] == "http://127.0.0.1:8080"
            assert hdrs["content-type"].startswith("application/json")
            assert json.loads(arm_reqs[0]["body"]) == {
                "confirm_live_cal": True,
                "confirm_continuous_live": True,
                "force_recalibrate": True,
            }

            # Immediate status refresh pushed over /ws with fresh strobe_cal + lm_running=True.
            ws_msg = ws.receive_json()
            assert ws_msg["type"] == "board_status"
            assert ws_msg["status"]["lm_running"] is True
            assert ws_msg["status"]["strobe_cal"]["valid"] is True
            assert ws_msg["status"]["strobe_cal"]["ready_for_live_shot"] is True
            assert ws_msg["status"]["strobe_cal"]["confirm_mean_a"] == pytest.approx(9.02)

        warm = client.post("/api/control/live-arm", headers=auth_headers,
                           json={"confirm_live_cal": True, "confirm_continuous_live": True})
        assert warm.status_code == 200 and warm.json()["warm_rearm"] is True
