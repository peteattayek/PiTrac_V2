/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 PiTrac contributors */
/* global AbortController */

let v4LiveTimer = null;
let v4CaptureInFlight = false;
let v4OtaImagesCache = [];
let v4OtaPreflightApproved = null;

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

async function refreshOperatorAuthStatus() {
  const { ok, data } = await fetchJson("/api/auth/status");
  const bar = document.getElementById("v4-auth-bar");
  if (!ok || !data) {
    updateOperatorAuthBadge("Auth: unknown", "badge-ghost");
    return;
  }
  if (!data.auth_required) {
    if (bar) bar.classList.add("hidden");
    return;
  }
  if (bar) bar.classList.remove("hidden");
  if (!data.configured) {
    updateOperatorAuthBadge("Auth: NOT CONFIGURED", "badge-error");
    return;
  }
  if (_v4GetToken()) {
    const v = await fetchJson("/api/auth/verify", { method: "POST" });
    if (v.status === 200 && v.data && v.data.ok) {
      updateOperatorAuthBadge("Operator: UNLOCKED", "badge-success");
      return;
    }
  }
  updateOperatorAuthBadge("Operator PIN required", "badge-warning");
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
  } else if (v.status === 503) {
    updateOperatorAuthBadge("Server token unset", "badge-error");
  } else {
    updateOperatorAuthBadge("Invalid PIN/token", "badge-error");
  }
}

function clearOperatorToken() {
  _v4SetToken("");
  updateOperatorAuthBadge("Operator PIN required", "badge-warning");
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
  if (method !== "GET" && method !== "HEAD") {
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
    } else if (r.status === 503 && parsed && parsed.error === "OPERATOR_AUTH_NOT_CONFIGURED") {
      updateOperatorAuthBadge("Server token unset", "badge-error");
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
    refreshOtaImages(),
    refreshV4SessionConfig(),
  ]);
}

const _refreshSeq = {
  boardStatus: 0,
  boardHist: 0,
  shutdownCheck: 0,
  camStatus: 0,
  raw12Status: 0,
  v4Session: 0,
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
  const mv = data.raw_status && data.raw_status.mv ? (data.raw_status.mv / 1000).toFixed(3) + " V" : "—";
  rail.textContent = `+5V: ${mv}`;

  const gates = data.gates || {};
  gDiag.textContent = gates.can_start_diagnostics ? "READY" : "BLOCKED";
  gDiag.className = "stat-value text-base " + (gates.can_start_diagnostics ? "text-success" : "text-warning");
  gLease.textContent = "Lease: " + (gates.busy_lease || "none");

  gArm.className = "stat-value text-base";
  gArm.textContent = `${gates.can_arm_dry ? "DRY OK" : "DRY GATED"} / ${gates.can_arm_live ? "LIVE OK" : "LIVE GATED"}`;
  if (data.shot_armed) {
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
  if (data.cam0 && c0Dev) {
    c0Dev.textContent = `(${data.cam0.module} · ${data.cam0.video})`;
  }
  if (data.cam1 && c1Dev) {
    c1Dev.textContent = `(${data.cam1.module} · ${data.cam1.video})`;
  }
}

function renderCamResult(role, info) {
  if (!info) return;
  const img = document.getElementById(`${role}-img`);
  const metrics = document.getElementById(`${role}-metrics`);
  const yoloEl = document.getElementById(`${role}-yolo`);
  if (info.image_url && img) {
    img.src = info.image_url;
  }
  if (metrics) {
    metrics.textContent = `mean ${Number(info.mean || 0).toFixed(1)} · max ${Number(info.max || 0).toFixed(0)} · sharp ${Number(info.sharpness || 0).toFixed(1)}`;
  }
  if (yoloEl) {
    const dets = info.detections || [];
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
  }
}

async function capturePreviewSnapshot() {
  if (v4CaptureInFlight) return;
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
      return;
    }
    renderCamResult("cam0", data.data.cam0);
    renderCamResult("cam1", data.data.cam1);
  } finally {
    v4CaptureInFlight = false;
    if (btn) btn.disabled = false;
  }
}

function toggleAutoRefresh() {
  const btn = document.getElementById("v4-live-btn");
  if (v4LiveTimer) {
    clearInterval(v4LiveTimer);
    v4LiveTimer = null;
    btn.className = "btn btn-sm btn-outline gap-1";
    btn.textContent = "Live Preview";
    return;
  }
  btn.className = "btn btn-sm btn-error gap-1";
  btn.textContent = "Stop Preview";
  capturePreviewSnapshot();
  v4LiveTimer = setInterval(() => {
    if (!v4CaptureInFlight) capturePreviewSnapshot();
  }, 900);
}

async function captureGuardedFlash() {
  const confirm = document.getElementById("v4-flash-confirm").checked;
  const out = document.getElementById("v4-flash-result");
  out.classList.remove("hidden");
  if (!confirm) {
    out.textContent = "Check the live 850 nm flash safety confirmation box first.";
    out.className = "text-xs font-mono text-warning";
    return;
  }
  const btn = document.getElementById("v4-flash-btn");
  btn.disabled = true;
  out.textContent = "Running guarded 3% staircase + single IR flash (auto-disarm guaranteed)…";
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
    badge.textContent = "Pairs: unknown";
    out.textContent = "RAW12 calibration unavailable: " + ((data && data.error) || "error");
    return;
  }
  badge.textContent = `Pairs ${data.paired_frames ?? data.cam0_frames} / ${data.target_frames}${data.has_world_pose ? " · World OK" : ""}`;
  const act = data.active_intrinsics || {};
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

async function captureRaw12Pair() {
  const btn = document.getElementById("raw12-cap-btn");
  const out = document.getElementById("raw12-output");
  btn.disabled = true;
  try {
    const exposure_us = Number(document.getElementById("v4-exp-slider").value);
    const { data } = await fetchJson("/api/v2/calibration/raw12/capture", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ exposure_us }),
    });
    if (!data || !data.ok) {
      out.textContent = "RAW12 capture failed: " + ((data && data.message) || JSON.stringify(data));
      return;
    }
    const c0 = data.data.cam0;
    const c1 = data.data.cam1;
    if (c0.image_url) document.getElementById("cam0-img").src = c0.image_url;
    if (c1.image_url) document.getElementById("cam1-img").src = c1.image_url;
    await refreshRaw12Status();
    out.textContent +=
      `\n\nCaptured pair #${data.data.frame_index}:\n` +
      `  CAM0: ${c0.bytes_used} B (stride ${c0.bytes_per_line}), 12-bit max ${c0.max12}, ChArUco corners=${c0.charuco ? c0.charuco.corners : 0}\n` +
      `  CAM1: ${c1.bytes_used} B (stride ${c1.bytes_per_line}), 12-bit max ${c1.max12}, ChArUco corners=${c1.charuco ? c1.charuco.corners : 0}`;
  } finally {
    btn.disabled = false;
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
    out.textContent = JSON.stringify(data, null, 2);
    await Promise.all([refreshRaw12Status(), refreshV4SessionConfig()]);
  } finally {
    btn.disabled = false;
  }
}

async function captureRaw12WorldPose() {
  const btn = document.getElementById("raw12-world-btn");
  const out = document.getElementById("raw12-output");
  if (btn) btn.disabled = true;
  try {
    const exposure_us = Number(document.getElementById("v4-exp-slider").value);
    const { data } = await fetchJson("/api/v2/calibration/raw12/capture-world", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ exposure_us }),
    });
    if (!data || !data.ok) {
      out.textContent = "World-pose capture failed: " + ((data && data.message) || JSON.stringify(data));
      return;
    }
    const c0 = data.data.cam0;
    const c1 = data.data.cam1;
    if (c0 && c0.image_url) document.getElementById("cam0-img").src = c0.image_url;
    if (c1 && c1.image_url) document.getElementById("cam1-img").src = c1.image_url;
    await refreshRaw12Status();
    out.textContent +=
      `\n\nCaptured World-Line Reference Pose:\n` +
      `  CAM0: ChArUco corners=${c0?.charuco?.corners ?? 0} (12-bit max ${c0?.max12 ?? "?"})\n` +
      `  CAM1: ChArUco corners=${c1?.charuco?.corners ?? 0} (12-bit max ${c1?.max12 ?? "?"})`;
  } finally {
    if (btn) btn.disabled = false;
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
    out.textContent = JSON.stringify(data, null, 2);
    await Promise.all([refreshRaw12Status(), refreshV4SessionConfig()]);
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function resetRaw12Session() {
  await fetchJson("/api/v2/calibration/raw12/reset", { method: "POST" });
  await refreshRaw12Status();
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
  const readyEl = document.getElementById("v4-sess-ready");
  const sheetEl = document.getElementById("v4-sess-sheet-x");
  const teeEl = document.getElementById("v4-sess-tee-side");
  const gainEl = document.getElementById("v4-sess-gain");
  if (modeEl) modeEl.value = s.mode || "standby";
  if (readyEl) readyEl.checked = Boolean(s.require_ready_ball);
  if (sheetEl) sheetEl.value = String(Number(s.sheet_x_boundary_px || 0));
  if (teeEl) teeEl.value = s.tee_side_is_left ? "left" : "right";
  if (gainEl) gainEl.value = String(Number(s.shot_analogue_gain || 4));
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
    const payload = {
      mode: document.getElementById("v4-sess-mode").value,
      require_ready_ball: document.getElementById("v4-sess-ready").checked,
      sheet_x_boundary_px: Number(document.getElementById("v4-sess-sheet-x").value) || 0,
      tee_side_is_left: document.getElementById("v4-sess-tee-side").value === "left",
      shot_analogue_gain: Number(document.getElementById("v4-sess-gain").value) || 4,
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
      msg.className = "text-xs font-mono text-success";
      const rstat = data.data?.restart_result?.status || "saved";
      msg.textContent = `Session saved: mode=${data.data.mode.toUpperCase()} ready_gate=${data.data.require_ready_ball} gain=${data.data.shot_analogue_gain} (${rstat})`;
    }
    await Promise.all([refreshV4SessionConfig(), refreshBoardStatus(), refreshCamStatus()]);
  } finally {
    if (btn) btn.disabled = false;
  }
}

async function controlPitracLm(action) {
  const startBtn = document.getElementById("v4-lm-start-btn");
  const stopBtn = document.getElementById("v4-lm-stop-btn");
  const msg = document.getElementById("v4-sess-msg");
  if (startBtn) startBtn.disabled = true;
  if (stopBtn) stopBtn.disabled = true;
  if (msg) {
    msg.classList.remove("hidden");
    msg.className = "text-xs font-mono text-info";
    msg.textContent = `${action === "stop" ? "Stopping" : "Starting"} pitrac-lm.service…`;
  }
  try {
    const { data } = await fetchJson(`/api/pitrac/${action}`, { method: "POST" });
    if (msg) {
      const ok = data && data.status && data.status !== "error";
      msg.className = "text-xs font-mono " + (ok ? "text-success" : "text-error");
      msg.textContent = (data && data.message) || JSON.stringify(data);
    }
    await Promise.all([refreshV4SessionConfig(), refreshBoardStatus(), refreshCamStatus()]);
  } finally {
    if (startBtn) startBtn.disabled = false;
    if (stopBtn) stopBtn.disabled = false;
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

async function runGuidedStrobeCal() {
  const confirm = document.getElementById("v4-cal-confirm").checked;
  const summary = document.getElementById("v4-cal-summary");
  const out = document.getElementById("v4-cal-output");
  const badge = document.getElementById("v4-cal-badge");
  const btn = document.getElementById("v4-cal-btn");
  if (!confirm) {
    summary.textContent = "Check the live 850 nm calibration safety box first.";
    summary.className = "text-xs font-mono text-warning";
    return;
  }
  const target_amps = Number(document.getElementById("v4-cal-amps").value) || 9.0;
  btn.disabled = true;
  if (badge) {
    badge.className = "badge badge-warning font-mono text-xs";
    badge.textContent = "LIVE CAL…";
  }
  summary.textContent = `Running 3% staircase + strobe cal ${target_amps.toFixed(1)} A (auto-disarm to DRY guaranteed)…`;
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

document.addEventListener("DOMContentLoaded", () => {
  updateExpLabel();
  refreshBoardAll();
  setInterval(refreshBoardStatus, 4000);
});
