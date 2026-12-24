/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 PiTrac contributors */
/* global AbortController */

let v4LiveTimer = null;
let v4CaptureInFlight = false;
let v4OtaImagesCache = [];
let v4OtaPreflightApproved = null;
let v4SwapCameras = false;
let v4ActiveRig = null;
let v4LastBallDets = { cam0: null, cam1: null };
let v4LastBall3D = null;
let v4CamRoiY = { cam0: 0, cam1: 0 };
let v4CamHeight = { cam0: 1400, cam1: 1400 };
let v4SessionRoiHeight = 1400;
let v4SessionRecommendedPivUs = 11500;
let v4SessionPivOverrideUs = null;
let v4SessionBeamPathMm = 38.0;
let v4SessionTargetA = 9.0;
let v4SessionLoaded = false;
let v4ConfirmDialogBusy = false;
let v4LastBoardArmedLive = null;
let v4LastSleepState = "awake";
let v4LastPowerEvent = "startup";
let v4LastWakeNeedsRearm = false;
let v4PlayMode = "auto";
let v4SimClub = null;
let v4EffectivePlayMode = "full_swing";
let v4AppliedTrigger = null;
let v4ExposureMode = "indoor";
let v4OutdoorHoldUs = 120;
let v4ShotGain = 8;
let v4SupportsOutdoorShutter = null;

function _renderPlayModeControls(playMode, simClub, effectiveMode, appliedTrigger) {
  if (appliedTrigger !== undefined) v4AppliedTrigger = appliedTrigger;
  if (typeof playMode === "string" && (playMode === "auto" || playMode === "full_swing" || playMode === "putt")) {
    v4PlayMode = playMode;
  }
  if (simClub !== undefined) {
    v4SimClub = simClub;
  }
  if (typeof effectiveMode === "string" && (effectiveMode === "putt" || effectiveMode === "full_swing")) {
    v4EffectivePlayMode = effectiveMode;
  } else {
    const clubLo = typeof v4SimClub === "string" ? v4SimClub.trim().toLowerCase() : "";
    v4EffectivePlayMode = (v4PlayMode === "putt" || (v4PlayMode === "auto" && (clubLo === "putter" || clubLo === "pt")))
      ? "putt"
      : "full_swing";
  }
  if (typeof document === "undefined") return;
  for (const [m, id] of [
    ["auto", "v4-play-mode-auto"],
    ["full_swing", "v4-play-mode-full-swing"],
    ["putt", "v4-play-mode-putt"],
  ]) {
    const el = document.getElementById(id);
    if (!el) continue;
    el.className = `btn btn-xs join-item ${v4PlayMode === m ? "btn-primary" : "btn-outline"}`;
  }
  const badge = document.getElementById("v4-play-mode-badge");
  if (badge) {
    const requestedTrigger = v4EffectivePlayMode === "putt" ? "mic_putter" : "optical_short";
    const prefix = !v4AppliedTrigger ? "Selected" : v4AppliedTrigger === requestedTrigger ? "Active" : "Pending";
    if (v4EffectivePlayMode === "putt") {
      badge.className = prefix === "Active" ? "badge badge-info badge-sm" : "badge badge-outline badge-sm";
      const src = v4PlayMode === "auto" ? "GSPro PT" : "Manual";
      badge.textContent = `${prefix}: Putt Mode (${src})`;
    } else {
      badge.className = "badge badge-outline badge-sm";
      badge.textContent = `${prefix}: Full Swing`;
    }
  }
}

function _renderExposureModeControls({ exposureMode, outdoorHoldUs, shotGain, supportsOutdoorShutter } = {}) {
  if (typeof exposureMode === "string" && (exposureMode === "indoor" || exposureMode === "outdoor")) {
    v4ExposureMode = exposureMode;
  }
  if (Number.isInteger(outdoorHoldUs) && outdoorHoldUs >= 110 && outdoorHoldUs <= 500) {
    v4OutdoorHoldUs = outdoorHoldUs;
  }
  if (shotGain === 4 || shotGain === 8) {
    v4ShotGain = shotGain;
  }
  if (typeof supportsOutdoorShutter === "boolean") {
    v4SupportsOutdoorShutter = supportsOutdoorShutter;
  }
  if (typeof document === "undefined") return;
  const inBtn = document.getElementById("v4-env-indoor");
  const outBtn = document.getElementById("v4-env-outdoor");
  const fwHint = document.getElementById("v4-env-fw-hint");
  if (inBtn) {
    inBtn.className = `btn btn-xs join-item ${v4ExposureMode === "indoor" ? "btn-primary" : "btn-outline"}`;
  }
  if (outBtn) {
    outBtn.className = `btn btn-xs join-item ${v4ExposureMode === "outdoor" ? "btn-primary" : "btn-outline"}`;
    const unsupported = v4SupportsOutdoorShutter === false;
    outBtn.disabled = unsupported;
    outBtn.title = unsupported
      ? "Outdoor shutter mode requires FW 1.86+"
      : "Outdoor short-shutter ambient rejection (FW 1.86+)";
  }
  if (fwHint && fwHint.classList && typeof fwHint.classList.toggle === "function") {
    fwHint.classList.toggle("hidden", v4SupportsOutdoorShutter !== false);
  }
  const gainSel = document.getElementById("v4-shot-gain");
  if (gainSel && (v4ShotGain === 4 || v4ShotGain === 8)) {
    gainSel.value = String(v4ShotGain);
  }
  const holdInp = document.getElementById("v4-outdoor-hold-us");
  if (holdInp && "value" in holdInp && document.activeElement !== holdInp) {
    holdInp.value = String(v4OutdoorHoldUs);
  }
  const holdWrap = document.getElementById("v4-outdoor-hold-wrap");
  if (holdWrap && holdWrap.classList && typeof holdWrap.classList.toggle === "function") {
    const showHold = v4ExposureMode === "outdoor" || (typeof v4AdvancedMode !== "undefined" && v4AdvancedMode);
    holdWrap.classList.toggle("hidden", !showHold);
  }
}

async function setV4PlayMode(playMode) {
  const msg = document.getElementById("v4-sess-msg");
  const { data } = await fetchJson("/api/v2/board/play-mode", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ play_mode: playMode }),
  });
  if (!data || !data.ok) {
    if (msg) {
      if (msg.classList && typeof msg.classList.remove === "function") msg.classList.remove("hidden");
      msg.className = "text-xs font-mono text-error";
      msg.textContent = "Play mode update failed: " + ((data && data.message) || "error");
    }
    return false;
  }
  const d = data.data || {};
  _renderPlayModeControls(d.play_mode, d.sim_club, d.effective_mode);
  if (msg) {
    if (msg.classList && typeof msg.classList.remove === "function") msg.classList.remove("hidden");
    msg.className = "text-xs font-mono text-success";
    msg.textContent = `Play Mode: ${d.play_mode} (requested: ${d.effective_mode})`;
  }
  return true;
}

async function applyV4ExposureMode(modeOverride) {
  const msg = document.getElementById("v4-sess-msg");
  const nextMode = (modeOverride === "indoor" || modeOverride === "outdoor") ? modeOverride : v4ExposureMode;
  const gainEl = document.getElementById("v4-shot-gain");
  const parsedGain = gainEl ? parseInt(String(gainEl.value), 10) : v4ShotGain;
  const shotGain = (parsedGain === 4 || parsedGain === 8) ? parsedGain : v4ShotGain;
  const holdEl = document.getElementById("v4-outdoor-hold-us");
  const rawHold = holdEl ? Number(holdEl.value) : v4OutdoorHoldUs;
  if (!Number.isInteger(rawHold) || rawHold < 110 || rawHold > 500) {
    if (msg) {
      if (msg.classList && typeof msg.classList.remove === "function") msg.classList.remove("hidden");
      msg.className = "text-xs font-mono text-error";
      msg.textContent = "Exposure update failed: Outdoor Hold (µs) must be integer 110..500.";
    }
    return false;
  }
  const { data } = await fetchJson("/api/v2/board/exposure-mode", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      exposure_mode: nextMode,
      outdoor_hold_us: rawHold,
      shot_gain: shotGain,
    }),
  });
  if (!data || !data.ok) {
    if (msg) {
      if (msg.classList && typeof msg.classList.remove === "function") msg.classList.remove("hidden");
      msg.className = "text-xs font-mono text-error";
      msg.textContent = "Exposure update failed: " + ((data && data.message) || "error");
    }
    _renderExposureModeControls();
    return false;
  }
  const d = data.data || {};
  _renderExposureModeControls({
    exposureMode: d.exposure_mode,
    outdoorHoldUs: d.outdoor_hold_us,
    shotGain: d.shot_gain ?? shotGain,
    supportsOutdoorShutter: d.supports_outdoor_shutter,
  });
  const advGainEl = document.getElementById("v4-sess-gain");
  if (advGainEl && "value" in advGainEl) {
    advGainEl.value = String(v4ShotGain);
  }
  if (msg) {
    if (msg.classList && typeof msg.classList.remove === "function") msg.classList.remove("hidden");
    const restartNote = d.lm_restart_required ? " · Restart LM to apply new Shot Gain" : "";
    const skipNote = d.skipped ? " (FW 1.85 indoor default)" : "";
    msg.className = "text-xs font-mono " + (d.lm_restart_required ? "text-warning" : "text-success");
    msg.textContent = `Environment: ${d.exposure_mode} · Hold ${d.outdoor_hold_us} µs · Shot Gain ${v4ShotGain}×${skipNote}${restartNote}`;
  }
  return true;
}

function _renderSleepWakeBadge(opts = {}) {
  if (typeof document === "undefined") return;
  if ("armedLive" in opts) v4LastBoardArmedLive = Boolean(opts.armedLive);
  if ("sleepState" in opts && typeof opts.sleepState === "string" && opts.sleepState) {
    v4LastSleepState = opts.sleepState;
  }
  if ("lastEvent" in opts && typeof opts.lastEvent === "string" && opts.lastEvent) {
    v4LastPowerEvent = opts.lastEvent;
  }
  if ("wakeNeedsLiveRearm" in opts) {
    v4LastWakeNeedsRearm = Boolean(opts.wakeNeedsLiveRearm);
  }
  const badge = document.getElementById("v4-sleep-badge");
  const wakeBanner = document.getElementById("v4-wake-rearm-banner");
  const st = v4LastSleepState;
  const ev = v4LastPowerEvent;
  const isSleeping = st === "sleeping";
  const isWaking = st === "waking_rearming";
  const needsRearm = v4LastWakeNeedsRearm || st === "needs_live_rearm";

  if (wakeBanner && wakeBanner.classList && typeof wakeBanner.classList.toggle === "function") {
    wakeBanner.classList.toggle("hidden", !needsRearm);
  }
  if (!badge) return;
  if (isSleeping) {
    badge.className = "badge badge-info badge-sm";
    badge.textContent = "Sleeping (5% Wake)";
  } else if (isWaking) {
    badge.className = "badge badge-warning badge-sm";
    badge.textContent = "Waking & Re-arming...";
  } else if (needsRearm) {
    badge.className = "badge badge-warning badge-sm";
    badge.textContent = "Standby (Re-arm Needed)";
  } else if (ev !== "session_stop" && (v4LastBoardArmedLive || (v4LastBoardArmedLive === null && ev === "wake_live_resumed"))) {
    badge.className = "badge badge-success badge-sm";
    badge.textContent = "Armed LIVE";
  } else {
    badge.className = "badge badge-sm hidden";
    badge.textContent = "";
  }
}

function confirmLive850nmModal({ title, body, okLabel = "OK", danger = false }) {
  if (typeof document === "undefined" || v4ConfirmDialogBusy) {
    return Promise.resolve(false);
  }
  const dialog = document.getElementById("confirm-dialog");
  const titleEl = document.getElementById("confirm-dialog-title");
  const bodyEl = document.getElementById("confirm-dialog-body");
  const okEl = document.getElementById("confirm-dialog-ok");
  if (!dialog || typeof dialog.showModal !== "function" || !titleEl || !bodyEl || !okEl) {
    return Promise.resolve(false);
  }
  v4ConfirmDialogBusy = true;
  titleEl.textContent = String(title || "850 nm Eye-Safety Confirmation");
  bodyEl.textContent = String(body || "");
  if (bodyEl.classList && typeof bodyEl.classList.add === "function") {
    bodyEl.classList.add("whitespace-pre-line");
  }
  okEl.textContent = String(okLabel || "OK");
  okEl.className = `btn ${danger ? "btn-error" : "btn-primary"}`;
  dialog.returnValue = "";
  return new Promise((resolve) => {
    const finish = () => {
      v4ConfirmDialogBusy = false;
      resolve(dialog.returnValue === "confirm");
    };
    if (typeof dialog.addEventListener === "function") {
      dialog.addEventListener("close", finish, { once: true });
    }
    try {
      dialog.showModal();
    } catch {
      v4ConfirmDialogBusy = false;
      resolve(false);
    }
  });
}

function _recommendedPivForRoiHeight(roiH) {
  const h = Number(roiH);
  if (!Number.isInteger(h) || h < 64 || h > 1400 || (h % 4) !== 0) return 11500;
  const rawUs = Math.floor((5000 + 95 * h + 11) / 12);
  const roundedUs = Math.floor((rawUs + 49) / 50) * 50;
  return Math.max(4500, Math.min(25000, roundedUs));
}

function _formatPivFps(pivUs) {
  const p = Number(pivUs);
  if (!Number.isFinite(p) || p <= 0) return "—";
  return `${Math.round(p)} µs (~${Math.round(1000000 / p)} fps)`;
}

function _readSessionPivOverrideInput() {
  const el = typeof document !== "undefined" ? document.getElementById("v4-sess-piv-period") : null;
  if (!el || el.value === undefined || el.value === null) return { present: false, value: v4SessionPivOverrideUs, valid: true };
  const raw = String(el.value).trim();
  if (raw === "") return { present: true, value: null, valid: true };
  if (!/^\d+$/.test(raw)) return { present: true, value: null, valid: false };
  const parsed = parseInt(raw, 10);
  if (!Number.isInteger(parsed) || parsed < 4500 || parsed > 25000) {
    return { present: true, value: null, valid: false };
  }
  return { present: true, value: parsed, valid: true };
}

function _readSessionBeamPathInput() {
  const el = typeof document !== "undefined" ? document.getElementById("v4-sess-beam-path") : null;
  if (!el || el.value === undefined || el.value === null || String(el.value).trim() === "") {
    return { present: false, value: v4SessionBeamPathMm, valid: true };
  }
  const parsed = Number(el.value);
  if (!Number.isFinite(parsed) || parsed < 0.01 || parsed > 1000.0) {
    return { present: true, value: NaN, valid: false };
  }
  return { present: true, value: Math.round(parsed * 100) / 100, valid: true };
}

function updateV4PivFpsDisplay() {
  if (typeof document === "undefined") return;
  const pivInfo = _readSessionPivOverrideInput();
  const effPiv = (pivInfo.valid && pivInfo.value !== null) ? pivInfo.value : v4SessionRecommendedPivUs;
  const isOverride = pivInfo.valid && pivInfo.value !== null;
  const effLabel = _formatPivFps(effPiv);
  const effSpan = document.getElementById("v4-sess-piv-effective");
  if (effSpan) {
    effSpan.textContent = pivInfo.valid
      ? (isOverride ? `Override: ${effLabel}` : `Auto (ROI ${v4SessionRoiHeight}): ${effLabel}`)
      : "Invalid (4500..25000 µs)";
  }
  const badge = document.getElementById("v4-piv-fps-badge");
  if (badge) {
    badge.textContent = `PIV: ${effLabel}`;
    badge.title = isOverride
      ? `Explicit PIV override (${effLabel})`
      : `ROI ${v4SessionRoiHeight} automatic default (${effLabel})`;
  }
  const autoOpt = document.getElementById("v4-trig-opt-piv-auto-opt");
  if (autoOpt) {
    autoOpt.textContent = `Auto (ROI ${v4SessionRoiHeight}: ${_formatPivFps(v4SessionRecommendedPivUs)})`;
  }
  const select = document.getElementById("v4-trig-opt-piv-period");
  if (select && pivInfo.present && pivInfo.valid) {
    const value = isOverride ? String(effPiv) : "";
    if (select.options && !Array.from(select.options).some(opt => opt.value === value)) {
      const custom = document.getElementById("v4-trig-opt-piv-custom") || document.createElement("option");
      custom.id = "v4-trig-opt-piv-custom";
      custom.value = value;
      custom.textContent = `Session: ${effLabel}`;
      select.append(custom);
    }
    select.value = value;
  }
  const note = document.getElementById("v4-trig-piv-note");
  if (note) {
    note.textContent = `Effective PIV cadence: ${effLabel} (${isOverride ? "manual override" : `ROI ${v4SessionRoiHeight} auto`}). Multi-Frame SHORT (FW 1.80+) handles full shots and putts within 150 ms; supervised commands below may disarm.`;
  }
}

function onV4TrigPivSelectChange() {
  const sel = typeof document !== "undefined" ? document.getElementById("v4-trig-opt-piv-period") : null;
  const sessInp = typeof document !== "undefined" ? document.getElementById("v4-sess-piv-period") : null;
  if (!sel || !sessInp) return;
  sessInp.value = sel.value || "";
  updateV4PivFpsDisplay();
}

function syncV4BeamPathInput(sourceEl) {
  if (!sourceEl || typeof document === "undefined") return;
  const val = Number(sourceEl.value);
  if (!Number.isFinite(val) || val < 0.01 || val > 1000.0) return;
  if (sourceEl.id === "v4-trig-opt-path-mm" && (val < 20 || val > 60 || !Number.isInteger(val * 2))) return;
  v4SessionBeamPathMm = Math.round(val * 100) / 100;
  const otherId = sourceEl.id === "v4-sess-beam-path" ? "v4-trig-opt-path-mm" : "v4-sess-beam-path";
  const other = document.getElementById(otherId);
  if (other && other !== sourceEl) {
    other.value = v4SessionBeamPathMm.toFixed(2);
  }
}

function _applySessionTargetAToInputs(targetA, sourceId) {
  if (typeof document === "undefined") return;
  const val = Number(targetA);
  if (!Number.isFinite(val) || val < 2.0 || val > 9.0) return;
  v4SessionTargetA = Math.round(val * 10) / 10;
  const formatted = v4SessionTargetA.toFixed(1);
  for (const id of ["v4-cal-amps", "v4-bench-cal-amps"]) {
    if (id === sourceId) continue;
    const inp = document.getElementById(id);
    if (inp && "value" in inp) inp.value = formatted;
  }
  // Never raise a safety-capped flash input; only clamp downward if session target_a is lower.
  for (const [id, cap] of [["v4-flash-amps", 5.5], ["guided-amps", 6.0], ["raw12-flash-amps", 6.0]]) {
    if (id === sourceId) continue;
    const inp = document.getElementById(id);
    if (!inp || !("value" in inp)) continue;
    const cur = Number(inp.value);
    const maxAllowed = Math.min(cap, v4SessionTargetA);
    if (Number.isFinite(cur) && cur > maxAllowed) {
      inp.value = maxAllowed.toFixed(1);
    }
  }
}

function onV4TargetAmpsInput(sourceEl) {
  if (!sourceEl) return;
  const raw = String(sourceEl.value ?? "").trim();
  if (!raw) return;
  const parsed = Number(raw);
  if (!Number.isFinite(parsed) || parsed < 2.0 || parsed > 9.0) return;
  _applySessionTargetAToInputs(parsed, sourceEl.id);
}
// A status reply describes configured previews, not a previously captured
// still (especially a full-frame calibration pose).
const v4PreviewGeometry = { cam0: {}, cam1: {} };
const v4ShowingStill = { cam0: false, cam1: false };

function _useCameraGeometry(role, info, still) {
  v4ShowingStill[role] = still;
  v4CamRoiY[role] = Math.max(0, Number(info.roi_y) || 0);
  v4CamHeight[role] = Number(info.height) || 1400;
}

function _v4GetToken() {
  if (typeof getOperatorToken === "function") return getOperatorToken();
  try {
    return sessionStorage.getItem("pitrac-operator-token") || "";
  } catch {
    return "";
  }
}

function _v4SetToken(tok) {
  if (typeof setOperatorToken === "function") {
    setOperatorToken(tok);
    return;
  }
  try {
    const clean = String(tok || "").trim();
    if (clean) sessionStorage.setItem("pitrac-operator-token", clean);
    else sessionStorage.removeItem("pitrac-operator-token");
  } catch {
    /* ignore */
  }
}

function updateOperatorAuthBadge(stateText, badgeClass) {
  const b = document.getElementById("v4-auth-badge");
  if (!b) return;
  b.className = `badge ${badgeClass} badge-xs`;
  b.textContent = stateText;
}

function _setOperatorAuthCollapsed(collapsed) {
  if (typeof document === "undefined") return;
  const wrap = document.getElementById("v4-auth-input-wrap");
  const hint = document.getElementById("v4-auth-hint");
  const expandBtn = document.getElementById("v4-auth-expand-btn");
  _toggleHidden(wrap, collapsed);
  _toggleHidden(hint, collapsed);
  _toggleHidden(expandBtn, !collapsed);
}

function expandOperatorAuthInput() {
  _setOperatorAuthCollapsed(false);
  const inp = typeof document !== "undefined" ? document.getElementById("v4-auth-token-input") : null;
  if (inp && typeof inp.focus === "function") inp.focus();
}

async function refreshOperatorAuthStatus() {
  const { ok, data } = await fetchJson("/api/auth/status");
  const bar = document.getElementById("v4-auth-bar");
  if (!ok || !data) {
    updateOperatorAuthBadge("Auth: unknown", "badge-ghost");
    return;
  }
  if (!data.auth_required) {
    _toggleHidden(bar, true);
    _setOperatorAuthCollapsed(true);
    return;
  }
  _toggleHidden(bar, false);
  if (!data.configured) {
    updateOperatorAuthBadge("Auth: NOT CONFIGURED", "badge-error");
    _setOperatorAuthCollapsed(false);
    return;
  }
  if (_v4GetToken()) {
    const v = await fetchJson("/api/auth/verify", { method: "POST" });
    if (v.status === 200 && v.data && v.data.ok) {
      updateOperatorAuthBadge("Operator: UNLOCKED", "badge-success");
      _setOperatorAuthCollapsed(true);
      return;
    }
  }
  updateOperatorAuthBadge("Operator PIN required", "badge-warning");
  _setOperatorAuthCollapsed(false);
}

async function applyOperatorToken() {
  const inp = document.getElementById("v4-auth-token-input");
  if (!inp) return;
  const tok = inp.value.trim();
  _v4SetToken(tok);
  const v = await fetchJson("/api/auth/verify", { method: "POST" });
  if (v.status === 200 && v.data && v.data.ok) {
    inp.value = "";
    updateOperatorAuthBadge("Operator: UNLOCKED", "badge-success");
    _setOperatorAuthCollapsed(true);
    refreshGuidedCalStatus();
  } else if (v.status === 503) {
    updateOperatorAuthBadge("Server token unset", "badge-error");
    _setOperatorAuthCollapsed(false);
  } else {
    updateOperatorAuthBadge("Invalid PIN/token", "badge-error");
    _setOperatorAuthCollapsed(false);
  }
}

function clearOperatorToken() {
  _v4SetToken("");
  updateOperatorAuthBadge("Operator PIN required", "badge-warning");
  _setOperatorAuthCollapsed(false);
}

function updateExpLabel() {
  const slider = document.getElementById("v4-exp-slider");
  const label = document.getElementById("v4-exp-label");
  if (!slider || !label) return;
  const us = Number(slider.value);
  label.textContent = (us / 1000).toFixed(0) + " ms";
}

async function fetchJson(url, opts) {
  const reqOpts = Object.assign({}, opts || {});
  const method = String(reqOpts.method || "GET").toUpperCase();
  if ((method !== "GET" && method !== "HEAD") || url === "/api/v2/calibration/raw12/guided/status") {
    const hdrs = Object.assign({}, reqOpts.headers || {});
    const tok = _v4GetToken();
    if (tok && !hdrs["X-PiTrac-Token"] && !hdrs["Authorization"]) {
      hdrs["X-PiTrac-Token"] = tok;
    }
    if (!hdrs["Content-Type"]) hdrs["Content-Type"] = "application/json";
    reqOpts.headers = hdrs;
  }
  try {
    const r = await fetch(url, reqOpts);
    const text = await r.text();
    let parsed;
    try {
      parsed = text ? JSON.parse(text) : {};
    } catch {
      parsed = { ok: false, error: text || `HTTP ${r.status}` };
    }
    if (r.status === 401) {
      updateOperatorAuthBadge("Operator PIN required", "badge-error");
      _setOperatorAuthCollapsed(false);
    } else if (r.status === 503 && parsed && parsed.error === "OPERATOR_AUTH_NOT_CONFIGURED") {
      updateOperatorAuthBadge("Server token unset", "badge-error");
      _setOperatorAuthCollapsed(false);
    }
    return { status: r.status, ok: r.ok, networkError: false, data: parsed };
  } catch (err) {
    const msg = (err && err.message) ? String(err.message) : String(err);
    return {
      status: 0,
      ok: false,
      networkError: true,
      data: { ok: false, error: "NETWORK_ERROR", message: msg },
    };
  }
}

async function refreshBoardAll() {
  await Promise.all([
    refreshOperatorAuthStatus(),
    refreshBoardStatus(),
    refreshBoardHist(),
    refreshShutdownCheck(),
    refreshCamStatus(),
    refreshRaw12Status(),
    refreshGuidedCalStatus(),
    refreshOtaImages(),
    refreshV4SessionConfig(),
    refreshPowerPolicy(),
  ]);
}

const _refreshSeq = {
  boardStatus: 0,
  boardHist: 0,
  shutdownCheck: 0,
  camStatus: 0,
  raw12Status: 0,
  guidedStatus: 0,
  v4Session: 0,
  lmControl: 0,
  powerPolicy: 0,
  otaImages: 0,
  otaApproval: 0,
};

// The status RPC can take 5 s, longer than the 4 s poll period. Order *completed*
// observations, and fail closed if the browser never receives an observation.
const STATUS_DEADLINE_MS = 6000;
let lastBoardStatusCompletion = 0;

function clearOtaSlot() {
  invalidateOtaApproval();
  const slot = document.getElementById("v4-ota-slot-badge");
  if (slot) {
    slot.className = "badge badge-neutral font-mono text-xs";
    slot.textContent = "Slot unknown";
  }
}

function _clearBoardStatusIndicators(reasonText) {
  renderLiveOnce(null);
  _renderPlayModeControls(v4PlayMode, v4SimClub, v4EffectivePlayMode, null);
  _refreshSeq.otaImages += 1;
  clearOtaSlot();
  const info = document.getElementById("v4-ota-info");
  if (info) info.textContent = "Current board/slot unavailable";
  const conn = document.getElementById("v4-conn-badge");
  const fw = document.getElementById("v4-fw-badge");
  const rail = document.getElementById("v4-rail-badge");
  const gDiag = document.getElementById("gate-diag");
  const gLease = document.getElementById("gate-lease");
  const gArm = document.getElementById("gate-arm");
  const gCaps = document.getElementById("gate-caps");

  if (conn) {
    conn.className = "badge badge-error";
    conn.textContent = "Board Unreachable";
  }
  if (fw) fw.textContent = "FW —";
  if (rail) rail.textContent = "+5V: —";
  if (gDiag) {
    gDiag.className = "stat-value text-base text-error";
    gDiag.textContent = "OFFLINE";
  }
  if (gLease) gLease.textContent = "Lease: unknown";
  if (gArm) {
    gArm.className = "stat-value text-base text-error";
    gArm.textContent = "GATED / UNKNOWN";
  }
  if (gCaps) gCaps.textContent = reasonText || "Status unavailable";
  const micBtn = document.getElementById("v4-trig-mic-btn");
  if (micBtn) micBtn.disabled = true;
  const micPresetSel = document.getElementById("v4-trig-mic-preset");
  if (micPresetSel) micPresetSel.disabled = true;
  const sessBtn = document.getElementById("v4-live-session-btn");
  if (sessBtn) sessBtn.disabled = true;
  const recalBtn = document.getElementById("v4-live-recal-btn");
  if (recalBtn) recalBtn.disabled = true;
  v4LastBoardArmedLive = false;
  const sleepBadge = document.getElementById("v4-sleep-badge");
  if (sleepBadge) {
    sleepBadge.className = "badge badge-sm hidden";
    sleepBadge.textContent = "";
  }
}

async function refreshBoardStatus() {
  const seq = ++_refreshSeq.boardStatus;
  const controller = new AbortController();
  const expire = () => {
    controller.abort();
    if (seq <= lastBoardStatusCompletion) return;
    lastBoardStatusCompletion = seq;
    _clearBoardStatusIndicators("Board status timed out");
  };
  const deadline = setTimeout(expire, STATUS_DEADLINE_MS);
  let response;
  try {
    response = await fetchJson("/api/v2/board/status", { signal: controller.signal });
  } finally {
    clearTimeout(deadline);
  }
  if (seq <= lastBoardStatusCompletion) return;
  lastBoardStatusCompletion = seq;
  const { ok, status, networkError, data } = response;
  const conn = document.getElementById("v4-conn-badge");
  const fw = document.getElementById("v4-fw-badge");
  const rail = document.getElementById("v4-rail-badge");
  const gDiag = document.getElementById("gate-diag");
  const gLease = document.getElementById("gate-lease");
  const gArm = document.getElementById("gate-arm");
  const gCaps = document.getElementById("gate-caps");

  if (networkError || !ok || status >= 400 || !data || !data.reachable || data.stale) {
    const errMsg = (data && (data.error || data.message)) || (networkError ? "Network error" : "Board offline");
    _clearBoardStatusIndicators(errMsg);
    return;
  }
  conn.className = data.fault === "none" ? "badge badge-success" : "badge badge-error";
  conn.textContent = `${data.power_state} · fault: ${data.fault}`;

  const caps = data.capabilities || {};
  fw.textContent = `FW ${caps.fw_version_str || "?"} (proto ${caps.protocol || "?"})`;
  const micBtn = document.getElementById("v4-trig-mic-btn");
  if (micBtn) micBtn.disabled = !caps.mic_only_beam_off;
  const micPresetSel = document.getElementById("v4-trig-mic-preset");
  if (micPresetSel) micPresetSel.disabled = !caps.mic_only_beam_off;
  const mv = data.raw_status && data.raw_status.mv ? (data.raw_status.mv / 1000).toFixed(3) + " V" : "—";
  rail.textContent = `+5V: ${mv}`;

  const gates = data.gates || {};
  const liveSessionBlocked =
    liveSessionBusy ||
    Boolean(data.live_once) ||
    data.power_state !== "RUNNING" ||
    data.fault_code !== 0 ||
    Boolean(gates.reconcile_required);
  const sessBtn = document.getElementById("v4-live-session-btn");
  if (sessBtn) sessBtn.disabled = liveSessionBlocked;
  const recalBtn = document.getElementById("v4-live-recal-btn");
  if (recalBtn) recalBtn.disabled = liveSessionBlocked;
  renderLiveOnce(data.power_state === "RUNNING" && data.fault_code === 0 && !gates.reconcile_required ? data.live_once : null);
  gDiag.textContent = gates.can_start_diagnostics ? "READY" : "BLOCKED";
  gDiag.className = "stat-value text-base " + (gates.can_start_diagnostics ? "text-success" : "text-warning");
  gLease.textContent = "Lease: " + (gates.busy_lease || "none");

  gArm.className = "stat-value text-base";
  gArm.textContent = `${gates.can_arm_dry ? "DRY OK" : "DRY GATED"} / ${gates.can_arm_live ? "LIVE OK" : "LIVE GATED"}`;
  const sleepBadgeOpts = { armedLive: Boolean(data.shot_armed && data.armed_live &&
    data.power_state === "RUNNING" && data.fault_code === 0 && !gates.reconcile_required) };
  if (typeof data.sleep_state === "string") sleepBadgeOpts.sleepState = data.sleep_state;
  if (typeof data.last_power_event === "string") sleepBadgeOpts.lastEvent = data.last_power_event;
  if (typeof data.wake_needs_live_rearm === "boolean") sleepBadgeOpts.wakeNeedsLiveRearm = data.wake_needs_live_rearm;
  _renderSleepWakeBadge(sleepBadgeOpts);
  if (typeof data.play_mode === "string" || typeof data.effective_mode === "string") {
    const applied = data.busy_lease === "SHOT_SESSION" && !data.live_once &&
      data.fault_code === 0 && !gates.reconcile_required ? data.live_trigger_mode : null;
    _renderPlayModeControls(data.play_mode, data.sim_club, data.effective_mode, applied || null);
  }
  if (typeof data.exposure_mode === "string" || typeof data.supports_outdoor_shutter === "boolean") {
    _renderExposureModeControls({
      exposureMode: data.exposure_mode,
      outdoorHoldUs: data.outdoor_hold_us,
      // Start LM reads the saved web session gain, which can differ from
      // boardd's default on upgraded installations.
      shotGain: document.getElementById("v4-sess-gain") ? undefined : data.shot_gain,
      supportsOutdoorShutter: data.supports_outdoor_shutter,
    });
  }

  if (data.live_once) {
    gCaps.textContent = `Supervised one-shot: ${data.live_once.phase} (check physical J7)`;
  } else if (data.sleep_state === "sleeping") {
    gCaps.textContent = "Sleeping (5% Wake) — wave club across light sheet to wake & re-arm";
  } else if (data.sleep_state === "waking_rearming") {
    gCaps.textContent = "Waking & Re-arming LIVE strobe…";
  } else if (data.shot_armed) {
    gCaps.textContent = data.armed_live ? "ARMED (LIVE shot mode)" : "ARMED (DRY shot mode)";
  } else if (caps.live_strobe_attestation) {
    gCaps.textContent = "WP5/WP6 live tier (verify live gate to arm live)";
  } else if (caps.binary_shot_report) {
    gCaps.textContent = "WP6 dry shot report active (1.46+ tier)";
  } else {
    gCaps.textContent = "Pre-WP0..WP6 (1.23 dry/cal tier)";
  }
}

async function refreshBoardHist() {
  const seq = ++_refreshSeq.boardHist;
  const { ok, data } = await fetchJson("/api/v2/board/hist");
  if (seq !== _refreshSeq.boardHist) return;
  const sum = document.getElementById("v4-hist-summary");
  const det = document.getElementById("v4-hist-detail");
  if (!ok || !data || !data.ok || !data.data) {
    if (sum) sum.textContent = "—";
    if (det) det.textContent = "Unavailable";
    return;
  }
  const h = data.data;
  const w = Array.isArray(h.words) ? h.words : [];
  const boots = h.boots ?? (w.length > 0 ? w[0] : "—");
  const downs = h.shutdown_requests ?? (w.length > 2 ? w[2] : "—");
  const cuts = h.power_cuts ?? (w.length > 7 ? w[7] : "—");
  const faults = h.faults ?? (w.length > 8 ? w[8] : "—");
  sum.textContent = `${boots} boots · ${cuts} cuts`;
  det.textContent = `Shutdowns: ${downs} · Faults: ${faults}`;
}

async function refreshShutdownCheck() {
  const seq = ++_refreshSeq.shutdownCheck;
  const { ok, data } = await fetchJson("/api/v2/board/shutdown-check");
  if (seq !== _refreshSeq.shutdownCheck) return;
  const v = document.getElementById("v4-shutdown-verdict");
  const raw = document.getElementById("v4-shutdown-raw");
  if (!ok || !data || !data.ok || !data.data) {
    if (v) {
      v.className = "stat-value text-base text-error";
      v.textContent = "ERROR";
    }
    if (raw) {
      raw.textContent = (data && (data.message || data.error)) || "Unavailable";
      raw.title = raw.textContent;
    }
    return;
  }
  const d = data.data;
  v.textContent = d.verdict || "UNKNOWN";
  v.className = "stat-value text-base " + (d.verdict === "NOT_SAFE" ? "text-info" : "text-warning");
  raw.textContent = d.raw || "";
  raw.title = d.raw || "";
}

async function refreshCamStatus() {
  const seq = ++_refreshSeq.camStatus;
  const { ok, data } = await fetchJson("/api/v2/cameras/status");
  if (seq !== _refreshSeq.camStatus) return;
  const line = document.getElementById("v4-cam-status-line");
  const c0Dev = document.getElementById("cam0-dev");
  const c1Dev = document.getElementById("cam1-dev");
  if (!ok || !data || !data.reachable || data.stale) {
    if (line) line.textContent = "pitrac-camd offline: " + ((data && (data.error || data.message)) || "unavailable");
    if (c0Dev) c0Dev.textContent = "";
    if (c1Dev) c1Dev.textContent = "";
    return;
  }
  if (!data.discovered) {
    if (line) line.textContent = "Mira220 discovery issue: " + (data.error || "not found");
    if (c0Dev) c0Dev.textContent = "";
    if (c1Dev) c1Dev.textContent = "";
    return;
  }
  line.textContent = `pitrac-camd online · lock: ${data.lock_busy ? "BUSY (pitrac-lm active)" : "FREE"} · YOLO26: ${data.yolo_ready ? "WARM (736×544)" : "unavailable"}`;
  if (typeof data.swap_cameras === "boolean") {
    v4SwapCameras = data.swap_cameras;
    const swapBadge = document.getElementById("v4-swap-badge");
    if (swapBadge) {
      swapBadge.textContent = v4SwapCameras ? "Roles: Swapped" : "Roles: Normal";
      swapBadge.className = v4SwapCameras ? "badge badge-info text-xs" : "badge badge-outline text-xs";
    }
  }
  for (const [role, dev] of [["cam0", c0Dev], ["cam1", c1Dev]]) {
    const cam = data[role];
    if (!cam) continue;
    v4PreviewGeometry[role] = {
      roi_y: cam.roi_y ?? data[`${role}_roi_y`] ?? 0,
      height: cam.height ?? data.roi_height ?? 1400,
    };
    if (!v4ShowingStill[role]) _useCameraGeometry(role, v4PreviewGeometry[role], false);
    if (dev) {
      dev.textContent = `(${cam.module} · ${cam.video}${v4SwapCameras ? " · SWAPPED" : ""})`;
      dev.className = v4SwapCameras ? "text-info font-semibold font-mono" : "opacity-60 font-mono";
    }
  }
}

async function toggleSwapCameras() {
  const btn = document.getElementById("v4-swap-cams-btn");
  const line = document.getElementById("v4-cam-status-line");
  const nextSwap = !v4SwapCameras;
  if (btn) btn.disabled = true;
  try {
    const { data } = await fetchJson("/api/v2/cameras/swap", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ swap_cameras: nextSwap }),
    });
    if (!data || !data.ok) {
      if (line) line.textContent = "Camera swap error: " + ((data && data.message) || "failed (unlock Operator Auth?)");
      return;
    }
    v4SwapCameras = Boolean(data.data.swap_cameras);
    await Promise.all([refreshCamStatus(), refreshV4SessionConfig(), refreshRaw12Status()]);
    const cams = data.data.cameras || {};
    for (const role of ["cam0", "cam1"]) {
      const img = document.getElementById(`${role}-img`);
      const metrics = document.getElementById(`${role}-metrics`);
      const info = cams[role];
      if (img) img.style.opacity = "0.35";
      if (metrics && info) {
        metrics.textContent = `${v4SwapCameras ? "SWAPPED" : "NORMAL"} → now ${info.module} (${info.video}) · capture Snapshot or Flash to refresh`;
        metrics.className = "font-mono text-info font-semibold";
      }
    }
    if (data.data.lm_running && line) {
      line.textContent += " · Restart pitrac-lm to apply swapped cameras";
    }
  } finally {
    if (btn) btn.disabled = false;
  }
}

function renderCamResult(role, info) {
  if (!info) return;
  _useCameraGeometry(role, info, true);
  const img = document.getElementById(`${role}-img`);
  const devEl = document.getElementById(`${role}-dev`);
  const metrics = document.getElementById(`${role}-metrics`);
  const yoloEl = document.getElementById(`${role}-yolo`);
  if (info.image_url && img) {
    img.style.opacity = "1";
    img.src = info.image_url;
  }
  if (devEl && info.module && info.video) {
    devEl.textContent = `(${info.module} · ${info.video}${v4SwapCameras ? " · SWAPPED" : ""})`;
    devEl.className = v4SwapCameras ? "text-info font-semibold font-mono" : "opacity-60 font-mono";
  }
  if (metrics) {
    const busTag = typeof info.i2c_bus === "number" ? `bus ${info.i2c_bus} · ` : "";
    metrics.textContent = `${busTag}mean ${Number(info.mean || 0).toFixed(1)} · max ${Number(info.max || 0).toFixed(0)} · sharp ${Number(info.sharpness || 0).toFixed(1)}`;
    metrics.className = "font-mono opacity-80";
  }
  if (yoloEl) {
    const dets = info.detections || [];
    v4LastBallDets[role] = dets.length > 0
      ? { cx: Number(dets[0].cx), cy: Number(dets[0].cy), r: Number(dets[0].r), conf: Number(dets[0].conf) }
      : null;
    if (dets.length > 0) {
      const d = dets[0];
      yoloEl.textContent = `YOLO26 (${Number(info.yolo_ms || 0).toFixed(1)} ms): ball ${(d.conf * 100).toFixed(1)}% @ (${d.cx.toFixed(1)}, ${d.cy.toFixed(1)}) r=${d.r.toFixed(1)} px`;
      yoloEl.className = "text-xs font-mono mt-1 text-success";
    } else if (info.yolo_ms > 0) {
      yoloEl.textContent = `YOLO26 (${Number(info.yolo_ms).toFixed(1)} ms): 0 balls (try IR flash if NIR-filtered)`;
      yoloEl.className = "text-xs font-mono mt-1 opacity-70";
    } else {
      yoloEl.textContent = "";
    }
    _updateDetectedBall3D();
  }
}

let v4LmRunning = false;
let v4RequireReadyBall = true;
let v4ReadyGate = "p6_required";

function _normalizeReadyGate(val, fallbackRequireReadyBall = true) {
  if (val === "p6_required" || val === "mat_mark_bypass") return val;
  return val === undefined && !fallbackRequireReadyBall ? "mat_mark_bypass" : "p6_required";
}

function _selectedReadyGate() {
  const el = document.getElementById("v4-sess-ready-gate");
  if (el && (el.value === "p6_required" || el.value === "mat_mark_bypass")) {
    return el.value;
  }
  return "p6_required";
}

function updateV4ReadyGateBadge(modeOverride) {
  const mode = _normalizeReadyGate(
    modeOverride !== undefined ? modeOverride : _selectedReadyGate(),
    true
  );
  const badge = document.getElementById("v4-ready-gate-badge");
  if (!badge) return;
  const onceBypass = liveOnce?.require_ready_ball === false;
  const configured = v4ReadyGate === "mat_mark_bypass";
  if (onceBypass || configured || mode === "mat_mark_bypass") {
    badge.className = "badge badge-warning badge-sm";
    badge.textContent = onceBypass
      ? "MAT-MARK BYPASS ACTIVE (P6 OFF · LIVE once)"
      : `MAT-MARK BYPASS ${configured ? "CONFIGURED" : "SELECTED"} (P6 OFF · >=2s cooldown)`;
    if (badge.classList && typeof badge.classList.remove === "function") {
      badge.classList.remove("hidden");
    }
  } else {
    badge.className = "badge badge-warning badge-sm hidden";
    badge.textContent = "";
    if (badge.classList && typeof badge.classList.add === "function") {
      badge.classList.add("hidden");
    }
  }
}

async function capturePreviewSnapshot() {
  if (v4LmRunning) {
    const sl = document.getElementById("v4-cam-status-line");
    if (sl) sl.textContent = "pitrac-lm owns cameras — click Live Preview to view the P6 Ready-Zone feed without preempting your session, or Stop LM first.";
    return false;
  }
  if (v4CaptureInFlight) return true;
  v4CaptureInFlight = true;
  const btn = document.getElementById("v4-snap-btn");
  if (btn) btn.disabled = true;
  try {
    const exposure_us = Number(document.getElementById("v4-exp-slider").value);
    const yolo = document.getElementById("v4-yolo-toggle").checked;
    const { data } = await fetchJson("/api/v2/cameras/snapshot", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ camera: "both", exposure_us, yolo }),
    });
    if (!data || !data.ok) {
      document.getElementById("v4-cam-status-line").textContent = "Snapshot error: " + ((data && data.message) || "failed");
      return false;
    }
    renderCamResult("cam0", data.data.cam0);
    renderCamResult("cam1", data.data.cam1);
    return true;
  } finally {
    v4CaptureInFlight = false;
    if (btn) btn.disabled = false;
  }
}

let v4LiveActive = false;

function _refreshLmReadyFeedOnce() {
  const sl = document.getElementById("v4-cam-status-line");
  if (!v4RequireReadyBall) {
    if (sl) sl.textContent = "pitrac-lm is armed with Ready Gate = mat_mark_bypass (P6 OFF; cameras are in hardware slave-trigger mode — select P6 Required for live free-running feed)";
    return;
  }
  const ts = Date.now();
  for (const role of ["cam0", "cam1"]) {
    _useCameraGeometry(role, v4PreviewGeometry[role], false);
    v4LastBallDets[role] = null;
  }
  if (v4LastBall3D) _updateDetectedBall3D();
  const c0 = document.getElementById("cam0-img");
  const c1 = document.getElementById("cam1-img");
  if (c0) c0.src = `/images/v4_ready_cam0.jpg?t=${ts}`;
  if (c1) c1.src = `/images/v4_ready_cam1.jpg?t=${ts}`;
  const m0 = document.getElementById("cam0-metrics");
  const m1 = document.getElementById("cam1-metrics");
  if (m0) m0.textContent = "LM P6 Ready-Zone Feed (free-running)";
  if (m1) m1.textContent = "LM P6 Ready-Zone Feed (free-running)";
  if (sl) sl.textContent = "Streaming live P6 Ready-Zone feed from pitrac-lm (green polygon = ready box · zero board lease contention)";
}

async function _runLivePreviewLoop() {
  if (!v4LiveActive) return;
  if (v4LmRunning) {
    _refreshLmReadyFeedOnce();
    v4LiveTimer = setTimeout(_runLivePreviewLoop, 250);
    return;
  }
  const ok = await capturePreviewSnapshot();
  if (!v4LiveActive) return;
  if (!ok) {
    // Stop auto-polling on camera error instead of hammering a faulted driver.
    toggleAutoRefresh();
    return;
  }
  // Wait 1800 ms AFTER capture finishes so mira220's 1000 ms runtime-PM
  // autosuspend settles completely before reopening the stream (avoids -EREMOTEIO
  // race inside rp1_cfe_downstream cfe_start_streaming).
  v4LiveTimer = setTimeout(_runLivePreviewLoop, 1800);
}

function toggleAutoRefresh() {
  const btn = document.getElementById("v4-live-btn");
  if (v4LiveActive || v4LiveTimer) {
    v4LiveActive = false;
    if (v4LiveTimer) clearTimeout(v4LiveTimer);
    v4LiveTimer = null;
    if (btn) {
      btn.className = "btn btn-sm btn-outline gap-1";
      btn.textContent = "Live Preview";
    }
    return;
  }
  v4LiveActive = true;
  if (btn) {
    btn.className = "btn btn-sm btn-error gap-1";
    btn.textContent = "Stop Preview";
  }
  _runLivePreviewLoop();
}

async function captureGuardedFlash() {
  const confirm = document.getElementById("v4-flash-confirm").checked;
  const out = document.getElementById("v4-flash-result");
  out.classList.remove("hidden");
  if (v4LmRunning) {
    out.textContent = "Stop pitrac-lm before running Single-Flash Ball Snapshot (otherwise it preempts SHOT_SESSION).";
    out.className = "text-xs font-mono text-warning";
    return;
  }
  if (!confirm) {
    out.textContent = "Check the live 850 nm flash safety confirmation box first.";
    out.className = "text-xs font-mono text-warning";
    return;
  }
  const btn = document.getElementById("v4-flash-btn");
  btn.disabled = true;
  out.textContent = "Running guarded 3% / 1% staircase + single IR flash (auto-disarm guaranteed)…";
  out.className = "text-xs font-mono text-info";
  try {
    const target_amps = Number(document.getElementById("v4-flash-amps").value);
    const pulse_us = Number(document.getElementById("v4-flash-us").value);
    const yolo = document.getElementById("v4-yolo-toggle").checked;
    const { data } = await fetchJson("/api/v2/cameras/flash-snapshot", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ confirm_live_flash: true, target_amps, pulse_us, yolo }),
    });
    const disarmedOk = Boolean(data && (data.disarmed === true || (data.data && data.data.disarmed === true)));
    if (!data || !data.ok) {
      const disarmNote = disarmedOk
        ? "Board returned to DRY"
        : "DISARM UNVERIFIED — BOARD STATE UNKNOWN (run Reconcile immediately!)";
      out.textContent = `Flash aborted (${disarmNote}): ${(data && data.message) || JSON.stringify(data)}`;
      out.className = "text-xs font-mono text-error";
      refreshBoardStatus();
      return;
    }
    renderCamResult("cam0", data.data.cam0);
    renderCamResult("cam1", data.data.cam1);
    const f = data.data.flash || {};
    if (!disarmedOk) {
      out.textContent = `Flash captured but DISARM UNVERIFIED — BOARD STATE UNKNOWN (run Reconcile!): gate ${f.gate_percent}% · ${f.pulse_us} µs`;
      out.className = "text-xs font-mono text-error";
    } else {
      out.textContent = `Flash OK (verified DRY): gate ${f.gate_percent}% · ${f.pulse_us} µs · plateau ${f.measured_amps ?? "?"} A`;
      out.className = "text-xs font-mono text-success";
    }
    refreshBoardStatus();
  } finally {
    btn.disabled = false;
  }
}

async function refreshRaw12Status() {
  const seq = ++_refreshSeq.raw12Status;
  const { ok, data } = await fetchJson("/api/v2/calibration/raw12/status");
  if (seq !== _refreshSeq.raw12Status) return;
  const badge = document.getElementById("raw12-count-badge");
  const out = document.getElementById("raw12-output");
  if (!ok || !data || data.error) {
    v4ActiveRig = null;
    _updateAlignInfoBadge();
    badge.textContent = "Pairs: unknown";
    out.textContent = "RAW12 calibration unavailable: " + ((data && data.error) || "error");
    return;
  }
  badge.textContent = `Pairs ${data.paired_frames ?? data.cam0_frames} / ${data.target_frames}${data.has_world_pose ? " · World OK" : ""}`;
  _updateGuidedWorldBadge(Boolean(data.has_world_pose));
  const act = data.active_intrinsics || {};
  v4ActiveRig = act;
  _updateAlignInfoBadge();
  _updateDetectedBall3D();
  updateFocusOverlay("cam0");
  updateFocusOverlay("cam1");
  const st = act.stereo;
  const stereoLine = st
    ? `${st.status} (baseline ${(Number(st.baseline_m || 0) * 1000).toFixed(1)} mm · holdout ${Number(st.holdout_rms_px || 0).toFixed(3)} px · world 3D ${Number(st.world_3d_rms_mm || 0).toFixed(2)} mm)`
    : "uncalibrated";
  const lines = [
    `Session dir: ${data.session_dir}`,
    `Frames: CAM0=${data.cam0_frames}, CAM1=${data.cam1_frames}, paired=${data.paired_frames ?? 0} (min ${data.min_frames || 11}, target ${data.target_frames})`,
    `World-line reference pose: ${data.has_world_pose ? "CAPTURED" : "not captured yet"}`,
    `Ready: intrinsics=${data.ready_to_solve ? "YES" : "NO"} · stereo+world=${data.ready_to_solve_stereo ? "YES" : "NO"}`,
    `Active CAM0 intrinsics: ${act.cam0 ? `${act.cam0.status} (holdout RMS ${Number(act.cam0.holdout_rms_px || 0).toFixed(3)} px)` : "uncalibrated"}`,
    `Active CAM1 intrinsics: ${act.cam1 ? `${act.cam1.status} (holdout RMS ${Number(act.cam1.holdout_rms_px || 0).toFixed(3)} px)` : "uncalibrated"}`,
    `Active Stereo + World:  ${stereoLine}`,
  ];
  out.textContent = lines.join("\n");
}

function onRaw12StrobeToggle() {
  const on = Boolean(document.getElementById("raw12-use-strobe")?.checked);
  const amps = document.getElementById("raw12-flash-amps");
  const us = document.getElementById("raw12-flash-us");
  const row = document.getElementById("raw12-strobe-confirm-row");
  if (amps) amps.disabled = !on;
  if (us) us.disabled = !on;
  if (row) row.classList.toggle("hidden", !on);
  const confirm = document.getElementById("raw12-strobe-confirm");
  if (confirm) confirm.checked = false;
}

function resetManualCapture() {
  const strobe = document.getElementById("raw12-use-strobe");
  const delay = document.getElementById("raw12-delay-sec");
  if (strobe) strobe.checked = false;
  if (delay) delay.value = "0";
  onRaw12StrobeToggle();
}

function _raw12FlashConfirmed() {
  return v4AdvancedMode && v4ActiveTab === "calibration" && document.visibilityState !== "hidden"
    && document.getElementById("raw12-manual-details")?.open
    && document.getElementById("raw12-use-strobe")?.checked
    && document.getElementById("raw12-strobe-confirm")?.checked;
}

async function _waitRaw12Delay(outEl, useStrobe) {
  const delaySec = Math.max(0, Math.min(10, Number(document.getElementById("raw12-delay-sec")?.value || 0)));
  for (let rem = delaySec; rem > 0; rem--) {
    if (outEl) outEl.textContent = `Hold ChArUco board steady… capturing in ${rem} s`;
    await new Promise((r) => setTimeout(r, 1000));
  }
  // A tab or Advanced change can revoke confirmation during the countdown.
  if (useStrobe && !_raw12FlashConfirmed()) {
    if (outEl) outEl.textContent = "Flash cancelled: manual strobe confirmation no longer active.";
    return false;
  }
  return true;
}

function _buildRaw12CapturePayload(outEl) {
  const use_strobe = Boolean(document.getElementById("raw12-use-strobe")?.checked);
  if (!use_strobe) {
    const exposure_us = Number(document.getElementById("v4-exp-slider").value);
    return { ok: true, use_strobe: false, payload: { exposure_us, use_strobe: false } };
  }
  if (!_raw12FlashConfirmed()) {
    if (outEl) outEl.textContent = "Open Advanced → Manual RAW12 and confirm live 850 nm flash safety first.";
    return { ok: false, use_strobe: true, payload: null };
  }
  const target_amps = Number(document.getElementById("raw12-flash-amps")?.value || 4.0);
  const pulse_us = Number(document.getElementById("raw12-flash-us")?.value || 70);
  return {
    ok: true,
    use_strobe: true,
    payload: {
      use_strobe: true,
      confirm_live_flash: true,
      target_amps,
      pulse_us,
      exposure_us: 120000,
    },
  };
}

function _showCalibrationPair(c0, c1) {
  for (const [role, frame] of [["cam0", c0], ["cam1", c1]]) {
    v4LastBallDets[role] = null;
    if (!frame || !frame.image_url) continue;
    _useCameraGeometry(role, { roi_y: 0, height: 1400 }, true);
    document.getElementById(`${role}-img`).src = frame.image_url;
  }
  _updateDetectedBall3D();
}

async function captureRaw12Pair() {
  const btn = document.getElementById("raw12-cap-btn");
  const wbtn = document.getElementById("raw12-world-btn");
  const out = document.getElementById("raw12-output");
  if (v4LmRunning) {
    if (out) out.textContent = "Stop pitrac-lm before capturing RAW12 ChArUco poses (cameras & board are owned by SHOT_SESSION).";
    return;
  }
  const spec = _buildRaw12CapturePayload(out);
  if (!spec.ok) return;
  btn.disabled = true;
  if (wbtn) wbtn.disabled = true;
  try {
    if (!await _waitRaw12Delay(out, spec.use_strobe)) return;
    if (spec.use_strobe) {
      out.textContent = `Firing guarded ${spec.payload.target_amps.toFixed(1)} A / ${spec.payload.pulse_us} µs RAW12 ChArUco flash (auto-disarm to DRY)…`;
    }
    const { data } = await fetchJson("/api/v2/calibration/raw12/capture", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(spec.payload),
    });
    if (!data || !data.ok) {
      const disarmNote = spec.use_strobe
        ? (data && data.disarmed === true ? " [verified DRY]" : " [DISARM UNVERIFIED — run Reconcile!]")
        : "";
      out.textContent = `RAW12 capture failed${disarmNote}: ` + ((data && data.message) || JSON.stringify(data));
      if (spec.use_strobe) refreshBoardStatus();
      return;
    }
    const c0 = data.data.cam0;
    const c1 = data.data.cam1;
    _showCalibrationPair(c0, c1);
    await refreshRaw12Status();
    if (spec.use_strobe) refreshBoardStatus();
    const fl = data.data.flash;
    const flLine = fl
      ? `  Strobe (verified DRY): gate ${fl.gate_percent}% · ${fl.measured_amps ?? "?"} A · ${fl.pulse_us} µs\n`
      : "";
    out.textContent +=
      `\n\nCaptured pair #${data.data.frame_index}:\n` +
      flLine +
      `  CAM0: ${c0.bytes_used} B (stride ${c0.bytes_per_line}), 12-bit max ${c0.max12 ?? "?"}, ChArUco corners=${c0.charuco ? c0.charuco.corners : 0}\n` +
      `  CAM1: ${c1.bytes_used} B (stride ${c1.bytes_per_line}), 12-bit max ${c1.max12 ?? "?"}, ChArUco corners=${c1.charuco ? c1.charuco.corners : 0}`;
  } finally {
    btn.disabled = false;
    if (wbtn) wbtn.disabled = false;
  }
}

async function solveRaw12Calibration() {
  const btn = document.getElementById("raw12-solve-btn");
  const out = document.getElementById("raw12-output");
  btn.disabled = true;
  out.textContent = "Solving pose-disjoint ChArUco intrinsics (80/20 holdout)…";
  try {
    const lens_id = document.getElementById("raw12-lens-id").value.trim() || "mira220-stock";
    const focus_mark = document.getElementById("raw12-focus-mark").value.trim();
    const { data } = await fetchJson("/api/v2/calibration/raw12/solve", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ lens_id, focus_mark }),
    });
    await Promise.all([refreshRaw12Status(), refreshV4SessionConfig()]);
    out.textContent += `\n\n--- Intrinsics solve result ---\n${JSON.stringify(data, null, 2)}`;
  } finally {
    btn.disabled = false;
  }
}

async function captureRaw12WorldPose() {
  const btn = document.getElementById("raw12-world-btn");
  const cbtn = document.getElementById("raw12-cap-btn");
  const out = document.getElementById("raw12-output");
  const summary = document.getElementById("guided-solve-summary");
  if (v4LmRunning) {
    const busyMsg = "Stop pitrac-lm before capturing World-Line Reference Pose (cameras & board are owned by SHOT_SESSION).";
    if (out) out.textContent = busyMsg;
    if (summary) summary.textContent = busyMsg;
    return;
  }
  const spec = _buildRaw12CapturePayload(out);
  if (!spec.ok) {
    if (summary && out) summary.textContent = out.textContent;
    return;
  }
  if (btn) btn.disabled = true;
  if (cbtn) cbtn.disabled = true;
  try {
    if (!await _waitRaw12Delay(out, spec.use_strobe)) {
      if (summary && out) summary.textContent = out.textContent;
      return;
    }
    if (spec.use_strobe) {
      const flashMsg = `Firing guarded ${spec.payload.target_amps.toFixed(1)} A / ${spec.payload.pulse_us} µs World-Pose flash (auto-disarm to DRY)…`;
      if (out) out.textContent = flashMsg;
      if (summary) summary.textContent = flashMsg;
    }
    const { data } = await fetchJson("/api/v2/calibration/raw12/capture-world", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(spec.payload),
    });
    if (!data || !data.ok) {
      const disarmNote = spec.use_strobe
        ? (data && data.disarmed === true ? " [verified DRY]" : " [DISARM UNVERIFIED — run Reconcile!]")
        : "";
      const errLine = `World-pose capture failed${disarmNote}: ` + ((data && data.message) || JSON.stringify(data));
      if (out) out.textContent = errLine;
      if (summary) summary.textContent = errLine;
      if (spec.use_strobe) refreshBoardStatus();
      return;
    }
    const c0 = data.data.cam0;
    const c1 = data.data.cam1;
    _showCalibrationPair(c0, c1);
    await refreshRaw12Status();
    if (spec.use_strobe) refreshBoardStatus();
    const fl = data.data.flash;
    const flLine = fl
      ? `  Strobe (verified DRY): gate ${fl.gate_percent}% · ${fl.measured_amps ?? "?"} A · ${fl.pulse_us} µs\n`
      : "";
    if (out) {
      out.textContent +=
        `\n\nCaptured World-Line Reference Pose:\n` +
        flLine +
        `  CAM0: ChArUco corners=${c0?.charuco?.corners ?? 0} (12-bit max ${c0?.max12 ?? "?"})\n` +
        `  CAM1: ChArUco corners=${c1?.charuco?.corners ?? 0} (12-bit max ${c1?.max12 ?? "?"})`;
    }
    if (summary) {
      summary.textContent =
        `World Pose captured: CAM0=${c0?.charuco?.corners ?? 0} corners, CAM1=${c1?.charuco?.corners ?? 0} corners.`;
    }
  } finally {
    if (btn) btn.disabled = false;
    if (cbtn) cbtn.disabled = false;
  }
}

async function solveRaw12StereoAndWorld() {
  const btn = document.getElementById("raw12-stereo-btn");
  const out = document.getElementById("raw12-output");
  if (btn) btn.disabled = true;
  out.textContent = "Solving M6 joint stereo extrinsics (R_10, t_10) + Kabsch world registration…";
  try {
    const board_placement = document.getElementById("raw12-world-placement")?.value || "vertical_facing_lm";
    const { data } = await fetchJson("/api/v2/calibration/raw12/solve-stereo", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ board_placement }),
    });
    await Promise.all([refreshRaw12Status(), refreshV4SessionConfig()]);
    out.textContent += `\n\n--- Stereo + World solve result ---\n${JSON.stringify(data, null, 2)}`;
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function solveRaw12WorldOnly() {
  const btn = document.getElementById("raw12-world-only-btn");
  const out = document.getElementById("raw12-output");
  const summary = document.getElementById("guided-solve-summary");
  if (btn) btn.disabled = true;
  const startMsg = "Solving World-Only registration (preserving rigid R_10 / t_10)…";
  if (out) out.textContent = startMsg;
  if (summary) summary.textContent = startMsg;
  try {
    const board_placement = document.getElementById("raw12-world-placement")?.value || "vertical_facing_lm";
    const { data } = await fetchJson("/api/v2/calibration/raw12/solve-world-only", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ board_placement }),
    });
    await Promise.all([refreshRaw12Status(), refreshV4SessionConfig()]);
    const restartNote = data?.lm_restart_required ? "\nNOTE: pitrac-lm is running — restart LM to load the new world pose!" : "";
    if (out) out.textContent += `\n\n--- World-Only result ---${restartNote}\n${JSON.stringify(data, null, 2)}`;
    if (summary) {
      if (data && data.ok) {
        const rms = data.solve?.world_3d_rms_mm;
        const rmsTxt = Number.isFinite(rms) ? ` (world 3D RMS ${rms.toFixed(3)} mm)` : "";
        summary.textContent = `World-Only imported${rmsTxt}.${data.lm_restart_required ? " Restart LM to load new world pose." : ""}`;
      } else {
        summary.textContent = `World-Only failed: ${(data && (data.message || data.error)) || "see raw log"}`;
      }
    }
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function resetRaw12Session() {
  await fetchJson("/api/v2/calibration/raw12/reset", { method: "POST" });
  await Promise.all([refreshRaw12Status(), refreshGuidedCalStatus()]);
}

// =========================================================================
// Guided 6-8 fps Strobe/Ambient Video Calibration, 5x4 Heatmap & Solve All
// =========================================================================

let _guidedWs = null;
let _guidedWsId = null;
let _guidedStarting = false;
let _guidedActive = false;
let _guidedUseStrobe = false;
let _guidedLastState = null;
let _guidedLastFrames = { cam0: null, cam1: null };
let _guidedLastDet = { cam0: null, cam1: null, accepted: false, reason: "" };
let _guidedFlashUntilMs = 0;
let _guidedPulseAnimTimer = null;
let _guidedChargeTimer = null;
let _guidedAudioCtx = null;

function _setBadgeState(el, text, cls) {
  if (!el) return;
  el.textContent = text;
  if (typeof el.className === "string" || el.className === undefined) {
    el.className = `badge badge-sm font-mono ${cls}`;
  }
}

function _updateGuidedWorldBadge(locked) {
  const wb = document.getElementById("guided-world-badge");
  if (wb) {
    _setBadgeState(wb, locked ? "World Pose Locked ✓" : "World Pose: pending", locked ? "badge-success" : "badge-outline");
  }
}

function _isGuidedStrobeSelected() {
  const strobeRadio = document.getElementById("guided-mode-strobe");
  return strobeRadio ? Boolean(strobeRadio.checked) : true;
}

function onGuidedModeChange() {
  const strobe = _isGuidedStrobeSelected();
  const confirmRow = document.getElementById("guided-strobe-confirm-row");
  const ampsWrap = document.getElementById("guided-amps-wrap");
  const pulseWrap = document.getElementById("guided-pulse-wrap");
  const fpsEl = document.getElementById("guided-fps");
  const durEl = document.getElementById("guided-max-duration");
  if (confirmRow && confirmRow.classList) confirmRow.classList.toggle("hidden", !strobe);
  if (ampsWrap && ampsWrap.classList) ampsWrap.classList.toggle("hidden", !strobe);
  if (pulseWrap && pulseWrap.classList) pulseWrap.classList.toggle("hidden", !strobe);
  if (fpsEl) {
    fpsEl.max = strobe ? "8" : "10";
    fpsEl.value = strobe ? "7" : "8";
  }
  if (durEl) {
    durEl.max = strobe ? "45" : "60";
    if (strobe && Number(durEl.value) > 45) durEl.value = "45";
  }
}

function _setGuidedRunningUI(running, useStrobe) {
  // A status GET started before this transition must not disable Stop or
  // hidden-tab cleanup (or restore a stale 'active' after confirmed OFF).
  ++_refreshSeq.guidedStatus;
  if (_guidedChargeTimer !== null) {
    clearTimeout(_guidedChargeTimer);
    _guidedChargeTimer = null;
  }
  _guidedActive = Boolean(running);
  _guidedUseStrobe = Boolean(running && useStrobe);
  const startBtn = document.getElementById("guided-start-btn");
  const resumeBtn = document.getElementById("guided-resume-btn");
  const stopBtn = document.getElementById("guided-stop-btn");
  const tagBtn = document.getElementById("guided-tag-world-btn");
  const solveBtn = document.getElementById("guided-solve-all-btn");
  if (startBtn) startBtn.disabled = _guidedActive;
  if (resumeBtn) resumeBtn.disabled = _guidedActive;
  if (stopBtn) stopBtn.disabled = !_guidedActive;
  if (tagBtn) tagBtn.disabled = !_guidedActive;
  if (solveBtn) solveBtn.disabled = _guidedActive;

  if (_guidedActive && !_guidedPulseAnimTimer && typeof setInterval === "function") {
    _guidedPulseAnimTimer = setInterval(() => {
      if (_guidedLastState) {
        drawGuidedCanvas("cam0", _guidedLastFrames.cam0, _guidedLastDet.cam0, _guidedLastState, _guidedLastDet.accepted, _guidedLastDet.reason);
        drawGuidedCanvas("cam1", _guidedLastFrames.cam1, _guidedLastDet.cam1, _guidedLastState, _guidedLastDet.accepted, _guidedLastDet.reason);
      }
    }, 180);
  } else if (!_guidedActive && _guidedPulseAnimTimer && typeof clearInterval === "function") {
    clearInterval(_guidedPulseAnimTimer);
    _guidedPulseAnimTimer = null;
  }
}

function playGuidedAcceptBeep() {
  const chk = document.getElementById("guided-audio-beep");
  if (chk && !chk.checked) return;
  if (typeof window === "undefined") return;
  const AudioCtx = window.AudioContext || window.webkitAudioContext;
  if (typeof AudioCtx !== "function") return;
  try {
    if (!_guidedAudioCtx) _guidedAudioCtx = new AudioCtx();
    if (_guidedAudioCtx.state === "suspended" && typeof _guidedAudioCtx.resume === "function") {
      _guidedAudioCtx.resume();
    }
    const now = _guidedAudioCtx.currentTime;
    const osc = _guidedAudioCtx.createOscillator();
    const gain = _guidedAudioCtx.createGain();
    osc.type = "sine";
    osc.frequency.setValueAtTime(880, now);
    osc.frequency.exponentialRampToValueAtTime(1174.66, now + 0.08);
    gain.gain.setValueAtTime(0.08, now);
    gain.gain.exponentialRampToValueAtTime(0.001, now + 0.11);
    osc.connect(gain);
    gain.connect(_guidedAudioCtx.destination);
    osc.start(now);
    osc.stop(now + 0.12);
  } catch {
    /* ignore WebAudio autoplay restrictions */
  }
}

function updateGuidedReadinessUI(state, safety) {
  if (!state) return;
  _guidedLastState = state;
  const r = state.readiness || {};
  const coach = state.coaching || {};

  _updateGuidedWorldBadge(Boolean(r.world_pose_captured));
  _setBadgeState(
    document.getElementById("guided-pill-world"),
    `World Pose: ${r.world_pose_captured ? "LOCKED ✓" : "MISSING"}`,
    r.world_pose_captured ? "badge-success" : "badge-warning",
  );
  _setBadgeState(
    document.getElementById("guided-pill-stereo"),
    `Stereo Pairs: ${r.stereo_pairs ?? 0}/${r.target_stereo_pairs ?? 20}`,
    r.stereo_pairs_ok ? "badge-success" : ((r.stereo_pairs || 0) > 0 ? "badge-warning" : "badge-outline"),
  );
  _setBadgeState(
    document.getElementById("guided-pill-cam0"),
    `CAM0 FOV: ${Number(r.cam0_fov_pct || 0).toFixed(0)}%`,
    r.cam0_fov_ok ? "badge-success" : ((r.cam0_fov_pct || 0) > 0 ? "badge-warning" : "badge-outline"),
  );
  _setBadgeState(
    document.getElementById("guided-pill-cam1"),
    `CAM1 FOV: ${Number(r.cam1_fov_pct || 0).toFixed(0)}%`,
    r.cam1_fov_ok ? "badge-success" : ((r.cam1_fov_pct || 0) > 0 ? "badge-warning" : "badge-outline"),
  );
  const div = r.diversity || {};
  const divTxt = r.diversity_ok
    ? `Tilt & Depth: OK (${Number(div.scale_ratio || 1).toFixed(2)}×)`
    : `Tilt ${div.tilt_ok ? "OK" : "need"} · Depth ${Number(div.scale_ratio || 1).toFixed(2)}×`;
  _setBadgeState(
    document.getElementById("guided-pill-diversity"),
    divTxt,
    r.diversity_ok ? "badge-success" : "badge-warning",
  );

  const banner = document.getElementById("guided-coaching-banner");
  if (banner) {
    banner.textContent = coach.message || "Sweep board smoothly across all red outer-rim cells.";
    banner.className = r.all_ready
      ? "alert alert-success py-2 px-3 text-xs font-semibold"
      : "alert alert-info py-2 px-3 text-xs font-semibold";
  }

  if (safety) {
    const rolling = Number(safety.rolling_charge_mc || 0);
    const hardCap = Number(safety.charge_hard_cap_mc || 30.0);
    const softCap = Number(safety.charge_soft_cap_mc || 24.0);
    const bar = document.getElementById("guided-charge-bar");
    const cTxt = document.getElementById("guided-charge-text");
    const pTxt = document.getElementById("guided-pulse-text");
    const tTxt = document.getElementById("guided-timer-text");
    if (bar) {
      bar.max = hardCap;
      bar.value = Math.min(hardCap, rolling);
      bar.className = rolling >= softCap * 0.8
        ? "progress progress-error w-full h-2"
        : "progress progress-warning w-full h-2";
    }
    if (cTxt) cTxt.textContent = `${rolling.toFixed(2)} / ${hardCap.toFixed(1)} mC`;
    if (!_guidedActive && safety.active === false && rolling > 0 && _guidedChargeTimer === null) {
      // After the last frame, ask the server when bookings age out; never
      // assume the ledger is empty based on a browser clock.
      _guidedChargeTimer = setTimeout(() => {
        _guidedChargeTimer = null;
        if (!_guidedActive) refreshGuidedCalStatus();
      }, 1000);
    }
    if (pTxt) {
      const gateStr = safety.gate_percent != null ? `${safety.gate_percent}%` : "—";
      pTxt.textContent = `Pulses: ${safety.strobe_pulses_fired ?? 0} · Gate: ${gateStr}`;
    }
    if (tTxt) {
      tTxt.textContent = `${Number(safety.elapsed_s || 0).toFixed(1)} s / ${Number(safety.max_duration_s || 45).toFixed(0)} s`;
    }
  }
}

function drawGuidedCanvas(role, imgObj, detInfo, state, accepted, reason) {
  const canvas = document.getElementById(`guided-canvas-${role}`);
  if (!canvas || typeof canvas.getContext !== "function") return;
  const ctx = canvas.getContext("2d");
  if (!ctx) return;
  const cw = canvas.width || 800;
  const ch = canvas.height || 700;

  ctx.clearRect(0, 0, cw, ch);
  ctx.fillStyle = "#111827";
  ctx.fillRect(0, 0, cw, ch);

  if (imgObj && imgObj.complete && imgObj.naturalWidth > 0) {
    ctx.drawImage(imgObj, 0, 0, cw, ch);
  }

  // Draw semi-transparent 5x4 FOV Coverage Heatmap
  const hm = state && state.heatmaps ? state.heatmaps[role] : null;
  const rows = (state && state.grid_rows) || 4;
  const cols = (state && state.grid_cols) || 5;
  const target = (state && state.cell_target) || 3;
  const cellW = cw / cols;
  const cellH = ch / rows;

  if (Array.isArray(hm)) {
    ctx.font = "bold 15px monospace";
    ctx.textAlign = "right";
    ctx.textBaseline = "top";
    for (let r = 0; r < rows; r++) {
      const rowArr = hm[r] || [];
      for (let c = 0; c < cols; c++) {
        const hits = Number(rowArr[c] || 0);
        if (hits === 0) ctx.fillStyle = "rgba(239, 68, 68, 0.22)";
        else if (hits < target) ctx.fillStyle = "rgba(245, 158, 11, 0.20)";
        else ctx.fillStyle = "rgba(34, 197, 94, 0.22)";
        ctx.fillRect(c * cellW, r * cellH, cellW, cellH);

        ctx.strokeStyle = "rgba(255, 255, 255, 0.22)";
        ctx.lineWidth = 1;
        ctx.strokeRect(c * cellW + 0.5, r * cellH + 0.5, cellW - 1, cellH - 1);

        ctx.fillStyle = hits === 0 ? "rgba(254, 202, 202, 0.9)" : (hits < target ? "rgba(253, 230, 138, 0.95)" : "rgba(187, 247, 208, 0.95)");
        ctx.fillText(hits >= target ? `${hits}✓` : String(hits), (c + 1) * cellW - 6, r * cellH + 5);
      }
    }
  }

  // Pulsing dashed target box on suggested next coaching cell
  const coach = state ? state.coaching : null;
  if (coach && coach.camera === role && coach.row != null && coach.col != null) {
    const pulse = 0.55 + 0.45 * Math.sin(Date.now() / 160);
    ctx.save();
    ctx.strokeStyle = `rgba(56, 189, 248, ${pulse.toFixed(2)})`;
    ctx.lineWidth = 4;
    ctx.setLineDash([10, 6]);
    ctx.strokeRect(coach.col * cellW + 4, coach.row * cellH + 4, cellW - 8, cellH - 8);
    ctx.restore();
  }

  // Draw detected board outline and ChArUco corners (native 1600x1400 -> canvas scale)
  const sx = cw / 1600.0;
  const sy = ch / 1400.0;
  const isGreenFlash = reason !== "REGION_FULL" && (accepted || Date.now() < _guidedFlashUntilMs);
  const isAmber = !isGreenFlash && (reason === "DUPLICATE_POSE" || reason === "REGION_FULL");
  const strokeColor = isGreenFlash ? "#22c55e" : (isAmber ? "#f59e0b" : "#ef4444");

  if (detInfo && Array.isArray(detInfo.board_outline_px) && detInfo.board_outline_px.length >= 4) {
    ctx.save();
    ctx.strokeStyle = strokeColor;
    ctx.lineWidth = isGreenFlash ? 4 : 2.5;
    ctx.beginPath();
    detInfo.board_outline_px.forEach((pt, idx) => {
      const px = pt[0] * sx;
      const py = pt[1] * sy;
      if (idx === 0) ctx.moveTo(px, py);
      else ctx.lineTo(px, py);
    });
    ctx.closePath();
    ctx.stroke();
    ctx.restore();
  }

  if (detInfo && Array.isArray(detInfo.corners_px)) {
    ctx.fillStyle = strokeColor;
    for (let i = 0; i < detInfo.corners_px.length; i++) {
      const pt = detInfo.corners_px[i];
      ctx.beginPath();
      ctx.arc(pt[0] * sx, pt[1] * sy, 3.2, 0, Math.PI * 2);
      ctx.fill();
    }
  }

  // Brief green frame border flash on accepted keyframe
  if (isGreenFlash && Date.now() < _guidedFlashUntilMs) {
    ctx.save();
    ctx.strokeStyle = "rgba(34, 197, 94, 0.95)";
    ctx.lineWidth = 8;
    ctx.strokeRect(4, 4, cw - 8, ch - 8);
    ctx.restore();
  }

  // Top-left live status HUD
  if (reason) {
    const nCorners = detInfo ? (detInfo.corner_count || 0) : 0;
    const reasonText = reason === "REGION_FULL"
      ? "Region full — move to a red cell"
      : reason;
    const label = `${reasonText} · ${nCorners} corners`;
    ctx.font = "bold 13px monospace";
    const tw = ctx.measureText(label).width + 16;
    ctx.fillStyle = "rgba(17, 24, 39, 0.82)";
    ctx.fillRect(8, 8, tw, 24);
    ctx.fillStyle = strokeColor;
    ctx.textAlign = "left";
    ctx.textBaseline = "middle";
    ctx.fillText(label, 16, 20);
  }
}

function renderGuidedFrame(msg) {
  if (!msg) return;
  ++_refreshSeq.guidedStatus;
  if (msg.accepted || msg.world_tagged) {
    _guidedFlashUntilMs = Date.now() + 260;
    playGuidedAcceptBeep();
  }
  _guidedLastDet = {
    cam0: msg.cam0 || null,
    cam1: msg.cam1 || null,
    accepted: Boolean(msg.accepted || msg.world_tagged),
    reason: msg.world_tagged ? "WORLD_TAGGED" : (msg.reason || ""),
  };
  updateGuidedReadinessUI(msg.state, msg.safety);

  if (msg.reason === "REGION_FULL") {
    const banner = document.getElementById("guided-coaching-banner");
    if (banner) {
      const coachMsg = msg.state?.coaching?.message || "";
      banner.textContent = coachMsg
        ? `Region full — ${coachMsg}`
        : "Region full — move to a red cell";
      banner.className = "alert alert-warning py-2 px-3 text-xs font-semibold";
    }
  }

  const m0 = document.getElementById("guided-cam0-meta");
  const m1 = document.getElementById("guided-cam1-meta");
  if (m0 && msg.cam0) {
    m0.textContent = `${msg.cam0.corner_count ?? 0} corners · max12=${msg.cam0.max12 ?? "—"} · tilt=(${msg.cam0.tilt_x_deg ?? 0}°,${msg.cam0.tilt_y_deg ?? 0}°)`;
  }
  if (m1 && msg.cam1) {
    m1.textContent = `${msg.cam1.corner_count ?? 0} corners · max12=${msg.cam1.max12 ?? "—"} · tilt=(${msg.cam1.tilt_x_deg ?? 0}°,${msg.cam1.tilt_y_deg ?? 0}°)`;
  }

  const stEl = document.getElementById("guided-stream-status");
  if (stEl) {
    const modeLbl = msg.use_strobe ? "STROBE LIVE" : "AMBIENT";
    const reasonLbl = msg.reason === "REGION_FULL"
      ? "Region full — move to a red cell"
      : (msg.reason || "");
    const worldNote = msg.world_tag_pending ? " · HOLD STEADY FOR WORLD TAG" : "";
    stEl.textContent = `${modeLbl} · grab #${msg.grab_id ?? 0} · ${reasonLbl}${worldNote}`;
  }

  for (const [role, b64] of [["cam0", msg.cam0_jpeg_b64], ["cam1", msg.cam1_jpeg_b64]]) {
    if (b64 && typeof Image === "function") {
      const img = new Image();
      img.onload = () => {
        _guidedLastFrames[role] = img;
        drawGuidedCanvas(role, img, _guidedLastDet[role], _guidedLastState, _guidedLastDet.accepted, _guidedLastDet.reason);
      };
      img.src = `data:image/jpeg;base64,${b64}`;
    } else {
      drawGuidedCanvas(role, _guidedLastFrames[role], _guidedLastDet[role], _guidedLastState, _guidedLastDet.accepted, _guidedLastDet.reason);
    }
  }
}

function _closeGuidedWs() {
  // Detach first: an intentional close must not re-enter emergency Stop.
  const ws = _guidedWs;
  _guidedWs = null;
  _guidedWsId = null;
  if (ws) ws.close();
}

function connectGuidedWs() {
  if (typeof WebSocket !== "function" || typeof window === "undefined" || !window.location) {
    return Promise.resolve(false);
  }
  if (_guidedWs && _guidedWs.readyState === WebSocket.OPEN && _guidedWsId) {
    return Promise.resolve(true);
  }
  return new Promise((resolve) => {
    const proto = window.location.protocol === "https:" ? "wss:" : "ws:";
    const ws = new WebSocket(`${proto}//${window.location.host}/ws/v2/calibration/guided`);
    _guidedWs = ws;
    _guidedWsId = null;
    let settled = false;
    const finish = (ok) => {
      if (!settled) {
        settled = true;
        if (timer) clearTimeout(timer);
        if (!ok) ws.close();
        resolve(ok);
      }
    };
    const timer = typeof setTimeout === "function" ? setTimeout(() => finish(false), 15000) : null;
    ws.onopen = () => {
      ws.send(JSON.stringify({ operator_token: _v4GetToken() }));
    };
    ws.onerror = () => {
      finish(false);
    };
    ws.onclose = () => {
      if (_guidedWs === ws) {
        _guidedWs = null;
        _guidedWsId = null;
        if (_guidedActive && !_guidedStarting) _sendGuidedEmergencyStop("WS_DISCONNECTED");
      }
      finish(false);
    };
    ws.onmessage = (evt) => {
      if (_guidedWs !== ws) return;
      try {
        const msg = JSON.parse(evt.data);
        if (msg.event === "frame") {
          renderGuidedFrame(msg);
        } else if (msg.event === "status" && msg.status) {
          _guidedWsId = msg.ws_id;
          finish(Boolean(_guidedWsId));
          if (!_guidedStarting) _setGuidedRunningUI(Boolean(msg.status.active), Boolean(msg.status.use_strobe));
          updateGuidedReadinessUI(msg.status.state, msg.status);
          drawGuidedCanvas("cam0", _guidedLastFrames.cam0, null, msg.status.state, false, "");
          drawGuidedCanvas("cam1", _guidedLastFrames.cam1, null, msg.status.state, false, "");
        } else if (msg.event === "session_stopped" && msg.status) {
          const wasStrobe = Boolean(msg.status.use_strobe);
          _guidedStarting = false;
          _setGuidedRunningUI(false, false);
          updateGuidedReadinessUI(msg.status.state, msg.status);
          const stEl = document.getElementById("guided-stream-status");
          if (stEl) {
            const disarmLbl = !wasStrobe ? "ambient" :
              (msg.status.disarmed === true ? "verified DRY" : "DISARM UNVERIFIED — run Reconcile!");
            stEl.textContent = `Stopped (${msg.status.stop_reason || "DONE"}) · ${disarmLbl}`;
          }
          refreshRaw12Status();
          if (wasStrobe) refreshBoardStatus();
        }
      } catch {
        /* ignore malformed ws frame */
      }
    };
  });
}

async function refreshGuidedCalStatus() {
  if (_guidedStarting) return;
  const seq = ++_refreshSeq.guidedStatus;
  const { ok, data } = await fetchJson("/api/v2/calibration/raw12/guided/status");
  if (seq !== _refreshSeq.guidedStatus || !ok || !data || !data.ok || _guidedStarting) return;
  _setGuidedRunningUI(Boolean(data.active), Boolean(data.use_strobe));
  // Refresh/unlock may discover a running sweep behind a persisted workspace.
  if (data.active && v4ActiveTab !== "calibration") setV4ActiveTab("calibration");
  const status = document.getElementById("guided-stream-status");
  if (status && data.active) {
    status.textContent = data.use_strobe ? "STROBE SESSION ACTIVE" : "AMBIENT SESSION ACTIVE";
  } else if (status && data.use_strobe && data.disarmed !== true) {
    status.textContent = "DISARM UNVERIFIED — run Reconcile!";
  }
  updateGuidedReadinessUI(data.state, data);
  drawGuidedCanvas("cam0", _guidedLastFrames.cam0, null, data.state, false, "");
  drawGuidedCanvas("cam1", _guidedLastFrames.cam1, null, data.state, false, "");
}

async function startGuidedSweep(resume) {
  if (_guidedStarting || _guidedActive) return;
  const stEl = document.getElementById("guided-stream-status");
  const banner = document.getElementById("guided-coaching-banner");
  if (v4LmRunning) {
    if (stEl) stEl.textContent = "Stop pitrac-lm before starting Guided Sweep (cameras owned by SHOT_SESSION).";
    return;
  }
  const use_strobe = _isGuidedStrobeSelected();
  const confirm_live_flash = Boolean(document.getElementById("guided-strobe-confirm")?.checked);
  if (use_strobe && !confirm_live_flash) {
    if (stEl) stEl.textContent = "Check the live 850 nm strobe video safety confirmation box first.";
    if (banner) banner.textContent = "Check the live 850 nm strobe video safety box before starting strobe sweep.";
    return;
  }

  const payload = {
    use_strobe,
    confirm_live_flash: use_strobe ? true : false,
    target_amps: Number(document.getElementById("guided-amps")?.value || 5.5),
    pulse_us: Number(document.getElementById("guided-pulse-us")?.value || 20),
    fps: Number(document.getElementById("guided-fps")?.value || (use_strobe ? 7 : 8)),
    max_frames: Number(document.getElementById("guided-max-frames")?.value || 40),
    max_cell_hits: Number(document.getElementById("guided-max-cell-hits")?.value || 4),
    max_duration_s: Number(document.getElementById("guided-max-duration")?.value || 45),
    resume: Boolean(resume),
  };

  if (stEl) {
    stEl.textContent = use_strobe
      ? "Arming SUPERVISED_CAL staircase once & opening persistent camera stream…"
      : "Opening persistent ambient RAW12 stream…";
  }

  // Enable Stop and unload handling before any await, including the staircase.
  const attempt = Symbol("guidedStart");
  _guidedStarting = attempt;
  _setGuidedRunningUI(true, use_strobe);
  const connected = await connectGuidedWs().catch(() => false);
  if (_guidedStarting !== attempt) return;
  if (!connected || !_guidedWsId || document.visibilityState === "hidden") {
    _guidedStarting = false;
    _setGuidedRunningUI(false, false);
    if (stEl) stEl.textContent = "Not started: authenticated guided WebSocket and visible tab required.";
    return;
  }
  payload.ws_id = _guidedWsId;
  const { data } = await fetchJson("/api/v2/calibration/raw12/guided/start", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(payload),
  });
  if (_guidedStarting !== attempt) return;
  _guidedStarting = false;
  if (!data || !data.ok) {
    if (!data || data.error === "NETWORK_ERROR") {
      _sendGuidedEmergencyStop("START_UNCONFIRMED");
      return;
    }
    _setGuidedRunningUI(false, false);
    const disarmNote = use_strobe
      ? (data.disarmed === true ? " [sweep inactive]" : " [DISARM UNVERIFIED — run Reconcile!]")
      : "";
    if (stEl) stEl.textContent = `Start failed${disarmNote}: ${(data && (data.message || data.error)) || "error"}`;
    if (use_strobe) {
      refreshBoardStatus();
      // Camera startup can fail after the staircase has booked charge.
      refreshGuidedCalStatus();
    }
    return;
  }
  if (!_guidedWsId || data.data?.active !== true) {
    _sendGuidedEmergencyStop("START_UNCONFIRMED");
    return;
  }

  const weakBtn = document.getElementById("guided-resume-weak-btn");
  if (weakBtn && weakBtn.classList) weakBtn.classList.add("hidden");
  _setGuidedRunningUI(true, use_strobe);
  if (data.data) updateGuidedReadinessUI(data.data.state, data.data);
  if (stEl) stEl.textContent = use_strobe ? "STROBE VIDEO ACTIVE — wave board smoothly!" : "AMBIENT VIDEO ACTIVE — wave board smoothly!";
}

async function stopGuidedSweep(reason) {
  const stEl = document.getElementById("guided-stream-status");
  if (stEl) stEl.textContent = "Stopping stream & verifying strobe DRY disarm…";
  const wasStrobe = _guidedUseStrobe;
  if (_guidedStarting) {
    _guidedStarting = false;
    _closeGuidedWs();
  }
  const { data } = await fetchJson("/api/v2/calibration/raw12/guided/stop", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ reason: reason || "USER_STOP" }),
  });
  const disarmed = data?.ok === true && data.disarmed === true;
  if (disarmed) {
    _setGuidedRunningUI(false, false);
  } else {
    _closeGuidedWs();
  }
  if (stEl) {
    stEl.textContent = disarmed
      ? (data.data?.use_strobe ? "Stopped · verified DRY" : (data.data ? "Stopped · ambient" : "No guided sweep running"))
      : "DISARM UNVERIFIED — check status and run Reconcile!";
  }
  await Promise.all([refreshRaw12Status(), refreshGuidedCalStatus()]);
  if (wasStrobe) refreshBoardStatus();
}

async function tagGuidedWorldFrame() {
  const stEl = document.getElementById("guided-stream-status");
  if (stEl) stEl.textContent = "Hold ChArUco board steady on target line — tagging World Pose…";
  const { data } = await fetchJson("/api/v2/calibration/raw12/guided/tag-world", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ timeout_s: 5.0 }),
  });
  if (!data || !data.ok) {
    if (stEl) stEl.textContent = `World tag failed: ${(data && (data.message || data.error)) || "error"}`;
    return;
  }
  if (data.state) updateGuidedReadinessUI(data.state, null);
  await refreshRaw12Status();
  if (stEl) stEl.textContent = `World Pose Locked ✓ (${data.common_stereo_corners ?? "?"} shared corners)`;
}

async function solveAllRaw12Calibration() {
  const btn = document.getElementById("guided-solve-all-btn");
  const summaryEl = document.getElementById("guided-solve-summary");
  const weakBtn = document.getElementById("guided-resume-weak-btn");
  const out = document.getElementById("raw12-output");
  if (btn) btn.disabled = true;
  if (summaryEl) summaryEl.textContent = "Solving CAM0 Mono + CAM1 Mono + Stereo Extrinsics + World Registration (atomic import)…";
  try {
    const payload = {
      board_placement: document.getElementById("raw12-world-placement")?.value || "vertical_facing_lm",
      origin_offset_world_m: [
        Number(document.getElementById("raw12-origin-x")?.value || 0),
        Number(document.getElementById("raw12-origin-y")?.value || 0),
        Number(document.getElementById("raw12-origin-z")?.value || 0),
      ],
      keep_intrinsics: Boolean(document.getElementById("guided-keep-intrinsics")?.checked),
      lens_id: (document.getElementById("raw12-lens-id")?.value || "").trim() || "mira220-stock",
      focus_mark: (document.getElementById("raw12-focus-mark")?.value || "").trim(),
    };
    const { data } = await fetchJson("/api/v2/calibration/raw12/solve-all", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    await Promise.all([refreshRaw12Status(), refreshV4SessionConfig(), refreshGuidedCalStatus()]);
    if (out) out.textContent += `\n\n--- Solve All result ---\n${JSON.stringify(data, null, 2)}`;
    if (!summaryEl) return;

    const s = (data && data.summary) || {};
    const fmt = (v, u, d = 3) => (v == null ? "—" : `${Number(v).toFixed(d)} ${u}`);
    const metricsLine =
      `CAM0 RMS: ${fmt(s.cam0_holdout_rms_px, "px")} · CAM1 RMS: ${fmt(s.cam1_holdout_rms_px, "px")} · ` +
      `Stereo Sampson: ${fmt(s.stereo_sampson_rms_px, "px")} · Baseline: ${fmt(s.baseline_mm, "mm", 1)} · ` +
      `World 3D RMS: ${fmt(s.world_3d_rms_mm, "mm", 2)}`;

    if (data && data.ok && data.all_validated) {
      if (weakBtn && weakBtn.classList) weakBtn.classList.add("hidden");
      const restartNote = data.lm_restart_required ? " · Restart pitrac-lm to load new rig!" : "";
      summaryEl.textContent = `VALIDATED & IMPORTED ATOMICALLY ✓${restartNote}\n${metricsLine}`;
    } else {
      if (weakBtn && weakBtn.classList) weakBtn.classList.remove("hidden");
      const weakList = Array.isArray(data && data.weak_regions) && data.weak_regions.length
        ? `\nWeak regions: ${data.weak_regions.join(" | ")}`
        : "";
      const stage = (data && data.failed_stage) || "validation";
      const msg = (data && (data.message || data.error)) || "Solve All failed";
      summaryEl.textContent =
        `NOT IMPORTED (active rig preserved) — failed stage: ${stage}\n${msg}\n${metricsLine}${weakList}`;
    }
  } finally {
    if (btn) btn.disabled = _guidedActive;
  }
}

function _sendGuidedEmergencyStop(reason) {
  if (!_guidedActive) return;
  _guidedStarting = false;
  _setGuidedRunningUI(false, false);
  _closeGuidedWs();
  const stEl = document.getElementById("guided-stream-status");
  if (stEl) stEl.textContent = `Stopping (${reason}) · DISARM UNVERIFIED until confirmed`;
  if (typeof fetch !== "function") return;
  const headers = { "Content-Type": "application/json" };
  const tok = _v4GetToken();
  if (tok) headers["X-PiTrac-Token"] = tok;
  try {
    fetch("/api/v2/calibration/raw12/guided/stop", {
      method: "POST",
      keepalive: true,
      headers,
      body: JSON.stringify({ reason }),
    }).then(async (response) => {
      if (!response.ok || !stEl || _guidedActive) return;
      const result = await response.json();
      if (!_guidedActive && result.ok === true && result.disarmed === true && result.data?.use_strobe) {
        stEl.textContent = "Stopped · verified DRY";
        updateGuidedReadinessUI(result.data.state, result.data);
      }
    }).catch(() => {});
  } catch {
    /* ignore */
  }
}

if (typeof window !== "undefined" && typeof window.addEventListener === "function") {
  window.addEventListener("beforeunload", () => _sendGuidedEmergencyStop("BEFORE_UNLOAD"));
}
if (typeof document !== "undefined" && typeof document.addEventListener === "function") {
  document.addEventListener("visibilitychange", () => {
    if (document.visibilityState === "hidden" && _guidedActive) {
      _sendGuidedEmergencyStop("TAB_HIDDEN");
    }
  });
}

async function runSafeDiag(diagnostic) {
  const out = document.getElementById("v4-diag-output");
  out.textContent = `$ diag ${diagnostic}\nRunning via pitrac-boardd…`;
  const { data } = await fetchJson("/api/v2/board/diagnostic", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ diagnostic }),
  });
  if (!data || !data.ok) {
    out.textContent = `$ diag ${diagnostic}\nERROR: ${(data && data.message) || JSON.stringify(data)}`;
    return;
  }
  out.textContent = `$ diag ${diagnostic}  [ticket ${data.data.ident || "?"} rc=${data.data.status}]\n\n${data.data.output || ""}`;
  refreshBoardStatus();
}

const V4_OPTICAL_GAPS_LABELS = {
  alt_56: "alt_56 [56,98,65,79] mm",
  alt_53: "alt_53 [53,99,64,78] mm",
  wide_halfball: "wide_halfball [64,72,108,68] mm",
  default: "default gaps",
};

const V4_MIC_PRESET_LABELS = {
  t1_a_20us: "t1_a_20us (13×20 µs)",
};

async function configureTriggerMode(kind) {
  const out = document.getElementById("v4-diag-output");
  const isMicOnly = kind === "mic_only";
  const url = isMicOnly ? "/api/v2/board/configure-mic-only" : "/api/v2/board/configure-optical-pilot";

  let body;
  let label;
  let pathMmStr = "38.00";
  let gapsPreset = "alt_56";
  let micPreset = "t1_a_20us";
  let pivPeriodUs = null;

  if (isMicOnly) {
    const presetEl = document.getElementById("v4-trig-mic-preset");
    const rawPreset = presetEl && typeof presetEl.value === "string" && presetEl.value ? presetEl.value : "t1_a_20us";
    micPreset = Object.prototype.hasOwnProperty.call(V4_MIC_PRESET_LABELS, rawPreset) ? rawPreset : "t1_a_20us";
    body = { confirm_mic_only: true, preset: micPreset };
    label = `Step 2b Audio-Only ${V4_MIC_PRESET_LABELS[micPreset]} (beam=off)`;
  } else {
    const pathEl = document.getElementById("v4-trig-opt-path-mm");
    // These buttons do not submit a form, so native min/max/step validation never runs.
    const rawPath = pathEl ? Number(pathEl.value) : 38.0;
    // The manual bench preset is narrower than a calibrated session path (e.g. 39.90 mm).
    const sessionPath = _readSessionBeamPathInput();
    const fromSession = sessionPath.present && sessionPath.valid && rawPath === sessionPath.value;
    if (!fromSession && (!Number.isFinite(rawPath) || rawPath < 20.0 || rawPath > 60.0 || !Number.isInteger(rawPath * 2))) {
      if (out) {
        out.textContent = "Trigger mode config ERROR: Optical path (mm) must be between 20.0 and 60.0 mm in 0.5 mm steps.";
      }
      return;
    }
    const pathHmm = Math.round(rawPath * 100);
    pathMmStr = (pathHmm / 100).toFixed(2);
    const gapsEl = document.getElementById("v4-trig-opt-gaps");
    const rawGaps = gapsEl && typeof gapsEl.value === "string" && gapsEl.value ? gapsEl.value : "alt_56";
    gapsPreset = Object.prototype.hasOwnProperty.call(V4_OPTICAL_GAPS_LABELS, rawGaps) ? rawGaps : "alt_56";
    body = {
      confirm_optical_pilot: true,
      path_hundredths_mm: pathHmm,
      pattern_mode: "short",
      short_width_us: 20,
      short_count: 5,
      gaps_preset: gapsPreset,
    };
    const pivEl = document.getElementById("v4-trig-opt-piv-period");
    // A missing option also exposes value="", but is not the explicit Auto choice.
    const rawPiv = pivEl?.selectedIndex === -1 ? null : (pivEl ? pivEl.value : "");
    if (rawPiv !== "") {
      if (typeof rawPiv !== "string" || !/^\d+$/.test(rawPiv)) {
        if (out) {
          out.textContent = "Trigger mode config ERROR: PIV period (µs) must be an integer between 4500 and 25000.";
        }
        return;
      }
      pivPeriodUs = parseInt(rawPiv, 10);
      if (!Number.isInteger(pivPeriodUs) || pivPeriodUs < 4500 || pivPeriodUs > 25000) {
        if (out) {
          out.textContent = "Trigger mode config ERROR: PIV period (µs) must be an integer between 4500 and 25000.";
        }
        return;
      }
      body.piv_period_us = pivPeriodUs;
    } else {
      body.auto_piv = true;
    }
    const pivNote = pivPeriodUs !== null ? `, piv=${pivPeriodUs} µs` : "";
    label = `Step 2a Optical-Only (SHORT 5×20 µs, ${V4_OPTICAL_GAPS_LABELS[gapsPreset]}, ${pathMmStr} mm${pivNote}, mic=log)`;
  }

  if (out) {
    out.textContent = `Configuring ${label} in RAM…`;
  }
  const { data } = await fetchJson(url, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });
  if (out) {
    if (!data || !data.ok) {
      out.textContent = `Trigger mode config ERROR: ${(data && data.message) || JSON.stringify(data)}`;
    } else {
      const d = data.data || {};
      const pivNote = pivPeriodUs !== null ? `, piv=${pivPeriodUs} µs` : "";
      const lines = [
        isMicOnly
          ? `Configured 2b MIC_ONLY (${d.preset || micPreset}, beam_off=${Boolean(d.beam_off)}):`
          : `Configured 2a OPTICAL_ONLY (mode=short, 5×20 µs requested, ${V4_OPTICAL_GAPS_LABELS[gapsPreset]}, ${pathMmStr} mm${pivNote}, mic=log). Check scheduled pulses in the shot report:`,
        d.output || "",
      ];
      if (d.custom_output) lines.push(d.custom_output);
      out.textContent = lines.filter(Boolean).join("\n\n");
    }
  }
  refreshBoardStatus();
}

async function reconcileBoard() {
  await fetchJson("/api/v2/board/reconcile", { method: "POST" });
  await refreshBoardAll();
}

async function refreshV4SessionConfig() {
  const seq = ++_refreshSeq.v4Session;
  const { data } = await fetchJson("/api/v2/session/config");
  if (seq !== _refreshSeq.v4Session) return;
  const lmBadge = document.getElementById("v4-lm-badge");
  const rigBadge = document.getElementById("v4-rig-badge");
  if (!data || !data.ok || !data.data) {
    v4SessionLoaded = false;
    if (rigBadge) {
      rigBadge.className = "badge badge-neutral badge-sm";
      rigBadge.textContent = "Rig: unknown";
    }
    if (lmBadge) {
      lmBadge.className = "badge badge-neutral badge-sm";
      lmBadge.textContent = "unavailable";
    }
    return;
  }
  const s = data.data;
  v4SessionLoaded = true;
  v4LmRunning = Boolean(s.lm_running);
  v4ReadyGate = _normalizeReadyGate(s.ready_gate, s.require_ready_ball !== false);
  v4RequireReadyBall = v4ReadyGate === "p6_required";
  if (lmBadge) {
    lmBadge.className = s.lm_running ? "badge badge-success badge-sm" : "badge badge-warning badge-sm";
    lmBadge.textContent = s.lm_running ? "RUNNING" : "STOPPED";
  }
  if (rigBadge) {
    const cal = s.calibration || {};
    if (cal.cam0_validated && cal.cam1_validated && cal.stereo_registered) {
      rigBadge.className = "badge badge-success badge-sm";
      rigBadge.textContent = "Rig: STEREO READY";
    } else if (cal.cam0_validated || cal.cam1_validated) {
      rigBadge.className = "badge badge-info badge-sm";
      rigBadge.textContent = `Rig: Intrinsics (${cal.cam0_validated ? "C0" : ""}${cal.cam1_validated ? " C1" : ""}) · No Stereo`;
    } else {
      rigBadge.className = "badge badge-outline badge-sm";
      rigBadge.textContent = "Rig: Uncalibrated (MONO fallback)";
    }
  }
  const modeEl = document.getElementById("v4-sess-mode");
  const readyGateEl = document.getElementById("v4-sess-ready-gate");
  const sheetEl = document.getElementById("v4-sess-sheet-x");
  const teeEl = document.getElementById("v4-sess-tee-side");
  const gainEl = document.getElementById("v4-sess-gain");
  const dutyEl = document.getElementById("v4-sess-beam-duty");
  const sleepEl = document.getElementById("v4-sess-idle-sleep");
  if (modeEl) modeEl.value = s.mode || "standby";
  if (readyGateEl) readyGateEl.value = v4ReadyGate;
  updateV4ReadyGateBadge(v4ReadyGate);
  if (sheetEl) sheetEl.value = String(Number(s.sheet_x_boundary_px || 0));
  if (teeEl) teeEl.value = s.tee_side_is_left ? "left" : "right";
  const savedGain = Number(s.shot_analogue_gain ?? 8);
  if (gainEl) gainEl.value = String(savedGain);
  if (typeof s.play_mode === "string" || typeof s.effective_mode === "string") {
    _renderPlayModeControls(s.play_mode, s.sim_club, s.effective_mode);
  }
  _renderExposureModeControls({
    exposureMode: s.exposure_mode,
    outdoorHoldUs: s.outdoor_hold_us,
    shotGain: (savedGain === 4 || savedGain === 8) ? savedGain : undefined,
  });
  if (dutyEl) dutyEl.value = String(Number(s.beam_duty_pct ?? 25));
  if (sleepEl) {
    const savedSleep = Number(s.idle_sleep_sec ?? 0);
    const stdSleepValues = [0, 60, 120, 240];
    if (Number.isFinite(savedSleep) && savedSleep >= 300) {
      sleepEl.value = "240";
      const note = `Legacy idle_sleep_sec (${Math.round(savedSleep)} s) exceeds FW 300 s timer; clamped to 240 s (4 min) — click Save Settings or Start LM to persist.`;
      sleepEl.title = note;
      const msgEl = document.getElementById("v4-sess-msg");
      if (msgEl && !msgEl.textContent) {
        if (msgEl.classList && typeof msgEl.classList.remove === "function") msgEl.classList.remove("hidden");
        msgEl.className = "text-xs font-mono text-warning";
        msgEl.textContent = note;
      }
    } else if (Number.isFinite(savedSleep) && savedSleep > 0 && !stdSleepValues.includes(savedSleep)) {
      const valStr = String(Math.round(savedSleep));
      if (sleepEl.options && !Array.from(sleepEl.options).some(opt => opt.value === valStr) &&
          typeof document.createElement === "function") {
        const customOpt = document.getElementById("v4-sess-idle-sleep-custom") || document.createElement("option");
        customOpt.id = "v4-sess-idle-sleep-custom";
        customOpt.value = valStr;
        customOpt.textContent = `${valStr} s (custom)`;
        if (typeof sleepEl.append === "function") sleepEl.append(customOpt);
      }
      sleepEl.value = valStr;
    } else {
      sleepEl.value = String(Number.isFinite(savedSleep) && savedSleep >= 0 ? Math.round(savedSleep) : 0);
    }
  }

  const roiH = Number(s.roi_height);
  if (Number.isInteger(roiH) && roiH >= 64 && roiH <= 1400 && (roiH % 4) === 0) {
    v4SessionRoiHeight = roiH;
  }
  const recPiv = Number(s.recommended_piv_period_us);
  v4SessionRecommendedPivUs = (Number.isInteger(recPiv) && recPiv >= 4500 && recPiv <= 25000)
    ? recPiv
    : _recommendedPivForRoiHeight(v4SessionRoiHeight);
  const savedPiv = s.piv_period_us;
  v4SessionPivOverrideUs = (Number.isInteger(savedPiv) && savedPiv >= 4500 && savedPiv <= 25000)
    ? savedPiv
    : null;
  const pivInp = document.getElementById("v4-sess-piv-period");
  if (pivInp) {
    pivInp.value = v4SessionPivOverrideUs !== null ? String(v4SessionPivOverrideUs) : "";
    pivInp.placeholder = `Auto (${v4SessionRecommendedPivUs})`;
  }
  const savedBp = Number(s.beam_path_mm);
  if (Number.isFinite(savedBp) && savedBp >= 0.01 && savedBp <= 1000.0) {
    v4SessionBeamPathMm = Math.round(savedBp * 100) / 100;
    const bpInp = document.getElementById("v4-sess-beam-path");
    if (bpInp && "value" in bpInp) bpInp.value = v4SessionBeamPathMm.toFixed(2);
    const trigBpInp = document.getElementById("v4-trig-opt-path-mm");
    if (trigBpInp && "value" in trigBpInp) trigBpInp.value = v4SessionBeamPathMm.toFixed(2);
  }

  const savedTargetA = Number(s.target_a);
  if (Number.isFinite(savedTargetA) && savedTargetA >= 2.0 && savedTargetA <= 9.0) {
    _applySessionTargetAToInputs(savedTargetA, null);
  }
  updateV4PivFpsDisplay();
}

function _formatPowerCountdown(sec) {
  const s = Math.max(0, Math.floor(Number(sec) || 0));
  const m = Math.floor(s / 60);
  const r = s % 60;
  return `${m}m ${String(r).padStart(2, "0")}s`;
}

function _renderPowerPolicy(p, wakeOnly = false) {
  const sleepOpts = { wakeNeedsLiveRearm: Boolean(p.wake_needs_live_rearm) };
  if (typeof p.sleep_state === "string") sleepOpts.sleepState = p.sleep_state;
  if (typeof p.last_event === "string") sleepOpts.lastEvent = p.last_event;
  _renderSleepWakeBadge(sleepOpts);
  if (wakeOnly) return;
  const badge = document.getElementById("v4-power-badge");
  const dbgEl = document.getElementById("v4-power-debug");
  const sshEl = document.getElementById("v4-power-pause-ssh");
  const toEl = document.getElementById("v4-power-timeout");
  if (dbgEl) dbgEl.checked = Boolean(p.debug_stay_on);
  if (sshEl) sshEl.checked = Boolean(p.pause_on_ssh);
  if (toEl) toEl.value = String(Number(p.auto_shutdown_sec ?? 3600));
  v4PowerCountdownActive = Boolean(
    p && (p.auto_shutdown_uncertain || p.auto_shutdown_last_error || p.auto_shutdown_triggered || !p.pause_reason)
  );
  _updateV4PowerBarVisibility();
  if (!badge) return;
  if (p.auto_shutdown_uncertain || p.auto_shutdown_last_error) {
    badge.className = "badge badge-warning badge-sm";
    badge.textContent = p.auto_shutdown_uncertain ? "Shutdown unconfirmed" : "Shutdown failed";
  } else if (p.auto_shutdown_triggered) {
    badge.className = "badge badge-error badge-sm";
    badge.textContent = "Shutdown requested";
  } else if (p.pause_reason === "env_override") {
    badge.className = "badge badge-warning badge-sm";
    badge.textContent = "Env Stay-On";
  } else if (p.pause_reason === "debug_stay_on") {
    badge.className = "badge badge-warning badge-sm";
    badge.textContent = "Debug Stay-On";
  } else if (p.pause_reason === "ssh_active") {
    badge.className = "badge badge-info badge-sm";
    badge.textContent = "Paused (SSH)";
  } else if (p.pause_reason === "disabled") {
    badge.className = "badge badge-outline badge-sm";
    badge.textContent = "Off";
  } else {
    badge.className = "badge badge-success badge-sm font-mono";
    badge.textContent = `Off in ${_formatPowerCountdown(p.remaining_sec)}`;
  }
}

async function refreshPowerPolicy(wakeOnly = false) {
  const seq = ++_refreshSeq.powerPolicy;
  const { ok, data } = await fetchJson("/api/v2/power/policy");
  if (seq !== _refreshSeq.powerPolicy) return;
  if (!ok || !data || !data.ok || !data.data) return;
  _renderPowerPolicy(data.data, wakeOnly);
}

// Board status waits for the UART lock held throughout wake calibration.
// Sample the independent power heartbeat faster than the ~2.4 s warm solve
// without rewriting the operator's power settings on every wake poll.
let powerPollTicks = 0;
function pollPowerPolicy() {
  if (++powerPollTicks >= 10) {
    powerPollTicks = 0;
    return refreshPowerPolicy();
  }
  if (document.visibilityState !== "hidden" &&
      (v4LastSleepState === "sleeping" || v4LastSleepState === "waking_rearming")) {
    return refreshPowerPolicy(true);
  }
}

async function savePowerPolicy() {
  const btn = document.getElementById("v4-power-save-btn");
  const msg = document.getElementById("v4-sess-msg");
  if (btn) btn.disabled = true;
  try {
    const payload = {
      debug_stay_on: Boolean(document.getElementById("v4-power-debug")?.checked),
      pause_on_ssh: Boolean(document.getElementById("v4-power-pause-ssh")?.checked),
      auto_shutdown_sec: Number(document.getElementById("v4-power-timeout")?.value ?? 3600),
      reset_timer: true,
    };
    const { data } = await fetchJson("/api/v2/power/policy", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    if (data && data.ok && data.data) {
      _renderPowerPolicy(data.data);
      if (msg) {
        msg.classList.remove("hidden");
        msg.className = "text-xs font-mono text-success";
        msg.textContent = `Power policy saved: debug_stay_on=${data.data.debug_stay_on} pause_on_ssh=${data.data.pause_on_ssh} limit=${data.data.auto_shutdown_sec}s`;
      }
    } else if (msg) {
      msg.classList.remove("hidden");
      msg.className = "text-xs font-mono text-error";
      msg.textContent = "Power policy update failed: " + ((data && data.message) || JSON.stringify(data));
    }
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function resetPowerTimer() {
  const { data } = await fetchJson("/api/v2/power/heartbeat", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ reason: "ui_reset" }),
  });
  if (data && data.ok && data.data) _renderPowerPolicy(data.data);
}

async function dismissWakeBanner() {
  const { data } = await fetchJson("/api/v2/power/heartbeat", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ reason: "dismiss_wake_banner", clear_wake_notice: true }),
  });
  if (data && data.ok && data.data) _renderPowerPolicy(data.data);
}

async function verifyLiveAndRestartLm() {
  const btn = document.getElementById("v4-wake-verify-btn");
  const msg = document.getElementById("v4-sess-msg");
  if (btn) btn.disabled = true;
  if (msg) {
    msg.classList.remove("hidden");
    msg.className = "text-xs font-mono text-info";
    msg.textContent = "Verifying LIVE strobe attestation on Board v4…";
  }
  try {
    const { data } = await fetchJson("/api/v2/board/verify-live-readiness", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({}),
    });
    if (!data || !data.ok || !data.data || data.data.attested !== true) {
      if (msg) {
        msg.className = "text-xs font-mono text-error";
        msg.textContent = "LIVE strobe NOT attested — run supervised live arm first (" +
          ((data && (data.message || data.data?.parsed?.reason)) || "strobe live is OFF") + ")";
      }
      await refreshPowerPolicy();
      return;
    }
    if (msg) {
      msg.className = "text-xs font-mono text-success";
      msg.textContent = "LIVE attested! Restarting pitrac-lm.service…";
    }
    await controlPitracLm("restart");
    await refreshPowerPolicy();
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function saveV4SessionConfig(restartLm) {
  const btn = document.getElementById("v4-sess-apply-btn");
  const msg = document.getElementById("v4-sess-msg");
  if (btn) btn.disabled = true;
  if (msg) {
    msg.classList.remove("hidden");
    msg.className = "text-xs font-mono text-info";
    msg.textContent = restartLm ? "Saving Board v4 session config & restarting pitrac-lm…" : "Saving config…";
  }
  try {
    const readyGate = _selectedReadyGate();
    const requireReadyBall = readyGate === "p6_required";
    const pivInfo = _readSessionPivOverrideInput();
    if (!pivInfo.valid) {
      if (msg) {
        msg.className = "text-xs font-mono text-error";
        msg.textContent = "Session update failed: PIV period (µs) must be blank (Auto) or integer 4500..25000.";
      }
      return;
    }
    const bpInfo = _readSessionBeamPathInput();
    if (!bpInfo.valid) {
      if (msg) {
        msg.className = "text-xs font-mono text-error";
        msg.textContent = "Session update failed: Beam Path (mm) must be between 0.01 and 1000.0 mm.";
      }
      return;
    }
    const targetAmpsEl = document.getElementById("v4-cal-amps");
    let targetA = v4SessionTargetA;
    if (targetAmpsEl && String(targetAmpsEl.value ?? "").trim() !== "") {
      const parsedA = Number(targetAmpsEl.value);
      if (!Number.isFinite(parsedA) || parsedA < 2.0 || parsedA > 9.0) {
        if (msg) {
          msg.className = "text-xs font-mono text-error";
          msg.textContent = "Session update failed: Target A must be between 2.0 and 9.0 A.";
        }
        return;
      }
      targetA = Math.round(parsedA * 10) / 10;
    }
    const payload = {
      mode: document.getElementById("v4-sess-mode").value,
      ready_gate: readyGate,
      require_ready_ball: requireReadyBall,
      sheet_x_boundary_px: Number(document.getElementById("v4-sess-sheet-x").value) || 0,
      tee_side_is_left: document.getElementById("v4-sess-tee-side").value === "left",
      shot_analogue_gain: Number(document.getElementById("v4-sess-gain").value) || 8,
      beam_duty_pct: Number(document.getElementById("v4-sess-beam-duty")?.value ?? 25),
      piv_period_us: pivInfo.value,
      beam_path_mm: bpInfo.value,
      target_a: targetA,
      idle_sleep_sec: Number(document.getElementById("v4-sess-idle-sleep")?.value ?? 0),
      standby_beam_duty_pct: 5,
      restart_lm: Boolean(restartLm),
    };
    const { data } = await fetchJson("/api/v2/session/config", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    if (!data || !data.ok) {
      if (msg) {
        msg.className = "text-xs font-mono text-error";
        msg.textContent = "Session update failed: " + ((data && data.message) || JSON.stringify(data));
      }
      return;
    }
    if (msg) {
      const rstat = data.data?.restart_result?.status || "saved";
      const savedGate = _normalizeReadyGate(data.data?.ready_gate, data.data?.require_ready_ball !== false);
      const effPiv = data.data?.effective_piv_period_us ?? (pivInfo.value ?? v4SessionRecommendedPivUs);
      const bpVal = data.data?.beam_path_mm ?? bpInfo.value;
      const rearmWarn = data.data?.live_rearm_required
        ? ` — WARNING: LIVE strobe was armed at ${data.data.live_applied_beam_duty_pct ?? "?"}%; re-arm LIVE to apply ${data.data.beam_duty_pct}%`
        : "";
      msg.className = "text-xs font-mono " + (data.data?.live_rearm_required ? "text-warning" : "text-success");
      msg.textContent = `Session saved: mode=${data.data.mode.toUpperCase()} ready_gate=${savedGate} gain=${data.data.shot_analogue_gain} beam=${data.data.beam_duty_pct}% piv=${_formatPivFps(effPiv)} path=${Number(bpVal).toFixed(2)}mm (${rstat})${rearmWarn}`;
    }
    await Promise.all([refreshV4SessionConfig(), refreshPowerPolicy(), refreshBoardStatus(), refreshCamStatus()]);
    return data.data?.mode;
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function startStandbyLm() {
  const modeEl = document.getElementById("v4-sess-mode");
  if (!modeEl) return;
  modeEl.value = "standby";
  const seq = _refreshSeq.lmControl;
  const savedMode = await saveV4SessionConfig(false);
  if (seq === _refreshSeq.lmControl && savedMode === "standby" && v4SessionLoaded && modeEl.value === "standby") {
    await controlPitracLm(v4LmRunning ? "restart" : "start");
  }
}

async function controlPitracLm(action) {
  const seq = ++_refreshSeq.lmControl;
  const startBtn = document.getElementById("v4-lm-start-btn");
  const stopBtn = document.getElementById("v4-lm-stop-btn");
  const msg = document.getElementById("v4-sess-msg");
  if (startBtn) startBtn.disabled = true;
  // This is now the only Stop control. Do not lock it behind a pending Start.
  if (stopBtn) stopBtn.disabled = action === "stop";
  if (msg) {
    msg.classList.remove("hidden");
    msg.className = "text-xs font-mono text-info";
    msg.textContent = `${action === "stop" ? "Stopping" : "Starting"} pitrac-lm.service…`;
  }
  try {
    const { data } = await fetchJson(`/api/pitrac/${action}`, { method: "POST" });
    if (seq === _refreshSeq.lmControl && msg) {
      const ok = ["started", "already_running", "stopped"].includes(data?.status);
      msg.className = "text-xs font-mono " + (ok ? "text-success" : "text-error");
      msg.textContent = (data && data.message) || JSON.stringify(data);
    }
    // Recheck actual service state even when a late Start reply follows Stop.
    await Promise.all([refreshV4SessionConfig(), refreshBoardStatus(), refreshCamStatus()]);
  } finally {
    if (seq === _refreshSeq.lmControl) {
      if (startBtn) startBtn.disabled = false;
      if (stopBtn) stopBtn.disabled = false;
    }
  }
}

async function checkAmbientNir() {
  const btn = document.getElementById("v4-nir-btn");
  const badge = document.getElementById("v4-nir-badge");
  const detail = document.getElementById("v4-nir-detail");
  if (btn) btn.disabled = true;
  if (badge) {
    badge.className = "badge badge-info text-xs";
    badge.textContent = "Ambient NIR: checking…";
  }
  try {
    const exposure_us = Number(document.getElementById("v4-exp-slider").value);
    const { data } = await fetchJson("/api/v2/cameras/ambient-health", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ exposure_us }),
    });
    if (!data || !data.ok || !data.data) {
      if (badge) {
        badge.className = "badge badge-error text-xs";
        badge.textContent = "Ambient NIR: error";
      }
      if (detail) {
        detail.classList.remove("hidden");
        detail.className = "text-xs font-mono text-error mt-1";
        detail.textContent = "Ambient NIR check failed: " + ((data && data.message) || JSON.stringify(data));
      }
      return;
    }
    const h = data.data;
    const grade = h.grade || "UNKNOWN";
    const badgeCls =
      grade === "EXCELLENT"
        ? "badge-success"
        : grade === "OK"
          ? "badge-info"
          : grade === "ELEVATED_GLARE"
            ? "badge-warning"
            : "badge-error";
    if (badge) {
      badge.className = `badge ${badgeCls} text-xs`;
      badge.textContent = `Ambient NIR: ${grade}`;
    }
    if (h.cam0) renderCamResult("cam0", h.cam0);
    if (h.cam1) renderCamResult("cam1", h.cam1);
    if (detail) {
      detail.classList.remove("hidden");
      detail.className = "text-xs font-mono mt-1 " + (h.healthy ? "text-success" : "text-warning");
      const c0m = h.cam0 ? `${Number(h.cam0.mean || 0).toFixed(1)}/${Number(h.cam0.max || 0).toFixed(0)}` : "—";
      const c1m = h.cam1 ? `${Number(h.cam1.mean || 0).toFixed(1)}/${Number(h.cam1.max || 0).toFixed(0)}` : "—";
      detail.textContent =
        `Dark frame (${Math.round((h.exposure_us || exposure_us) / 1000)} ms, strobe OFF): ` +
        `worst mean ${h.worst_mean} DN, worst max ${h.worst_max} DN (CAM0 ${c0m}, CAM1 ${c1m})` +
        (h.warning ? ` — ${h.warning}` : "");
    }
  } finally {
    if (btn) btn.disabled = false;
  }
}

function renderStrobeCalSvg(staircase, targetAmps, cal) {
  const svg = document.getElementById("v4-cal-svg");
  if (!svg) return;
  const NS = "http://www.w3.org/2000/svg";
  while (svg.firstChild) svg.removeChild(svg.firstChild);

  const el = (tag, attrs, text) => {
    const n = document.createElementNS(NS, tag);
    for (const [k, v] of Object.entries(attrs || {})) n.setAttribute(k, String(v));
    if (text !== undefined) n.textContent = String(text);
    svg.appendChild(n);
    return n;
  };

  const pts = (Array.isArray(staircase) ? staircase : [])
    .filter((p) => typeof p.gate_percent === "number" && typeof p.plateau_amps === "number")
    .map((p) => ({ x: p.gate_percent, y: p.plateau_amps }));
  if (cal && typeof cal.gate_percent === "number" && typeof cal.confirm_mean_amps === "number") {
    pts.push({ x: cal.gate_percent, y: cal.confirm_mean_amps, solved: true });
  }
  pts.sort((a, b) => a.x - b.x);

  const W = 420;
  const H = 165;
  const padL = 38;
  const padR = 14;
  const padT = 14;
  const padB = 26;
  const plotW = W - padL - padR;
  const plotH = H - padT - padB;
  const maxX = Math.max(45, ...pts.map((p) => p.x + 2));
  const maxY = Math.max(10.0, Number(targetAmps || 9.0) + 1.0, ...pts.map((p) => p.y + 0.5));
  const sx = (x) => padL + (x / maxX) * plotW;
  const sy = (y) => padT + plotH - (y / maxY) * plotH;

  // Grid lines & axes
  for (let a = 0; a <= Math.ceil(maxY); a += 2) {
    const yy = sy(a);
    el("line", { x1: padL, y1: yy, x2: W - padR, y2: yy, stroke: "currentColor", "stroke-opacity": 0.14, "stroke-width": 1 });
    el("text", { x: padL - 5, y: yy + 3, "text-anchor": "end", fill: "currentColor", opacity: 0.6, "font-size": 9, "font-family": "monospace" }, `${a}A`);
  }
  for (let g = 0; g <= 45; g += 9) {
    const xx = sx(g);
    el("line", { x1: xx, y1: padT, x2: xx, y2: padT + plotH, stroke: "currentColor", "stroke-opacity": 0.12, "stroke-width": 1 });
    el("text", { x: xx, y: H - 8, "text-anchor": "middle", fill: "currentColor", opacity: 0.6, "font-size": 9, "font-family": "monospace" }, `${g}%`);
  }
  // Axes border
  el("line", { x1: padL, y1: padT, x2: padL, y2: padT + plotH, stroke: "currentColor", "stroke-opacity": 0.35 });
  el("line", { x1: padL, y1: padT + plotH, x2: W - padR, y2: padT + plotH, stroke: "currentColor", "stroke-opacity": 0.35 });

  // Target current dashed reference line
  if (targetAmps > 0 && targetAmps <= maxY) {
    const ty = sy(targetAmps);
    el("line", { x1: padL, y1: ty, x2: W - padR, y2: ty, stroke: "#f59e0b", "stroke-dasharray": "4,3", "stroke-width": 1.2 });
    el("text", { x: W - padR - 2, y: ty - 3, "text-anchor": "end", fill: "#f59e0b", "font-size": 9, "font-family": "monospace" }, `target ${Number(targetAmps).toFixed(1)}A`);
  }

  if (pts.length === 0) {
    el("text", { x: W / 2, y: H / 2, "text-anchor": "middle", fill: "currentColor", opacity: 0.5, "font-size": 11, "font-family": "monospace" }, "No current pulses recorded");
    return;
  }

  const poly = pts.map((p) => `${sx(p.x).toFixed(1)},${sy(p.y).toFixed(1)}`).join(" ");
  el("polyline", { points: poly, fill: "none", stroke: "#38bdf8", "stroke-width": 2 });
  for (const p of pts) {
    el("circle", {
      cx: sx(p.x).toFixed(1),
      cy: sy(p.y).toFixed(1),
      r: p.solved ? 4.5 : 2.8,
      fill: p.solved ? "#22c55e" : "#38bdf8",
      stroke: "#0f172a",
      "stroke-width": 1,
    });
  }
}

let liveOnce = null;
let liveOnceBusy = false;
let liveSessionBusy = false;

function renderLiveOnce(run) {
  const status = document.getElementById("v4-once-status");
  const cal = document.getElementById("v4-once-calibrate");
  const arm = document.getElementById("v4-once-confirm");
  liveOnce = run && run.remaining_ms > 0 && run.request_id && typeof run.require_ready_ball === "boolean" ? run : null;
  updateV4ReadyGateBadge();
  if (!status || !cal || !arm) return;
  cal.disabled = liveOnceBusy || liveOnce?.phase !== "waiting";
  arm.disabled = liveOnceBusy || liveOnce?.phase !== "confirm";
  const labels = {
    waiting: "Cameras reserved. Calibration not started.",
    calibrating: "Calibrating. Stay clear.",
    confirm: "Calibration held LIVE. No shot armed. Confirm separately or stop LM.",
    approved: "Approved. Waiting for the LM and any ready-ball gate.",
    consumed: "Arm consumed. No rearm. Check J7, not this screen.",
  };
  status.textContent = liveOnce
    ? `${labels[liveOnce.phase] || "Unavailable"} P6 ${liveOnce.require_ready_ball ? "ON (p6_required)" : "OFF (mat_mark_bypass)"} · beam setting ${liveOnce.beam_duty_pct}% · ${Math.ceil(liveOnce.remaining_ms / 1000)} s at last poll`
    : "For one shot, select LIVE once and use Advanced → Save & Restart LM to prepare cameras.";
}

async function runLiveOnce(action) {
  const run = liveOnce;
  const cal = action === "calibrate";
  if (liveOnceBusy || !run || run.phase !== (cal ? "waiting" : "confirm")) return;
  const result = document.getElementById("v4-once-result");
  const body = { request_id: run.request_id };
  if (cal) {
    const rawOnceAmps = String(document.getElementById("v4-cal-amps")?.value ?? "").trim();
    const targetAmps = rawOnceAmps === "" ? NaN : Number(rawOnceAmps);
    if (!Number.isFinite(targetAmps) || targetAmps < 2 || targetAmps > 9) {
      if (result) result.textContent = "Set Target A between 2 and 9 A before calibrating.";
      return;
    }
    body.confirm_live_cal = true;
    body.target_amps = targetAmps;
  } else {
    body.confirm_one_shot = true;
  }
  body.ready_gate = run.require_ready_ball ? "p6_required" : "mat_mark_bypass";
  body.require_ready_ball = run.require_ready_ball;
  const modalTitle = cal
    ? "850 nm Eye-Safety Check — Supervised One-Shot Calibration"
    : "850 nm Eye-Safety Check — Authorize One LIVE Shot";
  const modalBody = cal
    ? `850 nm IR strobe calibration will fire pulses at ${body.target_amps.toFixed(1)} A and hold LIVE for separate shot approval.\n` +
      `Safety check: area clear, eyes away from emitters, heatsink verified, GPIO27=0.`
    : `Authorize ONE detected LIVE shot at ${run.beam_duty_pct}% beam duty.\n` +
      `Ready Gate: ${run.require_ready_ball ? "p6_required (P6 ON)" : "mat_mark_bypass (P6 OFF: no visible ball required)"}.\n` +
      `Safety check: area clear, eyes away from 850 nm emitters.`;
  if (!(await confirmLive850nmModal({ title: modalTitle, body: modalBody, okLabel: "OK", danger: !cal }))) return;
  liveOnceBusy = true;
  renderLiveOnce(null);
  result.textContent = cal ? "Calibrating; stay clear." : "Requesting approval; wait for hardware.";
  try {
    const { data } = await fetchJson(`/api/v2/board/live-once/${action}`, {
      method: "POST", body: JSON.stringify(body),
    });
    if (!data?.ok) {
      result.textContent = `STOP. ${data?.message || data?.error || "No acknowledgement."} Verify OFF before retrying.`;
    } else if (cal && data.data?.awaiting_confirmation === true) {
      renderStrobeCalSvg(data.data.staircase, body.target_amps, data.data.cal);
      result.textContent = `Solved: ${data.data.cal.confirm_mean_amps} A. Calibration is NOT a shot authorization.`;
    } else {
      result.textContent = data.data?.approved === true ? "Approval received. Not a ready signal." : "STOP. Unknown response.";
    }
  } finally {
    liveOnceBusy = false;
    await refreshBoardStatus();
  }
}

async function startLiveContinuousSession(forceRecalibrate = false) {
  if (liveSessionBusy) return;
  const out = document.getElementById("v4-live-session-result");
  const msg = document.getElementById("v4-sess-msg");
  const btn = document.getElementById("v4-live-session-btn");
  const recalBtn = document.getElementById("v4-live-recal-btn");
  const rawAmpsStr = String(document.getElementById("v4-cal-amps")?.value ?? "").trim();
  const targetAmps = rawAmpsStr === "" ? NaN : Number(rawAmpsStr);
  if (!Number.isInteger(targetAmps * 10) || targetAmps < 2 || targetAmps > 9) {
    if (out) out.textContent = "Set Target A between 2 and 9 A in 0.1 A steps in Advanced before confirming LIVE.";
    return;
  }
  const pivInfo = _readSessionPivOverrideInput();
  if (!v4SessionLoaded) {
    if (out) out.textContent = "Session settings unavailable. Refresh before arming LIVE.";
    return;
  }
  if (!pivInfo.valid) {
    if (out) out.textContent = "PIV period (µs) must be blank (Auto) or integer 4500..25000.";
    return;
  }
  const bpInfo = _readSessionBeamPathInput();
  if (!bpInfo.valid) {
    if (out) out.textContent = "Beam Path (mm) must be between 0.01 and 1000.0 mm.";
    return;
  }
  const effPiv = pivInfo.value !== null ? pivInfo.value : v4SessionRecommendedPivUs;
  const beamDuty = Number(document.getElementById("v4-sess-beam-duty")?.value ?? 25);
  const readyGate = _selectedReadyGate();
  const reqReady = readyGate === "p6_required";
  const gain = Number(document.getElementById("v4-sess-gain")?.value ?? 8);
  const sheetInput = document.getElementById("v4-sess-sheet-x")?.value ?? "0";
  const sheetX = Number(sheetInput);
  const teeLeft = (document.getElementById("v4-sess-tee-side")?.value ?? "left") === "left";
  const idleSleep = Number(document.getElementById("v4-sess-idle-sleep")?.value ?? 0);
  if (!Number.isInteger(beamDuty) || beamDuty < 2 || beamDuty > 25 ||
      !Number.isInteger(gain) || gain < 1 || gain > 8 ||
      String(sheetInput).trim() === "" || !Number.isFinite(sheetX) || sheetX < 0 || sheetX > 1600 ||
      !Number.isInteger(idleSleep) || idleSleep < 0 || idleSleep >= 300) {
    if (out) out.textContent = "Check beam duty (2–25%), gain (1–8), sheet boundary (0–1600 px) and idle sleep (0–299 s).";
    return;
  }
  const modalTitle = forceRecalibrate
    ? "850 nm Eye-Safety Check — Re-run Strobe Calibration"
    : "850 nm Eye-Safety Check — Start LM (LIVE)";
  const calPlanLine = forceRecalibrate
    ? `Calibration: Full 3% staircase + strobe calibration sweep (forced)`
    : `Calibration: Warm reuse of valid same-boot calibration if available; otherwise full 3% staircase and sweep.`;
  const modalBody =
    `850 nm IR Strobe & Light Sheet Eye-Safety Check:\n` +
    `• Area clear and eyes away from 850 nm emitters\n` +
    `• LED heatsink verified and GPIO27=0 pulse limiter armed\n\n` +
    `Target current: ${targetAmps.toFixed(1)} A\n` +
    `${calPlanLine}\n` +
    (idleSleep > 0 ? `After ${idleSleep} s idle, a wake gesture may automatically start LIVE calibration pulses. Keep eyes clear.\n` : "") +
    `Beam Duty: ${beamDuty}% · PIV: ${_formatPivFps(effPiv)} · Path: ${bpInfo.value.toFixed(2)} mm · Gain: ${gain}x · Ready Gate: ${readyGate === "mat_mark_bypass" ? "MAT-MARK BYPASS (P6 OFF)" : "P6 Required"}.`;
  const confirmed = await confirmLive850nmModal({
    title: modalTitle,
    body: modalBody,
    okLabel: "OK",
    danger: false,
  });
  if (!confirmed) return;
  const seq = ++_refreshSeq.lmControl;
  liveSessionBusy = true;
  if (btn) btn.disabled = true;
  if (recalBtn) recalBtn.disabled = true;
  const progressText = forceRecalibrate
    ? `Running fresh 3% staircase + strobe cal ${targetAmps.toFixed(1)} A and starting pitrac-lm…`
    : `Checking same-boot strobe cal (${targetAmps.toFixed(1)} A), syncing ${_formatPivFps(effPiv)} / ${bpInfo.value.toFixed(2)} mm, and starting pitrac-lm…`;
  if (out) out.textContent = progressText;
  if (msg) {
    msg.classList?.remove?.("hidden");
    msg.className = "text-xs font-mono text-info";
    msg.textContent = progressText;
  }
  try {
    const { data } = await fetchJson("/api/v2/board/live-session/arm", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        confirm_live_cal: true,
        confirm_continuous_live: true,
        force_recalibrate: Boolean(forceRecalibrate),
        target_amps: targetAmps,
        beam_duty_pct: beamDuty,
        piv_period_us: pivInfo.value,
        beam_path_mm: bpInfo.value,
        ready_gate: readyGate,
        require_ready_ball: reqReady,
        shot_analogue_gain: gain,
        sheet_x_boundary_px: sheetX,
        tee_side_is_left: teeLeft,
        idle_sleep_sec: idleSleep,
      }),
    });
    if (seq !== _refreshSeq.lmControl) return;
    if (!data || !data.ok) {
      if (data && Array.isArray(data.staircase)) renderStrobeCalSvg(data.staircase, targetAmps, null);
      const errText = `STOP. ${(data && (data.message || data.error)) || "Failed to start continuous LIVE"}. Verify DRY before retrying.`;
      if (out) out.textContent = errText;
      if (msg) {
        msg.className = "text-xs font-mono text-error";
        msg.textContent = errText;
      }
      return;
    }
    const d = data.data || {};
    const armedGate = _normalizeReadyGate(d.ready_gate, d.require_ready_ball !== false);
    if (Array.isArray(d.staircase) && d.staircase.length > 0) {
      renderStrobeCalSvg(d.staircase, targetAmps, d.cal || null);
    }
    const calModeText = d.cal_reused
      ? `reused valid in-RAM cal (level ${d.cal?.level ?? d.proven_level ?? "?"}, ${d.cal?.confirm_mean_amps ?? targetAmps.toFixed(1)} A)`
      : d.warm_rearm
        ? `warm re-armed level ${d.cal?.level ?? "?"} (${d.cal?.confirm_mean_amps ?? targetAmps.toFixed(1)} A)`
        : `solved level ${d.cal?.level ?? "?"} (${d.cal?.confirm_mean_amps ?? "?"} A)`;
    const okText =
      `LIVE auto-rearm active: ${calModeText}, duty ${d.beam_duty_pct ?? beamDuty}%, ` +
      `PIV ${_formatPivFps(d.effective_piv_period_us ?? effPiv)}, path ${Number(d.beam_path_mm ?? bpInfo.value).toFixed(2)} mm, ` +
      `Ready Gate ${armedGate === "mat_mark_bypass" ? "mat_mark_bypass (P6 OFF)" : "p6_required"}. Wait for solid J7 green LED before swinging.`;
    if (out) out.textContent = okText;
    if (msg) {
      msg.className = "text-xs font-mono text-success";
      msg.textContent = okText;
    }
  } finally {
    liveSessionBusy = false;
    if (btn) btn.disabled = false;
    if (recalBtn) recalBtn.disabled = false;
    await Promise.all([refreshBoardStatus(), refreshV4SessionConfig()]);
  }
}

async function runGuidedStrobeCal() {
  const confirmEl = document.getElementById("v4-bench-cal-confirm");
  const summary = document.getElementById("v4-cal-summary");
  const out = document.getElementById("v4-cal-output");
  const badge = document.getElementById("v4-cal-badge");
  const btn = document.getElementById("v4-cal-btn");
  if (!confirmEl?.checked) {
    summary.textContent = "Check the live 850 nm calibration safety box first.";
    summary.className = "text-xs font-mono text-warning";
    return;
  }
  const target_amps = Number(document.getElementById("v4-bench-cal-amps")?.value);
  confirmEl.checked = false;
  if (!Number.isFinite(target_amps) || target_amps < 2 || target_amps > 9) {
    summary.textContent = "Enter a calibration target between 2 and 9 A.";
    summary.className = "text-xs font-mono text-warning";
    return;
  }
  btn.disabled = true;
  if (badge) {
    badge.className = "badge badge-warning font-mono text-xs";
    badge.textContent = "LIVE CAL…";
  }
  summary.textContent = `Running 3% staircase + strobe cal ${target_amps.toFixed(1)} A. Wait for verified DRY…`;
  summary.className = "text-xs font-mono text-info";
  out.textContent = "Executing supervised staircase and bisection solve (up to ~15 s)…";
  try {
    const { data } = await fetchJson("/api/v2/board/strobe-cal", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ confirm_live_cal: true, target_amps, max_staircase_pct: 36 }),
    });
    const disarmedOk = Boolean(data && (data.disarmed === true || (data.data && data.data.disarmed === true)));
    if (!data || !data.ok) {
      if (data && Array.isArray(data.staircase)) {
        renderStrobeCalSvg(data.staircase, target_amps, null);
      } else if (data && data.data && Array.isArray(data.data.staircase)) {
        renderStrobeCalSvg(data.data.staircase, target_amps, data.data.cal || null);
      }
      if (badge) {
        badge.className = "badge badge-error font-mono text-xs";
        badge.textContent = disarmedOk ? "ABORTED (DRY)" : "DISARM UNKNOWN!";
      }
      summary.textContent = disarmedOk
        ? `Calibration stopped safely (verified DRY): ${(data && data.error) || "ERROR"}`
        : `DISARM UNVERIFIED — BOARD STATE UNKNOWN (run Reconcile!): ${(data && data.error) || "ERROR"}`;
      summary.className = "text-xs font-mono text-error";
      out.textContent = (data && data.message) || JSON.stringify(data, null, 2);
      refreshBoardStatus();
      return;
    }
    const d = data.data || {};
    const cal = d.cal || {};
    renderStrobeCalSvg(d.staircase || [], target_amps, cal);
    if (badge) {
      badge.className = (cal.solved && disarmedOk) ? "badge badge-success font-mono text-xs" : "badge badge-error font-mono text-xs";
      badge.textContent = !disarmedOk ? "DISARM UNKNOWN!" : (cal.solved ? `SOLVED (${cal.gate_percent}%) · DRY` : "NOT SOLVED · DRY");
    }
    const capNote = cal.session_cap_level != null ? ` · cap lvl ${cal.session_cap_level} (${cal.session_cap_percent}%)` : "";
    const disarmTxt = disarmedOk ? "Verified DRY" : "DISARM UNVERIFIED — run Reconcile!";
    summary.textContent =
      `Solved level ${cal.level ?? "?"} (${cal.gate_percent ?? "?"}%) → ` +
      `${cal.confirm_mean_amps ?? cal.plateau_amps ?? "?"} A confirm mean${capNote} · ${disarmTxt}`;
    summary.className = "text-xs font-mono " + (disarmedOk ? "text-success" : "text-error");
    out.textContent =
      `Quiescent ADC0:\n${d.baseline_adc0 || "(n/a)"}\n\n` +
      `strobe cal ${target_amps.toFixed(1)}:\n${cal.raw_output || ""}`;
    refreshBoardStatus();
  } finally {
    btn.disabled = false;
  }
}

async function verifyLiveReadiness() {
  const btn = document.getElementById("v4-live-verify-btn");
  const out = document.getElementById("v4-cal-output");
  const summary = document.getElementById("v4-cal-summary");
  if (btn) btn.disabled = true;
  try {
    const { data } = await fetchJson("/api/v2/board/verify-live-readiness", { method: "POST" });
    if (!data || !data.ok) {
      summary.textContent = `Live readiness check failed: ${(data && data.message) || JSON.stringify(data)}`;
      summary.className = "text-xs font-mono text-error";
      out.textContent = JSON.stringify(data, null, 2);
      return;
    }
    const d = data.data || {};
    summary.textContent = d.attested
      ? `LIVE GATE ATTESTED (epoch ${d.transport_epoch}, proven level ${d.parsed?.proven_level}, cap ${d.parsed?.session_cap_level})`
      : `Live gate NOT ready (board is DRY or uncalibrated — expected when strobe live is OFF)`;
    summary.className = "text-xs font-mono " + (d.attested ? "text-success" : "text-info");
    out.textContent = JSON.stringify(d, null, 2);
    refreshBoardStatus();
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function previewStrobeProfile() {
  const btn = document.getElementById("v4-prof-btn");
  const out = document.getElementById("v4-prof-output");
  const mode = document.getElementById("v4-prof-mode").value;
  const speed_mps = Number(document.getElementById("v4-prof-speed").value) || 40;
  const hand = document.getElementById("v4-prof-hand").value;
  if (btn) btn.disabled = true;
  out.textContent = "Querying RP2354B pattern planner (read-only)…";
  try {
    const { data } = await fetchJson("/api/v2/board/strobe-prof", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ mode, speed_mps, hand }),
    });
    if (!data || !data.ok || !data.data) {
      out.textContent = "Pattern preview failed: " + ((data && data.message) || JSON.stringify(data));
      return;
    }
    const p = data.data;
    const hdr = `$ ${p.command}  [pulses=${p.pulses ?? "?"} span=${p.span_us ?? "?"} us charge=${p.charge_mc ?? "?"} mC lut_hit=${p.lut_hit}]`;
    out.textContent = `${hdr}\n\n${p.raw_output || ""}`;
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function refreshOtaImages() {
  const seq = ++_refreshSeq.otaImages;
  const sel = document.getElementById("v4-ota-select");
  const infoEl = document.getElementById("v4-ota-info");
  const badge = document.getElementById("v4-ota-slot-badge");
  const { data } = await fetchJson("/api/v2/board/ota/images");
  if (seq !== _refreshSeq.otaImages) return;
  if (!data || !data.ok || !data.data) {
    clearOtaSlot();
    if (infoEl) infoEl.textContent = "OTA image listing unavailable: " + ((data && data.message) || "error");
    return;
  }
  const d = data.data;
  const bi = d.board_info;
  if (bi) {
    const slot = bi.boot_partition === 0 ? "A" : bi.boot_partition === 1 ? "B" : "?";
    const maj = (bi.version >>> 16) & 0xffff;
    const min = bi.version & 0xffff;
    const stateStr = bi.bought ? "BOUGHT" : bi.trial ? "TRIAL" : "RAW";
    if (badge) {
      badge.className = bi.bought ? "badge badge-success font-mono text-xs" : "badge badge-warning font-mono text-xs";
      badge.textContent = `Slot ${slot} · v${maj}.${min} (${stateStr})`;
    }
    if (infoEl) {
      infoEl.textContent =
        `Active: Slot ${slot} v${maj}.${min} (${bi.stamp || "?"}) · ${stateStr} · ` +
        `Staging capacity: ${Number(d.capacity || 0).toLocaleString()} B`;
    }
  } else if (infoEl) {
    clearOtaSlot();
    infoEl.textContent = `Staging capacity: ${d.capacity ? Number(d.capacity).toLocaleString() + " B" : "unknown"}`;
  }

  v4OtaImagesCache = Array.isArray(d.images) ? d.images : [];
  if (!sel) return;
  const prevPath = document.getElementById("v4-ota-path")?.value || "";
  while (sel.firstChild) sel.removeChild(sel.firstChild);
  if (v4OtaImagesCache.length === 0) {
    const opt = document.createElement("option");
    opt.value = "";
    opt.textContent = "— No staged .bin images found (upload below) —";
    sel.appendChild(opt);
    return;
  }
  v4OtaImagesCache.forEach((img, idx) => {
    const opt = document.createElement("option");
    opt.value = String(idx);
    const fit = img.fits_capacity === false ? " [OVER CAPACITY]" : img.fits_capacity === true ? " [fits]" : "";
    opt.textContent = `${img.name} (${img.size.toLocaleString()} B${fit}) — ${img.sha256.slice(0, 12)}…`;
    sel.appendChild(opt);
  });
  if (!prevPath) {
    sel.value = "0";
    onOtaSelectChange();
  }
}

function onOtaSelectChange() {
  const sel = document.getElementById("v4-ota-select");
  if (!sel || sel.value === "") return;
  const img = v4OtaImagesCache[Number(sel.value)];
  if (!img) return;
  document.getElementById("v4-ota-path").value = img.path;
  document.getElementById("v4-ota-sha").value = img.sha256;
  invalidateOtaApproval();
}

function invalidateOtaApproval() {
  v4OtaPreflightApproved = null;
  return ++_refreshSeq.otaApproval;
}

async function uploadOtaImage() {
  const fileInput = document.getElementById("v4-ota-file");
  const btn = document.getElementById("v4-ota-upload-btn");
  const out = document.getElementById("v4-ota-output");
  if (!fileInput || !fileInput.files || fileInput.files.length === 0) {
    out.textContent = "Choose a reviewed .bin file first.";
    return;
  }
  const file = fileInput.files[0];
  btn.disabled = true;
  invalidateOtaApproval();
  out.textContent = `Uploading ${file.name} (${file.size.toLocaleString()} B)…`;
  try {
    const buf = await file.arrayBuffer();
    const { data } = await fetchJson("/api/v2/board/ota/upload", {
      method: "POST",
      headers: {
        "Content-Type": "application/octet-stream",
        "X-Firmware-Filename": file.name,
      },
      body: buf,
    });
    if (!data || !data.ok || !data.data) {
      out.textContent = "Upload failed: " + ((data && data.message) || JSON.stringify(data));
      return;
    }
    const u = data.data;
    document.getElementById("v4-ota-path").value = u.path;
    document.getElementById("v4-ota-sha").value = u.sha256;
    out.textContent = `Uploaded ${u.name} (${u.size.toLocaleString()} B)\nPath: ${u.path}\nSHA-256: ${u.sha256}\n\nRun "1. Preflight" next.`;
    await refreshOtaImages();
  } finally {
    btn.disabled = false;
  }
}

async function runOtaPreflight() {
  const btn = document.getElementById("v4-ota-preflight-btn");
  const out = document.getElementById("v4-ota-output");
  const image_path = document.getElementById("v4-ota-path").value.trim();
  const expected_sha256 = document.getElementById("v4-ota-sha").value.trim();
  const allow_non_newer = document.getElementById("v4-ota-allow-non-newer").checked;
  if (!image_path || !expected_sha256) {
    out.textContent = "Image Path and Expected SHA-256 are required.";
    return;
  }
  btn.disabled = true;
  const generation = invalidateOtaApproval();
  const pendingText = "Running pitrac-boardd OTA preflight (SHA-256, header, slot & capacity checks)…";
  out.textContent = pendingText;
  try {
    const { data } = await fetchJson("/api/v2/board/ota/preflight", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ image_path, expected_sha256, allow_non_newer }),
    });
    if (generation !== _refreshSeq.otaApproval) {
      if (out.textContent === pendingText) out.textContent = "Preflight invalidated; run it again.";
      return;
    }
    if (data && data.ok && data.data && data.data.approval_sha256) {
      v4OtaPreflightApproved = {
        image_path,
        sha256: String(data.data.approval_sha256).toUpperCase(),
        allow_non_newer,
      };
    }
    out.textContent = JSON.stringify(data, null, 2);
  } finally {
    btn.disabled = false;
  }
}

async function runOtaApply() {
  const confirm = document.getElementById("v4-ota-confirm").checked;
  const out = document.getElementById("v4-ota-output");
  if (!confirm) {
    out.textContent = "Check the A/B TBYB apply confirmation checkbox first (this triggers an orderly Pi poweroff/reboot).";
    return;
  }
  const image_path = document.getElementById("v4-ota-path").value.trim();
  const expected_sha256 = document.getElementById("v4-ota-sha").value.trim().toUpperCase();
  const allow_non_newer = document.getElementById("v4-ota-allow-non-newer").checked;
  if (!image_path || !expected_sha256) {
    out.textContent = "Image Path and Expected SHA-256 are required.";
    return;
  }
  if (
    !v4OtaPreflightApproved ||
    v4OtaPreflightApproved.sha256 !== expected_sha256 ||
    v4OtaPreflightApproved.image_path !== image_path ||
    v4OtaPreflightApproved.allow_non_newer !== allow_non_newer
  ) {
    out.textContent = "Run \"1. Preflight\" for this exact image path, SHA-256, and options before clicking Apply.";
    return;
  }
  const btn = document.getElementById("v4-ota-apply-btn");
  btn.disabled = true;
  out.textContent = "Staging image over UART and sending UPD_APPLY (up to 90 s; Pi will power off cleanly and reboot into trial slot)…";
  try {
    const { data } = await fetchJson("/api/v2/board/ota/apply", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({
        image_path,
        expected_sha256,
        confirm_sha256: expected_sha256,
        confirm_ota_apply: true,
        allow_non_newer,
      }),
    });
    invalidateOtaApproval();
    out.textContent = JSON.stringify(data, null, 2);
  } finally {
    btn.disabled = false;
  }
}

async function runOtaAbort() {
  const out = document.getElementById("v4-ota-output");
  const btn = document.getElementById("v4-ota-abort-btn");
  if (btn) btn.disabled = true;
  out.textContent = "Requesting guarded OTA abort for confirmed STAGED slot…";
  try {
    const { data } = await fetchJson("/api/v2/board/ota/abort", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ confirm_abort: true }),
    });
    out.textContent = JSON.stringify(data, null, 2);
    refreshBoardAll();
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function runOtaReconcile() {
  const btn = document.getElementById("v4-ota-reconcile-btn");
  const out = document.getElementById("v4-ota-output");
  btn.disabled = true;
  out.textContent = "Reconciling OTA state (UPD_STATUS + LINK_HIST)…";
  try {
    const { data } = await fetchJson("/api/v2/board/ota/reconcile", { method: "POST" });
    out.textContent = JSON.stringify(data, null, 2);
    refreshBoardAll();
  } finally {
    btn.disabled = false;
  }
}

/* ===== Real-Time Focus Edge Meter Overlay (10–90% Slanted-Edge Width in px) ===== */

const V4_FOCUS_STORAGE_KEY = "pitrac-v4-focus-rois-v1";
const V4_FOCUS_DEFAULT_ROIS = {
  cam0: {
    near: { x: 1015, y: 695, w: 90, h: 120 },
    far: { x: 725, y: 405, w: 55, h: 80 },
  },
  cam1: {
    near: { x: 940, y: 1020, w: 80, h: 115 },
    far: { x: 705, y: 490, w: 55, h: 75 },
  },
};

let v4FocusRois = _loadFocusRois();
let v4FocusBest = {
  cam0: { near: Infinity, far: Infinity },
  cam1: { near: Infinity, far: Infinity },
};
let v4FocusDrawMode = null; // null | "near" | "far"
let v4FocusDrag = null; // { role, x0, y0, x1, y1 }
let v4FocusScratchCanvas = null;

function _cloneDefaultFocusRois() {
  return JSON.parse(JSON.stringify(V4_FOCUS_DEFAULT_ROIS));
}

function _loadFocusRois() {
  try {
    if (typeof localStorage !== "undefined") {
      const raw = localStorage.getItem(V4_FOCUS_STORAGE_KEY);
      if (raw) {
        const parsed = JSON.parse(raw);
        if (parsed && parsed.cam0 && parsed.cam1 && parsed.cam0.near && parsed.cam0.far) {
          return parsed;
        }
      }
    }
  } catch {
    /* ignore */
  }
  return _cloneDefaultFocusRois();
}

function _saveFocusRois() {
  try {
    if (typeof localStorage !== "undefined") {
      localStorage.setItem(V4_FOCUS_STORAGE_KEY, JSON.stringify(v4FocusRois));
    }
  } catch {
    /* ignore */
  }
}

function _isFocusOverlayEnabled() {
  if (_isElHidden("v4-preview-focus-bar")) return false;
  const el = typeof document !== "undefined" ? document.getElementById("v4-focus-toggle") : null;
  return !el || el.checked;
}

function _medianNumeric(arr) {
  if (!arr.length) return null;
  const s = arr.slice().sort((a, b) => a - b);
  const m = Math.floor(s.length / 2);
  return s.length % 2 ? s[m] : 0.5 * (s[m - 1] + s[m]);
}

function _measureSlantedEdge1090(rgba, w, h) {
  if (w < 12 || h < 12) return null;
  const gray = new Float32Array(w * h);
  for (let i = 0, j = 0; i < gray.length; i++, j += 4) {
    gray[i] = rgba[j]; // Mira220 frames are grayscale (R=G=B)
  }
  // Auto-select vertical edge (horizontal gradient) vs horizontal edge (vertical gradient)
  let gxSum = 0;
  let gySum = 0;
  for (let y = 1; y < h - 1; y++) {
    const row = y * w;
    for (let x = 1; x < w - 1; x++) {
      gxSum += Math.abs(gray[row + x + 1] - gray[row + x - 1]);
      gySum += Math.abs(gray[row + w + x] - gray[row - w + x]);
    }
  }
  const isVerticalEdge = gxSum >= gySum;
  const outerLen = isVerticalEdge ? h : w;
  const innerLen = isVerticalEdge ? w : h;
  const line = new Float32Array(innerLen);
  const sorted = new Float32Array(innerLen);
  const widths = [];
  const contrasts = [];

  for (let o = 0; o < outerLen; o++) {
    for (let k = 0; k < innerLen; k++) {
      const val = isVerticalEdge ? gray[o * w + k] : gray[k * w + o];
      line[k] = val;
      sorted[k] = val;
    }
    sorted.sort();
    const lo = sorted[Math.floor(innerLen * 0.1)];
    const hi = sorted[Math.min(innerLen - 1, Math.floor(innerLen * 0.9))];
    const span = hi - lo;
    if (span < 22) continue;

    let bestIdx = 0;
    let bestDiff = -1;
    for (let k = 0; k < innerLen - 1; k++) {
      const d = Math.abs(line[k + 1] - line[k]);
      if (d > bestDiff) {
        bestDiff = d;
        bestIdx = k;
      }
    }
    const s0 = Math.max(0, bestIdx - 12);
    const s1 = Math.min(innerLen, bestIdx + 13);
    const segLen = s1 - s0;
    if (segLen < 5) continue;

    const inv = 1.0 / span;
    const flip = (line[s0] - lo) * inv > (line[s1 - 1] - lo) * inv;
    const seg = new Float32Array(segLen);
    let mid = 0;
    let midDist = Infinity;
    for (let k = 0; k < segLen; k++) {
      let nv = (line[s0 + k] - lo) * inv;
      if (flip) nv = 1.0 - nv;
      seg[k] = nv;
      const dist = Math.abs(nv - 0.5);
      if (dist < midDist) {
        midDist = dist;
        mid = k;
      }
    }
    let x10 = null;
    for (let k = mid; k > 0; k--) {
      if (seg[k - 1] <= 0.1 && seg[k] >= 0.1 && seg[k] > seg[k - 1]) {
        x10 = (k - 1) + (0.1 - seg[k - 1]) / (seg[k] - seg[k - 1]);
        break;
      }
    }
    let x90 = null;
    for (let k = mid; k < segLen - 1; k++) {
      if (seg[k] <= 0.9 && seg[k + 1] >= 0.9 && seg[k + 1] > seg[k]) {
        x90 = k + (0.9 - seg[k]) / (seg[k + 1] - seg[k]);
        break;
      }
    }
    if (x10 !== null && x90 !== null && x90 > x10 && x90 - x10 < 20) {
      widths.push(x90 - x10);
      contrasts.push(span);
    }
  }
  if (widths.length < 5) return null;
  return {
    px: _medianNumeric(widths),
    contrast: _medianNumeric(contrasts),
    lines: widths.length,
    axis: isVerticalEdge ? "V" : "H",
  };
}

function setFocusDrawMode(mode) {
  v4FocusDrawMode = v4FocusDrawMode === mode ? null : mode;
  const btnNear = document.getElementById("v4-focus-draw-near");
  const btnFar = document.getElementById("v4-focus-draw-far");
  if (btnNear) btnNear.className = v4FocusDrawMode === "near" ? "btn btn-xs btn-warning" : "btn btn-xs btn-outline btn-warning";
  if (btnFar) btnFar.className = v4FocusDrawMode === "far" ? "btn btn-xs btn-info" : "btn btn-xs btn-outline btn-info";
  for (const role of ["cam0", "cam1"]) {
    const cv = document.getElementById(`${role}-focus-canvas`);
    if (!cv) continue;
    cv.className = v4FocusDrawMode
      ? "absolute w-full pointer-events-auto cursor-crosshair"
      : "absolute w-full pointer-events-none";
  }
}

function onFocusOverlayToggle() {
  updateFocusOverlay("cam0");
  updateFocusOverlay("cam1");
}

function resetFocusBest() {
  v4FocusBest = {
    cam0: { near: Infinity, far: Infinity },
    cam1: { near: Infinity, far: Infinity },
  };
  updateFocusOverlay("cam0");
  updateFocusOverlay("cam1");
}

function resetFocusBoxes() {
  v4FocusRois = _cloneDefaultFocusRois();
  _saveFocusRois();
  resetFocusBest();
}

const V4_ALIGN_STORAGE_KEY = "pitrac_v4_align_guide_v1";

function _mat3Vec(M, v) {
  return [
    M[0][0] * v[0] + M[0][1] * v[1] + M[0][2] * v[2],
    M[1][0] * v[0] + M[1][1] * v[1] + M[1][2] * v[2],
    M[2][0] * v[0] + M[2][1] * v[1] + M[2][2] * v[2],
  ];
}

function _mat3TVec(M, v) {
  return [
    M[0][0] * v[0] + M[1][0] * v[1] + M[2][0] * v[2],
    M[0][1] * v[0] + M[1][1] * v[1] + M[2][1] * v[2],
    M[0][2] * v[0] + M[1][2] * v[1] + M[2][2] * v[2],
  ];
}

function _resolveCamRoiScale(iw, ih, calW, calH, roiY) {
  const cw = calW || iw || 1600;
  const ch = calH || ih || 1400;
  const w = iw || cw;
  const h = ih || ch;
  const ry = (roiY !== undefined && roiY !== null && Number.isFinite(Number(roiY)))
    ? Math.max(0, Number(roiY))
    : 0;
  const sx = w / cw;
  const isProportionalDownscale =
    ry === 0 &&
    w < cw &&
    h < ch &&
    Math.abs(sx - (h / ch)) <= 1e-3;
  const isVerticalCrop =
    ry > 0 ||
    (w === cw && h < ch) ||
    (!isProportionalDownscale && h < ch);
  if (isVerticalCrop) {
    return { sx, sy: sx, roiY: ry };
  }
  return { sx, sy: h / ch, roiY: 0 };
}

function _projectCamPoint(pCam, camCal, iw, ih, roiY = 0) {
  if (!pCam || !(pCam[2] > 0.05)) return null;
  const x = pCam[0] / pCam[2];
  const y = pCam[1] / pCam[2];
  const K = camCal && Array.isArray(camCal.camera_matrix) ? camCal.camera_matrix : null;
  const D = camCal && Array.isArray(camCal.dist_coeffs) ? camCal.dist_coeffs : null;
  let xd = x;
  let yd = y;
  if (D && D.length >= 4) {
    const k1 = Number(D[0] || 0);
    const k2 = Number(D[1] || 0);
    const p1 = Number(D[2] || 0);
    const p2 = Number(D[3] || 0);
    const k3 = Number(D[4] || 0);
    const r2 = x * x + y * y;
    const rad = 1.0 + k1 * r2 + k2 * r2 * r2 + k3 * r2 * r2 * r2;
    xd = x * rad + 2.0 * p1 * x * y + p2 * (r2 + 2.0 * x * x);
    yd = y * rad + p1 * (r2 + 2.0 * y * y) + 2.0 * p2 * x * y;
  }
  const calW = Number(camCal?.image_size?.[0] || 1600);
  const calH = Number(camCal?.image_size?.[1] || 1400);
  const scale = _resolveCamRoiScale(iw, ih, calW, calH, roiY);
  const fx = K ? Number(K[0][0]) : 1230.0 * (calW / 1600.0);
  const fy = K ? Number(K[1][1]) : 1230.0 * (calW / 1600.0);
  const cx = K ? Number(K[0][2]) : calW * 0.5;
  const cy = K ? Number(K[1][2]) : calH * 0.5;
  const cyEff = cy - scale.roiY;
  return {
    u: (fx * xd + cx) * scale.sx,
    v: (fy * yd + cyEff) * scale.sy,
  };
}

function _projectAlignmentPoint(xM, dM, zRelCam0M, role, mode, rig, iw, ih, roiY) {
  const st = rig && rig.stereo ? rig.stereo : null;
  const hasWorld = Boolean(
    st &&
    Array.isArray(st.R_world_from_cam0) &&
    st.R_world_from_cam0.length === 3
  );
  const hasStereo = Boolean(
    st &&
    Array.isArray(st.R_10) &&
    st.R_10.length === 3 &&
    Array.isArray(st.t_10) &&
    st.t_10.length === 3
  );
  let pCam0;
  if (mode === "world" && hasWorld) {
    // Delta from CAM0 origin in world coordinates: +X target right, +Y away from pod, +Z up.
    pCam0 = _mat3TVec(st.R_world_from_cam0, [xM, dM, zRelCam0M]);
  } else {
    // Pure CAM0 sensor frame: +X right, +Y down, +Z forward along optical axis.
    pCam0 = [xM, -zRelCam0M, dM];
  }
  let pCam = pCam0;
  if (role === "cam1") {
    if (hasStereo) {
      const rVec = _mat3Vec(st.R_10, pCam0);
      pCam = [rVec[0] + st.t_10[0], rVec[1] + st.t_10[1], rVec[2] + st.t_10[2]];
    } else {
      // Nominal -21.9 deg upper-camera fallback when stereo rig is uncalibrated
      const a = (-21.9 * Math.PI) / 180.0;
      const ca = Math.cos(a);
      const sa = Math.sin(a);
      pCam = [
        pCam0[0],
        ca * pCam0[1] + sa * pCam0[2] + 0.218,
        -sa * pCam0[1] + ca * pCam0[2] + 0.086,
      ];
    }
  }
  const effRoiY = roiY !== undefined ? roiY : (v4CamRoiY[role] || 0);
  return _projectCamPoint(pCam, rig ? rig[role] : null, iw, ih, effRoiY);
}

function _undistortPixel(u, v, camCal, iw, ih, roiY = 0) {
  const K = camCal && Array.isArray(camCal.camera_matrix) ? camCal.camera_matrix : null;
  const D = camCal && Array.isArray(camCal.dist_coeffs) ? camCal.dist_coeffs : null;
  const calW = Number(camCal?.image_size?.[0] || 1600);
  const calH = Number(camCal?.image_size?.[1] || 1400);
  const scale = _resolveCamRoiScale(iw, ih, calW, calH, roiY);
  const uc = u / (scale.sx || 1.0);
  const vc = (v / (scale.sy || 1.0)) + scale.roiY;
  const fx = K ? Number(K[0][0]) : 1230.0 * ((calW || 1600) / 1600.0);
  const fy = K ? Number(K[1][1]) : 1230.0 * ((calW || 1600) / 1600.0);
  const cx = K ? Number(K[0][2]) : (calW || 1600) * 0.5;
  const cy = K ? Number(K[1][2]) : (calH || 1400) * 0.5;
  const xd = (uc - cx) / fx;
  const yd = (vc - cy) / fy;
  let x = xd;
  let y = yd;
  if (D && D.length >= 4) {
    const k1 = Number(D[0] || 0);
    const k2 = Number(D[1] || 0);
    const p1 = Number(D[2] || 0);
    const p2 = Number(D[3] || 0);
    const k3 = Number(D[4] || 0);
    for (let it = 0; it < 6; it++) {
      const r2 = x * x + y * y;
      const rad = 1.0 + k1 * r2 + k2 * r2 * r2 + k3 * r2 * r2 * r2;
      const dx = 2.0 * p1 * x * y + p2 * (r2 + 2.0 * x * x);
      const dy = p1 * (r2 + 2.0 * y * y) + 2.0 * p2 * x * y;
      x = (xd - dx) / rad;
      y = (yd - dy) / rad;
    }
  }
  const n = Math.hypot(x, y, 1.0);
  return [x / n, y / n, 1.0 / n];
}

function _triangulateStereoBall(det0, det1, mode, rig, iw, ih, roiY0, roiY1) {
  if (!det0 || !det1 || !Number.isFinite(det0.cx) || !Number.isFinite(det1.cx)) return null;
  const st = rig && rig.stereo ? rig.stereo : null;
  const hasStereo = Boolean(
    st &&
    Array.isArray(st.R_10) &&
    st.R_10.length === 3 &&
    Array.isArray(st.t_10) &&
    st.t_10.length === 3
  );
  if (!hasStereo) return null;
  const w = iw || 1600;
  const h = ih || 1400;
  const ry0 = roiY0 !== undefined ? roiY0 : (v4CamRoiY.cam0 || 0);
  const ry1 = roiY1 !== undefined ? roiY1 : (v4CamRoiY.cam1 || 0);
  const d0 = _undistortPixel(det0.cx, det0.cy, rig.cam0, w, h, ry0);
  const d1c = _undistortPixel(det1.cx, det1.cy, rig.cam1, w, h, ry1);
  const d1 = _mat3TVec(st.R_10, d1c);
  const negO1 = _mat3TVec(st.R_10, st.t_10);
  const O1 = [-negO1[0], -negO1[1], -negO1[2]];
  const a = d0[0] * d0[0] + d0[1] * d0[1] + d0[2] * d0[2];
  const b = d0[0] * d1[0] + d0[1] * d1[1] + d0[2] * d1[2];
  const c = d1[0] * d1[0] + d1[1] * d1[1] + d1[2] * d1[2];
  const d = d0[0] * O1[0] + d0[1] * O1[1] + d0[2] * O1[2];
  const e = d1[0] * O1[0] + d1[1] * O1[1] + d1[2] * O1[2];
  const denom = a * c - b * b;
  if (!(Math.abs(denom) > 1e-8)) return null;
  const s = (c * d - b * e) / denom;
  const t = (b * d - a * e) / denom;
  if (!(s > 0.05 && t > 0.05)) return null;
  const P0 = [s * d0[0], s * d0[1], s * d0[2]];
  const P1 = [O1[0] + t * d1[0], O1[1] + t * d1[1], O1[2] + t * d1[2]];
  const pCam0 = [0.5 * (P0[0] + P1[0]), 0.5 * (P0[1] + P1[1]), 0.5 * (P0[2] + P1[2])];
  const raySepMm = Math.hypot(P0[0] - P1[0], P0[1] - P1[1], P0[2] - P1[2]) * 1000.0;
  const hasWorld = Boolean(Array.isArray(st.R_world_from_cam0) && st.R_world_from_cam0.length === 3);
  let xM, dM, zM;
  if (mode === "world" && hasWorld) {
    const dw = _mat3Vec(st.R_world_from_cam0, pCam0);
    xM = dw[0];
    dM = dw[1];
    zM = dw[2];
  } else {
    xM = pCam0[0];
    dM = pCam0[2];
    zM = -pCam0[1];
  }
  const rp0 = _projectAlignmentPoint(xM, dM, zM, "cam0", mode, rig, w, h, ry0);
  const rp1 = _projectAlignmentPoint(xM, dM, zM, "cam1", mode, rig, w, h, ry1);
  const err0 = rp0 ? Math.hypot(rp0.u - det0.cx, rp0.v - det0.cy) : 999;
  const err1 = rp1 ? Math.hypot(rp1.u - det1.cx, rp1.v - det1.cy) : 999;
  return {
    xM,
    dM,
    zM,
    zMatM: zM - 0.021335,
    raySepMm,
    reprojPx: 0.5 * (err0 + err1),
    pCam0,
  };
}

function _updateDetectedBall3D() {
  if (typeof document === "undefined") return;
  const prefs = _readAlignGuidePrefsFromDom();
  const img0 = document.getElementById("cam0-img");
  const iw = (img0 && img0.naturalWidth >= 100) ? img0.naturalWidth : 1600;
  const ih = (img0 && img0.naturalHeight >= 64) ? img0.naturalHeight : (v4CamHeight.cam0 || 1400);
  v4LastBall3D = _triangulateStereoBall(
    v4LastBallDets.cam0,
    v4LastBallDets.cam1,
    prefs.mode,
    v4ActiveRig,
    iw,
    ih,
    v4CamRoiY.cam0,
    v4CamRoiY.cam1
  );

  const readout = document.getElementById("v4-align-ball-readout");
  const bBtn = document.getElementById("v4-align-snap-ball");
  const mBtn = document.getElementById("v4-align-snap-mat");
  if (bBtn) bBtn.disabled = !v4LastBall3D;
  if (mBtn) mBtn.disabled = !v4LastBall3D;
  if (!readout) return;

  if (!v4LastBall3D) {
    readout.textContent = "Stereo Ball 3D: take a Snapshot / Flash with ball detected in both CAM0 and CAM1 to lock Z.";
    readout.className = "font-mono text-xs opacity-80";
    return;
  }
  const b = v4LastBall3D;
  const frameLbl = prefs.mode === "world" ? "World 0°" : "Camera 0°";
  readout.textContent =
    `Ball 3D (${frameLbl}): X=${(b.xM * 100).toFixed(1)}cm · d=${(b.dM * 100).toFixed(1)}cm · ` +
    `Center Z=${(b.zM * 100).toFixed(1)}cm · Mat Z=${(b.zMatM * 100).toFixed(1)}cm ` +
    `(reproj ${b.reprojPx.toFixed(1)}px)`;
  readout.className = "font-mono text-xs text-success";
}

function snapAlignZToBall(which) {
  if (!v4LastBall3D || typeof document === "undefined") return;
  const zEl = document.getElementById("v4-align-z-cm");
  const tEl = document.getElementById("v4-align-toggle");
  const zMeters = which === "mat" ? v4LastBall3D.zMatM : v4LastBall3D.zM;
  if (zEl) zEl.value = (zMeters * 100.0).toFixed(1);
  if (tEl && !tEl.checked) tEl.checked = true;
  onAlignGuideChange();
}

function _isAlignGuideEnabled() {
  if (_isElHidden("v4-preview-align-bar")) return false;
  const el = typeof document !== "undefined" ? document.getElementById("v4-align-toggle") : null;
  return Boolean(el && el.checked);
}

function _readAlignGuidePrefsFromDom() {
  const enabled = Boolean(document.getElementById("v4-align-toggle")?.checked);
  const modeEl = document.getElementById("v4-align-frame");
  const mode = modeEl && modeEl.value === "cam0" ? "cam0" : "world";
  const zEl = document.getElementById("v4-align-z-cm");
  const zRaw = zEl && zEl.value !== "" ? Number(zEl.value) : -5.6;
  const zCm = Number.isFinite(zRaw) ? Math.max(-25, Math.min(30, zRaw)) : -5.6;
  const sheetEl = document.getElementById("v4-align-sheet-toggle");
  const showSheet = sheetEl ? Boolean(sheetEl.checked) : true;
  return { enabled, mode, zCm, showSheet };
}

function _saveAlignGuidePrefs(prefs) {
  try {
    if (typeof localStorage !== "undefined") {
      localStorage.setItem(V4_ALIGN_STORAGE_KEY, JSON.stringify(prefs));
    }
  } catch {
    /* ignore */
  }
}

function _loadAlignGuidePrefs() {
  try {
    if (typeof localStorage === "undefined" || typeof document === "undefined") return;
    const raw = localStorage.getItem(V4_ALIGN_STORAGE_KEY);
    if (!raw) return;
    const p = JSON.parse(raw);
    if (!p || typeof p !== "object") return;
    const tEl = document.getElementById("v4-align-toggle");
    const mEl = document.getElementById("v4-align-frame");
    const zEl = document.getElementById("v4-align-z-cm");
    const sEl = document.getElementById("v4-align-sheet-toggle");
    if (tEl && typeof p.enabled === "boolean") tEl.checked = p.enabled;
    if (mEl && (p.mode === "world" || p.mode === "cam0")) mEl.value = p.mode;
    if (zEl && typeof p.zCm === "number" && Number.isFinite(p.zCm)) zEl.value = String(p.zCm);
    if (sEl && typeof p.showSheet === "boolean") sEl.checked = p.showSheet;
  } catch {
    /* ignore */
  }
}

function _updateAlignInfoBadge() {
  if (typeof document === "undefined") return;
  const el = document.getElementById("v4-align-info");
  if (!el) return;
  const st = v4ActiveRig && v4ActiveRig.stereo ? v4ActiveRig.stereo : null;
  if (st && Array.isArray(st.R_world_from_cam0) && st.R_world_from_cam0.length === 3) {
    const R = st.R_world_from_cam0;
    const yawDeg = (Math.atan2(R[1][0], R[0][0]) * 180.0) / Math.PI;
    el.textContent = `Calibrated stereo rig · World↔CAM0 yaw: ${yawDeg >= 0 ? "+" : ""}${yawDeg.toFixed(2)}°`;
  } else if (v4ActiveRig && (v4ActiveRig.cam0 || v4ActiveRig.cam1)) {
    el.textContent = "Partial rig · Nominal stereo parallax fallback";
  } else {
    el.textContent = "Nominal fallback (no calibrated stereo rig)";
  }
}

function onAlignGuideChange() {
  const prefs = _readAlignGuidePrefsFromDom();
  _saveAlignGuidePrefs(prefs);
  _updateDetectedBall3D();
  updateFocusOverlay("cam0");
  updateFocusOverlay("cam1");
}

const V4_ALIGN_DEPTH_BANDS = [
  { dCm: 25, color: "#f472b6", side: "right", label: "25cm" },
  { dCm: 35, color: "#22d3ee", side: "left",  label: "35cm" },
  { dCm: 45, color: "#22c55e", side: "right", label: "45cm TEE", tee: true },
  { dCm: 55, color: "#facc15", side: "left",  label: "55cm" },
  { dCm: 70, color: "#fb923c", side: "right", label: "70cm" },
  { dCm: 90, color: "#c084fc", side: "left",  label: "90cm" },
];

function _drawTagPill(ctx, text, x, y, color, iw, ih) {
  ctx.font = "bold 22px monospace";
  const w = ctx.measureText(text).width + 12;
  const h = 28;
  const px = Math.max(8, Math.min(iw - w - 8, x));
  const py = Math.max(86, Math.min(ih - h - 8, y));
  ctx.fillStyle = "rgba(0, 0, 0, 0.78)";
  ctx.fillRect(px, py, w, h);
  ctx.fillStyle = color;
  ctx.fillText(text, px + 6, py + 21);
}

function _drawPolylinePts(ctx, pts, color, lineWidth, dash) {
  if (pts.length < 2) return;
  ctx.save();
  ctx.strokeStyle = color;
  ctx.lineWidth = lineWidth;
  if (dash) ctx.setLineDash(dash);
  ctx.beginPath();
  let started = false;
  for (const p of pts) {
    if (!p) {
      started = false;
      continue;
    }
    if (!started) {
      ctx.moveTo(p.u, p.v);
      started = true;
    } else {
      ctx.lineTo(p.u, p.v);
    }
  }
  ctx.stroke();
  ctx.restore();
}

function _drawAlignmentGuideOverlay(ctx, role, iw, ih) {
  const prefs = _readAlignGuidePrefsFromDom();
  const zM = prefs.zCm / 100.0;
  const rig = v4ActiveRig;
  const placedLabels = { left: [], right: [] };

  for (const band of V4_ALIGN_DEPTH_BANDS) {
    const dM = band.dCm / 100.0;
    const pts = [];
    for (let xi = -22; xi <= 22; xi++) {
      const p = _projectAlignmentPoint(xi * 0.025, dM, zM, role, prefs.mode, rig, iw, ih);
      pts.push(p && p.u >= -200 && p.u <= iw + 200 && p.v >= -200 && p.v <= ih + 200 ? p : null);
    }
    _drawPolylinePts(ctx, pts, band.color, band.tee ? 4.5 : 2.5, null);

    const vis = pts.filter((p) => p && p.u >= 20 && p.u <= iw - 20 && p.v >= 92 && p.v <= ih - 16);
    if (vis.length > 0) {
      const anchor = band.side === "left" ? vis[0] : vis[vis.length - 1];
      let ly = anchor.v - 14;
      for (const prevY of placedLabels[band.side]) {
        if (Math.abs(ly - prevY) < 30) {
          ly = prevY > ly ? prevY - 30 : prevY + 30;
        }
      }
      placedLabels[band.side].push(ly);
      const lx = band.side === "left" ? Math.max(12, anchor.u) : anchor.u - 115;
      _drawTagPill(ctx, band.label, lx, ly, band.color, iw, ih);
    }
  }

  if (prefs.showSheet) {
    for (const xCm of [-20, -10, 0, 10, 20]) {
      const xM = xCm / 100.0;
      const pts = [];
      for (let dCm = 25; dCm <= 90; dCm += 5) {
        const p = _projectAlignmentPoint(xM, dCm / 100.0, zM, role, prefs.mode, rig, iw, ih);
        pts.push(p && p.u >= -200 && p.u <= iw + 200 && p.v >= -200 && p.v <= ih + 200 ? p : null);
      }
      const isCenter = xCm === 0;
      _drawPolylinePts(
        ctx,
        pts,
        isCenter ? "rgba(255, 255, 255, 0.82)" : "rgba(148, 163, 184, 0.50)",
        isCenter ? 2.5 : 1.8,
        isCenter ? [10, 8] : [6, 8]
      );
      const tickPt = _projectAlignmentPoint(xM, 0.45, zM, role, prefs.mode, rig, iw, ih);
      if (tickPt && tickPt.u >= 12 && tickPt.u <= iw - 60 && tickPt.v >= 92 && tickPt.v <= ih - 32) {
        _drawTagPill(ctx, isCenter ? "X=0" : `${xCm > 0 ? "+" : ""}${xCm}`, tickPt.u + 4, tickPt.v + 6, isCenter ? "#ffffff" : "#cbd5e1", iw, ih);
      }
    }

    // +12 deg uprange optical light-sheet centerline (x = -d * tan(12°))
    const tan12 = Math.tan((12.0 * Math.PI) / 180.0);
    const sheetPts = [];
    for (let dCm = 20; dCm <= 90; dCm += 5) {
      const dM = dCm / 100.0;
      const p = _projectAlignmentPoint(-dM * tan12, dM, zM, role, prefs.mode, rig, iw, ih);
      sheetPts.push(p && p.u >= -200 && p.u <= iw + 200 && p.v >= -200 && p.v <= ih + 200 ? p : null);
    }
    _drawPolylinePts(ctx, sheetPts, "#f59e0b", 3.5, [14, 8]);
    const sAnchor = _projectAlignmentPoint(-0.45 * tan12, 0.45, zM, role, prefs.mode, rig, iw, ih);
    if (sAnchor && sAnchor.u >= 12 && sAnchor.u <= iw - 140 && sAnchor.v >= 92 && sAnchor.v <= ih - 32) {
      _drawTagPill(ctx, "+12° SHEET", sAnchor.u - 130, sAnchor.v - 32, "#f59e0b", iw, ih);
    }
  }

  // Exact stereo-locked 0-deg yaw line through the currently detected ball center (at its true 3D Z)
  if (v4LastBall3D) {
    const b = v4LastBall3D;
    const ballPts = [];
    for (let xi = -22; xi <= 22; xi++) {
      const p = _projectAlignmentPoint(xi * 0.025, b.dM, b.zM, role, prefs.mode, rig, iw, ih);
      ballPts.push(p && p.u >= -200 && p.u <= iw + 200 && p.v >= -200 && p.v <= ih + 200 ? p : null);
    }
    _drawPolylinePts(ctx, ballPts, "#ef4444", 3.0, [8, 6]);
    const bp = _projectAlignmentPoint(b.xM, b.dM, b.zM, role, prefs.mode, rig, iw, ih);
    if (bp) {
      ctx.save();
      ctx.strokeStyle = "#ef4444";
      ctx.lineWidth = 3;
      ctx.beginPath();
      ctx.moveTo(bp.u - 14, bp.v);
      ctx.lineTo(bp.u + 14, bp.v);
      ctx.moveTo(bp.u, bp.v - 14);
      ctx.lineTo(bp.u, bp.v + 14);
      ctx.stroke();
      ctx.restore();
      _drawTagPill(ctx, `BALL d=${(b.dM * 100).toFixed(1)}cm Z=${(b.zM * 100).toFixed(1)}cm`, bp.u + 18, bp.v - 36, "#ef4444", iw, ih);
    }
  }

  const hasWorld = Boolean(rig && rig.stereo && Array.isArray(rig.stereo.R_world_from_cam0));
  const frameTag = prefs.mode === "world" && hasWorld ? "WORLD 0° (HLA=0°)" : "CAM0 0°";
  _drawTagPill(ctx, `${frameTag} · Z=${prefs.zCm.toFixed(1)}cm | 25/35/45TEE/55/70/90cm`, 12, ih - 38, "#22c55e", iw, ih);
}

function updateFocusOverlay(role) {
  if (typeof document === "undefined") return;
  const cv = document.getElementById(`${role}-focus-canvas`);
  const img = document.getElementById(`${role}-img`);
  if (!cv || !img) return;
  const ctx = cv.getContext("2d");
  if (!ctx) return;
  ctx.clearRect(0, 0, cv.width, cv.height);
  const focusOn = _isFocusOverlayEnabled();
  const alignOn = _isAlignGuideEnabled();
  if (!focusOn && !alignOn) return;

  const haveImg = Boolean(img.complete && img.naturalWidth >= 100 && img.naturalHeight >= 64);
  const iw = haveImg ? img.naturalWidth : (cv.width || 1600);
  const ih = haveImg ? img.naturalHeight : (cv.height || v4CamHeight[role] || 1400);
  if (cv.width !== iw || cv.height !== ih) {
    cv.width = iw;
    cv.height = ih;
  }

  if (alignOn) {
    _drawAlignmentGuideOverlay(ctx, role, iw, ih);
  }

  if (!focusOn || !haveImg) return;
  if (!v4FocusScratchCanvas) {
    v4FocusScratchCanvas = document.createElement("canvas");
  }
  if (v4FocusScratchCanvas.width !== iw || v4FocusScratchCanvas.height !== ih) {
    v4FocusScratchCanvas.width = iw;
    v4FocusScratchCanvas.height = ih;
  }
  const sctx = v4FocusScratchCanvas.getContext("2d", { willReadFrequently: true });
  if (!sctx) return;
  try {
    sctx.drawImage(img, 0, 0, iw, ih);
  } catch {
    return;
  }

  const rois = v4FocusRois[role];
  const res = {};
  for (const key of ["near", "far"]) {
    const r = rois[key];
    const x = Math.max(0, Math.min(iw - 16, Math.round(r.x)));
    const y = Math.max(0, Math.min(ih - 16, Math.round(r.y)));
    const w = Math.max(16, Math.min(iw - x, Math.round(r.w)));
    const h = Math.max(16, Math.min(ih - y, Math.round(r.h)));
    try {
      const idata = sctx.getImageData(x, y, w, h);
      res[key] = _measureSlantedEdge1090(idata.data, w, h);
    } catch {
      res[key] = null;
    }
    if (res[key] && res[key].px < v4FocusBest[role][key]) {
      v4FocusBest[role][key] = res[key].px;
    }

    const baseColor = key === "near" ? "#facc15" : "#22d3ee";
    const sharp = res[key] && res[key].px <= 2.6;
    const stroke = sharp ? "#4ade80" : baseColor;
    ctx.strokeStyle = stroke;
    ctx.lineWidth = 5;
    ctx.strokeRect(x, y, w, h);

    const tag = res[key]
      ? `${key.toUpperCase()} ${res[key].px.toFixed(2)}px [${res[key].axis}]`
      : `${key.toUpperCase()} (no edge)`;
    ctx.font = "bold 28px monospace";
    const tw = ctx.measureText(tag).width + 18;
    const ty = y > 44 ? y - 40 : y + h + 6;
    ctx.fillStyle = "rgba(0, 0, 0, 0.78)";
    ctx.fillRect(x, ty, tw, 36);
    ctx.fillStyle = stroke;
    ctx.fillText(tag, x + 9, ty + 27);
  }

  // Draw live drag preview box if user is dragging on this canvas
  if (v4FocusDrag && v4FocusDrag.role === role) {
    const dx = Math.min(v4FocusDrag.x0, v4FocusDrag.x1);
    const dy = Math.min(v4FocusDrag.y0, v4FocusDrag.y1);
    const dw = Math.abs(v4FocusDrag.x1 - v4FocusDrag.x0);
    const dh = Math.abs(v4FocusDrag.y1 - v4FocusDrag.y0);
    ctx.strokeStyle = "#ffffff";
    ctx.lineWidth = 4;
    ctx.setLineDash([12, 8]);
    ctx.strokeRect(dx, dy, dw, dh);
    ctx.setLineDash([]);
  }

  // Top HUD bar with big readable numbers & balance direction
  const nPx = res.near ? res.near.px : null;
  const fPx = res.far ? res.far.px : null;
  const nBest = Number.isFinite(v4FocusBest[role].near) ? v4FocusBest[role].near.toFixed(2) : "—";
  const fBest = Number.isFinite(v4FocusBest[role].far) ? v4FocusBest[role].far.toFixed(2) : "—";
  const nStr = nPx !== null ? `${nPx.toFixed(2)}px (best ${nBest})` : "no edge";
  const fStr = fPx !== null ? `${fPx.toFixed(2)}px (best ${fBest})` : "no edge";

  let verdict = "Place NEAR & FAR boxes on edges";
  let vColor = "#e5e7eb";
  if (nPx !== null && fPx !== null) {
    const diff = fPx - nPx;
    if (Math.abs(diff) <= 0.35) {
      if (nPx <= 2.6 && fPx <= 2.6) {
        verdict = "SHARP & BALANCED";
        vColor = "#4ade80";
      } else {
        verdict = "BALANCED";
        vColor = "#86efac";
      }
    } else if (diff > 0.35) {
      verdict = "-> FOCUS FARTHER";
      vColor = "#fbbf24";
    } else {
      verdict = "<- FOCUS CLOSER";
      vColor = "#fbbf24";
    }
  }

  ctx.fillStyle = "rgba(0, 0, 0, 0.80)";
  ctx.fillRect(0, 0, iw, 82);
  ctx.font = "bold 32px monospace";
  ctx.fillStyle = "#facc15";
  ctx.fillText(`NEAR ${nStr}`, 18, 52);
  ctx.fillStyle = "#22d3ee";
  ctx.fillText(`FAR ${fStr}`, 590, 52);
  ctx.fillStyle = vColor;
  ctx.fillText(verdict, 1140, 52);
}

function _initFocusCanvasInteraction() {
  if (typeof document === "undefined") return;
  for (const role of ["cam0", "cam1"]) {
    const cv = document.getElementById(`${role}-focus-canvas`);
    if (!cv) continue;
    const toImgCoords = (ev) => {
      const rect = cv.getBoundingClientRect();
      const x = Math.max(0, Math.min(cv.width, ((ev.clientX - rect.left) / rect.width) * cv.width));
      const y = Math.max(0, Math.min(cv.height, ((ev.clientY - rect.top) / rect.height) * cv.height));
      return { x, y };
    };
    cv.addEventListener("pointerdown", (ev) => {
      if (!v4FocusDrawMode) return;
      ev.preventDefault();
      cv.setPointerCapture(ev.pointerId);
      const pt = toImgCoords(ev);
      v4FocusDrag = { role, x0: pt.x, y0: pt.y, x1: pt.x, y1: pt.y };
      updateFocusOverlay(role);
    });
    cv.addEventListener("pointermove", (ev) => {
      if (!v4FocusDrag || v4FocusDrag.role !== role) return;
      const pt = toImgCoords(ev);
      v4FocusDrag.x1 = pt.x;
      v4FocusDrag.y1 = pt.y;
      updateFocusOverlay(role);
    });
    cv.addEventListener("pointerup", () => {
      if (!v4FocusDrag || v4FocusDrag.role !== role) return;
      const x = Math.min(v4FocusDrag.x0, v4FocusDrag.x1);
      const y = Math.min(v4FocusDrag.y0, v4FocusDrag.y1);
      const w = Math.abs(v4FocusDrag.x1 - v4FocusDrag.x0);
      const h = Math.abs(v4FocusDrag.y1 - v4FocusDrag.y0);
      const mode = v4FocusDrawMode;
      v4FocusDrag = null;
      if (mode && w >= 20 && h >= 20) {
        v4FocusRois[role][mode] = { x: Math.round(x), y: Math.round(y), w: Math.round(w), h: Math.round(h) };
        v4FocusBest[role][mode] = Infinity;
        _saveFocusRois();
      }
      setFocusDrawMode(null);
      updateFocusOverlay(role);
    });
  }
}

const V4_ADVANCED_STORAGE_KEY = "pitrac_v4_advanced_mode";
const V4_TAB_STORAGE_KEY = "pitrac_v4_active_tab";
let v4AdvancedMode = false;
let v4ActiveTab = "session";
let v4PowerCountdownActive = false;

function _toggleHidden(el, hidden) {
  if (!el || !el.classList || typeof el.classList.toggle !== "function") return;
  el.classList.toggle("hidden", Boolean(hidden));
}

function _isElHidden(id) {
  const el = typeof document !== "undefined" ? document.getElementById(id) : null;
  return Boolean(el && el.classList && typeof el.classList.contains === "function" && el.classList.contains("hidden"));
}

function _updateV4PowerBarVisibility() {
  const bar = typeof document !== "undefined" ? document.getElementById("v4-power-bar") : null;
  _toggleHidden(bar, !(v4AdvancedMode || v4PowerCountdownActive));
}

function _updateV4PreviewToolbar() {
  if (typeof document === "undefined") return;
  const onCal = v4ActiveTab === "calibration";
  const onSession = v4ActiveTab === "session";
  _toggleHidden(document.getElementById("v4-preview-card"), !(onSession || onCal));
  _toggleHidden(document.getElementById("v4-preview-swap-wrap"), !onCal);
  _toggleHidden(document.getElementById("v4-preview-nir-wrap"), !onCal);
  _toggleHidden(document.getElementById("v4-preview-nir-detail-wrap"), !onCal);
  _toggleHidden(document.getElementById("v4-preview-exp-wrap"), !(onCal || v4AdvancedMode));
  _toggleHidden(document.getElementById("v4-preview-flash-wrap"), !v4AdvancedMode);
  _toggleHidden(document.getElementById("v4-preview-focus-bar"), !onCal);
  _toggleHidden(document.getElementById("v4-preview-align-bar"), !onCal);
}

function setV4AdvancedMode(enabled, persist = true) {
  v4AdvancedMode = Boolean(enabled);
  if (typeof document !== "undefined") {
    if (!v4AdvancedMode) {
      resetManualCapture();
      const flash = document.getElementById("v4-flash-confirm");
      if (flash) flash.checked = false;
    }
    const toggle = document.getElementById("v4-advanced-toggle");
    if (toggle) toggle.checked = v4AdvancedMode;
    if (typeof document.querySelectorAll === "function") {
      document.querySelectorAll(".v4-advanced-only").forEach((el) => {
        _toggleHidden(el, !v4AdvancedMode);
      });
    }
    _toggleHidden(document.getElementById("v4-tab-btn-bench"), !v4AdvancedMode);
    _renderExposureModeControls();
  }
  if (persist) {
    try {
      if (typeof localStorage !== "undefined") {
        localStorage.setItem(V4_ADVANCED_STORAGE_KEY, v4AdvancedMode ? "1" : "0");
      }
    } catch {
      /* ignore */
    }
  }
  _updateV4PowerBarVisibility();
  if (!v4AdvancedMode && v4ActiveTab === "bench") {
    setV4ActiveTab("session", persist);
    return;
  }
  _updateV4PreviewToolbar();
}

function onV4AdvancedToggle() {
  const toggle = typeof document !== "undefined" ? document.getElementById("v4-advanced-toggle") : null;
  setV4AdvancedMode(Boolean(toggle && toggle.checked), true);
}

function setV4ActiveTab(tab, persist = true) {
  let next = tab === "calibration" || tab === "bench" ? tab : "session";
  if (next === "bench" && !v4AdvancedMode) {
    next = "session";
  }
  if ((_guidedActive || _guidedStarting) && next !== "calibration") {
    stopGuidedSweep("TAB_SWITCH");
    next = "calibration";
  }
  const prevTab = v4ActiveTab;
  v4ActiveTab = next;
  if (typeof document !== "undefined") {
    for (const name of ["session", "calibration", "bench"]) {
      const btn = document.getElementById(`v4-tab-btn-${name}`);
      const panel = document.getElementById(`v4-panel-${name}`);
      const active = name === v4ActiveTab;
      if (btn) {
        if (btn.classList && typeof btn.classList.toggle === "function") {
          btn.classList.toggle("tab-active", active);
        }
        if (typeof btn.setAttribute === "function") {
          btn.setAttribute("aria-selected", active ? "true" : "false");
        }
      }
      _toggleHidden(panel, !active);
    }
    if (prevTab !== v4ActiveTab) {
      if (prevTab === "calibration") resetManualCapture();
      if (v4ActiveTab === "bench" && v4LiveActive) toggleAutoRefresh();
      for (const id of ["v4-bench-cal-confirm", "v4-flash-confirm", "guided-strobe-confirm"]) {
        const check = document.getElementById(id);
        if (check) check.checked = false;
      }
    }
  }
  _updateV4PreviewToolbar();
  if (v4ActiveTab !== "calibration" && v4FocusDrawMode) {
    setFocusDrawMode(null);
  }
  updateFocusOverlay("cam0");
  updateFocusOverlay("cam1");
  if (persist) {
    try {
      if (typeof localStorage !== "undefined") {
        localStorage.setItem(V4_TAB_STORAGE_KEY, v4ActiveTab);
      }
    } catch {
      /* ignore */
    }
    try {
      if (typeof window !== "undefined" && window.history && typeof window.history.replaceState === "function" && window.location) {
        const hash = `#${v4ActiveTab}`;
        if (window.location.hash !== hash) {
          window.history.replaceState(null, "", hash);
        }
      }
    } catch {
      /* ignore */
    }
  }
}

function _readV4TabFromHash() {
  try {
    const raw = (typeof window !== "undefined" && window.location && window.location.hash)
      ? window.location.hash.replace(/^#/, "").trim().toLowerCase()
      : "";
    if (raw === "session" || raw === "calibration" || raw === "bench") return raw;
  } catch {
    /* ignore */
  }
  return "";
}

function _initV4Workspace() {
  let savedAdv = false;
  let savedTab = "session";
  try {
    if (typeof localStorage !== "undefined") {
      savedAdv = localStorage.getItem(V4_ADVANCED_STORAGE_KEY) === "1";
      const storedTab = localStorage.getItem(V4_TAB_STORAGE_KEY);
      if (storedTab === "session" || storedTab === "calibration" || storedTab === "bench") {
        savedTab = storedTab;
      }
    }
  } catch {
    /* ignore */
  }
  const hashTab = _readV4TabFromHash();
  const initialTab = hashTab || savedTab;
  setV4AdvancedMode(savedAdv, false);
  setV4ActiveTab(initialTab, false);
}

if (typeof window !== "undefined" && typeof window.addEventListener === "function") {
  window.addEventListener("hashchange", () => {
    const h = _readV4TabFromHash();
    if (h) setV4ActiveTab(h, true);
  });
}

document.addEventListener("DOMContentLoaded", () => {
  updateExpLabel();
  _loadAlignGuidePrefs();
  _initV4Workspace();
  _initFocusCanvasInteraction();
  refreshBoardAll();
  setInterval(refreshBoardStatus, 4000);
  setInterval(pollPowerPolicy, 1000);
});
