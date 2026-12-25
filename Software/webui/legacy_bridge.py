# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Unified WebSocket hub, upstream :8080 bridge, 2s diff-only status poller, and secure control proxy."""

from __future__ import annotations

import asyncio
import json
import logging
import math
from typing import Any

import httpx
from fastapi import WebSocket

try:
    import websockets  # type: ignore[import-untyped]
except ImportError:
    websockets = None

try:
    import aiohttp  # type: ignore[import-untyped]
except ImportError:
    aiohttp = None

try:
    from .config import Settings, read_active_dataset
    from .db_reader import ReadOnlyShotStore
    from .enrichment import BundleEnricher
    from .sidecar_db import SidecarNotesDB, apply_annotation
except ImportError:
    from config import Settings, read_active_dataset
    from db_reader import ReadOnlyShotStore
    from enrichment import BundleEnricher
    from sidecar_db import SidecarNotesDB, apply_annotation

logger = logging.getLogger("pitrac.webui.bridge")


def _finite_float(val: Any) -> float | None:
    if val is None or isinstance(val, bool):
        return None
    try:
        f = float(val)
    except (TypeError, ValueError):
        return None
    return f if math.isfinite(f) else None


def _finite_int(val: Any) -> int | None:
    if val is None or isinstance(val, bool):
        return None
    if isinstance(val, int):
        return val
    f = _finite_float(val)
    return int(round(f)) if f is not None else None


class WebSocketHub:
    """Tracks connected :8081/ws clients and fans out JSON events safely."""

    def __init__(self) -> None:
        self._clients: set[WebSocket] = set()
        self._lock = asyncio.Lock()

    async def connect(self, ws: WebSocket) -> None:
        await ws.accept()
        async with self._lock:
            self._clients.add(ws)

    async def disconnect(self, ws: WebSocket) -> None:
        async with self._lock:
            self._clients.discard(ws)

    @property
    def client_count(self) -> int:
        return len(self._clients)

    async def broadcast_json(self, message: dict[str, Any]) -> None:
        async with self._lock:
            targets = list(self._clients)
        if not targets:
            return
        dead: list[WebSocket] = []
        for ws in targets:
            try:
                await ws.send_json(message)
            except Exception:
                dead.append(ws)
        if dead:
            async with self._lock:
                for ws in dead:
                    self._clients.discard(ws)


def normalize_legacy_ws_shot(raw: dict[str, Any]) -> dict[str, Any]:
    """Convert flat :8080/ws ShotData payload into our normalized shot dictionary."""
    raw_mv = raw.get("metric_validity")
    mv = raw_mv if isinstance(raw_mv, dict) else {}
    speed_valid = bool(mv.get("speed", True))
    vla_valid = bool(mv.get("vla", True))
    hla_valid = bool(mv.get("hla", True))
    spin_valid = bool(mv.get("spin", True))

    raw_images = raw.get("images")
    images = [str(item) for item in raw_images if item] if isinstance(raw_images, list) else []

    carry_raw = _finite_float(raw.get("carry"))
    carry_yd = carry_raw if (carry_raw is not None and carry_raw > 0.0) else None

    return {
        "shot_id": _finite_int(raw.get("shot_id")),
        "session_id": raw.get("session_id"),
        "created_at": str(raw.get("timestamp") or raw.get("captured_utc") or ""),
        "result_type": str(raw.get("result_type") or "Hit"),
        "message": str(raw.get("message") or ""),
        "event_key": str(raw["event_key"]) if raw.get("event_key") else None,
        "trigger_kind": str(raw.get("trigger_kind") or "DETECTED"),
        "strobe_mode": str(raw.get("strobe_mode") or "LIVE"),
        "reconstruction_mode": str(raw.get("reconstruction_mode") or "LEGACY"),
        "trajectory_model": str(raw.get("trajectory_model") or ""),
        "publish_eligible": bool(raw.get("publish_eligible", True)),
        "speed_mph": _finite_float(raw.get("speed")) if speed_valid else None,
        "carry_yd": carry_yd,
        "vla_deg": _finite_float(raw.get("launch_angle")) if vla_valid else None,
        "hla_deg": _finite_float(raw.get("side_angle")) if hla_valid else None,
        "back_spin": _finite_int(raw.get("back_spin")) if spin_valid else None,
        "side_spin": _finite_int(raw.get("side_spin")) if spin_valid else None,
        "total_spin": _finite_float(raw.get("total_spin")) if spin_valid else None,
        "rifle_spin": _finite_int(raw.get("rifle_spin")) if spin_valid else None,
        "spin_source": str(raw.get("spin_source") or ""),
        "metric_validity": {
            "speed": speed_valid,
            "vla": vla_valid,
            "hla": hla_valid,
            "spin": spin_valid,
        },
        "images": images,
    }


def _build_merged_status(
    *,
    legacy_reachable: bool,
    upstream_ws_connected: bool,
    board_data: dict[str, Any] | None,
    lm_data: dict[str, Any] | None,
    ready_state: str,
    ready_message: str,
    dataset_tag: str,
    dataset_dir: str,
) -> dict[str, Any]:
    bd = board_data if isinstance(board_data, dict) else {}
    lm = lm_data if isinstance(lm_data, dict) else {}
    caps = bd.get("capabilities") if isinstance(bd.get("capabilities"), dict) else {}
    gates = bd.get("gates") if isinstance(bd.get("gates"), dict) else {}

    fw_version = str(caps.get("fw_version_str") or bd.get("fw_version_str") or "")
    fault_val = bd.get("fault")
    if isinstance(fault_val, dict):
        fault_code = _finite_int(fault_val.get("code"))
        fault_name = str(fault_val.get("name") or "")
    else:
        fault_code = _finite_int(bd.get("fault_code"))
        fault_name = str(bd.get("fault_name") or fault_val or "")

    fresh = bd.get("reachable") is True and bd.get("stale") is False
    running = lm.get("is_running") if isinstance(lm.get("is_running"), bool) else None
    ready_known = fresh and fault_code == 0 and running and upstream_ws_connected

    raw_cal = bd.get("strobe_cal") if fresh else None
    if isinstance(raw_cal, dict):
        raw_target_a = raw_cal.get("target_a")
        if raw_target_a is None:
            raw_target_a = raw_cal.get("cal_target_a")
        strobe_cal: dict[str, Any] | None = {
            "valid": raw_cal.get("valid") is True,
            "confirm_ok": raw_cal.get("confirm_ok") is True,
            "live_armed": raw_cal.get("live_armed") if isinstance(raw_cal.get("live_armed"), bool) else None,
            "ready_for_live_shot": raw_cal.get("ready_for_live_shot") is True,
            "target_a": _finite_float(raw_target_a),
            "confirm_mean_a": _finite_float(raw_cal.get("confirm_mean_a")),
            "level": _finite_int(raw_cal.get("level")),
            "boot_session_id": _finite_int(raw_cal.get("boot_session_id")),
        }
    else:
        strobe_cal = None

    return {
        "legacy_reachable": bool(legacy_reachable),
        "upstream_ws_connected": bool(upstream_ws_connected),
        "board_reachable": bool(bd.get("reachable", False)),
        "stale": bool(bd.get("stale", True)),
        "fw_version": fw_version,
        "power_state": str(bd.get("power_state") or "UNKNOWN"),
        "fault_code": fault_code if fresh else None,
        "fault_name": fault_name,
        "sleep_state": str(bd.get("sleep_state") or "") if fresh else "",
        "wake_needs_live_rearm": bool(bd.get("wake_needs_live_rearm", False)),
        "play_mode": str(bd.get("play_mode") or ""),
        "effective_mode": str(bd.get("effective_mode") or bd.get("play_mode") or ""),
        "sim_club": bd.get("sim_club"),
        "exposure_mode": str(bd.get("exposure_mode") or "") if fresh else "",
        "outdoor_hold_us": _finite_int(bd.get("outdoor_hold_us")),
        "supports_outdoor_shutter": bool(bd.get("supports_outdoor_shutter", False)),
        "live_trigger_mode": str(bd.get("live_trigger_mode") or ""),
        "strobe_cal": strobe_cal,
        "lm_running": running,
        "lm_pid": _finite_int(lm.get("pid")),
        "ready_state": ready_state if ready_known else "",
        "ready_message": ready_message if ready_known else "",
        "dataset_tag": dataset_tag,
        "dataset_dir": dataset_dir,
        "gates": {
            "can_arm_dry": bool(gates.get("can_arm_dry", False)),
            "can_arm_live": bool(gates.get("can_arm_live", False)),
            "reconcile_required": bool(gates.get("reconcile_required", False)),
        },
    }


class LegacyBridge:
    """Bridges :8080 WS + status polling into unified :8081/ws and proxies operator controls."""

    def __init__(
        self,
        settings: Settings,
        shot_store: ReadOnlyShotStore,
        enricher: BundleEnricher,
        sidecar: SidecarNotesDB,
        hub: WebSocketHub,
        *,
        http_client: httpx.AsyncClient | None = None,
    ) -> None:
        self.settings = settings
        self.shot_store = shot_store
        self.enricher = enricher
        self.sidecar = sidecar
        self.hub = hub
        self._external_client = http_client is not None
        self._http_client = http_client or httpx.AsyncClient(timeout=httpx.Timeout(3.0, connect=2.0), trust_env=False)
        self._tasks: list[asyncio.Task[Any]] = []
        self._meta_task: asyncio.Task[None] | None = None
        self._stop_event = asyncio.Event()

        self._upstream_ws_connected = False
        self._last_board_data: dict[str, Any] | None = None
        self._last_lm_data: dict[str, Any] | None = None
        self._legacy_reachable = False
        self._poll_seq = 0
        self._published_poll_seq = 0
        self._ready_state = "Waiting for ball..."
        self._ready_message = ""
        tag, ddir = read_active_dataset(settings.dataset_conf_path, settings.shots_dir)
        self._board_status = _build_merged_status(
            legacy_reachable=False,
            upstream_ws_connected=False,
            board_data=None,
            lm_data=None,
            ready_state=self._ready_state,
            ready_message=self._ready_message,
            dataset_tag=tag,
            dataset_dir=ddir,
        )
        self._last_broadcast_key: str = ""
        self.latest_shot: dict[str, Any] | None = None

    @property
    def current_status(self) -> dict[str, Any]:
        return dict(self._board_status)

    def load_initial_latest_shot(self) -> dict[str, Any] | None:
        if self.latest_shot is not None:
            return self.latest_shot
        row = self.shot_store.get_latest_shot()
        if row is None:
            return None
        enriched = self._decorate_shot(row)
        self.latest_shot = enriched
        return enriched

    def _decorate_shot(self, shot: dict[str, Any]) -> dict[str, Any]:
        enriched = self.enricher.enrich_shot(shot)
        keys = [k for k in (str(enriched["event_key"]) if enriched.get("event_key") else "", str(enriched["shot_id"]) if enriched.get("shot_id") is not None else "") if k]
        anns = self.sidecar.get_for_keys(keys)
        return apply_annotation(enriched, anns)

    async def start(self) -> None:
        self._stop_event.clear()
        self.load_initial_latest_shot()
        if not self.settings.enable_background_bridge:
            return
        self._tasks = [
            asyncio.create_task(self._poll_loop(), name="webui-status-poller"),
            asyncio.create_task(self._upstream_ws_loop(), name="webui-upstream-ws"),
        ]

    async def stop(self) -> None:
        self._stop_event.set()
        if self._meta_task is not None:
            self._tasks.append(self._meta_task)
            self._meta_task = None
        for task in self._tasks:
            task.cancel()
        if self._tasks:
            await asyncio.gather(*self._tasks, return_exceptions=True)
        self._tasks.clear()
        if not self._external_client:
            await self._http_client.aclose()

    async def _publish_status_if_changed(self) -> bool:
        tag, ddir = read_active_dataset(self.settings.dataset_conf_path, self.settings.shots_dir)
        merged = _build_merged_status(
            legacy_reachable=self._legacy_reachable,
            upstream_ws_connected=self._upstream_ws_connected,
            board_data=self._last_board_data,
            lm_data=self._last_lm_data,
            ready_state=self._ready_state,
            ready_message=self._ready_message,
            dataset_tag=tag,
            dataset_dir=ddir,
        )
        diff_key = json.dumps(merged, sort_keys=True, separators=(",", ":"))
        self._board_status = merged
        if diff_key != self._last_broadcast_key:
            self._last_broadcast_key = diff_key
            await self.hub.broadcast_json({"type": "board_status", "status": merged})
            return True
        return False

    async def poll_once(self) -> dict[str, Any]:
        """Poll :8080 board & LM status once and broadcast only if meaningfully changed."""
        self._poll_seq += 1
        seq = self._poll_seq
        board_data: dict[str, Any] | None = None
        lm_data: dict[str, Any] | None = None
        any_ok = False

        try:
            b_resp = await self._http_client.get(f"{self.settings.legacy_url}/api/v2/board/status")
            if b_resp.status_code == 200:
                payload = b_resp.json()
                if isinstance(payload, dict):
                    board_data = payload
                    any_ok = True
        except Exception:
            pass

        try:
            l_resp = await self._http_client.get(f"{self.settings.legacy_url}/api/pitrac/status")
            if l_resp.status_code == 200:
                payload = l_resp.json()
                if isinstance(payload, dict):
                    lm_data = payload
                    any_ok = True
        except Exception:
            pass

        # A slow background poll must not undo a newer post-control refresh.
        if seq < self._published_poll_seq:
            return self.current_status
        self._published_poll_seq = seq
        self._legacy_reachable = any_ok
        self._last_board_data = board_data
        self._last_lm_data = lm_data
        if not lm_data or lm_data.get("is_running") is not True:
            self._ready_state = self._ready_message = ""
        await self._publish_status_if_changed()
        return self.current_status

    async def _poll_loop(self) -> None:
        while not self._stop_event.is_set():
            try:
                await self.poll_once()
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                logger.debug("Status poll error: %s", exc)
            try:
                await asyncio.wait_for(
                    self._stop_event.wait(),
                    timeout=self.settings.status_poll_interval_s,
                )
            except asyncio.TimeoutError:
                continue

    async def _delayed_meta_recheck(self, event_key: str) -> None:
        """JPEGs and multi-frame RAW bundles are written after publish, sometimes seconds later."""
        for delay in (0.35, 1.0, 2.0, 4.0, 8.0):
            await asyncio.sleep(delay)
            shot = self.latest_shot
            if self._stop_event.is_set() or not shot or shot.get("event_key") != event_key:
                return
            refreshed = self._decorate_shot(shot)
            if refreshed != shot:
                self.latest_shot = refreshed
                await self.hub.broadcast_json({"type": "shot", "shot": refreshed})
            if refreshed.get("dataset_tag"):
                return

    def _schedule_meta_recheck(self, shot: dict[str, Any]) -> None:
        if self._meta_task is not None:
            self._meta_task.cancel()
        if shot.get("event_key") and not shot.get("dataset_tag") and self.settings.enable_background_bridge:
            self._meta_task = asyncio.create_task(self._delayed_meta_recheck(shot["event_key"]))

    async def _on_upstream_connect(self) -> None:
        self._upstream_ws_connected = True
        await self._publish_status_if_changed()
        # The upstream handshake returns its most recent *message*, which can be
        # a readiness update. Recover a hit missed during downtime from the DB.
        row = self.shot_store.get_latest_shot()
        if row and (not self.latest_shot or row["shot_id"] != self.latest_shot.get("shot_id")):
            self.latest_shot = self._decorate_shot(row)
            await self.hub.broadcast_json({"type": "shot", "shot": self.latest_shot, "initial": True})
        if self.latest_shot:
            self._schedule_meta_recheck(self.latest_shot)

    async def handle_upstream_message(self, raw_msg: dict[str, Any]) -> None:
        """Process one decoded JSON message from :8080/ws and fan out structured events."""
        if not isinstance(raw_msg, dict):
            return

        if raw_msg.get("type") == "image_ready" and isinstance(raw_msg.get("filename"), str):
            filename = raw_msg["filename"].strip()
            if filename:
                await self.hub.broadcast_json({"type": "image_ready", "filename": filename})
                # The sender only supplies a filename, not a shot ID. The original
                # Hit lists all planned frames. Never assign a late frame to a new hit.
                if self.latest_shot and filename in self.latest_shot.get("images", []):
                    decorated = self._decorate_shot(self.latest_shot)
                    if decorated != self.latest_shot:
                        self.latest_shot = decorated
                        await self.hub.broadcast_json({"type": "shot", "shot": decorated})
            return

        result_type = raw_msg.get("result_type")
        if result_type == "Hit":
            self._ready_state = self._ready_message = ""
            await self._publish_status_if_changed()
            normalized = normalize_legacy_ws_shot(raw_msg)
            decorated = self._decorate_shot(normalized)
            self.latest_shot = decorated
            await self.hub.broadcast_json({"type": "shot", "shot": decorated})
            self._schedule_meta_recheck(decorated)
            return

        if isinstance(result_type, str) and result_type.strip():
            self._ready_state = result_type.strip()
            self._ready_message = str(raw_msg.get("message") or "")
            await self._publish_status_if_changed()

    async def _connect_and_consume_ws(self) -> None:
        ws_url = self.settings.legacy_ws_url
        if websockets is not None:
            async with websockets.connect(ws_url, open_timeout=3.0, close_timeout=2.0) as sock:
                await self._on_upstream_connect()
                async for raw_text in sock:
                    if self._stop_event.is_set():
                        break
                    try:
                        decoded = json.loads(raw_text)
                    except ValueError:
                        continue
                    if isinstance(decoded, dict):
                        await self.handle_upstream_message(decoded)
            return

        if aiohttp is not None:
            timeout = aiohttp.ClientTimeout(total=None, sock_connect=3.0)
            async with aiohttp.ClientSession(timeout=timeout) as session:
                async with session.ws_connect(ws_url) as sock:
                    await self._on_upstream_connect()
                    async for msg in sock:
                        if self._stop_event.is_set():
                            break
                        if msg.type == aiohttp.WSMsgType.TEXT:
                            try:
                                decoded = json.loads(msg.data)
                            except ValueError:
                                continue
                            if isinstance(decoded, dict):
                                await self.handle_upstream_message(decoded)
                        elif msg.type in (aiohttp.WSMsgType.CLOSED, aiohttp.WSMsgType.ERROR):
                            break
            return

        logger.warning("Neither websockets nor aiohttp is installed; upstream WS disabled")
        await self._stop_event.wait()

    async def _upstream_ws_loop(self) -> None:
        backoff = 1.0
        while not self._stop_event.is_set():
            try:
                await self._connect_and_consume_ws()
                backoff = 1.0
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                logger.debug("Upstream :8080/ws disconnected: %s", exc)
            finally:
                if self._upstream_ws_connected:
                    self._upstream_ws_connected = False
                    self._ready_state = self._ready_message = ""
                    try:
                        await self._publish_status_if_changed()
                    except Exception:
                        pass
            try:
                await asyncio.wait_for(self._stop_event.wait(), timeout=backoff)
            except asyncio.TimeoutError:
                backoff = min(10.0, backoff * 2.0)

    async def proxy_control(
        self,
        upstream_path: str,
        *,
        client_token: str,
        payload: dict[str, Any] | None = None,
        timeout_sec: float = 20.0,
        trigger_refresh: bool = True,
    ) -> tuple[int, dict[str, Any]]:
        """Forward a validated control POST to :8080 with client X-PiTrac-Token and loopback Origin."""
        if self.settings.legacy_url != "http://127.0.0.1:8080":
            return 503, {"ok": False, "error": "CONTROL_REQUIRES_LOOPBACK"}
        headers = {
            "X-PiTrac-Token": client_token,
            "Content-Type": "application/json",
            "Origin": self.settings.legacy_origin,
        }
        url = f"{self.settings.legacy_url}{upstream_path}"
        body = payload if payload is not None else {}
        try:
            # :8080 can wait up to 15 s on service control or 45+ s on live strobe cal & arm.
            resp = await self._http_client.post(url, headers=headers, json=body, timeout=float(timeout_sec))
        except httpx.HTTPError:
            return 502, {
                "ok": False,
                "error": "LEGACY_UNREACHABLE",
                "message": "Control result unknown. Check Bench (:8080) before proceeding.",
            }

        try:
            data = resp.json()
        except ValueError:
            data = None
        if not isinstance(data, dict):
            return 502, {"ok": False, "error": "INVALID_CONTROL_RESPONSE"}

        if 200 <= resp.status_code < 300:
            # Legacy service refusals (including an unverified disarm) can be HTTP 200.
            if trigger_refresh and self.settings.enable_background_bridge:
                asyncio.create_task(self.poll_once())
            accepted = data.get("ok") is True or data.get("status") in ("started", "stopped", "already_running")
            if (not accepted or data.get("ok") is False or data.get("disarmed") is False
                    or data.get("status") in ("error", "failed")):
                return 409, {**data, "ok": False}
        return resp.status_code, data
