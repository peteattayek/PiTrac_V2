// SPDX-FileCopyrightText: 2026 PiTrac contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
(function () {
  "use strict";

  const R6_KEY = "pitrac_webui_r6_outdoor";
  let loadedShots = [];
  let activeDetailShot = null;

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

  function fmt(val, digits) {
    if (val === null || val === undefined || val === "") return "—";
    const n = Number(val);
    return Number.isFinite(n) ? n.toFixed(digits) : "—";
  }

  function fmtInt(val) {
    if (val === null || val === undefined || val === "") return "—";
    const n = Number(val);
    return Number.isFinite(n) ? Math.round(n).toLocaleString("en-US") : "—";
  }

  function populateSelect(sel, options, placeholder) {
    const prev = sel.value;
    sel.innerHTML = "";
    const def = document.createElement("option");
    def.value = "";
    def.textContent = placeholder;
    sel.appendChild(def);
    for (const opt of options) {
      const o = document.createElement("option");
      o.value = String(opt.value);
      o.textContent = opt.label;
      sel.appendChild(o);
    }
    sel.value = prev;
  }

  function buildFilterQuery() {
    const params = new URLSearchParams();
    const sid = $("f-session")?.value || "";
    const tag = $("f-dataset")?.value || "";
    const club = $("f-club")?.value || "";
    params.set("session_id", sid);
    params.set("dataset_tag", tag);
    params.set("club", club);
    return params;
  }

  function updateCsvHref() {
    const link = $("btn-export-csv");
    if (link) {
      const params = buildFilterQuery();
      params.set("search", $("f-search").value);
      link.href = `/api/export/csv?${params.toString()}`;
    }
  }

  function renderTable() {
    const tbody = $("shots-tbody");
    if (!tbody) return;
    const search = ($("f-search")?.value || "").trim().toLowerCase();

    const rows = loadedShots.filter((sh) => {
      if (!search) return true;
      const hay = [
        sh.club,
        sh.note,
        sh.spin_source,
        sh.detector,
        sh.dataset_tag,
        sh.event_key,
        sh.shot_id,
      ]
        .filter((x) => x !== null && x !== undefined)
        .join(" ")
        .toLowerCase();
      return hay.includes(search);
    });

    tbody.innerHTML = "";
    if (rows.length === 0) {
      const tr = document.createElement("tr");
      const td = document.createElement("td");
      td.colSpan = 13;
      td.style.textAlign = "center";
      td.style.color = "var(--muted)";
      td.textContent = "No matching shots found";
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    for (const sh of rows) {
      const flight = window.PiTracBallistics.computeShotFlight(sh);
      const carry = sh.carry_yd != null ? sh.carry_yd : flight?.carry_yd;
      const tr = document.createElement("tr");
      const ts = sh.created_at ? new Date(sh.created_at).toLocaleString() : "—";

      const cells = [
        ts,
        sh.club || "—",
        fmt(sh.speed_mph, 1),
        fmt(carry, 1),
        fmt(sh.vla_deg, 1),
        fmt(sh.hla_deg, 1),
        fmtInt(sh.back_spin),
        fmtInt(sh.side_spin),
        fmtInt(sh.total_spin),
        sh.spin_source || "—",
        sh.detector || "—",
        fmt(sh.e2e_ms, 1),
        sh.note || "",
      ];

      cells.forEach((val, idx) => {
        const td = document.createElement("td");
        if (idx === cells.length - 1) td.className = "note-cell";
        td.textContent = val;
        tr.appendChild(td);
      });

      tr.addEventListener("click", () => openDetailModal(sh));
      tbody.appendChild(tr);
    }
  }

  function setImg(imgId, phId, url) {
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

  function openDetailModal(sh) {
    activeDetailShot = sh;
    $("detail-title").textContent = `Shot #${sh.shot_id ?? "—"} · ${fmt(sh.speed_mph, 1)} mph`;
    $("detail-subtitle").textContent = `${sh.event_key || "no-event-key"} · ${sh.dataset_tag || "no-dataset"} · ${sh.spin_source || "—"}`;

    const flight = window.PiTracBallistics.computeShotFlight(sh);
    if (window.PiTracTrajectorySvg) {
      $("detail-svg-side").innerHTML = window.PiTracTrajectorySvg.renderSideViewSvg(flight);
      $("detail-svg-top").innerHTML = window.PiTracTrajectorySvg.renderTopDownSvg(flight);
    }

    setImg("detail-cam0", "detail-ph0", sh.cam0_image_url);
    setImg("detail-cam1", "detail-ph1", sh.cam1_image_url);

    const setVal = (id, v) => {
      const el = $(id);
      if (el) el.value = v === null || v === undefined ? "" : String(v);
    };
    setVal("da-club", sh.club || "");
    setVal("da-note", sh.note || "");
    setVal("da-ref-speed", sh.ref_speed_mph);
    setVal("da-ref-vla", sh.ref_vla_deg);
    setVal("da-ref-hla", sh.ref_hla_deg);
    setVal("da-ref-back", sh.ref_back_spin);
    setVal("da-ref-side", sh.ref_side_spin);
    setVal("da-ref-carry", sh.ref_carry_yd);

    const modal = $("detail-modal");
    if (modal && typeof modal.showModal === "function") {
      modal.showModal();
    }
  }

  async function fetchShots() {
    updateCsvHref();
    const params = buildFilterQuery();
    params.set("limit", "250");
    try {
      const resp = await fetch(`/api/shots?${params.toString()}`);
      if (!resp.ok) {
        showToast(`Failed loading history (${resp.status})`);
        return;
      }
      const data = await resp.json();
      loadedShots = Array.isArray(data.shots) ? data.shots : [];
      populateSelect(
        $("f-session"),
        (data.sessions || []).map((s) => ({ value: s.id, label: `${s.label} (${s.shot_count})` })),
        "All sessions"
      );
      populateSelect(
        $("f-dataset"),
        (data.dataset_tags || []).map((t) => ({ value: t, label: t })),
        "All datasets"
      );
      populateSelect(
        $("f-club"),
        (data.clubs || []).map((c) => ({ value: c, label: c })),
        "All clubs"
      );
      renderTable();
    } catch (err) {
      showToast(`Network error: ${err.message}`);
    }
  }

  document.addEventListener("DOMContentLoaded", () => {
    updateBenchLink();
    if ("serviceWorker" in navigator) {
      navigator.serviceWorker.register("/sw.js").catch(() => {});
    }
    initR6Mode();

    $("f-session")?.addEventListener("change", fetchShots);
    $("f-dataset")?.addEventListener("change", fetchShots);
    $("f-club")?.addEventListener("change", fetchShots);
    $("f-search")?.addEventListener("input", () => {
      updateCsvHref();
      renderTable();
    });

    $("btn-detail-close")?.addEventListener("click", () => $("detail-modal")?.close());

    $("detail-annot-form")?.addEventListener("submit", async (e) => {
      e.preventDefault();
      if (!activeDetailShot) return;
      const key =
        activeDetailShot.annotation_key ||
        activeDetailShot.event_key ||
        String(activeDetailShot.shot_id || "");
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
          showToast(data.message || data.error || "Save failed");
          return;
        }
        showToast("Annotation saved");
        $("detail-modal")?.close();
        await fetchShots();
      } catch (err) {
        showToast(`Save failed: ${err.message}`);
      }
    });

    fetchShots();
  });
})();
