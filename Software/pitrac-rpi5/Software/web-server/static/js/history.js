// Shot history page
/* global api, toast, confirmDialog, openSocket, formatNumber, formatSided */

const PAGE_SIZE = 50;

// Stems from the image filename defaults in configurations.json (gs_config.user_interface.kWebServer*)
const IMAGE_LABELS = {
    spin_ball_1_gray_image1: 'Spin, ball 1',
    spin_ball_2_gray_image1: 'Spin, ball 2',
    ball1_rotated_by_best_angles: 'Spin, best fit rotation',
    ball_exposure_candidates: 'Ball exposure candidates',
    log_cam2_last_strobed_img: 'Camera 2 strobed shot',
    log_ball_final_found_ball_img: 'Teed ball',
    log_cam1_search_area_img: 'Camera 1 search area',
};

const COLUMNS = [
    ['Speed (mph)', (s) => formatNumber(s.speed, 1)],
    ['Launch (°)', (s) => formatNumber(s.launch_angle, 1)],
    ['Side (°)', (s) => formatSided(s.side_angle, 1)],
    ['Back spin (rpm)', (s) => formatNumber(s.back_spin, 0)],
    ['Side spin (rpm)', (s) => formatSided(s.side_spin, 0)],
];

let sessions = [];
let hasMore = false;
let selectedId = null;
let shots = [];
let expandedId = null;
let shotsRequest = 0;
const shotDetails = new Map();

const byId = (id) => document.getElementById(id);

function el(tag, className = '', text = '') {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text) node.textContent = text;
    return node;
}

function sessionLabel(iso) {
    const d = new Date(iso);
    const time = d.toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' });
    const today = new Date();
    const days = Math.round((new Date(today).setHours(0, 0, 0, 0) - new Date(d).setHours(0, 0, 0, 0)) / 86400000);
    if (days === 0) return `Today, ${time}`;
    if (days === 1) return `Yesterday, ${time}`;
    const opts = { month: 'short', day: 'numeric' };
    if (d.getFullYear() !== today.getFullYear()) opts.year = 'numeric';
    return `${d.toLocaleDateString([], opts)}, ${time}`;
}

const shotCount = (n) => `${n} shot${n === 1 ? '' : 's'}`;

function formatMb(mb) {
    return mb >= 1024 ? `${(mb / 1024).toFixed(1)} GB` : `${mb} MB`;
}

async function loadStorageUsage() {
    const target = byId('storage-usage');
    try {
        const data = await api('/api/storage/usage');
        target.textContent = `Images use ${formatMb(data.used_mb)} of ${formatMb(data.cap_mb)}`;
    } catch (err) {
        console.error('Failed to load storage usage:', err);
        target.textContent = 'Storage usage unavailable';
    }
}

// -- Sessions --

async function loadSessions({ more = false } = {}) {
    const moreBtn = byId('sessions-more');
    if (more && moreBtn.disabled) return;
    const offset = more ? sessions.length : 0;
    const limit = more ? PAGE_SIZE : Math.max(PAGE_SIZE, sessions.length);
    let data;
    if (more) moreBtn.disabled = true;
    try {
        data = await api(`/api/sessions?limit=${limit}&offset=${offset}`);
    } catch (err) {
        toast(`Could not load sessions: ${err.message}`, 'error');
        return;
    } finally {
        if (more) moreBtn.disabled = false;
    }
    sessions = more ? sessions.concat(data.sessions) : data.sessions;
    hasMore = data.has_more;
    renderSessions();
    if (!sessions.some(s => s.id === selectedId)) await selectSession(sessions.length ? sessions[0].id : null);
}

function renderSessions() {
    byId('history-empty').classList.toggle('hidden', sessions.length > 0);
    byId('history-main').classList.toggle('hidden', sessions.length === 0);

    const list = byId('sessions-list');
    list.replaceChildren(...sessions.map(s => {
        const row = el('div', 'session-row flex items-center gap-1 rounded-box hover:bg-base-300');
        row.dataset.sessionId = s.id;
        const pick = el('button', 'session-pick flex-1 min-w-0 text-left px-3 py-2');
        pick.append(el('div', 'text-sm font-medium truncate', sessionLabel(s.started_at)),
            el('div', 'text-xs opacity-60', shotCount(s.shot_count)));
        const del = el('button', 'session-delete btn btn-ghost btn-sm btn-square text-base-content/40 hover:text-error focus-visible:text-error');
        del.setAttribute('aria-label', `Delete session from ${sessionLabel(s.started_at)}`);
        del.title = 'Delete session';
        del.innerHTML = '<i data-lucide="trash-2" class="icon-sm"></i>';
        row.append(pick, del);
        return row;
    }));
    byId('sessions-more-wrap').classList.toggle('hidden', !hasMore);

    const select = byId('sessions-select');
    select.replaceChildren(...sessions.map(s => {
        const opt = el('option', '', `${sessionLabel(s.started_at)} (${shotCount(s.shot_count)})`);
        opt.value = s.id;
        return opt;
    }));
    if (hasMore) {
        const more = el('option', '', 'Load more sessions...');
        more.value = 'more';
        select.append(more);
    }
    highlightSession();
    if (typeof lucide !== 'undefined') lucide.createIcons({ nodes: [list] });
}

function highlightSession() {
    document.querySelectorAll('.session-row').forEach(row => {
        const on = Number(row.dataset.sessionId) === selectedId;
        row.classList.toggle('bg-primary/10', on);
        row.querySelector('.session-pick').setAttribute('aria-current', on ? 'true' : 'false');
    });
    if (selectedId !== null) byId('sessions-select').value = String(selectedId);
}

async function selectSession(id) {
    if (id !== selectedId) {
        expandedId = null;
        shots = [];
    }
    selectedId = id;
    highlightSession();
    if (id === null) return;
    renderSessionHeader();
    await loadShots();
}

async function deleteSession(id) {
    const session = sessions.find(s => s.id === id);
    if (!session) return;
    const ok = await confirmDialog({
        title: 'Delete this session?',
        body: `This removes the session from ${sessionLabel(session.started_at)}, its ${shotCount(session.shot_count)} and their images. It can't be undone.`,
        confirmLabel: 'Delete',
        danger: true,
    });
    if (!ok) return;
    try {
        await api(`/api/sessions/${id}`, { method: 'DELETE' });
    } catch (err) {
        toast(`Could not delete the session: ${err.message}`, 'error');
        return;
    }
    sessions = sessions.filter(s => s.id !== id);
    renderSessions();
    if (selectedId === id) await selectSession(sessions.length ? sessions[0].id : null);
    loadStorageUsage();
}

// -- Shots --

function renderSessionHeader() {
    const session = sessions.find(s => s.id === selectedId);
    if (!session) return;
    byId('session-title').textContent = sessionLabel(session.started_at);
    const speeds = shots.map(s => s.speed).filter(v => v > 0);
    const average = speeds.length ? `${formatNumber(speeds.reduce((a, b) => a + b, 0) / speeds.length, 1)} mph` : '--';
    byId('session-summary').textContent = `${shotCount(shots.length || session.shot_count)} · Average ball speed ${average}`;
}

async function loadShots() {
    const request = ++shotsRequest;
    const id = selectedId;
    const wrap = byId('shots-wrap');
    wrap.classList.add('opacity-50');
    let rows;
    try {
        rows = await api(`/api/sessions/${id}/shots`);
    } catch (err) {
        if (request === shotsRequest) {
            wrap.classList.remove('opacity-50');
            toast(`Could not load shots: ${err.message}`, 'error');
        }
        return;
    }
    if (request !== shotsRequest) return;
    wrap.classList.remove('opacity-50');
    shots = rows;
    renderSessionHeader();
    renderShots();
}

function renderShots() {
    const wrap = byId('shots-wrap');
    const focusedId = document.activeElement?.closest?.('.shot-row')?.dataset.shotId;
    if (!shots.length) {
        wrap.replaceChildren(el('p', 'p-6 text-center text-sm opacity-60', 'No shots in this session.'));
        return;
    }
    const table = el('table', 'table table-sm tabular-nums');
    const head = el('tr');
    head.append(el('th', '', 'Time'), ...COLUMNS.map(([label]) => el('th', 'text-right whitespace-nowrap', label)));
    const thead = el('thead');
    thead.append(head);
    table.append(thead);
    const body = el('tbody');
    shots.forEach(shot => {
        const tr = el('tr', 'shot-row cursor-pointer hover:bg-base-300');
        tr.tabIndex = 0;
        tr.dataset.shotId = shot.id;
        tr.setAttribute('aria-expanded', 'false');
        const time = new Date(shot.created_at).toLocaleTimeString([], { hour: 'numeric', minute: '2-digit', second: '2-digit' });
        tr.append(el('td', 'whitespace-nowrap', time), ...COLUMNS.map(([, fmt]) => el('td', 'text-right whitespace-nowrap', fmt(shot))));
        body.append(tr);
    });
    table.append(body);
    wrap.replaceChildren(table);
    if (focusedId) wrap.querySelector(`.shot-row[data-shot-id="${focusedId}"]`)?.focus();
    if (expandedId !== null && shots.some(s => s.id === expandedId)) expandShot(expandedId);
    else expandedId = null;
}

function collapseShot() {
    const open = byId('shots-wrap').querySelector('.shot-detail');
    if (open) open.remove();
    byId('shots-wrap').querySelectorAll('.shot-row[aria-expanded="true"]').forEach(tr => {
        tr.setAttribute('aria-expanded', 'false');
        tr.classList.remove('bg-base-300');
    });
}

function fitDetail() {
    const inner = byId('shots-wrap').querySelector('.shot-detail-inner');
    if (inner) inner.style.width = `${byId('shots-wrap').clientWidth}px`;
}

async function expandShot(id) {
    collapseShot();
    expandedId = id;
    const tr = byId('shots-wrap').querySelector(`.shot-row[data-shot-id="${id}"]`);
    if (!tr) return;
    tr.setAttribute('aria-expanded', 'true');
    tr.classList.add('bg-base-300');

    const detail = el('tr', 'shot-detail');
    const td = el('td', 'p-0 bg-base-100');
    td.colSpan = COLUMNS.length + 1;
    const inner = el('div', 'shot-detail-inner sticky left-0 p-4 flex flex-col gap-3');
    const spinner = el('div', 'flex justify-center py-4');
    spinner.append(el('span', 'loading loading-spinner loading-sm text-primary'));
    inner.append(spinner);
    td.append(inner);
    detail.append(td);
    tr.after(detail);
    fitDetail();

    let shot = shotDetails.get(id);
    if (!shot) {
        try {
            shot = await api(`/api/shots/${id}`);
            shotDetails.set(id, shot);
        } catch (err) {
            if (expandedId === id) inner.replaceChildren(el('p', 'text-sm text-error', `Could not load this shot: ${err.message}`));
            return;
        }
    }
    if (expandedId !== id || !inner.isConnected) return;
    renderDetail(inner, shot);
}

const DUAL_CAM_IMAGE_RE = /(?:^|_)cam([01])(?:_(composite|bg|f(\d+)))?$/i;

function parseShotImageEntry(image) {
    const filePath = typeof image === 'string' ? image : String(image?.file_path || '');
    const kind = typeof image === 'string' ? '' : String(image?.kind || '');
    const baseName = filePath.split('/').pop() || '';
    const stem = baseName.replace(/\.[^.]+$/, '') || kind;
    const match = DUAL_CAM_IMAGE_RE.exec(stem) || DUAL_CAM_IMAGE_RE.exec(kind);
    if (!match) return null;
    const cam = `cam${match[1]}`;
    const rawSuffix = match[2] ? match[2].toLowerCase() : '';
    if (rawSuffix === 'composite') {
        return { cam, slotKey: 'composite', label: 'Composite', order: 1000001, image };
    }
    if (rawSuffix === 'bg') {
        return { cam, slotKey: 'bg', label: 'bg', order: 1000000, image };
    }
    if (match[3] !== undefined) {
        const frameIndex = parseInt(match[3], 10);
        return { cam, slotKey: `f${frameIndex}`, label: `f${frameIndex}`, frameIndex, order: frameIndex, image };
    }
    return { cam, slotKey: 'shot', label: 'Shot', order: 0, image };
}

function groupShotImages(images) {
    const list = Array.isArray(images) ? images : [];
    const slotMap = new Map();
    const otherImages = [];
    for (const image of list) {
        const parsed = parseShotImageEntry(image);
        if (!parsed) {
            otherImages.push(image);
            continue;
        }
        let slot = slotMap.get(parsed.slotKey);
        if (!slot) {
            slot = {
                key: parsed.slotKey,
                label: parsed.label,
                order: parsed.order,
                cam0: null,
                cam1: null,
            };
            slotMap.set(parsed.slotKey, slot);
        }
        if (parsed.cam === 'cam0' && !slot.cam0) slot.cam0 = parsed.image;
        else if (parsed.cam === 'cam1' && !slot.cam1) slot.cam1 = parsed.image;
        else otherImages.push(parsed.image);
    }
    const slots = Array.from(slotMap.values()).sort((a, b) => a.order - b.order);
    const ballSlots = slots.filter(s => s.key !== 'composite' && s.key !== 'bg');
    const compositeSlot = slots.find(s => s.key === 'composite') || null;
    const bgSlot = slots.find(s => s.key === 'bg') || null;
    return {
        isDualCamera: slots.length > 0,
        slots,
        ballSlots,
        compositeSlot,
        bgSlot,
        defaultSlotKey: ballSlots.length ? ballSlots[0].key : (slots.length ? slots[0].key : null),
        otherImages,
    };
}

function buildImageCard(image, heading, fallbackText = 'Image expired or not available') {
    const fig = el('figure', 'm-0 flex flex-col items-stretch gap-1 min-w-0');
    if (!image || !image.file_path) {
        const empty = el('div', 'rounded-box border border-base-300 bg-base-300/60 aspect-[8/7] flex items-center justify-center p-2 text-xs opacity-60 text-center', fallbackText);
        fig.append(empty, el('figcaption', 'text-xs opacity-70 truncate', heading));
        return fig;
    }
    const src = `/images/${encodeURI(image.file_path)}`;
    const link = el('a', 'block rounded-box border border-base-300 bg-black overflow-hidden aspect-[8/7]');
    link.href = src;
    link.target = '_blank';
    link.rel = 'noopener';
    link.setAttribute('aria-label', `Open ${heading} full size`);
    const img = el('img', 'w-full h-full object-contain');
    img.src = src;
    img.alt = heading;
    img.loading = 'lazy';
    img.addEventListener('error', () => link.replaceChildren(
        el('span', 'flex h-full items-center justify-center p-2 text-xs opacity-60 text-center', 'Image expired or not available')));
    link.append(img);
    fig.append(link, el('figcaption', 'text-xs opacity-70 truncate', heading));
    return fig;
}

function buildLegacyImageGrid(images) {
    const grid = el('div', 'grid grid-cols-2 sm:grid-cols-3 xl:grid-cols-4 gap-3');
    images.forEach(image => {
        const src = `/images/${encodeURI(image.file_path)}`;
        const label = IMAGE_LABELS[image.kind] || image.kind || image.file_path;
        const fig = el('figure', 'm-0 flex flex-col items-stretch gap-1 min-w-0');
        const link = el('a', 'block rounded-box border border-base-300 bg-base-300 overflow-hidden aspect-[4/3]');
        link.href = src;
        link.target = '_blank';
        link.rel = 'noopener';
        link.setAttribute('aria-label', `Open ${label} full size`);
        const img = el('img', 'w-full h-full object-contain');
        img.src = src;
        img.alt = label;
        img.loading = 'lazy';
        img.addEventListener('error', () => link.replaceChildren(
            el('span', 'flex h-full items-center justify-center p-2 text-xs opacity-60 text-center', 'Image expired or not available')));
        link.append(img);
        fig.append(link, el('figcaption', 'text-xs opacity-70 truncate', label));
        grid.append(fig);
    });
    return grid;
}

function renderDetail(inner, shot) {
    const captured = new Date(shot.created_at).toLocaleString([], { dateStyle: 'medium', timeStyle: 'medium' });
    inner.replaceChildren(el('p', 'text-sm opacity-60', `Captured ${captured}`));
    const images = shot.images || [];
    if (!images.length) {
        inner.append(el('p', 'text-sm opacity-60', 'Images expired or not available'));
        return;
    }

    const grouped = groupShotImages(images);
    if (!grouped.isDualCamera) {
        inner.append(buildLegacyImageGrid(grouped.otherImages));
        return;
    }

    const slots = grouped.slots;
    const ballSlots = grouped.ballSlots;
    const compositeSlot = grouped.compositeSlot;
    const bgSlot = grouped.bgSlot;

    // Default gallery shows ONLY individual ball-bearing fN frames side-by-side (excluding
    // overlapping composite and dark bg until explicitly toggled).
    let showAllFrames = true;
    let showComposite = false;
    let showBg = false;
    let activeKey = grouped.defaultSlotKey;

    const viewer = el('div', 'flex flex-col gap-3');
    const viewport = el('div', 'flex flex-col gap-3');
    let prevBtn = null;
    let nextBtn = null;
    let allBtn = null;
    let singleBtn = null;
    let compositeBtn = null;
    let bgBtn = null;
    const slotButtons = [];

    const getVisibleSlots = () => {
        const list = ballSlots.length ? [...ballSlots] : [...slots];
        if (ballSlots.length) {
            if (showComposite && compositeSlot) list.push(compositeSlot);
            if (showBg && bgSlot) list.push(bgSlot);
        }
        return list;
    };

    const renderDualPair = (slot) => {
        const pair = el('div', 'grid grid-cols-1 md:grid-cols-2 gap-3');
        pair.dataset.slotKey = slot.key;
        pair.append(
            buildImageCard(slot.cam0, `Cam 0 · ${slot.label}`, `No Cam 0 image (${slot.label})`),
            buildImageCard(slot.cam1, `Cam 1 · ${slot.label}`, `No Cam 1 image (${slot.label})`),
        );
        return pair;
    };

    const syncView = () => {
        const visible = getVisibleSlots();
        let activeIdx = visible.findIndex(s => s.key === activeKey);
        if (activeIdx < 0) {
            activeIdx = 0;
            activeKey = visible.length ? visible[0].key : null;
        }
        slotButtons.forEach((btn) => {
            const active = !showAllFrames && btn.dataset.slotKey === activeKey;
            btn.className = active
                ? 'btn btn-xs btn-primary font-mono'
                : 'btn btn-xs btn-outline font-mono';
            btn.setAttribute('aria-pressed', active ? 'true' : 'false');
        });
        if (prevBtn) prevBtn.disabled = showAllFrames || activeIdx <= 0;
        if (nextBtn) nextBtn.disabled = showAllFrames || activeIdx >= visible.length - 1;
        if (allBtn) {
            allBtn.className = showAllFrames
                ? 'btn btn-xs btn-primary'
                : 'btn btn-xs btn-ghost';
            allBtn.setAttribute('aria-pressed', showAllFrames ? 'true' : 'false');
        }
        if (singleBtn) {
            singleBtn.className = !showAllFrames
                ? 'btn btn-xs btn-primary'
                : 'btn btn-xs btn-ghost';
            singleBtn.setAttribute('aria-pressed', !showAllFrames ? 'true' : 'false');
        }
        if (compositeBtn) {
            compositeBtn.className = showComposite
                ? 'btn btn-xs btn-secondary'
                : 'btn btn-xs btn-ghost';
            compositeBtn.setAttribute('aria-pressed', showComposite ? 'true' : 'false');
        }
        if (bgBtn) {
            bgBtn.className = showBg
                ? 'btn btn-xs btn-secondary'
                : 'btn btn-xs btn-ghost';
            bgBtn.setAttribute('aria-pressed', showBg ? 'true' : 'false');
        }
        if (showAllFrames) {
            if (visible.length === 1 && visible[0].key === 'shot') {
                viewport.replaceChildren(renderDualPair(visible[0]));
            } else {
                const stack = el('div', 'flex flex-col gap-4');
                visible.forEach(slot => {
                    const section = el('div', 'flex flex-col gap-1.5');
                    section.append(
                        el('div', 'text-xs font-semibold uppercase tracking-wide opacity-70 font-mono', slot.label),
                        renderDualPair(slot),
                    );
                    stack.append(section);
                });
                viewport.replaceChildren(stack);
            }
        } else if (visible.length) {
            viewport.replaceChildren(renderDualPair(visible[activeIdx]));
        }
    };

    if (slots.length > 1) {
        const bar = el('div', 'flex flex-wrap items-center gap-1.5 bg-base-200 rounded-box p-2 border border-base-300');

        allBtn = el('button', 'btn btn-xs btn-primary', 'Ball Frames (All)');
        allBtn.type = 'button';
        allBtn.dataset.role = 'frame-all-toggle';
        allBtn.addEventListener('click', () => {
            showAllFrames = true;
            syncView();
        });
        bar.append(allBtn);

        singleBtn = el('button', 'btn btn-xs btn-ghost', 'Single Frame');
        singleBtn.type = 'button';
        singleBtn.dataset.role = 'frame-single-toggle';
        singleBtn.addEventListener('click', () => {
            showAllFrames = false;
            syncView();
        });
        bar.append(singleBtn);

        prevBtn = el('button', 'btn btn-xs btn-outline', '←');
        prevBtn.type = 'button';
        prevBtn.dataset.role = 'frame-prev';
        prevBtn.setAttribute('aria-label', 'Previous frame');
        prevBtn.addEventListener('click', () => {
            if (showAllFrames) return;
            const visible = getVisibleSlots();
            const idx = visible.findIndex(s => s.key === activeKey);
            if (idx > 0) {
                activeKey = visible[idx - 1].key;
                syncView();
            }
        });

        nextBtn = el('button', 'btn btn-xs btn-outline', '→');
        nextBtn.type = 'button';
        nextBtn.dataset.role = 'frame-next';
        nextBtn.setAttribute('aria-label', 'Next frame');
        nextBtn.addEventListener('click', () => {
            if (showAllFrames) return;
            const visible = getVisibleSlots();
            const idx = visible.findIndex(s => s.key === activeKey);
            if (idx >= 0 && idx < visible.length - 1) {
                activeKey = visible[idx + 1].key;
                syncView();
            }
        });

        bar.append(prevBtn);
        const pillSlots = ballSlots.length ? ballSlots : slots;
        pillSlots.forEach((slot) => {
            const btn = el('button', 'btn btn-xs btn-outline font-mono', slot.label);
            btn.type = 'button';
            btn.dataset.slotKey = slot.key;
            btn.addEventListener('click', () => {
                showAllFrames = false;
                activeKey = slot.key;
                syncView();
            });
            slotButtons.push(btn);
            bar.append(btn);
        });
        bar.append(nextBtn);

        if (compositeSlot && ballSlots.length) {
            compositeBtn = el('button', 'btn btn-xs btn-ghost ml-auto', 'Show Composite');
            compositeBtn.type = 'button';
            compositeBtn.dataset.role = 'toggle-composite';
            compositeBtn.addEventListener('click', () => {
                showComposite = !showComposite;
                if (!showAllFrames) {
                    if (showComposite) activeKey = 'composite';
                    else if (activeKey === 'composite') activeKey = grouped.defaultSlotKey;
                }
                syncView();
            });
            bar.append(compositeBtn);
        }

        if (bgSlot && ballSlots.length) {
            bgBtn = el('button', compositeBtn ? 'btn btn-xs btn-ghost' : 'btn btn-xs btn-ghost ml-auto', 'Show BG');
            bgBtn.type = 'button';
            bgBtn.dataset.role = 'toggle-bg';
            bgBtn.addEventListener('click', () => {
                showBg = !showBg;
                if (!showAllFrames) {
                    if (showBg) activeKey = 'bg';
                    else if (activeKey === 'bg') activeKey = grouped.defaultSlotKey;
                }
                syncView();
            });
            bar.append(bgBtn);
        }

        viewer.append(bar);

        viewer.tabIndex = 0;
        viewer.addEventListener('keydown', (e) => {
            if (showAllFrames) return;
            const visible = getVisibleSlots();
            const idx = visible.findIndex(s => s.key === activeKey);
            if (e.key === 'ArrowLeft' && idx > 0) {
                e.preventDefault();
                activeKey = visible[idx - 1].key;
                syncView();
            } else if (e.key === 'ArrowRight' && idx >= 0 && idx < visible.length - 1) {
                e.preventDefault();
                activeKey = visible[idx + 1].key;
                syncView();
            }
        });
    }

    syncView();
    viewer.append(viewport);
    inner.append(viewer);

    if (grouped.otherImages.length) {
        inner.append(buildLegacyImageGrid(grouped.otherImages));
    }
}

function toggleShot(tr) {
    const id = Number(tr.dataset.shotId);
    if (expandedId === id) {
        collapseShot();
        expandedId = null;
    } else {
        expandShot(id);
    }
}

// -- Init --

function initHistoryPage() {
    byId('sessions-list').addEventListener('click', (e) => {
        const row = e.target.closest('.session-row');
        if (!row) return;
        const id = Number(row.dataset.sessionId);
        if (e.target.closest('.session-delete')) deleteSession(id);
        else if (e.target.closest('.session-pick')) selectSession(id);
    });

    byId('sessions-more').addEventListener('click', () => loadSessions({ more: true }));

    byId('sessions-select').addEventListener('change', (e) => {
        if (e.target.value === 'more') {
            e.target.value = String(selectedId);
            loadSessions({ more: true });
        } else {
            selectSession(Number(e.target.value));
        }
    });

    byId('session-delete-phone').addEventListener('click', () => {
        if (selectedId !== null) deleteSession(selectedId);
    });

    byId('shots-wrap').addEventListener('click', (e) => {
        const tr = e.target.closest('.shot-row');
        if (tr) toggleShot(tr);
    });

    byId('shots-wrap').addEventListener('keydown', (e) => {
        const tr = e.target.closest('.shot-row');
        if (tr && (e.key === 'Enter' || e.key === ' ')) {
            e.preventDefault();
            toggleShot(tr);
        }
    });

    window.addEventListener('resize', fitDetail);

    openSocket('/ws', (msg) => {
        if (msg.result_type !== 'Hit' || msg.type) return;
        const before = selectedId;
        loadSessions().then(() => {
            if (before !== null && selectedId === before) loadShots();
        });
        loadStorageUsage();
    });

    loadStorageUsage();
    loadSessions();
}

if (typeof document !== 'undefined' && byId('sessions-list')) {
    initHistoryPage();
}
