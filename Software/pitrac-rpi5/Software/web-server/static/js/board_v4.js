/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 PiTrac contributors */

let v4LiveTimer = null;
let v4CaptureInFlight = false;

function updateExpLabel() {
  const slider = document.getElementById("v4-exp-slider");
  const label = document.getElementById("v4-exp-label");
  if (!slider || !label) return;
  const us = Number(slider.value);
  label.textContent = (us / 1000).toFixed(0) + " ms";
}

async function fetchJson(url, opts) {
  const r = await fetch(url, opts);
  const text = await r.text();
  try {
    return { status: r.status, data: JSON.parse(text) };
  } catch {
    return { status: r.status, data: { error: text } };
  }
}

async function refreshBoardAll() {
  await Promise.all([
    refreshBoardStatus(),
    refreshBoardHist(),
    refreshShutdownCheck(),
    refreshCamStatus(),
    refreshRaw12Status(),
  ]);
}

async function refreshBoardStatus() {
  const { data } = await fetchJson("/api/v2/board/status");
  const conn = document.getElementById("v4-conn-badge");
  const fw = document.getElementById("v4-fw-badge");
  const rail = document.getElementById("v4-rail-badge");
  const gDiag = document.getElementById("gate-diag");
  const gLease = document.getElementById("gate-lease");
  const gArm = document.getElementById("gate-arm");
  const gCaps = document.getElementById("gate-caps");

  if (!data || !data.reachable) {
    conn.className = "badge badge-error";
    conn.textContent = "Board Unreachable";
    gDiag.textContent = "OFFLINE";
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

  gArm.textContent = `${gates.can_arm_dry ? "DRY OK" : "DRY GATED"} / ${gates.can_arm_live ? "LIVE OK" : "LIVE GATED"}`;
  gCaps.textContent = caps.binary_shot_report ? "WP6 shot report active" : "Pre-WP0..WP6 (1.23 dry/cal tier)";
}

async function refreshBoardHist() {
  const { data } = await fetchJson("/api/v2/board/hist");
  const sum = document.getElementById("v4-hist-summary");
  const det = document.getElementById("v4-hist-detail");
  if (!data || !data.ok || !data.data) {
    sum.textContent = "—";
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
  const { data } = await fetchJson("/api/v2/board/shutdown-check");
  const v = document.getElementById("v4-shutdown-verdict");
  const raw = document.getElementById("v4-shutdown-raw");
  if (!data || !data.ok || !data.data) {
    v.textContent = "ERROR";
    return;
  }
  const d = data.data;
  v.textContent = d.verdict || "UNKNOWN";
  v.className = "stat-value text-base " + (d.verdict === "NOT_SAFE" ? "text-info" : "text-warning");
  raw.textContent = d.raw || "";
  raw.title = d.raw || "";
}

async function refreshCamStatus() {
  const { data } = await fetchJson("/api/v2/cameras/status");
  const line = document.getElementById("v4-cam-status-line");
  if (!data || !data.reachable) {
    line.textContent = "pitrac-camd offline: " + ((data && data.error) || "unavailable");
    return;
  }
  if (!data.discovered) {
    line.textContent = "Mira220 discovery issue: " + (data.error || "not found");
    return;
  }
  line.textContent = `pitrac-camd online · lock: ${data.lock_busy ? "BUSY (pitrac-lm active)" : "FREE"} · YOLO26: ${data.yolo_ready ? "WARM (736×544)" : "unavailable"}`;
  if (data.cam0) {
    document.getElementById("cam0-dev").textContent = `(${data.cam0.module} · ${data.cam0.video})`;
  }
  if (data.cam1) {
    document.getElementById("cam1-dev").textContent = `(${data.cam1.module} · ${data.cam1.video})`;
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
    if (!data || !data.ok) {
      out.textContent = `Flash aborted safely (Board 5 returned to DRY): ${(data && data.message) || JSON.stringify(data)}`;
      out.className = "text-xs font-mono text-error";
      return;
    }
    renderCamResult("cam0", data.data.cam0);
    renderCamResult("cam1", data.data.cam1);
    const f = data.data.flash || {};
    out.textContent = `Flash OK (disarmed to DRY): gate ${f.gate_percent}% · ${f.pulse_us} µs · measured ${f.measured_amps ?? "?"} A`;
    out.className = "text-xs font-mono text-success";
    refreshBoardStatus();
  } finally {
    btn.disabled = false;
  }
}

async function refreshRaw12Status() {
  const { data } = await fetchJson("/api/v2/calibration/raw12/status");
  const badge = document.getElementById("raw12-count-badge");
  const out = document.getElementById("raw12-output");
  if (!data || data.error) {
    out.textContent = "RAW12 calibration unavailable: " + ((data && data.error) || "error");
    return;
  }
  badge.textContent = `CAM0 ${data.cam0_frames} · CAM1 ${data.cam1_frames} / ${data.target_frames}`;
  const act = data.active_intrinsics || {};
  const lines = [
    `Session dir: ${data.session_dir}`,
    `Frames: CAM0=${data.cam0_frames}, CAM1=${data.cam1_frames} (min ${data.min_frames || 11}, target ${data.target_frames})`,
    `Ready to solve: ${data.ready_to_solve ? "YES" : "NO (capture more diverse ChArUco poses)"}`,
    `Active CAM0 intrinsics: ${act.cam0 ? `${act.cam0.status} (holdout RMS ${Number(act.cam0.holdout_rms_px || 0).toFixed(3)} px)` : "uncalibrated"}`,
    `Active CAM1 intrinsics: ${act.cam1 ? `${act.cam1.status} (holdout RMS ${Number(act.cam1.holdout_rms_px || 0).toFixed(3)} px)` : "uncalibrated"}`,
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
  } finally {
    btn.disabled = false;
  }
}

async function resetRaw12Session() {
  await fetchJson("/api/v2/calibration/raw12/reset", { method: "POST" });
  await refreshRaw12Status();
}

async function runSafeDiag(command) {
  const out = document.getElementById("v4-diag-output");
  out.textContent = `$ ${command}\nRunning via pitrac-boardd…`;
  const { data } = await fetchJson("/api/v2/board/supervised-cal", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ command, intent: "web_cockpit_diag" }),
  });
  if (!data || !data.ok) {
    out.textContent = `$ ${command}\nERROR: ${(data && data.message) || JSON.stringify(data)}`;
    return;
  }
  out.textContent = `$ ${command}  [ticket ${data.data.ident || "?"} rc=${data.data.status}]\n\n${data.data.output || ""}`;
  refreshBoardStatus();
}

async function reconcileBoard() {
  await fetchJson("/api/v2/board/reconcile", { method: "POST" });
  await refreshBoardAll();
}

document.addEventListener("DOMContentLoaded", () => {
  updateExpLabel();
  refreshBoardAll();
  setInterval(refreshBoardStatus, 4000);
});
