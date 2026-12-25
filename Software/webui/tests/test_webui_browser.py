# SPDX-FileCopyrightText: 2026 PiTrac contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Offline Chromium checks. Load the real PWA files; intercept all HTTP and WS traffic."""

import json
from pathlib import Path
from urllib.parse import urlsplit

import pytest

pw = pytest.importorskip("playwright.sync_api")
ROOT = Path(__file__).resolve().parents[1]
ORIGIN = "http://webui.test"
CAL = {"valid": True, "confirm_ok": True, "live_armed": True, "ready_for_live_shot": True,
       "target_a": 5.0, "confirm_mean_a": 5.02, "boot_session_id": 14}


@pytest.fixture(scope="module")
def browser():
    with pw.sync_playwright() as p:
        if not Path(p.chromium.executable_path).is_file():
            pytest.skip("Playwright Chromium not installed")
        with p.chromium.launch() as chromium:
            yield chromium


@pytest.fixture
def page(browser):
    def local(route):
        path = urlsplit(route.request.url).path
        if path in ("/", "/history"):
            route.fulfill(path=ROOT / "templates" / ("live.html" if path == "/" else "history.html"))
        elif path.startswith("/static/"):
            route.fulfill(path=ROOT / path[1:])
        else:
            route.abort()

    with browser.new_context(service_workers="block") as context:
        tab = context.new_page()
        tab.set_default_timeout(3000)
        tab.route("**/*", local)
        errors = []
        tab.on("pageerror", lambda exc: errors.append(str(exc)))
        yield tab
        assert not errors


@pytest.fixture
def live(page):
    sockets, pending = [], []
    page.route_web_socket("**/ws", lambda socket: sockets.append(socket))
    page.route("**/api/control/**", lambda route: pending.append(route))
    page.add_init_script("sessionStorage.pitrac_webui_operator_token = 'test'")
    page.goto(ORIGIN)
    pw.expect(page.locator("#txt-ws")).to_have_text("WS Connected")

    def status(**fields):
        state = {"board_reachable": True, "stale": False, "power_state": "RUNNING",
                 "lm_running": False, "fault_code": 0, **fields}
        sockets[0].send(json.dumps({"type": "board_status", "status": state}))

    status()
    pw.expect(page.locator("#btn-lm-toggle")).to_have_text("Cal & Arm LIVE")
    return status, pending


def test_live_confirmation_tracks_board_and_stop_remains_available(page, live):
    status, pending = live
    primary = page.locator("#btn-lm-toggle")
    primary.click()
    assert page.is_hidden("#live-arm-force-wrap")
    assert "eyes away" in page.inner_text("#live-arm-modal")
    status(lm_running=True)
    pw.expect(primary).to_have_text("Stop LM & Disarm")
    assert page.is_hidden("#live-arm-modal") and not pending

    status(strobe_cal={**CAL, "ready_for_live_shot": False})
    pw.expect(page.locator("#pill-strobe-cal")).to_have_text("Cal 5.02A (Armed, not ready)")
    status(strobe_cal=CAL)
    pw.expect(primary).to_have_text("Start LM")
    page.click("#btn-recal-arm")
    assert page.is_checked("#live-arm-force")
    with page.expect_request("**/api/control/live-arm"):
        page.click("#btn-live-arm-confirm")
    status(stale=True)
    status(lm_running=True, strobe_cal=CAL)
    pw.expect(page.locator("#pill-strobe-cal")).to_have_text("Strobe: calibrating")
    assert primary.is_disabled() and primary.locator(".spinner").is_visible()
    assert page.is_hidden("#btn-recal-arm")
    with page.expect_request("**/api/control/lm/stop"):
        page.click("#btn-live-stop")
    pw.expect(page.locator("#btn-live-stop")).to_be_disabled()
    arm, stop = pending
    assert arm.request.post_data_json == {
        "confirm_continuous_live": True, "confirm_live_cal": True, "force_recalibrate": True,
    }
    assert arm.request.headers["x-pitrac-token"] == "test"
    arm.fulfill(json={"ok": True, "lm_started": True})
    pw.expect(primary).to_have_text("Stopping…")
    assert "LIVE Armed" not in page.inner_text("#toast")
    status(strobe_cal={**CAL, "live_armed": False, "ready_for_live_shot": False})
    stop.fulfill(json={"status": "stopped"})
    pw.expect(page.locator("#pill-strobe-cal")).to_have_text("Cal 5.02A (Disarmed)")
    pw.expect(primary).to_have_text("Cal & Arm LIVE")


@pytest.mark.parametrize("code,body", [
    (502, {"error": "DISARM_UNVERIFIED"}),
    (500, {"error": "LM_START_FAILED", "disarmed": False}),
])
def test_unverified_off_sticks_until_stop(page, live, code, body):
    status, _ = live
    page.route("**/api/control/live-arm", lambda r: r.fulfill(status=code, json={"ok": False, **body}))
    page.route("**/api/control/play-mode", lambda r: r.fulfill(json={"ok": True}))
    page.route("**/api/control/lm/stop", lambda r: r.fulfill(json={"status": "stopped"}))
    page.click("#btn-lm-toggle")
    page.click("#btn-live-arm-confirm")
    alert = page.locator("#control-error")
    pw.expect(alert).to_contain_text("Disarm unverified")
    status(strobe_cal=CAL)
    page.click("[data-play-mode=auto]")
    pw.expect(page.locator("#toast")).to_have_text("Command accepted")
    assert alert.is_visible() and page.is_hidden("#btn-recal-arm")
    pw.expect(page.locator("#btn-lm-toggle")).to_have_text("Stop LM & Disarm")
    page.click("#btn-lm-toggle")
    pw.expect(alert).to_be_hidden()


def test_success_before_ws_refresh_keeps_stop_available(page, live):
    status, _ = live
    page.route("**/api/control/live-arm", lambda r: r.fulfill(json={
        "ok": True, "lm_started": True, "warm_rearm": True, "target_a": 5, "effective_fps": 119.8,
    }))
    page.click("#btn-lm-toggle")
    page.click("#btn-live-arm-confirm")
    pw.expect(page.locator("#toast")).to_contain_text("Warm re-armed (5.0A · 119.8 fps)")
    primary = page.locator("#btn-lm-toggle")
    pw.expect(primary).to_have_text("Stop LM & Disarm")
    status(lm_running=True, strobe_cal=CAL)
    pw.expect(page.locator("#pill-strobe-cal")).to_have_text("Cal 5.02A ✓")
    status(stale=True, lm_running=None)
    pw.expect(page.locator("#pill-strobe-cal")).to_have_text("Strobe: —")
    pw.expect(primary).to_have_text("Stop LM & Disarm")
    assert primary.is_enabled()


def test_history_measurements_and_missing_data(page):
    shot = {"shot_id": 7, "speed_mph": 135, "vla_deg": 12, "hla_deg": -2.3, "back_spin": 3000,
            "side_spin": -4000, "total_spin": None, "rifle_spin": None, "spin_source": "ZERO_ML_RELIEF_STEREO",
            "detect_ms": 0, "spin_ms": 22.5, "matched_3d": 0, "note": "wedge"}
    shots = [shot, {**shot, "total_spin": 5100, "rifle_spin": -1005, "hla_deg": 2.3, "side_spin": 4000},
             {**shot, "metric_validity": {"spin": False}}, {**shot, "side_spin": None}]
    page.route("**/api/shots?*", lambda r: r.fulfill(json={"shots": shots}))
    page.goto(ORIGIN + "/history")
    rows = page.locator("#shots-tbody tr")
    pw.expect(rows).to_have_count(4)
    text = page.text_content
    for i in range(4):
        if i == 1:
            page.click("#btn-r6-mode")
            assert page.locator("body.r6-outdoor").count() == 1
        rows.nth(i).click()
        assert text("#dm-total-spin") == ["5,000", "5,100", "—", "—"][i]
        assert text("#dm-total-spin-unit") == ("rpm (2D)" if i == 0 else "rpm")
        assert text("#dm-rifle") == ("-1,005" if i == 1 else "—")
        assert text("#dp-timing") == "E2E / Det / Spin: — / 0.0 / 22.5 ms"
        assert text("#dp-matched-3d") == "Matched 3D: 0"
        assert page.input_value("#da-note") == "wedge"
        if i < 2:
            for metric, unit in (("hla", "°"), ("side", "rpm"), ("offline", "yd")):
                assert text(f"#dm-{metric}-unit") == unit + (" L" if i == 0 else " R")
            assert text("#dm-offline") == "70.5" and text("#dm-apex") == "52.5"
            assert page.locator("#detail-modal .traj-svg").count() == 2
        else:
            assert text("#dm-offline") == "—" and text("#dm-offline-unit") == "yd"
        page.click("#btn-detail-close")
