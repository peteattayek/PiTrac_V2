<!-- SPDX-FileCopyrightText: 2026 PiTrac contributors -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# PiTrac V2 WebUI (`:8081` Side-by-Side PWA)

Standalone clean-room (`AGPL-3.0-or-later`) FastAPI + offline PWA providing **Live Hitting**,
**`R6` Outdoor High-Contrast Range Mode**, **3D RK4 Ballistic Flight**, **Shot History**,
**`meta.json` Telemetry Enrichment**, **Sidecar Club/Note/`1E` Ref LM Annotations**, and
**Formula-Safe CSV Export** alongside the untouched legacy `:8080` server
(`Software/pitrac-rpi5/Software/web-server/`).

## Design & Security Invariants

- **Zero edits to `:8080`:** Guided ChArUco, calibration settings and OTA stay on Bench.
  **Cal & Arm LIVE** on `:8081` asks `:8080` to run the guarded continuous session using
  its saved settings. Even a warm re-arm can fall back to a full staircase. **Stop LM &
  Disarm** also requests cancellation during a sweep; verify LIVE OFF on Bench after
  a stop, timeout or disconnect. The calibration pill is not proof of hardware readiness.
- **Strictly read-only `pitrac.db`:** Opened via SQLite URI `file:<path>?mode=ro` (WAL-safe,
  `PRAGMA query_only = ON`). Per-shot `club`, `note`, and `1E` reference LM readings live in
  the standalone WAL database `PITRAC_WEBUI_SIDECAR_DB` (`/var/lib/pitrac/webui_notes.db`).
- **Zero disk token reads:** This app never reads `/etc/pitrac/operator.token` from disk or
  touches AF_UNIX sockets. Hardware control mutations (`/api/control/*`) require same-origin
  `Origin`/`Referer` + `Content-Type: application/json` + client-supplied `X-PiTrac-Token`
  (stored in browser `sessionStorage`). Controls require the loopback default
  `http://127.0.0.1:8080`; an alternate feed URL disables forwarding control credentials.
  A refused command or unverified stop is an error even if `:8080` replies HTTP 200.
- **Single unified `/ws`:** Server-side bridge subscribes to `ws://<legacy>/ws` and polls
  `:8080` status every `2.0 s`, broadcasting diffs only — zero HTTP polling timers in the browser.
- **Zero external CDNs:** 100% local CSS, SVG, and pure-JS RK4 aerodynamics for offline use.

## Reading the measurements

- History and CSV preserve SQLite `shots.created_at` verbatim, not the archive's
  `captured_utc`. The legacy server may supply a timezone-naive admission timestamp;
  do not treat that as independently verified sensor UTC.
- The `v1.87` archive supplies detector **configuration**, not necessarily the winning
  detector. Its timings are logged, not serialized. The reader uses per-shot timing
  fields when present and leaves missing values blank. Exposure uses explicit mode
  or the recorded multi-frame shutter holds, never the current board setting.
- Unknown rifle spin is not zero. A 3D total needs a reported total or all three
  components. When unavailable, History detail labels the magnitude of valid back
  and side spin **rpm (2D)**. Airborne RK4 estimates require valid speed, launch angles and spin.
  CSV `carry_yd` is the stored measurement, not a browser estimate.
- History displays the latest 250 matches; search narrows the displayed rows.
  CSV applies the filters and search to the full history.

## Environment Variables (Pi Defaults)

| Variable | Default | Purpose |
| :--- | :--- | :--- |
| `PITRAC_WEBUI_HOST` | `0.0.0.0` | Bind address |
| `PITRAC_WEBUI_PORT` | `8081` | Listen port (side-by-side with `:8080`) |
| `PITRAC_LEGACY_URL` | `http://127.0.0.1:8080` | Legacy `pitrac-web` base URL |
| `PITRAC_DB_PATH` | `/var/lib/pitrac/pitrac.db` | Read-only SQLite shot database |
| `PITRAC_SHOTS_DIR` | `/var/lib/pitrac/shots` | Archived shot bundles (`meta.json`, `.pgm`) |
| `PITRAC_IMAGES_DIR` | `/var/lib/pitrac/images` | Shot History JPEG images |
| `PITRAC_WEBUI_SIDECAR_DB` | `/var/lib/pitrac/webui_notes.db` | Owned WAL DB for club/note/`1E` ref LM |

## Running Locally (Development)

```bash
cd Software/webui
pip install -r requirements.txt
uvicorn app:app --host 127.0.0.1 --port 8081
```

## Running Side-by-Side on `pitrac2`

```bash
cd /path/to/PiTrac_V2/Software/webui
PITRAC_WEBUI_HOST=0.0.0.0 \
PITRAC_WEBUI_PORT=8081 \
PITRAC_LEGACY_URL=http://127.0.0.1:8080 \
uvicorn app:app --host 0.0.0.0 --port 8081
```

Open `http://<pi-host>:8081/` for Live Hitting & `R6` Outdoor Range, `http://<pi-host>:8081/history`
for History & CSV Export, or click **Bench (:8080)** for Calibration and OTA.
The local UI does not need internet access. Service-worker shell caching requires HTTPS
or a browser-local loopback origin; plain HTTP over LAN does not provide it. Live data,
history queries and mutations require connectivity to the Pi.

## Running Offline Tests

```bash
# Backend API, read-only SQLite, enrichment, path-traversal, CSV, WS, and proxy header tests
pytest Software/webui/tests/test_webui_backend.py

# Optional offline DOM checks with Playwright >= 1.48 and its Chromium browser installed
pytest Software/webui/tests/test_webui_browser.py

# Pure-JS 3D RK4 ballistic flight model tests
node --test Software/webui/tests/test_rk4_ballistics.test.js
```
