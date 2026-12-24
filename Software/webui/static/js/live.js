// SPDX-FileCopyrightText: 2026 PiTrac contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
(function () {
  "use strict";

  const TOKEN_KEY = "pitrac_webui_operator_token";
  const R6_KEY = "pitrac_webui_r6_outdoor";
  const SPEECH_KEY = "pitrac_webui_speech_enabled";

  let currentStatus = null;
  let currentShot = null;
  let lastAnnouncedKey = null;
  let ws = null;
  let wsBackoffMs = 1000;

  const $ = (id) => document.getElementById(id);

  function showToast(msg) {
    const el = $("toast");
    if (!el) return;
    el.textContent = msg;
    el.classList.add("visible");
    window.clearTimeout(showToast._timer);
    showToast._timer = window.setTimeout(() => el.classList.remove("visible"), 3000);
  }

  function updateBenchLink() {
    const link = $("bench-link");
    if (link && window.location.hostname) {
      link.href = `http://${window.location.hostname}:8080/board-v4`;
    }
  }

  function registerServiceWorker() {
    if ("serviceWorker" in navigator) {
      navigator.serviceWorker.register("/sw.js").catch(() => {});
    }
  }

  // --- R6 High-Contrast Outdoor Range Mode (persisted in localStorage) ---
  function applyR6Mode(enabled) {
    document.body.classList.toggle("r6-outdoor", enabled);
    const btn = $("btn-r6-mode");
    if (btn) {
      btn.setAttribute("aria-pressed", enabled ? "true" : "false");
      btn.classList.toggle("btn-active", enabled);
      btn.textContent = enabled ? "R6 Range: ON" : "R6 Range";
    }
    try {
      window.localStorage.setItem(R6_KEY, enabled ? "1" : "0");
    } catch (_) {}
  }

  function initR6Mode() {
    let saved = false;
    try {
      saved = window.localStorage.getItem(R6_KEY) === "1";
    } catch (_) {}
    applyR6Mode(saved);
    $("btn-r6-mode")?.addEventListener("click", () => {
      applyR6Mode(!document.body.classList.contains("r6-outdoor"));
    });
  }

  // --- Web Speech API (gracefully hidden if unsupported) ---
  const speechSupported =
    typeof window !== "undefined" &&
    "speechSynthesis" in window &&
    typeof window.SpeechSynthesisUtterance === "function";

  function isSpeechEnabled() {
    if (!speechSupported) return false;
    try {
      return window.localStorage.getItem(SPEECH_KEY) === "1";
    } catch (_) {
      return false;
    }
  }

  function applySpeechUi(enabled) {
    const btn = $("btn-speech");
    if (!btn) return;
    if (!speechSupported) {
      btn.classList.add("hidden");
      btn.disabled = true;
      return;
    }
    btn.setAttribute("aria-pressed", enabled ? "true" : "false");
    btn.classList.toggle("btn-active", enabled);
    btn.textContent = enabled ? "Voice On" : "Voice Off";
  }

  function initSpeech() {
    applySpeechUi(isSpeechEnabled());
    $("btn-speech")?.addEventListener("click", () => {
      const next = !isSpeechEnabled();
      try {
        window.localStorage.setItem(SPEECH_KEY, next ? "1" : "0");
      } catch (_) {}
      applySpeechUi(next);
      if (next && speechSupported) {
        window.speechSynthesis.cancel();
      }
    });
  }

  function announceShot(shot, flight) {
    if (!isSpeechEnabled() || !shot) return;
    const key = shot.event_key || String(shot.shot_id || shot.created_at || "");
    if (!key || key === lastAnnouncedKey) return;
    lastAnnouncedKey = key;

    const parts = [];
    if (Number.isFinite(shot.speed_mph)) {
      parts.push(`${Math.round(shot.speed_mph)} miles per hour`);
    }
    const carry = shot.carry_yd ?? flight?.carry_yd;
    if (Number.isFinite(carry) && carry > 0) {
      parts.push(`carry ${Math.round(carry)}`);
    }
    if (Number.isFinite(shot.total_spin)) {
      parts.push(`${Math.round(shot.total_spin).toLocaleString("en-US")} spin`);
    } else if (Number.isFinite(shot.back_spin)) {
      parts.push(`${Math.round(shot.back_spin).toLocaleString("en-US")} backspin`);
    }
    if (parts.length === 0) return;

    try {
      window.speechSynthesis.cancel();
      const utter = new window.SpeechSynthesisUtterance(parts.join(", "));
      utter.rate = 1.05;
      window.speechSynthesis.speak(utter);
    } catch (_) {}
  }

  // --- Operator Token (strictly sessionStorage only) ---
  function getToken() {
    try {
      return window.sessionStorage.getItem(TOKEN_KEY) || "";
    } catch (_) {
      return "";
    }
  }

  function setToken(tok) {
    try {
      if (tok) {
        window.sessionStorage.setItem(TOKEN_KEY, tok);
      } else {
        window.sessionStorage.removeItem(TOKEN_KEY);
      }
    } catch (_) {}
    renderTokenButton();
  }

  function renderTokenButton() {
    const unlocked = Boolean(getToken());
    const icon = $("token-icon");
    const label = $("token-label");
    const btn = $("btn-token-lock");
    if (icon) icon.innerHTML = unlocked ? "&#128275;" : "&#128274;";
    if (label) label.textContent = unlocked ? "Unlocked" : "Locked";
    if (btn) btn.classList.toggle("btn-active", unlocked);
  }

  function openTokenModal() {
    const modal = $("token-modal");
    const input = $("token-input");
    if (input) input.value = getToken();
    if (modal && typeof modal.showModal === "function") {
      modal.showModal();
    }
  }

  function initTokenModal() {
    renderTokenButton();
    $("btn-token-lock")?.addEventListener("click", openTokenModal);
    $("btn-token-close")?.addEventListener("click", () => $("token-modal")?.close());
    $("btn-token-clear")?.addEventListener("click", () => {
      setToken("");
      $("token-modal")?.close();
      showToast("Operator token cleared");
    });
    $("token-form")?.addEventListener("submit", (e) => {
      e.preventDefault();
      const val = ($("token-input")?.value || "").trim();
      setToken(val);
      $("token-modal")?.close();
      showToast(val ? "Operator session unlocked" : "Operator token cleared");
    });
  }

  // --- Rendering Status & Controls ---
  function setPillClass(el, cls) {
    if (!el) return;
    el.classList.remove("pill-ok", "pill-warn", "pill-danger", "pill-info");
    if (cls) el.classList.add(cls);
  }

  function renderStatus(st) {
    currentStatus = st || {};
    const fresh = st.board_reachable === true && st.stale === false;
    const wsPill = $("pill-ws");
    const wsTxt = $("txt-ws");
    if (ws && ws.readyState === WebSocket.OPEN) {
      if (st.legacy_reachable) {
        setPillClass(wsPill, fresh && st.upstream_ws_connected ? "pill-ok" : "pill-warn");
        if (wsTxt) wsTxt.textContent = !fresh ? "Board stale / unavailable"
          : st.upstream_ws_connected ? "Board Online" : "Shot feed disconnected";
      } else {
        setPillClass(wsPill, "pill-warn");
        if (wsTxt) wsTxt.textContent = "WS Live · :8080 Offline";
      }
    }

    const fwPill = $("pill-fw");
    if (fwPill) {
      fwPill.textContent = st.fw_version ? `FW ${st.fw_version}` : "FW —";
      setPillClass(fwPill, st.fw_version ? "pill-ok" : "");
    }

    const faultPill = $("pill-fault");
    if (faultPill) {
      const code = st.fault_code;
      if (!fresh || !Number.isInteger(code)) {
        faultPill.textContent = "Fault: unknown";
        setPillClass(faultPill, "pill-warn");
      } else if (code === 0) {
        faultPill.textContent = "Fault: OK";
        setPillClass(faultPill, "pill-ok");
      } else {
        faultPill.textContent = `Fault ${code}${st.fault_name ? ` (${st.fault_name})` : ""}`;
        setPillClass(faultPill, "pill-danger");
      }
    }

    const wakePill = $("pill-wake");
    if (wakePill) {
      if (!fresh || !st.sleep_state) {
        wakePill.textContent = "Wake: —";
        setPillClass(wakePill, "pill-warn");
      } else if (st.wake_needs_live_rearm) {
        wakePill.textContent = "Wake: Re-arm Needed";
        setPillClass(wakePill, "pill-warn");
      } else if (st.sleep_state === "sleeping") {
        wakePill.textContent = "Wave-to-Wake Sleeping";
        setPillClass(wakePill, "pill-info");
      } else if (st.sleep_state === "awake") {
        wakePill.textContent = "Awake";
        setPillClass(wakePill, "pill-ok");
      } else {
        wakePill.textContent = st.sleep_state;
        setPillClass(wakePill, "pill-info");
      }
    }

    const readyPill = $("pill-ready");
    if (readyPill) {
      const rs = st.ready_state || "Ready: —";
      readyPill.textContent = rs;
      const isReady = /^(ball )?ready[.!]*$/i.test(rs);
      setPillClass(readyPill, isReady ? "pill-ok" : "pill-info");
    }

    const dsPill = $("pill-dataset");
    if (dsPill) {
      dsPill.textContent = st.dataset_tag ? `Dataset: ${st.dataset_tag}` : "Dataset: —";
    }

    const lmBtn = $("btn-lm-toggle");
    if (lmBtn) {
      const running = st.lm_running === true;
      const canStart = st.lm_running === false && fresh && st.fault_code === 0 && !st.gates?.reconcile_required;
      lmBtn.disabled = !running && !canStart;
      lmBtn.textContent = running ? "Stop LM" : canStart ? "Start LM" : "LM: —";
      lmBtn.classList.toggle("btn-danger", running);
      lmBtn.classList.toggle("btn-primary", !running);
    }

    document.querySelectorAll("[data-play-mode]").forEach((btn) => {
      btn.classList.toggle("active", btn.getAttribute("data-play-mode") === st.play_mode);
    });
    document.querySelectorAll("[data-exposure-mode]").forEach((btn) => {
      btn.classList.toggle("active", btn.getAttribute("data-exposure-mode") === st.exposure_mode);
    });
  }

  // --- Rendering Shot Metrics, RK4 Trajectory, Dual-Cam & Annotation ---
  function fmtNum(val, digits) {
    if (val === null || val === undefined || val === "") return "—";
    const n = Number(val);
    return Number.isFinite(n) ? n.toFixed(digits) : "—";
  }

  function fmtSignedAngle(val) {
    if (val === null || val === undefined || val === "") return "—";
    const n = Number(val);
    if (!Number.isFinite(n)) return "—";
    const dir = Math.abs(n) < 0.05 ? "" : n > 0 ? " R" : " L";
    return `${Math.abs(n).toFixed(1)}${dir}`;
  }

  function fmtInt(val) {
    if (val === null || val === undefined || val === "") return "—";
    const n = Number(val);
    return Number.isFinite(n) ? Math.round(n).toLocaleString("en-US") : "—";
  }

  function setCamSlot(imgId, phId, url) {
    const img = $(imgId);
    const ph = $(phId);
    if (!img || !ph) return;
    if (url) {
      img.src = url;
      img.classList.remove("hidden");
      ph.classList.add("hidden");
    } else {
      img.removeAttribute("src");
      img.classList.add("hidden");
      ph.classList.remove("hidden");
    }
  }

  function populateQuickAnnotation(shot) {
    const key = shot ? (shot.annotation_key || shot.event_key || (shot.shot_id != null ? String(shot.shot_id) : "")) : "";
    const badge = $("annot-shot-key");
    if (badge) badge.textContent = key || "No active shot";
    const saveBtn = $("btn-save-annot");
    if (saveBtn) saveBtn.disabled = !key;
    if (!shot) return;

    const setVal = (id, v) => {
      const el = $(id);
      if (el) el.value = v === null || v === undefined ? "" : String(v);
    };
    setVal("qa-club", shot.club || "");
    setVal("qa-note", shot.note || "");
    setVal("qa-ref-speed", shot.ref_speed_mph);
    setVal("qa-ref-vla", shot.ref_vla_deg);
    setVal("qa-ref-hla", shot.ref_hla_deg);
    setVal("qa-ref-back", shot.ref_back_spin);
    setVal("qa-ref-side", shot.ref_side_spin);
    setVal("qa-ref-carry", shot.ref_carry_yd);
  }

  function renderShot(shot, isLiveUpdate) {
    const editingSameShot = currentShot?.annotation_key && currentShot.annotation_key === shot.annotation_key &&
      $("quick-annot-form").dataset.dirty === "true";
    currentShot = shot;
    const flight = window.PiTracBallistics.computeShotFlight(shot);

    const metaEl = $("hero-shot-meta");
    if (metaEl) {
      const ts = shot.created_at ? new Date(shot.created_at).toLocaleTimeString() : "Live";
      const traj = shot.trajectory_model ? ` · ${shot.trajectory_model}` : "";
      metaEl.textContent = `Shot ${shot.shot_id ?? shot.event_key ?? ""} · ${ts}${traj}`;
    }
    const clubPill = $("hero-club-pill");
    if (clubPill) {
      clubPill.textContent = `Club: ${shot.club || "—"}`;
    }

    $("m-speed").textContent = fmtNum(shot.speed_mph, 1);
    $("m-carry").textContent = fmtNum(flight?.carry_yd, 1);
    $("m-vla").textContent = fmtNum(shot.vla_deg, 1);
    $("m-hla").textContent = fmtSignedAngle(shot.hla_deg);
    $("m-back").textContent = fmtInt(shot.back_spin);
    $("m-side").textContent = fmtInt(shot.side_spin);
    $("m-total-spin").textContent = fmtInt(shot.total_spin);
    $("m-apex").textContent = flight ? fmtNum(flight.apex_ft, 1) : "—";
    $("m-offline").textContent = flight ? fmtSignedAngle(flight.offline_yd) : "—";

    const strip = $("telemetry-strip");
    if (strip) {
      const e2e = shot.e2e_ms != null ? `${Number(shot.e2e_ms).toFixed(1)} ms` : "—";
      const det = shot.detector || "—";
      const spinSrc = shot.spin_source || "—";
      const exp = shot.exposure_mode || "—";
      const m3d = shot.matched_3d != null ? ` · 3D pts: ${shot.matched_3d}` : "";
      strip.textContent = `e2e: ${e2e} · Detector: ${det} · Spin Src: ${spinSrc} · Exposure: ${exp}${m3d}`;
    }

    if (window.PiTracTrajectorySvg) {
      $("svg-side").innerHTML = window.PiTracTrajectorySvg.renderSideViewSvg(flight);
      $("svg-top").innerHTML = window.PiTracTrajectorySvg.renderTopDownSvg(flight);
    }

    setCamSlot("img-cam0", "ph-cam0", shot.cam0_image_url);
    setCamSlot("img-cam1", "ph-cam1", shot.cam1_image_url);
    if (!editingSameShot) {
      delete $("quick-annot-form").dataset.dirty;
      populateQuickAnnotation(shot);
    }

    if (isLiveUpdate) {
      announceShot(shot, flight);
    }
  }

  // --- Control Proxy Requests ---
  function controlFailed(url, message) {
    const alert = $("control-error");
    if (url === "/api/control/lm/stop") {
      alert.dataset.stopUnverified = "true";
      alert.textContent = `Stop unverified. Check Bench (:8080). ${message}`;
    } else if (!alert.dataset.stopUnverified) {
      alert.textContent = message;
    }
    alert.hidden = false;
    showToast(message);
  }

  async function postControl(url, payload) {
    const token = getToken();
    if (!token) {
      openTokenModal();
      showToast("Enter operator token first");
      return;
    }
    try {
      const resp = await fetch(url, {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
          "X-PiTrac-Token": token,
        },
        body: JSON.stringify(payload || {}),
      });
      const data = await resp.json().catch(() => ({}));
      if (resp.status === 401) {
        openTokenModal();
        controlFailed(url, "Invalid or missing operator token");
        return;
      }
      if (!resp.ok || data.ok === false || data.disarmed === false || ["failed", "error"].includes(data.status)) {
        controlFailed(url, data.message || data.error || `Control error (${resp.status})`);
        return;
      }
      const alert = $("control-error");
      if (!alert.dataset.stopUnverified || url === "/api/control/lm/stop") {
        delete alert.dataset.stopUnverified;
        alert.hidden = true;
      }
      showToast(data.data?.lm_restart_required ? "LM restart required" : data.message || "Command accepted");
    } catch (err) {
      controlFailed(url, `Request failed: ${err.message}`);
    }
  }

  function initControls() {
    $("btn-lm-toggle")?.addEventListener("click", () => {
      const action = currentStatus && currentStatus.lm_running ? "stop" : "start";
      postControl(`/api/control/lm/${action}`, {});
    });

    document.querySelectorAll("[data-play-mode]").forEach((btn) => {
      btn.addEventListener("click", () => {
        postControl("/api/control/play-mode", { play_mode: btn.getAttribute("data-play-mode") });
      });
    });

    document.querySelectorAll("[data-exposure-mode]").forEach((btn) => {
      btn.addEventListener("click", () => {
        postControl("/api/control/exposure-mode", {
          exposure_mode: btn.getAttribute("data-exposure-mode"),
          outdoor_hold_us: 120,
        });
      });
    });

    $("quick-annot-form")?.addEventListener("input", (e) => {
      e.currentTarget.dataset.dirty = "true";
    });
    $("quick-annot-form")?.addEventListener("submit", async (e) => {
      e.preventDefault();
      if (!currentShot) return;
      const key = currentShot.annotation_key || currentShot.event_key || String(currentShot.shot_id || "");
      if (!key) return;
      const fd = new FormData(e.target);
      const body = {};
      for (const [k, v] of fd.entries()) {
        body[k] = typeof v === "string" ? v.trim() : v;
      }
      try {
        const resp = await fetch(`/api/shots/${encodeURIComponent(key)}/annotation`, {
          method: "PUT",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify(body),
        });
        const data = await resp.json().catch(() => ({}));
        if (!resp.ok) {
          showToast(data.message || data.error || "Failed saving annotation");
          return;
        }
        if (currentShot?.annotation_key === key) delete e.target.dataset.dirty;
        showToast("Annotation saved");
      } catch (err) {
        showToast(`Save failed: ${err.message}`);
      }
    });
  }

  // --- Single Unified WebSocket (Zero HTTP Polling Timers) ---
  function connectWs() {
    const proto = window.location.protocol === "https:" ? "wss:" : "ws:";
    const url = `${proto}//${window.location.host}/ws`;
    ws = new WebSocket(url);

    ws.addEventListener("open", () => {
      wsBackoffMs = 1000;
      const wsPill = $("pill-ws");
      const wsTxt = $("txt-ws");
      setPillClass(wsPill, "pill-ok");
      if (wsTxt) wsTxt.textContent = "WS Connected";
    });

    ws.addEventListener("message", (event) => {
      let msg;
      try {
        msg = JSON.parse(event.data);
      } catch (_) {
        return;
      }
      if (msg.type === "board_status" && msg.status) {
        renderStatus(msg.status);
      } else if (msg.type === "shot" && msg.shot) {
        const isLive = !msg.initial;
        if (msg.initial) {
          lastAnnouncedKey = msg.shot.event_key || String(msg.shot.shot_id || msg.shot.created_at || "");
        }
        renderShot(msg.shot, isLive);
      }
    });

    ws.addEventListener("close", () => {
      renderStatus({});
      const wsPill = $("pill-ws");
      const wsTxt = $("txt-ws");
      setPillClass(wsPill, "pill-warn");
      if (wsTxt) wsTxt.textContent = "Reconnecting...";
      window.setTimeout(connectWs, wsBackoffMs);
      wsBackoffMs = Math.min(10000, wsBackoffMs * 2);
    });

    ws.addEventListener("error", () => {
      try {
        ws.close();
      } catch (_) {}
    });
  }

  document.addEventListener("DOMContentLoaded", () => {
    updateBenchLink();
    registerServiceWorker();
    initR6Mode();
    initSpeech();
    initTokenModal();
    initControls();
    if (window.PiTracTrajectorySvg) {
      $("svg-side").innerHTML = window.PiTracTrajectorySvg.renderSideViewSvg(null);
      $("svg-top").innerHTML = window.PiTracTrajectorySvg.renderTopDownSvg(null);
    }
    connectWs();
  });
})();
