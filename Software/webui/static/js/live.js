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
  let liveArmInFlight = false;
  let stopInFlight = false;
  let stopRequestedDuringArm = false;
  // Keep Stop available if the start receipt beats /ws, or the feed drops.
  let keepStopAvailable = false;
  let ws = null;
  let wsBackoffMs = 1000;

  const $ = (id) => document.getElementById(id);

  function toFinite(val) {
    if (val === null || val === undefined || val === "" || typeof val === "boolean") return null;
    const n = Number(val);
    return Number.isFinite(n) ? n : null;
  }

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

  function canStartLM(st) {
    return !liveArmInFlight && !stopInFlight && !keepStopAvailable && !$("control-error").dataset.stopUnverified &&
      st?.lm_running === false && st.board_reachable === true && st.stale === false &&
      st.power_state === "RUNNING" && st.fault_code === 0 && !st.gates?.reconcile_required;
  }

  function confirmedCal(cal) {
    return cal?.valid === true && cal.confirm_ok === true;
  }

  function renderStatus(st) {
    const previous = currentStatus;
    currentStatus = st || {};
    const canStart = canStartLM(st);
    const modal = $("live-arm-modal");
    if (modal.open && (!canStart || previous?.wake_needs_live_rearm !== st.wake_needs_live_rearm ||
        JSON.stringify(previous?.strobe_cal) !== JSON.stringify(st.strobe_cal))) {
      modal.close();
      showToast("Board state changed. Review before arming.");
    }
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

    const cal = fresh && st.strobe_cal && typeof st.strobe_cal === "object" ? st.strobe_cal : null;
    const calValid = confirmedCal(cal);
    const calReady = calValid && cal.live_armed === true && cal.ready_for_live_shot === true && !st.wake_needs_live_rearm;
    const stopUnverified = Boolean($("control-error").dataset.stopUnverified);

    const calPill = $("pill-strobe-cal");
    if (calPill) {
      if (stopUnverified || stopInFlight || liveArmInFlight) {
        calPill.textContent = stopUnverified ? "Strobe: OFF unverified"
          : stopInFlight ? "Strobe: stopping" : "Strobe: calibrating";
        setPillClass(calPill, stopUnverified ? "pill-danger" : "pill-warn");
      } else if (!fresh || (keepStopAvailable && st.lm_running !== true)) {
        calPill.textContent = "Strobe: —";
        setPillClass(calPill, "pill-warn");
      } else if (calValid) {
        const amps = toFinite(cal.confirm_mean_a) ?? toFinite(cal.target_a);
        const ampsTxt = amps !== null ? `${amps.toFixed(2)}A` : "OK";
        if (calReady) {
          calPill.textContent = `Cal ${ampsTxt} ✓`;
          setPillClass(calPill, "pill-ok");
        } else if (cal.live_armed === false) {
          calPill.textContent = `Cal ${ampsTxt} (Disarmed)`;
          setPillClass(calPill, "pill-info");
        } else {
          // The strobe may still be armed while firing is inhibited.
          calPill.textContent = `Cal ${ampsTxt} (${cal.live_armed ? "Armed, not ready" : "State unknown"})`;
          setPillClass(calPill, "pill-warn");
        }
      } else {
        calPill.textContent = cal?.live_armed ? "Uncalibrated (Armed)" : "Uncalibrated";
        setPillClass(calPill, "pill-warn");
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
    const recalBtn = $("btn-recal-arm");
    const stopBtn = $("btn-live-stop");
    // :8080's Stop cancels an in-progress sweep, even when LM is not running.
    const primaryStop = st.lm_running === true || keepStopAvailable || stopUnverified || stopInFlight;
    const separateStop = liveArmInFlight || (!primaryStop && cal?.live_armed === true && !calReady);
    stopBtn.classList.toggle("hidden", !separateStop);
    stopBtn.disabled = !separateStop || stopInFlight;
    stopBtn.textContent = stopInFlight ? "Stopping…" : "Stop LM & Disarm";
    if (lmBtn) {
      lmBtn.setAttribute("aria-busy", String(liveArmInFlight || stopInFlight));
      if (liveArmInFlight) {
        lmBtn.disabled = true;
        lmBtn.dataset.action = "";
        lmBtn.classList.remove("btn-danger");
        lmBtn.classList.add("btn-primary");
        lmBtn.textContent = "";
        const sp = document.createElement("span");
        sp.className = "spinner";
        sp.setAttribute("aria-hidden", "true");
        const txt = document.createElement("span");
        txt.textContent = "Calibrating & Arming (~10–20 s)...";
        lmBtn.appendChild(sp);
        lmBtn.appendChild(txt);
        if (recalBtn) {
          recalBtn.classList.add("hidden");
          recalBtn.disabled = true;
        }
      } else {
        lmBtn.classList.remove("btn-danger", "btn-primary");
        if (primaryStop) {
          lmBtn.disabled = stopInFlight;
          lmBtn.dataset.action = "stop";
          lmBtn.textContent = stopInFlight ? "Stopping…" : "Stop LM & Disarm";
          lmBtn.classList.add("btn-danger");
          if (recalBtn) {
            recalBtn.classList.add("hidden");
            recalBtn.disabled = true;
          }
        } else if (canStart && calReady) {
          lmBtn.disabled = false;
          lmBtn.dataset.action = "start";
          lmBtn.textContent = "Start LM";
          lmBtn.classList.add("btn-primary");
          if (recalBtn) {
            recalBtn.classList.remove("hidden");
            recalBtn.disabled = false;
          }
        } else if (canStart) {
          lmBtn.disabled = false;
          lmBtn.dataset.action = "live-arm";
          lmBtn.textContent = "Cal & Arm LIVE";
          lmBtn.classList.add("btn-primary");
          if (recalBtn) {
            recalBtn.classList.add("hidden");
            recalBtn.disabled = true;
          }
        } else {
          lmBtn.disabled = true;
          lmBtn.dataset.action = "";
          lmBtn.textContent = "LM: —";
          lmBtn.classList.add("btn-primary");
          if (recalBtn) {
            recalBtn.classList.add("hidden");
            recalBtn.disabled = true;
          }
        }
      }
    }

    document.querySelectorAll("[data-play-mode]").forEach((btn) => {
      btn.disabled = liveArmInFlight || stopInFlight;
      btn.classList.toggle("active", btn.getAttribute("data-play-mode") === st.play_mode);
    });
    document.querySelectorAll("[data-exposure-mode]").forEach((btn) => {
      btn.disabled = liveArmInFlight || stopInFlight;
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
  function controlFailed(url, message, disarmUnknown = false) {
    const alert = $("control-error");
    if (url === "/api/control/lm/stop" || disarmUnknown) {
      alert.dataset.stopUnverified = "true";
      alert.textContent = `STOP — Disarm unverified! Check Bench (:8080). ${message}`;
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
      if (!resp.ok || data.ok === false || data.disarmed === false || ["failed", "error"].includes(data.status) ||
          (url === "/api/control/lm/stop" && data.status !== "stopped")) {
        controlFailed(url, data.message || data.error || `Control error (${resp.status})`);
        return;
      }
      const alert = $("control-error");
      if (!alert.dataset.stopUnverified || url === "/api/control/lm/stop") {
        delete alert.dataset.stopUnverified;
        alert.hidden = true;
      }
      if (url === "/api/control/lm/stop") keepStopAvailable = false;
      if (url === "/api/control/lm/start") {
        keepStopAvailable = true;
        renderStatus(currentStatus || {});
      }
      showToast(data.data?.lm_restart_required ? "LM restart required" : data.message || "Command accepted");
    } catch (err) {
      controlFailed(url, `Request failed: ${err.message}`);
    }
  }

  async function requestStop() {
    if (stopInFlight) return;
    if (!getToken()) {
      openTokenModal();
      showToast("Enter operator token first");
      return;
    }
    if (liveArmInFlight) stopRequestedDuringArm = true;
    stopInFlight = true;
    renderStatus(currentStatus || {});
    try {
      await postControl("/api/control/lm/stop", {});
    } finally {
      stopInFlight = false;
      renderStatus(currentStatus || {});
    }
  }

  function openLiveArmModal(defaultForce) {
    if (!canStartLM(currentStatus)) return;
    if (!getToken()) {
      openTokenModal();
      showToast("Enter operator token first");
      return;
    }
    const cal = currentStatus.strobe_cal;
    const calValid = confirmedCal(cal);

    const forceWrap = $("live-arm-force-wrap");
    const forceInput = $("live-arm-force");
    const noteEl = $("live-arm-note");

    if (forceWrap && forceInput) {
      if (calValid) {
        forceWrap.classList.remove("hidden");
        forceInput.checked = Boolean(defaultForce);
      } else {
        forceWrap.classList.add("hidden");
        forceInput.checked = false;
      }
    }

    if (noteEl) {
      if (calValid) {
        const amps = toFinite(cal.confirm_mean_a) ?? toFinite(cal.target_a);
        const ampsTxt = amps !== null ? ` (${amps.toFixed(2)}A)` : "";
        noteEl.textContent = `Last calibration${ampsTxt}. Unless forced, Bench may reuse it or warm re-arm. A full sweep is still possible.`;
      } else {
        noteEl.textContent = "No confirmed calibration. Expect a full sweep (~10–20 s).";
      }
    }

    const modal = $("live-arm-modal");
    if (modal && typeof modal.showModal === "function") {
      modal.showModal();
    }
  }

  async function executeLiveArm(forceRecalibrate) {
    const token = getToken();
    if (!token) {
      openTokenModal();
      showToast("Enter operator token first");
      return;
    }
    if (!canStartLM(currentStatus)) return;
    stopRequestedDuringArm = false;
    liveArmInFlight = true;
    renderStatus(currentStatus || {});

    const url = "/api/control/live-arm";
    try {
      const resp = await fetch(url, {
        method: "POST",
        headers: {
          "Content-Type": "application/json",
          "X-PiTrac-Token": token,
        },
        body: JSON.stringify({
          confirm_live_cal: true,
          confirm_continuous_live: true,
          force_recalibrate: Boolean(forceRecalibrate),
        }),
      });
      const data = await resp.json().catch(() => ({}));
      // A Stop issued during calibration takes precedence over a late arm reply.
      if (stopRequestedDuringArm && stopInFlight) return;
      if (data.disarmed === false || ["DISARM_UNVERIFIED", "LM_STOP_FAILED", "LEGACY_UNREACHABLE",
          "INVALID_CONTROL_RESPONSE"].includes(data.error)) {
        controlFailed(url, data.message || data.error || `HTTP ${resp.status}`, true);
        return;
      }
      if (resp.status === 401) {
        openTokenModal();
        controlFailed(url, "Invalid or missing operator token (401)");
        return;
      }
      if (resp.status === 409) {
        controlFailed(
          url,
          data.message || data.error || "Live Cal & Arm refused by board (409). Verify board state on Bench (:8080)."
        );
        return;
      }
      if (resp.status === 502) {
        controlFailed(
          url,
          data.message || data.error || "Legacy :8080 unreachable or timed out (502). Check Bench (:8080) before retrying."
        );
        return;
      }
      if (resp.status === 503) {
        controlFailed(
          url,
          data.message || data.error || "Board daemon unavailable (503). Check board power and Bench (:8080)."
        );
        return;
      }
      if (!resp.ok) {
        controlFailed(url, data.message || data.error || `Live Cal & Arm failed (${resp.status})`);
        return;
      }
      if (data.ok !== true || data.lm_started !== true || stopRequestedDuringArm) {
        controlFailed(url, "Unexpected LIVE result. Verify LM and strobe state.", true);
        return;
      }

      keepStopAvailable = true;
      const alert = $("control-error");
      if (!alert.dataset.stopUnverified) alert.hidden = true;
      const modeLabel = data.cal_reused
        ? "Reused cal"
        : data.warm_rearm
          ? "Warm re-armed"
          : "Calibrated & armed";
      const amps = toFinite(data.target_a);
      const fps = toFinite(data.effective_fps);
      const details = [
        amps !== null ? `${amps.toFixed(1)}A` : null,
        fps !== null ? `${fps.toFixed(1)} fps` : null,
      ].filter(Boolean);
      showToast(`LIVE Armed — ${modeLabel}${details.length ? ` (${details.join(" · ")})` : ""}`);
    } catch (err) {
      controlFailed(url, `Live Cal & Arm request failed: ${err.message}.`, true);
    } finally {
      liveArmInFlight = false;
      renderStatus(currentStatus || {});
    }
  }

  function initControls() {
    $("btn-lm-toggle")?.addEventListener("click", () => {
      if (liveArmInFlight) return;
      const action = $("btn-lm-toggle")?.dataset.action;
      if (action === "stop") {
        requestStop();
      } else if (action === "start") {
        postControl("/api/control/lm/start", {});
      } else if (action === "live-arm") {
        openLiveArmModal(false);
      }
    });

    $("btn-live-stop")?.addEventListener("click", requestStop);
    $("btn-recal-arm")?.addEventListener("click", () => {
      if (liveArmInFlight) return;
      openLiveArmModal(true);
    });

    $("btn-live-arm-close")?.addEventListener("click", () => $("live-arm-modal")?.close());
    $("btn-live-arm-cancel")?.addEventListener("click", () => $("live-arm-modal")?.close());
    $("live-arm-form")?.addEventListener("submit", (e) => {
      e.preventDefault();
      if (!$("live-arm-modal").open) return;
      const force = Boolean($("live-arm-force")?.checked);
      $("live-arm-modal")?.close();
      executeLiveArm(force);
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
        if (typeof msg.status.lm_running === "boolean") keepStopAvailable = msg.status.lm_running;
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
