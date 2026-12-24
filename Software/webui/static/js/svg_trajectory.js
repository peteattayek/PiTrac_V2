// SPDX-FileCopyrightText: 2026 PiTrac contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
/**
 * Pure-JS inline SVG side-view (carry vs apex) and top-down (carry vs offline) trajectory renderer.
 */
(function (root) {
  "use strict";

  function esc(str) {
    return String(str)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function renderSideViewSvg(flight) {
    if (!flight) return "Flight unavailable";
    const W = 420;
    const H = 150;
    const padL = 36;
    const padR = 16;
    const padT = 18;
    const padB = 26;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;

    const pts = (flight && Array.isArray(flight.points) && flight.points.length > 0)
      ? flight.points
      : [{ x_yd: 0, y_yd: 0, z_ft: 0 }];

    const maxX = Math.max(20, Math.ceil(Math.max(...pts.map((p) => p.x_yd), flight?.carry_yd || 0) * 1.1 / 10) * 10);
    const maxZ = Math.max(15, Math.ceil(Math.max(...pts.map((p) => p.z_ft), flight?.apex_ft || 0) * 1.2 / 10) * 10);

    const sx = (x) => padL + (Math.max(0, x) / maxX) * plotW;
    const sz = (z) => padT + plotH - (Math.max(0, z) / maxZ) * plotH;

    const pathD = pts
      .map((p, idx) => `${idx === 0 ? "M" : "L"}${sx(p.x_yd).toFixed(1)},${sz(p.z_ft).toFixed(1)}`)
      .join(" ");

    const endPt = pts[pts.length - 1];
    const apexPt = pts.reduce((best, p) => (p.z_ft > best.z_ft ? p : best), pts[0]);

    const gridLines = [0.25, 0.5, 0.75, 1.0]
      .map((f) => {
        const gx = sx(maxX * f).toFixed(1);
        const label = Math.round(maxX * f);
        return `<line x1="${gx}" y1="${padT}" x2="${gx}" y2="${padT + plotH}" class="traj-grid"/>` +
          `<text x="${gx}" y="${H - 7}" text-anchor="middle" class="traj-axis">${label}y</text>`;
      })
      .join("");

    const zLines = [0.5, 1.0]
      .map((f) => {
        const gz = sz(maxZ * f).toFixed(1);
        const label = Math.round(maxZ * f);
        return `<line x1="${padL}" y1="${gz}" x2="${W - padR}" y2="${gz}" class="traj-grid"/>` +
          `<text x="${padL - 5}" y="${Number(gz) + 3}" text-anchor="end" class="traj-axis">${label}ft</text>`;
      })
      .join("");

    const apexMarker = apexPt.z_ft > 0.5
      ? `<circle cx="${sx(apexPt.x_yd).toFixed(1)}" cy="${sz(apexPt.z_ft).toFixed(1)}" r="3.5" class="traj-apex"/>` +
        `<text x="${sx(apexPt.x_yd).toFixed(1)}" y="${Math.max(12, sz(apexPt.z_ft) - 6).toFixed(1)}" text-anchor="middle" class="traj-label">Apex ${esc(flight.apex_ft)} ft</text>`
      : "";

    return (
      `<svg viewBox="0 0 ${W} ${H}" class="traj-svg" role="img" aria-label="Side-view trajectory">` +
      `${gridLines}${zLines}` +
      `<line x1="${padL}" y1="${padT + plotH}" x2="${W - padR}" y2="${padT + plotH}" class="traj-baseline"/>` +
      `<path d="${pathD}" fill="none" class="traj-line"/>` +
      `${apexMarker}` +
      `<circle cx="${sx(endPt.x_yd).toFixed(1)}" cy="${sz(endPt.z_ft).toFixed(1)}" r="4" class="traj-end"/>` +
      `<text x="${padL + 4}" y="${padT - 5}" class="traj-title">SIDE VIEW (yd / ft)</text>` +
      `</svg>`
    );
  }

  function renderTopDownSvg(flight) {
    if (!flight) return "";
    const W = 420;
    const H = 130;
    const padL = 36;
    const padR = 16;
    const padT = 18;
    const padB = 24;
    const plotW = W - padL - padR;
    const plotH = H - padT - padB;

    const pts = (flight && Array.isArray(flight.points) && flight.points.length > 0)
      ? flight.points
      : [{ x_yd: 0, y_yd: 0, z_ft: 0 }];

    const maxX = Math.max(20, Math.ceil(Math.max(...pts.map((p) => p.x_yd), flight?.carry_yd || 0) * 1.1 / 10) * 10);
    const maxAbsY = Math.max(15, Math.ceil(Math.max(...pts.map((p) => Math.abs(p.y_yd)), Math.abs(flight?.offline_yd || 0)) * 1.35 / 5) * 5);

    const sx = (x) => padL + (Math.max(0, x) / maxX) * plotW;
    // Top of chart is LEFT (-y), bottom is RIGHT (+y), matching golfer's view downrange left-to-right.
    const sy = (y) => padT + plotH * 0.5 + (y / maxAbsY) * (plotH * 0.48);
    const midY = (padT + plotH * 0.5).toFixed(1);

    const pathD = pts
      .map((p, idx) => `${idx === 0 ? "M" : "L"}${sx(p.x_yd).toFixed(1)},${sy(p.y_yd).toFixed(1)}`)
      .join(" ");

    const endPt = pts[pts.length - 1];
    const gridLines = [0.25, 0.5, 0.75, 1.0]
      .map((f) => {
        const gx = sx(maxX * f).toFixed(1);
        const label = Math.round(maxX * f);
        return `<line x1="${gx}" y1="${padT}" x2="${gx}" y2="${padT + plotH}" class="traj-grid"/>` +
          `<text x="${gx}" y="${H - 6}" text-anchor="middle" class="traj-axis">${label}y</text>`;
      })
      .join("");

    const offVal = flight ? Number(flight.offline_yd || 0) : 0;
    const offStr = Math.abs(offVal) < 0.05 ? "0.0y" : `${Math.abs(offVal).toFixed(1)}y ${offVal > 0 ? "R" : "L"}`;

    return (
      `<svg viewBox="0 0 ${W} ${H}" class="traj-svg" role="img" aria-label="Top-down dispersion">` +
      `${gridLines}` +
      `<line x1="${padL}" y1="${midY}" x2="${W - padR}" y2="${midY}" class="traj-targetline"/>` +
      `<text x="${padL - 5}" y="${padT + 8}" text-anchor="end" class="traj-axis">${maxAbsY}L</text>` +
      `<text x="${padL - 5}" y="${padT + plotH}" text-anchor="end" class="traj-axis">${maxAbsY}R</text>` +
      `<path d="${pathD}" fill="none" class="traj-line"/>` +
      `<circle cx="${sx(endPt.x_yd).toFixed(1)}" cy="${sy(endPt.y_yd).toFixed(1)}" r="4" class="traj-end"/>` +
      `<text x="${padL + 4}" y="${padT - 5}" class="traj-title">TOP-DOWN DISPERSION (${esc(offStr)})</text>` +
      `</svg>`
    );
  }

  root.PiTracTrajectorySvg = {
    renderSideViewSvg,
    renderTopDownSvg,
  };
})(typeof globalThis !== "undefined" ? globalThis : this);
