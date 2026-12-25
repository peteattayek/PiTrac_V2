# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Standalone clean-room PiTrac V2 WebUI (Live + R6 Outdoor Range + History on :8081)."""

from __future__ import annotations

from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

import httpx
from fastapi import FastAPI, Query, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, HTMLResponse, JSONResponse, Response
from fastapi.staticfiles import StaticFiles

try:
    from .config import Settings
    from .csv_export import render_shots_csv
    from .db_reader import ReadOnlyShotStore
    from .enrichment import BundleEnricher
    from .legacy_bridge import LegacyBridge, WebSocketHub
    from .sidecar_db import SidecarNotesDB, apply_annotation
except ImportError:
    from config import Settings
    from csv_export import render_shots_csv
    from db_reader import ReadOnlyShotStore
    from enrichment import BundleEnricher
    from legacy_bridge import LegacyBridge, WebSocketHub
    from sidecar_db import SidecarNotesDB, apply_annotation

APP_VERSION = "0.1.0"
BASE_DIR = Path(__file__).resolve().parent
STATIC_DIR = BASE_DIR / "static"
TEMPLATES_DIR = BASE_DIR / "templates"

_VALID_PLAY_MODES = frozenset({"auto", "full_swing", "putt"})
_VALID_EXPOSURE_MODES = frozenset({"indoor", "outdoor"})


def _default_port_for_scheme(scheme: str) -> int:
    return 443 if scheme == "https" else 80


def _parse_host_header(host_header: str, scheme: str) -> tuple[str, int] | None:
    raw = host_header.strip()
    if not raw:
        return None
    parsed = urlsplit(f"{scheme}://{raw}")
    if not parsed.hostname:
        return None
    try:
        port = parsed.port if parsed.port is not None else _default_port_for_scheme(scheme)
    except ValueError:
        return None
    return parsed.hostname.lower(), port


def _is_same_origin(origin_or_referer: str, host_header: str, request_scheme: str) -> bool:
    expected = _parse_host_header(host_header, request_scheme)
    if expected is None:
        return False
    parsed = urlsplit(origin_or_referer.strip())
    if parsed.scheme not in ("http", "https") or not parsed.hostname:
        return False
    if parsed.scheme != request_scheme:
        return False
    try:
        port = parsed.port if parsed.port is not None else _default_port_for_scheme(parsed.scheme)
    except ValueError:
        return False
    return (parsed.hostname.lower(), port) == expected


def _validate_csrf(request: Request) -> JSONResponse | None:
    """Enforce same-origin Origin/Referer and application/json Content-Type on mutating routes."""
    sec_fetch = request.headers.get("sec-fetch-site", "").strip().lower()
    if sec_fetch == "cross-site":
        return JSONResponse(
            status_code=403,
            content={"ok": False, "error": "CSRF_BLOCKED", "message": "Cross-site request rejected"},
        )

    host_header = request.headers.get("host", "")
    scheme = request.url.scheme or "http"
    origin = request.headers.get("origin", "").strip()
    referer = request.headers.get("referer", "").strip()

    if origin:
        if not _is_same_origin(origin, host_header, scheme):
            return JSONResponse(
                status_code=403,
                content={"ok": False, "error": "CSRF_ORIGIN_MISMATCH", "message": "Origin does not match server host"},
            )
    elif referer:
        if not _is_same_origin(referer, host_header, scheme):
            return JSONResponse(
                status_code=403,
                content={"ok": False, "error": "CSRF_REFERER_MISMATCH", "message": "Referer does not match server host"},
            )
    else:
        return JSONResponse(
            status_code=403,
            content={"ok": False, "error": "CSRF_ORIGIN_REQUIRED", "message": "Origin or Referer header required"},
        )

    raw_ct = request.headers.get("content-type", "")
    media_type = raw_ct.split(";", 1)[0].strip().lower()
    if media_type != "application/json":
        return JSONResponse(
            status_code=415,
            content={"ok": False, "error": "UNSUPPORTED_MEDIA_TYPE", "message": "Content-Type must be application/json"},
        )
    return None


def _extract_operator_token(request: Request) -> str:
    """Read client-supplied X-PiTrac-Token header ONLY (never reads any file from disk)."""
    return request.headers.get("x-pitrac-token", "").strip()


def _parse_optional_int_query(raw: str | None, name: str) -> tuple[int | None, JSONResponse | None]:
    if raw is None or not raw.strip():
        return None, None
    try:
        return int(raw.strip()), None
    except ValueError:
        return None, JSONResponse(
            status_code=400,
            content={"ok": False, "error": "INVALID_QUERY_PARAM", "message": f"{name} must be an integer"},
        )


def _load_merged_shots(
    shot_store: ReadOnlyShotStore,
    enricher: BundleEnricher,
    sidecar: SidecarNotesDB,
    *,
    limit: int | None,
    session_id: int | None,
    dataset_tag: str,
    club: str,
    search: str = "",
) -> tuple[list[dict[str, Any]], list[str], list[str]]:
    tag_filter = dataset_tag.strip().lower()
    club_filter = club.strip().lower()
    text_filter = search.strip().lower()
    seen_tags: set[str] = set()
    seen_clubs: set[str] = set(sidecar.list_distinct_clubs())
    filtered: list[dict[str, Any]] = []

    # Never truncate CSV or discard older matches with a pre-filter SQL limit.
    before_id = None
    index = None
    batch_size = min(limit or 400, 400) if not (tag_filter or club_filter) else 400
    while limit is None or len(filtered) < limit:
        rows = shot_store.list_shots(limit=batch_size, session_id=session_id, before_id=before_id)
        if not rows:
            break
        if index is None and any(row.get("event_key") for row in rows):
            index = enricher.bundle_index()
        annotations = sidecar.get_for_keys(
            str(key) for row in rows for key in (row["event_key"], row["shot_id"]) if key is not None
        )
        for row in rows:
            enriched = enricher.enrich_shot(row, index)
            apply_annotation(enriched, annotations)
            row_tag = str(enriched.get("dataset_tag") or "")
            row_club = str(enriched.get("club") or "")
            if row_tag:
                seen_tags.add(row_tag)
            if row_club:
                seen_clubs.add(row_club)
            if tag_filter and row_tag.lower() != tag_filter:
                continue
            if club_filter and row_club.lower() != club_filter:
                continue
            if text_filter and text_filter not in " ".join(
                str(enriched[k]) for k in ("club", "note", "spin_source", "detector", "dataset_tag", "event_key", "shot_id")
                if enriched[k] is not None
            ).lower():
                continue
            filtered.append(enriched)
            if limit is not None and len(filtered) == limit:
                break
        if len(rows) < batch_size:
            break
        before_id = rows[-1]["shot_id"]

    return filtered, sorted(seen_tags), sorted(seen_clubs)


def create_app(
    settings: Settings | None = None,
    *,
    http_client: httpx.AsyncClient | None = None,
) -> FastAPI:
    cfg = settings or Settings.from_env()
    # Fail before even initializing the writable schema. Resolve aliases also
    # when the input database hasn't been created by :8080 yet.
    source = cfg.db_path.resolve()
    notes = cfg.sidecar_db_path.resolve()
    for suffix in ("", "-wal", "-shm", "-journal"):
        protected = Path(f"{source}{suffix}")
        if notes == protected or (notes.exists() and protected.exists() and notes.samefile(protected)):
            raise ValueError("Sidecar must be separate from the read-only shot database and its journals")
    shot_store = ReadOnlyShotStore(cfg.db_path)
    enricher = BundleEnricher(cfg.shots_dir, cfg.images_dir)
    sidecar = SidecarNotesDB(cfg.sidecar_db_path)
    hub = WebSocketHub()
    bridge = LegacyBridge(cfg, shot_store, enricher, sidecar, hub, http_client=http_client)

    @asynccontextmanager
    async def lifespan(_app: FastAPI):
        await bridge.start()
        try:
            yield
        finally:
            await bridge.stop()

    app = FastAPI(title="PiTrac V2 WebUI", version=APP_VERSION, lifespan=lifespan)
    app.state.settings = cfg
    app.state.shot_store = shot_store
    app.state.enricher = enricher
    app.state.sidecar = sidecar
    app.state.hub = hub
    app.state.bridge = bridge

    app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")

    @app.get("/health")
    async def health() -> dict[str, Any]:
        return {"ok": True, "app": "pitrac-webui", "version": APP_VERSION}

    @app.get("/", response_class=HTMLResponse)
    async def live_page() -> HTMLResponse:
        html = (TEMPLATES_DIR / "live.html").read_text(encoding="utf-8")
        return HTMLResponse(content=html, headers={"Cache-Control": "no-cache"})

    @app.get("/history", response_class=HTMLResponse)
    async def history_page() -> HTMLResponse:
        html = (TEMPLATES_DIR / "history.html").read_text(encoding="utf-8")
        return HTMLResponse(content=html, headers={"Cache-Control": "no-cache"})

    @app.get("/manifest.json")
    async def manifest_json() -> FileResponse:
        return FileResponse(STATIC_DIR / "manifest.json", media_type="application/manifest+json")

    @app.get("/sw.js")
    async def service_worker_js() -> FileResponse:
        return FileResponse(
            STATIC_DIR / "sw.js",
            media_type="application/javascript",
            headers={"Service-Worker-Allowed": "/", "Cache-Control": "no-cache"},
        )

    @app.websocket("/ws")
    async def unified_ws(websocket: WebSocket) -> None:
        await hub.connect(websocket)
        try:
            await websocket.send_json({"type": "board_status", "status": bridge.current_status})
            latest = bridge.load_initial_latest_shot()
            if latest is not None:
                await websocket.send_json({"type": "shot", "shot": latest, "initial": True})
            while True:
                # Keep connection open; ignore optional client keepalive pings.
                await websocket.receive_text()
        except WebSocketDisconnect:
            pass
        except Exception:
            pass
        finally:
            await hub.disconnect(websocket)

    @app.get("/api/sessions")
    async def api_sessions() -> dict[str, Any]:
        return {"sessions": shot_store.list_sessions(limit=200)}

    @app.get("/api/shots")
    def api_list_shots(
        limit: int = Query(default=100, ge=1, le=1000),
        session_id: str | None = Query(default=None),
        dataset_tag: str = Query(default=""),
        club: str = Query(default=""),
    ) -> Response:
        parsed_sid, sid_err = _parse_optional_int_query(session_id, "session_id")
        if sid_err is not None:
            return sid_err
        shots, tags, clubs = _load_merged_shots(
            shot_store,
            enricher,
            sidecar,
            limit=limit,
            session_id=parsed_sid,
            dataset_tag=dataset_tag,
            club=club,
        )
        return JSONResponse(
            content={
                "shots": shots,
                "sessions": shot_store.list_sessions(limit=200),
                "dataset_tags": tags,
                "clubs": clubs,
            }
        )

    @app.get("/api/shots/bundle-image/{safe_key}/{cam}")
    async def api_bundle_image(safe_key: str, cam: str) -> Response:
        rendered = enricher.render_bundle_image(safe_key, cam)
        if rendered is None:
            return JSONResponse(status_code=404, content={"ok": False, "error": "IMAGE_NOT_FOUND"})
        data, media_type = rendered
        return Response(
            content=data,
            media_type=media_type,
            headers={"Cache-Control": "private, max-age=300"},
        )

    @app.get("/api/shots/{shot_id}")
    async def api_get_shot(shot_id: int) -> Response:
        row = shot_store.get_shot(shot_id)
        if row is None:
            return JSONResponse(status_code=404, content={"ok": False, "error": "SHOT_NOT_FOUND"})
        enriched = enricher.enrich_shot(row)
        keys = [k for k in (str(enriched["event_key"]) if enriched.get("event_key") else "", str(shot_id)) if k]
        anns = sidecar.get_for_keys(keys)
        apply_annotation(enriched, anns)
        return JSONResponse(content={"shot": enriched})

    @app.put("/api/shots/{key:path}/annotation")
    async def api_put_annotation(key: str, request: Request) -> Response:
        csrf_err = _validate_csrf(request)
        if csrf_err is not None:
            return csrf_err
        try:
            body = await request.json()
        except ValueError:
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_JSON"})
        try:
            saved = sidecar.upsert(key, body)
        except ValueError as exc:
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_ANNOTATION", "message": str(exc)})

        # Keep live latest_shot in sync when annotating the active shot.
        if bridge.latest_shot is not None:
            cur_ek = str(bridge.latest_shot.get("event_key") or "")
            cur_sid = str(bridge.latest_shot.get("shot_id")) if bridge.latest_shot.get("shot_id") is not None else ""
            if saved["shot_key"] in {cur_ek, cur_sid}:
                updated = dict(bridge.latest_shot)
                apply_annotation(updated, {saved["shot_key"]: saved})
                bridge.latest_shot = updated
                await hub.broadcast_json({"type": "shot", "shot": updated})
        return JSONResponse(content={"ok": True, "annotation": saved})

    @app.get("/api/export/csv")
    def api_export_csv(
        session_id: str | None = Query(default=None),
        dataset_tag: str = Query(default=""),
        club: str = Query(default=""),
        search: str = Query(default=""),
    ) -> Response:
        parsed_sid, sid_err = _parse_optional_int_query(session_id, "session_id")
        if sid_err is not None:
            return sid_err
        shots, _, _ = _load_merged_shots(
            shot_store,
            enricher,
            sidecar,
            limit=None,
            session_id=parsed_sid,
            dataset_tag=dataset_tag,
            club=club,
            search=search,
        )
        csv_body = render_shots_csv(shots)
        return Response(
            content=csv_body.encode("utf-8"),
            media_type="text/csv; charset=utf-8",
            headers={"Content-Disposition": 'attachment; filename="pitrac_shots.csv"'},
        )

    @app.get("/api/images/{filename}")
    async def api_legacy_image(filename: str) -> Response:
        img_path = enricher.resolve_legacy_image_path(filename)
        if img_path is None:
            return JSONResponse(status_code=404, content={"ok": False, "error": "IMAGE_NOT_FOUND"})
        return FileResponse(img_path, headers={"Cache-Control": "private, max-age=300"})

    async def _require_control_auth(request: Request) -> tuple[str | None, JSONResponse | None]:
        csrf_err = _validate_csrf(request)
        if csrf_err is not None:
            return None, csrf_err
        token = _extract_operator_token(request)
        if not token:
            return None, JSONResponse(
                status_code=401,
                content={
                    "ok": False,
                    "error": "OPERATOR_TOKEN_REQUIRED",
                    "message": "Client must provide X-PiTrac-Token header.",
                },
            )
        return token, None

    @app.post("/api/control/lm/{action}")
    async def api_control_lm(action: str, request: Request) -> Response:
        if action not in ("start", "stop"):
            return JSONResponse(status_code=404, content={"ok": False, "error": "INVALID_ACTION"})
        token, err = await _require_control_auth(request)
        if err is not None:
            return err
        try:
            if not isinstance(await request.json(), dict):
                return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
        except ValueError:
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_JSON"})
        status_code, data = await bridge.proxy_control(f"/api/pitrac/{action}", client_token=token or "")
        return JSONResponse(status_code=status_code, content=data)

    @app.post("/api/control/play-mode")
    async def api_control_play_mode(request: Request) -> Response:
        token, err = await _require_control_auth(request)
        if err is not None:
            return err
        try:
            body = await request.json()
        except ValueError:
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_JSON"})
        if not isinstance(body, dict):
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
        raw_pm = body.get("play_mode")
        if not isinstance(raw_pm, str) or raw_pm.strip().lower() not in _VALID_PLAY_MODES:
            return JSONResponse(
                status_code=400,
                content={"ok": False, "error": "INVALID_PLAY_MODE", "message": "play_mode must be auto, full_swing, or putt"},
            )
        status_code, data = await bridge.proxy_control(
            "/api/v2/board/play-mode",
            client_token=token or "",
            payload={"play_mode": raw_pm.strip().lower()},
        )
        return JSONResponse(status_code=status_code, content=data)

    @app.post("/api/control/exposure-mode")
    async def api_control_exposure_mode(request: Request) -> Response:
        token, err = await _require_control_auth(request)
        if err is not None:
            return err
        try:
            body = await request.json()
        except ValueError:
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_JSON"})
        if not isinstance(body, dict):
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
        raw_exp = body.get("exposure_mode")
        if not isinstance(raw_exp, str) or raw_exp.strip().lower() not in _VALID_EXPOSURE_MODES:
            return JSONResponse(
                status_code=400,
                content={"ok": False, "error": "INVALID_EXPOSURE_MODE", "message": "exposure_mode must be indoor or outdoor"},
            )
        payload: dict[str, Any] = {"exposure_mode": raw_exp.strip().lower()}
        if "outdoor_hold_us" in body and body["outdoor_hold_us"] is not None:
            raw_hold = body["outdoor_hold_us"]
            if isinstance(raw_hold, bool) or not isinstance(raw_hold, int) or not (110 <= raw_hold <= 500):
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "error": "INVALID_OUTDOOR_HOLD_US", "message": "outdoor_hold_us must be int in [110, 500]"},
                )
            payload["outdoor_hold_us"] = raw_hold
        else:
            payload["outdoor_hold_us"] = 120
        status_code, data = await bridge.proxy_control(
            "/api/v2/board/exposure-mode",
            client_token=token or "",
            payload=payload,
        )
        return JSONResponse(status_code=status_code, content=data)

    @app.post("/api/control/live-arm")
    async def api_control_live_arm(request: Request) -> Response:
        token, err = await _require_control_auth(request)
        if err is not None:
            return err
        try:
            body = await request.json()
        except ValueError:
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_JSON"})
        if not isinstance(body, dict):
            return JSONResponse(status_code=400, content={"ok": False, "error": "INVALID_BODY"})
        if body.get("confirm_live_cal") is not True or body.get("confirm_continuous_live") is not True:
            return JSONResponse(
                status_code=400,
                content={
                    "ok": False,
                    "error": "CONFIRMATION_REQUIRED",
                    "message": "confirm_live_cal=true and confirm_continuous_live=true required",
                },
            )
        raw_force = body.get("force_recalibrate", False)
        if type(raw_force) is not bool:
            return JSONResponse(
                status_code=400,
                content={
                    "ok": False,
                    "error": "INVALID_FORCE_RECALIBRATE",
                    "message": "force_recalibrate must be a boolean",
                },
            )
        status_code, data = await bridge.proxy_control(
            "/api/v2/board/live-session/arm",
            client_token=token or "",
            payload={
                "confirm_live_cal": True,
                "confirm_continuous_live": True,
                "force_recalibrate": raw_force,
            },
            timeout_sec=65.0,
            trigger_refresh=False,
        )
        # Even a 502/503 can follow a service stop, sweep or failed disarm.
        if status_code not in (401, 403) and data.get("error") != "CONTROL_REQUIRES_LOOPBACK":
            try:
                await bridge.poll_once()
            except Exception:
                pass
        if status_code == 200 and data.get("ok") is True:
            inner = data.get("data") if isinstance(data.get("data"), dict) else data
            return JSONResponse(
                status_code=200,
                content={
                    "ok": True,
                    "cal_reused": inner.get("cal_reused") is True,
                    "warm_rearm": inner.get("warm_rearm") is True,
                    "target_a": inner.get("target_a"),
                    "effective_fps": inner.get("effective_fps"),
                    "lm_started": inner.get("lm_started") is True,
                },
            )
        return JSONResponse(status_code=status_code, content=data)

    return app


app = create_app()
