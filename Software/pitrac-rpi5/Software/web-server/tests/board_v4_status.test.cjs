// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 PiTrac contributors
const test = require('node:test');
const assert = require('node:assert/strict');
const vm = require('node:vm');
const fs = require('node:fs');
const path = require('node:path');

test('LIVE once never auto-confirms, and a stale observation cannot authorize a shot', async () => {
    const elements = {};
    const ctx = vm.createContext({document: {
        addEventListener() {},
        getElementById: id => elements[id] ||= {},
    }, window: {confirm: () => true}});
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);
    const calls = [];
    ctx.refreshBoardStatus = async () => {};
    ctx.renderStrobeCalSvg = () => {};
    ctx.fetchJson = async (url, opts) => {
        calls.push([url, JSON.parse(opts.body)]);
        return {data: {ok: true, data: {awaiting_confirmation: true, cal: {confirm_mean_amps: 4}}}};
    };
    const state = {phase:'waiting', request_id:'first', remaining_ms:120000, beam_duty_pct:15, require_ready_ball:false};
    elements['v4-cal-confirm'] = {checked:true};
    elements['v4-cal-amps'] = {value:'4'};
    elements['v4-sess-ready-gate'] = {value:'p6_required'};
    ctx.renderLiveOnce({...state, require_ready_ball:undefined});
    assert.equal(elements['v4-once-calibrate'].disabled, true);
    ctx.renderLiveOnce(state);
    assert.match(elements['v4-ready-gate-badge'].textContent, /MAT-MARK BYPASS ACTIVE/);
    await ctx.runLiveOnce('confirm');
    assert.equal(calls.length, 0);
    await ctx.runLiveOnce('calibrate');
    assert.equal(calls.length, 1);
    assert.equal(calls[0][1].confirm_live_cal,true);
    assert.equal(calls[0][1].ready_gate, 'mat_mark_bypass');
    assert.equal(calls[0][1].require_ready_ball, false);
    assert.equal(elements['v4-cal-confirm'].checked, false);
    ctx.renderLiveOnce({...state, phase:'confirm', request_id:'second'});
    ctx._clearBoardStatusIndicators('stale');
    await ctx.runLiveOnce('confirm');
    assert.equal(calls.length, 1);
    ctx.renderLiveOnce({...state, phase:'confirm', request_id:'second'});
    await ctx.runLiveOnce('confirm');
    await ctx.runLiveOnce('confirm');
    assert.equal(calls.length, 2);
    assert.deepEqual(calls[1], ['/api/v2/board/live-once/confirm', {
        request_id:'second', confirm_one_shot:true, ready_gate:'mat_mark_bypass', require_ready_ball:false,
    }]);
});

test('non-RUNNING controller cannot offer one-shot controls', async () => {
    const elements = {};
    const ctx = vm.createContext({AbortController, setTimeout, clearTimeout, document: {
        addEventListener() {},
        getElementById: id => elements[id] ||= {},
    }});
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);
    for (const power_state of ['RUNNING', 'SHUTTING_DOWN', 'POWERING_ON']) {
        ctx.fetchJson = async () => ({ok:true, status:200, data:{
            reachable:true, stale:false, fault_code:0, power_state, gates:{reconcile_required:false},
            live_once:{phase:'confirm',request_id:'next',remaining_ms:2000,require_ready_ball:true},
        }});
        await ctx.refreshBoardStatus();
        assert.equal(elements['v4-once-confirm'].disabled, power_state !== 'RUNNING');
    }
});

test('a stale or lost poll clears previously green gate and rail indicators', async () => {
    const elements = {};
    const ctx = vm.createContext({AbortController, setTimeout, clearTimeout, document: {
        addEventListener() {},
        getElementById: id => elements[id] ||= {},
    }});
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);
    function snapshot(data) {
        ctx.fetch = async () => ({status: 200, ok: true, text: async () => JSON.stringify(data)});
    }
    for (const stale of [true, false]) {
        snapshot({reachable: true, stale:false, fault:'none', raw_status:{mv:5100}, gates:{can_arm_live:true}});
        await ctx.refreshBoardStatus();
        assert.match(elements['gate-arm'].textContent, /LIVE OK/);
        if (stale) snapshot({reachable:true, stale:true, gates:{can_arm_live:true}});
        else ctx.fetch = async () => { throw Error('offline'); };
        await ctx.refreshBoardStatus();
        assert.match(elements['gate-arm'].textContent, /UNKNOWN/);
        assert.match(elements['v4-ota-slot-badge'].textContent, /unknown/);
        assert.doesNotMatch(elements['v4-rail-badge'].textContent, /5\.100/);
        if (!stale) {
            await ctx.refreshV4SessionConfig();
            await ctx.refreshRaw12Status();
            assert.match(elements['v4-rig-badge'].textContent, /unknown/);
            assert.match(elements['raw12-count-badge'].textContent, /unknown/);
        }
    }
});

test('out-of-order older healthy poll cannot restore green indicators after newer offline poll', async () => {
    const elements = {};
    const ctx = vm.createContext({AbortController, setTimeout, clearTimeout, document: {
        addEventListener() {},
        getElementById: id => elements[id] ||= {},
    }});
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);

    const pending = [];
    ctx.fetch = () => new Promise((resolve, reject) => pending.push({resolve, reject}));
    const okResp = data => ({status: 200, ok: true, text: async () => JSON.stringify(data)});
    const healthy = {
        reachable: true,
        stale: false,
        power_state: 'RUNNING',
        fault: 'none',
        raw_status: {mv: 5100},
        capabilities: {fw_version_str: '1.65', protocol: 5, live_strobe_attestation: true},
        gates: {can_start_diagnostics: true, can_arm_dry: true, can_arm_live: true},
    };

    // Poll #0: initial healthy display -> LIVE OK / +5V: 5.100 V
    const p0 = ctx.refreshBoardStatus();
    pending.shift().resolve(okResp(healthy));
    await p0;
    assert.match(elements['gate-arm'].textContent, /LIVE OK/);
    assert.equal(elements['v4-rail-badge'].textContent, '+5V: 5.100 V');

    // Start overlapping Poll #1 (slow healthy) and Poll #2 (fast offline/error)
    const p1 = ctx.refreshBoardStatus();
    const p2 = ctx.refreshBoardStatus();
    assert.equal(pending.length, 2);
    const req1 = pending.shift();
    const req2 = pending.shift();

    // Newer Poll #2 fails first -> display clears to GATED / UNKNOWN and +5V: —
    req2.reject(new Error('offline'));
    await p2;
    assert.match(elements['gate-arm'].textContent, /GATED \/ UNKNOWN/);
    assert.equal(elements['v4-rail-badge'].textContent, '+5V: —');

    // Older Poll #1 resolves later with healthy data -> MUST be ignored!
    req1.resolve(okResp(healthy));
    await p1;
    assert.match(elements['gate-arm'].textContent, /GATED \/ UNKNOWN/);
    assert.equal(elements['v4-rail-badge'].textContent, '+5V: —');

    // Genuinely newer Poll #3 succeeds -> display cleanly recovers!
    const p3 = ctx.refreshBoardStatus();
    pending.shift().resolve(okResp(healthy));
    await p3;
    assert.match(elements['gate-arm'].textContent, /LIVE OK/);
    assert.equal(elements['v4-rail-badge'].textContent, '+5V: 5.100 V');

    // Reverse out-of-order: slow Poll #4 fails AFTER newer Poll #5 succeeded -> stays LIVE OK!
    const p4 = ctx.refreshBoardStatus();
    const p5 = ctx.refreshBoardStatus();
    const req4 = pending.shift();
    const req5 = pending.shift();
    req5.resolve(okResp(healthy));
    await p5;
    req4.reject(new Error('old timeout'));
    await p4;
    assert.match(elements['gate-arm'].textContent, /LIVE OK/);
    assert.equal(elements['v4-rail-badge'].textContent, '+5V: 5.100 V');
});

function controlledPoller() {
    const el = {}, pending = [], timers = new Map();
    let nextTimer = 0;
    const ctx = vm.createContext({AbortController,
        document: {addEventListener() {}, getElementById: id => el[id] ||= {}},
        setTimeout: fn => { timers.set(++nextTimer, fn); return nextTimer; },
        clearTimeout: id => timers.delete(id),
        fetch: (url, opts) => new Promise((resolve, reject) => pending.push({resolve, reject, url, opts})),
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);
    const reply = data => ({status: 200, ok: true, text: async () => JSON.stringify(data)});
    const healthy = reply({reachable:true, stale:false, fault:'none', raw_status:{mv:5100}, gates:{can_arm_live:true}});
    return {ctx, el, pending, timers, reply, healthy};
}

test('slow or stalled status requests cannot keep the last healthy reading green', async () => {
    const {ctx, el, pending, timers, healthy} = controlledPoller();
    const first = ctx.refreshBoardStatus(); pending.shift().resolve(healthy); await first;
    assert.match(el['gate-arm'].textContent, /LIVE OK/);
    let older = ctx.refreshBoardStatus();
    for (let i = 0; i < 3; ++i) {
        // An RPC takes longer than the polling interval: a new request is always outstanding.
        const newer = ctx.refreshBoardStatus();
        pending.shift().reject(Error('status unavailable')); await older;
        assert.match(el['gate-arm'].textContent, /UNKNOWN/);
        older = newer;
    }
    pending.shift().resolve(healthy); await older;
    assert.match(el['gate-arm'].textContent, /LIVE OK/);

    const stalled = ctx.refreshBoardStatus();
    const request = pending.shift();
    assert.equal(timers.size, 1);
    for (const fn of [...timers.values()]) fn();
    assert.match(el['gate-arm'].textContent, /UNKNOWN/);
    assert.doesNotMatch(el['v4-rail-badge'].textContent, /5\.100/);
    assert.equal(request.opts.signal.aborted, true);
    request.resolve(healthy); await stalled; // A late completion cannot undo the deadline.
    assert.match(el['gate-arm'].textContent, /UNKNOWN/);
    const recovered = ctx.refreshBoardStatus(); pending.shift().resolve(healthy); await recovered;
    assert.match(el['gate-arm'].textContent, /LIVE OK/);
});

test('an offline status invalidates an in-flight preflight as well as the old approval', async () => {
    const {ctx, el, pending, reply, healthy} = controlledPoller();
    el['v4-ota-path'] = {value:'/test.bin'};
    el['v4-ota-sha'] = {value:'AB'.repeat(32)};
    el['v4-ota-allow-non-newer'] = {checked:false};
    const approved = reply({ok:true, data:{approval_sha256:el['v4-ota-sha'].value}});
    const preflight = ctx.runOtaPreflight(); const pre = pending.shift();
    const status = ctx.refreshBoardStatus(); pending.shift().reject(Error('offline')); await status;
    pre.resolve(approved); await preflight;
    assert.equal(vm.runInContext('v4OtaPreflightApproved', ctx), null);
    assert.doesNotMatch(el['v4-ota-output'].textContent, /approval_sha256/);
    const recovered = ctx.refreshBoardStatus(); pending.shift().resolve(healthy); await recovered;
    const retry = ctx.runOtaPreflight(); pending.shift().resolve(approved); await retry;
    assert.equal(vm.runInContext('v4OtaPreflightApproved.sha256', ctx), el['v4-ota-sha'].value);
});

test('v4-live-session-btn recovers after clear on healthy RUNNING status and disables when gated', async () => {
    const elements = {};
    const ctx = vm.createContext({AbortController, setTimeout, clearTimeout, document: {
        addEventListener() {},
        getElementById: id => elements[id] ||= {},
    }});
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);

    ctx._clearBoardStatusIndicators('Board status timed out');
    assert.equal(elements['v4-live-session-btn'].disabled, true);

    const healthyPayload = {
        reachable: true,
        stale: false,
        power_state: 'RUNNING',
        fault: 'none',
        fault_code: 0,
        live_once: null,
        raw_status: {mv: 5174},
        capabilities: {fw_version_str: '1.74', protocol: 5, mic_only_beam_off: true},
        gates: {
            can_start_diagnostics: true,
            can_arm_dry: true,
            can_arm_live: false,
            reconcile_required: false,
            busy_lease: null,
        },
    };
    ctx.fetchJson = async () => ({ok: true, status: 200, data: healthyPayload});
    await ctx.refreshBoardStatus();
    assert.equal(elements['v4-live-session-btn'].disabled, false);
    assert.equal(elements['v4-trig-mic-btn'].disabled, false);
    assert.equal(elements['v4-rail-badge'].textContent, '+5V: 5.174 V');
    assert.equal(elements['gate-diag'].textContent, 'READY');

    const gatedVariants = [
        {...healthyPayload, gates: {...healthyPayload.gates, reconcile_required: true}},
        {...healthyPayload, fault_code: 1},
        {...healthyPayload, power_state: 'SHUTTING_DOWN'},
        {...healthyPayload, live_once: {phase: 'waiting', request_id: 'abc', remaining_ms: 5000}},
    ];
    for (const variant of gatedVariants) {
        ctx.fetchJson = async () => ({ok: true, status: 200, data: variant});
        await ctx.refreshBoardStatus();
        assert.equal(elements['v4-live-session-btn'].disabled, true);
    }
});

test('0-deg yaw alignment guide projects calibrated parallax points and draws onto overlay canvas', () => {
    const ops = [];
    const mockCtx = {
        clearRect: (...a) => ops.push(['clearRect', a]),
        save: () => {},
        restore: () => {},
        beginPath: () => {},
        moveTo: (x, y) => ops.push(['moveTo', x, y]),
        lineTo: (x, y) => ops.push(['lineTo', x, y]),
        stroke: () => ops.push(['stroke']),
        setLineDash: () => {},
        fillRect: () => {},
        fillText: (t) => ops.push(['fillText', t]),
        measureText: (t) => ({width: t.length * 12}),
    };
    const elements = {
        'v4-align-toggle': {checked: true},
        'v4-focus-toggle': {checked: false},
        'v4-align-frame': {value: 'world'},
        'v4-align-z-cm': {value: '-6.5'},
        'v4-align-sheet-toggle': {checked: true},
        'cam0-focus-canvas': {width: 1600, height: 1400, getContext: () => mockCtx},
        'cam0-img': {complete: true, naturalWidth: 1600, naturalHeight: 1400},
        'cam1-focus-canvas': {width: 1600, height: 1400, getContext: () => mockCtx},
        'cam1-img': {complete: true, naturalWidth: 1600, naturalHeight: 1400},
    };
    const ctx = vm.createContext({
        AbortController,
        setTimeout,
        clearTimeout,
        document: {addEventListener() {}, getElementById: id => elements[id] ||= {}},
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);

    const rig = {
        cam0: {
            image_size: [1600, 1400],
            camera_matrix: [[1227.40676546484, 0, 792.058976244644], [0, 1232.31686180271, 674.891195702173], [0, 0, 1]],
            dist_coeffs: [0.029974253065418, -0.0587145626948425, -0.00168151951129403, -1.755986118933e-06, 0.0115790279650838],
        },
        cam1: {
            image_size: [1600, 1400],
            camera_matrix: [[1226.53419623503, 0, 762.772517462753], [0, 1232.47377471367, 671.364422368394], [0, 0, 1]],
            dist_coeffs: [0.0333500459923356, -0.0615213753468015, 0.000174591546625365, 0.00164950691423789, 0.00359442245689963],
        },
        stereo: {
            R_10: [[0.999960661686418, -0.00161130196553437, -0.0087223153828441], [-0.00162525217963112, 0.933428199600535, -0.358760581371277], [0.00871972677407602, 0.358760644297114, 0.933388861337281]],
            t_10: [0.000563515482499155, 0.218185953328354, 0.086006098172131],
            R_world_from_cam0: [[0.999999460651922, 0.00064573896234978, 0.000813459929784493], [-0.000838448618706926, 0.0396901892703724, 0.999211682217335], [0.00061294353626579, -0.999211825338789, 0.0396907092824861]],
            t_world_cam0: [-0.00758986337094591, -0.405708927028153, -0.0502286995953063],
        },
    };

    const p0 = ctx._projectAlignmentPoint(0, 0.45, -0.065, 'cam0', 'world', rig, 1600, 1400);
    const p1 = ctx._projectAlignmentPoint(0, 0.45, -0.065, 'cam1', 'world', rig, 1600, 1400);
    assert.ok(Math.abs(p0.u - 790.9) < 2.0 && Math.abs(p0.v - 903.2) < 2.0, `unexpected cam0 proj ${JSON.stringify(p0)}`);
    assert.ok(Math.abs(p1.u - 753.9) < 2.0 && Math.abs(p1.v - 984.4) < 2.0, `unexpected cam1 proj ${JSON.stringify(p1)}`);

    const pc0 = ctx._projectAlignmentPoint(0, 0.45, 0, 'cam0', 'cam0', rig, 1600, 1400);
    assert.ok(Math.abs(pc0.u - 792.1) < 1.0 && Math.abs(pc0.v - 674.9) < 1.0, `unexpected cam0 sensor proj ${JSON.stringify(pc0)}`);

    vm.runInContext('v4ActiveRig = ' + JSON.stringify(rig), ctx);
    ctx._updateAlignInfoBadge();
    assert.match(elements['v4-align-info'].textContent, /Calibrated stereo rig/);

    ctx.updateFocusOverlay('cam0');
    assert.ok(ops.some(o => o[0] === 'stroke'));
    assert.ok(ops.some(o => o[0] === 'fillText' && String(o[1]).includes('45cm TEE')));

    // Stereo ball triangulation & Snap Z -> Ball / Snap Z -> Mat
    const bWorld = ctx._triangulateStereoBall({cx: 361.2, cy: 842.2}, {cx: 402.0, cy: 1050.1}, 'world', rig, 1600, 1400);
    assert.ok(bWorld && Math.abs(bWorld.dM - 0.362) < 0.005, `unexpected world dM ${JSON.stringify(bWorld)}`);
    assert.ok(Math.abs(bWorld.xM + 0.126) < 0.005);
    assert.ok(Math.abs(bWorld.zM + 0.035) < 0.005);
    assert.ok(Math.abs(bWorld.zMatM + 0.056) < 0.005);
    assert.ok(bWorld.reprojPx < 2.5);

    const bCam0 = ctx._triangulateStereoBall({cx: 361.2, cy: 842.2}, {cx: 402.0, cy: 1050.1}, 'cam0', rig, 1600, 1400);
    assert.ok(bCam0 && Math.abs(bCam0.zM + 0.049) < 0.005, `unexpected cam0 zM ${JSON.stringify(bCam0)}`);
    assert.ok(Math.abs(bCam0.zMatM + 0.070) < 0.005);

    elements['cam0-img'] = {complete: true, naturalWidth: 1600, naturalHeight: 1400};
    ctx.renderCamResult('cam0', {detections: [{cx: 361.2, cy: 842.2, r: 75, conf: 0.96}]});
    ctx.renderCamResult('cam1', {detections: [{cx: 402.0, cy: 1050.1, r: 62, conf: 0.95}]});
    assert.equal(elements['v4-align-snap-ball'].disabled, false);
    assert.equal(elements['v4-align-snap-mat'].disabled, false);
    assert.match(elements['v4-align-ball-readout'].textContent, /Center Z=-3\.5cm/);

    ops.length = 0;
    ctx.snapAlignZToBall('center');
    assert.equal(elements['v4-align-z-cm'].value, '-3.5');
    assert.ok(ops.some(o => o[0] === 'fillText' && String(o[1]).includes('BALL d=')));

    ctx.snapAlignZToBall('mat');
    assert.equal(elements['v4-align-z-cm'].value, '-5.6');

    ops.length = 0;
    elements['v4-align-toggle'].checked = false;
    ctx.updateFocusOverlay('cam0');
    assert.equal(ops.length, 1);
    assert.equal(ops[0][0], 'clearRect');
});

test('configureTriggerMode sends alt_56/t1_a_20us defaults, optional piv_period_us, custom path/gaps, and rejects out-of-range inputs', async () => {
    const htmlSrc = fs.readFileSync(path.join(__dirname, '../templates/board_v4.html'), 'utf8');
    assert.doesNotMatch(htmlSrc, /id="v4-trig-opt-lut-btn"/);
    assert.doesNotMatch(htmlSrc, /<option value="t1_a">/);
    const pivSelect = htmlSrc.match(/<select id="v4-trig-opt-piv-period"[^>]*>([\s\S]*?)<\/select>/)[1];
    assert.deepEqual([...pivSelect.matchAll(/<option value="([^"]*)"/g)].map(m => m[1]), ['', '11500', '8350', '7550']);
    assert.match(pivSelect, /value="" selected>Keep current period/);
    assert.equal((htmlSrc.match(/controlPitracLm\('stop'\)/g) || []).length, 1);
    assert.match(htmlSrc, /id="v4-lm-stop-btn"[^>]*onclick="controlPitracLm\('stop'\)"/);

    const elements = {
        'v4-trig-opt-path-mm': {value: '38.0'},
        'v4-trig-opt-gaps': {value: 'alt_56'},
        'v4-trig-opt-piv-period': {value: ''},
        'v4-trig-mic-preset': {value: 't1_a_20us'},
    };
    const ctx = vm.createContext({
        AbortController,
        setTimeout,
        clearTimeout,
        document: {addEventListener() {}, getElementById: id => elements[id] ||= {}},
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);
    const calls = [];
    ctx.refreshBoardStatus = async () => {};
    ctx.fetchJson = async (url, opts) => {
        const body = JSON.parse(opts.body);
        calls.push([url, body]);
        return {data: {ok: true, data: {output: 'shot cfg : ok', preset: body.preset, beam_off: true}}};
    };

    // Defaults: alt_56 + 38.00 mm + empty PIV period (omits piv_period_us), t1_a_20us for 2b
    await ctx.configureTriggerMode('optical');
    assert.match(elements['v4-diag-output'].textContent, /5×20 µs requested.*alt_56.*38\.00 mm, mic=log.*scheduled pulses/);
    assert.equal('piv_period_us' in calls[0][1], false);
    await ctx.configureTriggerMode('mic_only');
    assert.match(elements['v4-diag-output'].textContent, /t1_a_20us/);

    // Custom selections: alt_53 + 40.5 mm + piv_period_us = 7550 for 2a
    elements['v4-trig-opt-path-mm'].value = '40.5';
    elements['v4-trig-opt-gaps'].value = 'alt_53';
    elements['v4-trig-opt-piv-period'].value = '7550';
    await ctx.configureTriggerMode('optical');
    assert.match(elements['v4-diag-output'].textContent, /piv=7550 µs/);

    // Out-of-range optical path (< 20.0 or > 60.0) and invalid PIV period must be rejected without posting
    elements['v4-trig-opt-piv-period'].value = '';
    for (const badPath of ['19.5', '60.5', '', '38.25']) {
        elements['v4-trig-opt-path-mm'].value = badPath;
        await ctx.configureTriggerMode('optical');
        assert.match(elements['v4-diag-output'].textContent, /ERROR/);
    }
    elements['v4-trig-opt-path-mm'].value = '38.0';
    elements['v4-trig-opt-piv-period'].selectedIndex = -1;
    await ctx.configureTriggerMode('optical');
    assert.match(elements['v4-diag-output'].textContent, /PIV period/);
    delete elements['v4-trig-opt-piv-period'].selectedIndex;
    for (const badPiv of ['4499', '25001', '7550.5', 'abc', ' ', ' 7550', '7550us']) {
        elements['v4-trig-opt-piv-period'].value = badPiv;
        await ctx.configureTriggerMode('optical');
        assert.match(elements['v4-diag-output'].textContent, /PIV period/);
    }

    assert.equal(calls.length, 3);
    assert.deepEqual(calls[0], [
        '/api/v2/board/configure-optical-pilot',
        {
            confirm_optical_pilot: true,
            path_hundredths_mm: 3800,
            pattern_mode: 'short',
            short_width_us: 20,
            short_count: 5,
            gaps_preset: 'alt_56',
        },
    ]);
    assert.deepEqual(calls[1], [
        '/api/v2/board/configure-mic-only',
        {confirm_mic_only: true, preset: 't1_a_20us'},
    ]);
    assert.deepEqual(calls[2], [
        '/api/v2/board/configure-optical-pilot',
        {
            confirm_optical_pilot: true,
            path_hundredths_mm: 4050,
            pattern_mode: 'short',
            short_width_us: 20,
            short_count: 5,
            gaps_preset: 'alt_53',
            piv_period_us: 7550,
        },
    ]);
    for (const period of [4500, 8350, 11500, 25000]) {
        elements['v4-trig-opt-piv-period'].value = String(period);
        await ctx.configureTriggerMode('optical');
        assert.equal(calls.at(-1)[1].piv_period_us, period);
    }
    elements['v4-trig-opt-piv-period'].value = '';
    await ctx.configureTriggerMode('optical');
    assert.equal('piv_period_us' in calls.at(-1)[1], false);
});

test('common.js renders null speed cleanly as -- while preserving 2-ball VLA/HLA angles', () => {
    const ctx = vm.createContext({
        document: {
            addEventListener() {},
            getElementById: () => null,
            documentElement: {setAttribute() {}},
        },
        window: {matchMedia: () => ({matches: false, addEventListener() {}})},
        localStorage: {getItem: () => null, setItem() {}},
        sessionStorage: {getItem: () => '', setItem() {}, removeItem() {}},
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/common.js'), 'utf8'), ctx);
    assert.equal(ctx.formatNumber(null, 1), '--');
    assert.equal(ctx.formatNumber(undefined, 1), '--');
    assert.equal(ctx.formatNumber(7.9, 1), '7.9');
    assert.equal(ctx.formatSided(29.3, 1), '29.3 R');
    assert.equal(ctx.formatSided(-5.8, 1), '5.8 L');
    assert.equal(ctx.formatNumber(0.0, 1), '0.0');
});

test('Ready Gate selector defaults to p6_required, shows textContent-only warning badge on mat_mark_bypass, and syncs payloads', async () => {
    const jsSrc = fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8');
    const htmlSrc = fs.readFileSync(path.join(__dirname, '../templates/board_v4.html'), 'utf8');
    assert.match(htmlSrc, /id="v4-sess-ready-gate"/);
    assert.match(htmlSrc, /<option value="p6_required" selected>/);
    assert.match(htmlSrc, /<option value="mat_mark_bypass">/);
    assert.match(htmlSrc, /id="v4-ready-gate-badge"/);
    assert.doesNotMatch(jsSrc, /innerHTML/);

    const elements = {
        'v4-sess-mode': {value: 'dry'},
        'v4-sess-ready-gate': {value: 'p6_required'},
        'v4-ready-gate-badge': {className: 'badge badge-warning badge-sm hidden', textContent: ''},
        'v4-sess-sheet-x': {value: '0'},
        'v4-sess-tee-side': {value: 'left'},
        'v4-sess-gain': {value: '8'},
        'v4-sess-beam-duty': {value: '25'},
        'v4-sess-idle-sleep': {value: '0'},
        'v4-sess-msg': {classList: {remove() {}, add() {}}, className: '', textContent: ''},
        'v4-cal-confirm': {checked: true},
        'v4-cal-amps': {value: '9.0'},
    };
    const ctx = vm.createContext({
        AbortController,
        setTimeout,
        clearTimeout,
        window: {confirm: () => true},
        document: {addEventListener() {}, getElementById: id => elements[id] ||= {}},
    });
    vm.runInContext(jsSrc, ctx);

    // Default p6_required keeps warning badge hidden and empty
    ctx.updateV4ReadyGateBadge();
    assert.match(elements['v4-ready-gate-badge'].className, /\bhidden\b/);
    assert.equal(elements['v4-ready-gate-badge'].textContent, '');

    // Switching to mat_mark_bypass reveals warning badge via textContent only
    elements['v4-sess-ready-gate'].value = 'mat_mark_bypass';
    ctx.updateV4ReadyGateBadge();
    assert.doesNotMatch(elements['v4-ready-gate-badge'].className, /\bhidden\b/);
    assert.match(elements['v4-ready-gate-badge'].textContent, /MAT-MARK BYPASS SELECTED/i);

    // saveV4SessionConfig posts synced ready_gate + require_ready_ball
    const calls = [];
    ctx.refreshPowerPolicy = async () => {};
    ctx.refreshBoardStatus = async () => {};
    ctx.refreshCamStatus = async () => {};
    ctx.renderStrobeCalSvg = () => {};
    ctx.fetchJson = async (url, opts) => {
        if (url === '/api/v2/session/config' && opts && opts.method === 'POST') {
            const body = JSON.parse(opts.body);
            calls.push([url, body]);
            return {ok: true, data: {ok: true, data: {...body}}};
        }
        if (url === '/api/v2/session/config') {
            return {ok: true, data: {ok: true, data: {mode: 'dry', ready_gate: 'mat_mark_bypass', require_ready_ball: false, shot_analogue_gain: 8}}};
        }
        if (url === '/api/v2/board/live-session/arm') {
            const body = JSON.parse(opts.body);
            calls.push([url, body]);
            return {ok: true, data: {ok: true, data: {beam_duty_pct: body.beam_duty_pct, ready_gate: body.ready_gate, require_ready_ball: body.require_ready_ball, cal: {level: 437, confirm_mean_amps: 9.0}}}};
        }
        return {ok: true, data: {ok: true, data: {}}};
    };

    await ctx.saveV4SessionConfig(false);
    assert.equal(calls[0][0], '/api/v2/session/config');
    assert.equal(calls[0][1].ready_gate, 'mat_mark_bypass');
    assert.equal(calls[0][1].require_ready_ball, false);
    assert.match(elements['v4-sess-msg'].textContent, /ready_gate=mat_mark_bypass/);

    await ctx.startLiveContinuousSession();
    assert.equal(calls[1][0], '/api/v2/board/live-session/arm');
    assert.equal(calls[1][1].ready_gate, 'mat_mark_bypass');
    assert.equal(calls[1][1].require_ready_ball, false);
    assert.match(elements['v4-live-session-result'].textContent, /mat_mark_bypass/);
    elements['v4-sess-ready-gate'].value = 'p6_required';
    ctx.updateV4ReadyGateBadge();
    assert.match(elements['v4-ready-gate-badge'].textContent, /MAT-MARK BYPASS CONFIGURED/i);

    // refreshV4SessionConfig handles legacy require_ready_ball-only responses (p6_required default)
    ctx.fetchJson = async () => ({ok: true, data: {ok: true, data: {mode: 'standby', require_ready_ball: true}}});
    await ctx.refreshV4SessionConfig();
    assert.equal(elements['v4-sess-ready-gate'].value, 'p6_required');
    assert.match(elements['v4-ready-gate-badge'].className, /\bhidden\b/);
});

test('Guided ChArUco UI updates 5 readiness pills, renders 5x4 heatmap canvas, handles Solve All weak regions & beforeunload stop', async () => {
    const jsSrc = fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8');
    const htmlSrc = fs.readFileSync(path.join(__dirname, '../templates/board_v4.html'), 'utf8');
    for (const id of [
        'guided-canvas-cam0', 'guided-canvas-cam1', 'guided-coaching-banner',
        'guided-pill-world', 'guided-pill-stereo', 'guided-pill-cam0', 'guided-pill-cam1', 'guided-pill-diversity',
        'guided-charge-bar', 'guided-solve-all-btn', 'guided-keep-intrinsics', 'raw12-cap-btn',
        'guided-max-cell-hits', 'guided-max-frames',
    ]) {
        assert.match(htmlSrc, new RegExp(`id="${id}"`));
    }
    assert.match(htmlSrc, /id="guided-max-frames"[^>]*value="40"[^>]*max="60"/);
    assert.match(htmlSrc, /id="guided-max-cell-hits"[^>]*value="4"[^>]*min="2"[^>]*max="8"/);
    assert.doesNotMatch(jsSrc, /innerHTML/);

    const canvasOps = [];
    const mockCtx = {
        clearRect: () => {},
        fillRect: (...a) => canvasOps.push(['fillRect', a]),
        strokeRect: (...a) => canvasOps.push(['strokeRect', a]),
        fillText: (t) => canvasOps.push(['fillText', t]),
        measureText: (t) => ({width: t.length * 8}),
        save: () => {},
        restore: () => {},
        setLineDash: (d) => canvasOps.push(['setLineDash', d]),
        beginPath: () => {},
        moveTo: () => {},
        lineTo: () => {},
        closePath: () => {},
        stroke: function() { canvasOps.push(['stroke', this.strokeStyle]); },
        arc: () => {},
        fill: () => {},
    };
    const winHandlers = {};
    const docHandlers = {};
    const weakClasses = new Set(['hidden']);
    const elements = {
        'guided-canvas-cam0': {width: 800, height: 700, getContext: () => mockCtx},
        'guided-canvas-cam1': {width: 800, height: 700, getContext: () => mockCtx},
        'guided-mode-strobe': {checked: true},
        'guided-strobe-confirm': {checked: false},
        'guided-amps': {value: '5.5'},
        'guided-pulse-us': {value: '20'},
        'guided-fps': {value: '7'},
        'guided-max-frames': {value: '40'},
        'guided-max-cell-hits': {value: '4'},
        'guided-max-duration': {value: '45'},
        'guided-keep-intrinsics': {checked: false},
        'guided-resume-weak-btn': {classList: {add: c => weakClasses.add(c), remove: c => weakClasses.delete(c)}},
        'raw12-world-placement': {value: 'vertical_facing_lm'},
        'raw12-lens-id': {value: 'mira220-stock'},
        'raw12-focus-mark': {value: '0.70m'},
        'raw12-origin-x': {value: '0'},
        'raw12-origin-y': {value: '0'},
        'raw12-origin-z': {value: '0'},
    };
    const emergencyFetches = [];
    let wsAccepted = false;
    class GuidedSocket {
        static OPEN = 1;
        constructor() {
            this.readyState = 1;
            queueMicrotask(() => this.onopen());
        }
        send() {
            queueMicrotask(() => {
                if (!wsAccepted) this.close();
                else this.onmessage({data: JSON.stringify({event: 'status', ws_id: 'ws1', status: {active: false}})});
            });
        }
        close() {
            if (this.readyState !== 1) return;
            this.readyState = 3;
            queueMicrotask(() => this.onclose());
        }
    }
    const ctx = vm.createContext({
        AbortController,
        setTimeout,
        clearTimeout,
        WebSocket: GuidedSocket,
        window: {location: {protocol: 'http:', host: 'testserver'}, addEventListener: (e, fn) => { winHandlers[e] = fn; }},
        document: {
            visibilityState: 'visible',
            addEventListener: (e, fn) => { docHandlers[e] = fn; },
            getElementById: id => elements[id] ||= {},
        },
        fetch: (url, opts) => { emergencyFetches.push([url, opts]); return Promise.resolve({ok: true, status: 200, text: async () => '{}'}); },
    });
    vm.runInContext(jsSrc, ctx);

    // Unchecked strobe safety confirmation blocks start without hitting API
    let apiCalls = [];
    ctx.fetchJson = async (url, opts) => {
        apiCalls.push([url, opts ? JSON.parse(opts.body || '{}') : null]);
        if (url === '/api/v2/calibration/raw12/guided/start') {
            return {ok: true, status: 200, data: {ok: true, session_id: 'g1', data: {active: true, use_strobe: true, state: {readiness: {}, heatmaps: {cam0: [], cam1: []}}}}};
        }
        if (url === '/api/v2/calibration/raw12/solve-all') {
            return {
                ok: true, status: 200,
                data: {
                    ok: false, all_validated: false, failed_stage: 'cam0_mono',
                    message: 'Holdout RMS exceeded', weak_regions: ['CAM0 top-right (0 hits)'],
                    summary: {cam0_holdout_rms_px: 0.62, cam1_holdout_rms_px: 0.21},
                },
            };
        }
        return {ok: true, status: 200, data: {ok: true}};
    };
    ctx.refreshRaw12Status = async () => {};
    ctx.refreshV4SessionConfig = async () => {};
    ctx.refreshGuidedCalStatus = async () => {};
    ctx.refreshBoardStatus = async () => {};

    await ctx.startGuidedSweep(false);
    assert.equal(apiCalls.length, 0);
    assert.match(elements['guided-stream-status'].textContent, /safety confirmation/i);

    // Confirmed strobe sweep starts and beforeunload fires keepalive emergency stop
    elements['guided-strobe-confirm'].checked = true;
    await ctx.startGuidedSweep(false);
    assert.equal(apiCalls.length, 0, 'socket open alone is not operator authentication');
    wsAccepted = true;
    await ctx.startGuidedSweep(false);
    assert.equal(apiCalls.length, 1);
    assert.equal(apiCalls[0][0], '/api/v2/calibration/raw12/guided/start');
    assert.equal(apiCalls[0][1].confirm_live_flash, true);
    assert.equal(apiCalls[0][1].max_frames, 40);
    assert.equal(apiCalls[0][1].max_cell_hits, 4);
    assert.equal(apiCalls[0][1].ws_id, 'ws1');

    winHandlers.beforeunload();
    assert.equal(emergencyFetches.length, 1);
    assert.equal(emergencyFetches[0][0], '/api/v2/calibration/raw12/guided/stop');
    assert.equal(emergencyFetches[0][1].keepalive, true);

    // Render heatmap + pulsing target cell + readiness pills
    const sampleState = {
        grid_rows: 4, grid_cols: 5, cell_target: 3,
        heatmaps: {
            cam0: [[0,1,2,3,0],[1,3,3,2,1],[1,2,3,3,1],[0,1,2,1,0]],
            cam1: [[3,3,3,3,3],[3,3,3,3,3],[3,3,3,3,3],[3,3,3,3,3]],
        },
        readiness: {
            world_pose_captured: true, stereo_pairs: 21, target_stereo_pairs: 20, stereo_pairs_ok: true,
            cam0_fov_pct: 80, cam0_fov_ok: true, cam1_fov_pct: 100, cam1_fov_ok: true,
            diversity_ok: true, diversity: {tilt_ok: true, scale_ratio: 1.35}, all_ready: true,
        },
        coaching: {camera: 'cam0', row: 0, col: 4, message: 'Move board to CAM0 top-right'},
    };
    ctx.renderGuidedFrame({
        use_strobe: true, grab_id: 5, accepted: true, reason: 'ACCEPTED',
        cam0: {corner_count: 24, max12: 2600, tilt_x_deg: 15, tilt_y_deg: -10, corners_px: [[400, 350]], board_outline_px: [[200,200],[600,200],[600,500],[200,500]]},
        cam1: {corner_count: 22, max12: 2500, tilt_x_deg: 14, tilt_y_deg: -9, corners_px: [[410, 360]], board_outline_px: [[200,200],[600,200],[600,500],[200,500]]},
        state: sampleState,
        safety: {rolling_charge_mc: 4.4, charge_soft_cap_mc: 24, charge_hard_cap_mc: 30, strobe_pulses_fired: 40, gate_percent: 18, elapsed_s: 6.2, max_duration_s: 45},
    });
    assert.match(elements['guided-pill-world'].textContent, /LOCKED/);
    assert.match(elements['guided-pill-stereo'].textContent, /21\/20/);
    assert.match(elements['guided-charge-text'].textContent, /4\.40 \/ 30\.0 mC/);
    assert.ok(canvasOps.some(o => o[0] === 'setLineDash'));

    // REGION_FULL must be amber even during the preceding accept's 260 ms green flash.
    canvasOps.length = 0;
    vm.runInContext('_guidedFlashUntilMs = Date.now() + 260;', ctx);
    ctx.renderGuidedFrame({
        use_strobe: true, grab_id: 6, accepted: false, reason: 'REGION_FULL',
        cam0: {corner_count: 42, max12: 2400, tilt_x_deg: 2, tilt_y_deg: 1, corners_px: [[400, 350]], board_outline_px: [[200,200],[600,200],[600,500],[200,500]]},
        cam1: {corner_count: 40, max12: 2300, tilt_x_deg: 2, tilt_y_deg: 1, corners_px: [[410, 360]], board_outline_px: [[200,200],[600,200],[600,500],[200,500]]},
        state: sampleState,
        safety: {rolling_charge_mc: 4.58, charge_soft_cap_mc: 24, charge_hard_cap_mc: 30, strobe_pulses_fired: 41, gate_percent: 36, elapsed_s: 6.4, max_duration_s: 45},
    });
    assert.ok(canvasOps.some(o => o[0] === 'stroke' && o[1] === '#f59e0b'), 'REGION_FULL should use amber board outline');
    assert.ok(canvasOps.some(o => o[0] === 'fillText' && String(o[1]).includes('Region full — move to a red cell')));
    assert.match(elements['guided-stream-status'].textContent, /Region full — move to a red cell/);
    assert.match(elements['guided-coaching-banner'].textContent, /Region full — Move board to CAM0 top-right/);
    assert.match(elements['guided-coaching-banner'].className, /alert-warning/);

    // Failed Solve All reveals Resume & Add Frames button and displays weak regions
    await ctx.solveAllRaw12Calibration();
    assert.equal(weakClasses.has('hidden'), false);
    assert.match(elements['guided-solve-summary'].textContent, /NOT IMPORTED/);
    assert.match(elements['guided-solve-summary'].textContent, /CAM0 top-right/);

    // A hidden tab during a pending arm must stop; a late POST cannot re-enable the sweep.
    let reply;
    ctx.fetchJson = () => new Promise(resolve => { reply = resolve; });
    const pendingStart = ctx.startGuidedSweep(true);
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(elements['guided-stop-btn'].disabled, false);
    ctx.document.visibilityState = 'hidden';
    docHandlers.visibilitychange();
    assert.equal(JSON.parse(emergencyFetches.at(-1)[1].body).reason, 'TAB_HIDDEN');
    reply({data: {ok: true, data: {active: true}}});
    await pendingStart;
    assert.doesNotMatch(elements['guided-stream-status'].textContent, /VIDEO ACTIVE/);
    // Explicit Stop while the staircase POST is pending must also detach
    // before closing. Even a failed POST should leave Stop available.
    ctx.document.visibilityState = 'visible';
    const beforePendingStop = emergencyFetches.length;
    const pendingArm = ctx.startGuidedSweep(false);
    await new Promise(resolve => setImmediate(resolve));
    let stopPosts = 0;
    ctx.fetchJson = async url => {
        assert.match(url, /guided\/stop$/);
        stopPosts++;
        return {ok: false, data: {ok: false, error: 'NETWORK_ERROR'}};
    };
    await ctx.stopGuidedSweep('USER_STOP');
    reply({data: {ok: true, data: {active: true}}});
    await pendingArm;
    assert.equal(stopPosts, 1);
    assert.equal(emergencyFetches.length, beforePendingStop);
    assert.equal(elements['guided-stop-btn'].disabled, false);
    assert.match(elements['guided-stream-status'].textContent, /DISARM UNVERIFIED/);

    ctx.fetchJson = async () => ({ok: false, data: {ok: false, error: 'NETWORK_ERROR'}});
    const prevEmergencyCount = emergencyFetches.length;
    // Simulate an active sweep with real connectGuidedWs() where Stop fails DISARM_UNVERIFIED:
    // closing WS inside stopGuidedSweep must NOT trigger a duplicate WS_DISCONNECTED emergency stop.
    assert.equal(await ctx.connectGuidedWs(), true);
    vm.runInContext('_guidedActive = true; _guidedStarting = false;', ctx);
    await ctx.stopGuidedSweep('USER_STOP');
    await new Promise(resolve => setImmediate(resolve));
    assert.match(elements['guided-stream-status'].textContent, /DISARM UNVERIFIED/);
    assert.equal(emergencyFetches.length, prevEmergencyCount);

    // Unlocking operator PIN must refresh guided calibration status so heatmaps/pills populate.
    let guidedRefreshed = 0;
    ctx.refreshGuidedCalStatus = async () => { guidedRefreshed += 1; };
    elements['v4-auth-token-input'] = {value: 'pin-1234'};
    ctx.fetchJson = async (url) => ({status: 200, ok: true, data: {ok: true, url}});
    await ctx.applyOperatorToken();
    assert.equal(guidedRefreshed, 1);
});

test('Delayed idle status cannot suppress live Stop; idle booked charge expires only on a fresh reading', async () => {
    const elements = {'guided-strobe-confirm': {checked: true}, 'guided-mode-strobe': {checked: true}};
    const handlers = {};
    const emergency = [];
    let tick = null;
    const ctx = vm.createContext({
        setTimeout: cb => { tick = cb; return 1; },
        clearTimeout: () => { tick = null; },
        window: {location: {host: 'testserver'}},
        WebSocket: class { static OPEN = 1; },
        document: {
            visibilityState: 'visible',
            getElementById: id => elements[id] ||= {},
            addEventListener: (event, fn) => { handlers[event] = fn; },
        },
        fetch: async (url, opts) => { emergency.push(JSON.parse(opts.body).reason); return {ok: false}; },
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);
    vm.runInContext('_guidedWs = {readyState: 1, close() {}}; _guidedWsId = "connected";', ctx);
    const idle = charge => ({ok: true, data: {ok: true, active: false, rolling_charge_mc: charge, state: {}}});
    ctx.fetchJson = async () => idle(23.94);
    await ctx.refreshGuidedCalStatus();
    assert.equal(elements['guided-charge-bar'].value, 23.94);
    ctx.fetchJson = async () => idle(0);
    tick();
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(elements['guided-charge-bar'].value, 0);

    let reply;
    ctx.fetchJson = () => new Promise(resolve => { reply = resolve; });
    const delayed = ctx.refreshGuidedCalStatus();
    ctx.fetchJson = async () => ({ok: true, data: {ok: true, data: {active: true, use_strobe: true}}});
    await ctx.startGuidedSweep(false);
    reply(idle(0));
    await delayed;
    assert.equal(elements['guided-stop-btn'].disabled, false);
    ctx.document.visibilityState = 'hidden';
    handlers.visibilitychange();
    assert.deepEqual(emergency, ['TAB_HIDDEN']);
});

test('SW-3 vertical ROI overlay projection & undistortion subtract roi_y without vertical squash', async () => {
    const elements = {};
    const ctx = vm.createContext({
        document: {
            addEventListener() {},
            getElementById: id => elements[id] ||= {},
        },
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);

    const cam0Cal = {
        image_size: [1600, 1400],
        camera_matrix: [
            [1235.4, 0.0, 804.2],
            [0.0, 1239.1, 698.6],
            [0.0, 0.0, 1.0],
        ],
        dist_coeffs: [-0.082, 0.031, 0.0004, -0.0006, -0.005],
    };
    const cam1Cal = {
        image_size: [1600, 1400],
        camera_matrix: [
            [1231.8, 0.0, 793.5],
            [0.0, 1236.2, 706.4],
            [0.0, 0.0, 1.0],
        ],
        dist_coeffs: [-0.079, 0.028, -0.0003, 0.0005, -0.004],
    };
    const pCam = [0.065, -0.048, 0.440];

    // 1. Full-frame 1600x1400 (roi_y = 0) produces bit-exact reference coordinates
    const full = ctx._projectCamPoint(pCam, cam0Cal, 1600, 1400, 0);
    const fullDefault = ctx._projectCamPoint(pCam, cam0Cal, 1600, 1400);
    assert.equal(full.u, fullDefault.u);
    assert.equal(full.v, fullDefault.v);
    const rayFull = ctx._undistortPixel(full.u, full.v, cam0Cal, 1600, 1400, 0);
    const rayFullDefault = ctx._undistortPixel(full.u, full.v, cam0Cal, 1600, 1400);
    assert.deepEqual(rayFull, rayFullDefault);

    // 2. Cropped 1600x900 with roi_y = 260 shifts v by -260 (NOT v_full * 900 / 1400!)
    const crop900 = ctx._projectCamPoint(pCam, cam0Cal, 1600, 900, 260);
    assert.ok(Math.abs(crop900.u - full.u) < 1e-12, `u changed on vertical crop: ${crop900.u} vs ${full.u}`);
    assert.ok(Math.abs(crop900.v - (full.v - 260)) < 1e-12, `v_crop=${crop900.v} want ${full.v - 260}`);
    const squashedV = full.v * (900 / 1400);
    assert.ok(Math.abs(crop900.v - squashedV) > 50, 'must NOT apply legacy ih/calH squash');

    // Exact inverse in _undistortPixel on cropped 1600x900 with roi_y = 260
    const rayCrop = ctx._undistortPixel(crop900.u, crop900.v, cam0Cal, 1600, 900, 260);
    for (let i = 0; i < 3; i++) {
        assert.ok(Math.abs(rayCrop[i] - rayFull[i]) < 1e-12, `ray[${i}] mismatch: ${rayCrop[i]} vs ${rayFull[i]}`);
    }

    // 3. Cropped 1600x1000 with roi_y = 0 at native width 1600 still does NOT squash vertically
    const crop1000 = ctx._projectCamPoint(pCam, cam0Cal, 1600, 1000, 0);
    assert.ok(Math.abs(crop1000.u - full.u) < 1e-12);
    assert.ok(Math.abs(crop1000.v - full.v) < 1e-12);

    // 4. Proportional uniform downscale (800x700, roi_y = 0) retains 0.5x scaling on both axes
    const down = ctx._projectCamPoint(pCam, cam0Cal, 800, 700, 0);
    assert.ok(Math.abs(down.u - full.u * 0.5) < 1e-12);
    assert.ok(Math.abs(down.v - full.v * 0.5) < 1e-12);
    const rayDown = ctx._undistortPixel(down.u, down.v, cam0Cal, 800, 700, 0);
    for (let i = 0; i < 3; i++) {
        assert.ok(Math.abs(rayDown[i] - rayFull[i]) < 1e-12);
    }

    // 5. Stereo 3D triangulation with asymmetric per-camera ROI offsets (cam0=260, cam1=240, H=900)
    const a = (-21.9 * Math.PI) / 180.0;
    const ca = Math.cos(a), sa = Math.sin(a);
    const rig = {
        cam0: cam0Cal,
        cam1: cam1Cal,
        stereo: {
            R_10: [[1, 0, 0], [0, ca, sa], [0, -sa, ca]],
            t_10: [0.001, 0.217, 0.089],
            R_world_from_cam0: [[1, 0, 0], [0, 0, 1], [0, -1, 0]],
        },
    };
    const pCam1 = [
        pCam[0] + rig.stereo.t_10[0],
        ca * pCam[1] + sa * pCam[2] + rig.stereo.t_10[1],
        -sa * pCam[1] + ca * pCam[2] + rig.stereo.t_10[2],
    ];
    const uv0Full = ctx._projectCamPoint(pCam, cam0Cal, 1600, 1400, 0);
    const uv1Full = ctx._projectCamPoint(pCam1, cam1Cal, 1600, 1400, 0);
    const triFull = ctx._triangulateStereoBall(
        { cx: uv0Full.u, cy: uv0Full.v },
        { cx: uv1Full.u, cy: uv1Full.v },
        'world', rig, 1600, 1400, 0, 0
    );
    const triCrop = ctx._triangulateStereoBall(
        { cx: uv0Full.u, cy: uv0Full.v - 260 },
        { cx: uv1Full.u, cy: uv1Full.v - 240 },
        'world', rig, 1600, 900, 260, 240
    );
    assert.ok(triFull && triCrop);
    assert.ok(Math.abs(triCrop.xM - triFull.xM) < 1e-9);
    assert.ok(Math.abs(triCrop.dM - triFull.dM) < 1e-9);
    assert.ok(Math.abs(triCrop.zM - triFull.zM) < 1e-9);
    assert.ok(triCrop.reprojPx < 1e-4);

    // 6. refreshCamStatus and renderCamResult propagate per-camera roi_y into v4CamRoiY
    ctx.fetchJson = async () => ({
        ok: true,
        data: {
            reachable: true,
            discovered: true,
            lock_busy: false,
            yolo_ready: true,
            cam0: { module: 'mira220 11-0054', video: '/dev/video8', width: 1600, height: 900, roi_y: 260 },
            cam1: { module: 'mira220 10-0054', video: '/dev/video0', width: 1600, height: 900, roi_y: 240 },
        },
    });
    await ctx.refreshCamStatus();
    assert.equal(vm.runInContext('v4CamRoiY.cam0', ctx), 260);
    assert.equal(vm.runInContext('v4CamRoiY.cam1', ctx), 240);
    assert.equal(vm.runInContext('v4CamHeight.cam0', ctx), 900);
    ctx.renderCamResult('cam0', { width: 1600, height: 1000, roi_y: 180, mean: 10, max: 20, sharpness: 5 });
    assert.equal(vm.runInContext('v4CamRoiY.cam0', ctx), 180);
    assert.equal(vm.runInContext('v4CamHeight.cam0', ctx), 1000);
    await ctx.refreshCamStatus();
    assert.equal(vm.runInContext('v4CamRoiY.cam0', ctx), 180, 'late status cannot move a captured image');
    ctx._showCalibrationPair({image_url: 'cal0.jpg'}, {image_url: 'cal1.jpg'});
    await ctx.refreshCamStatus();
    assert.equal(vm.runInContext('v4CamRoiY.cam0', ctx), 0);
    assert.equal(vm.runInContext('v4CamHeight.cam1', ctx), 1400);
    ctx._refreshLmReadyFeedOnce();
    assert.equal(vm.runInContext('v4CamRoiY.cam1', ctx), 240);
    assert.equal(vm.runInContext('v4CamHeight.cam0', ctx), 900);
    const nominal = ctx._projectCamPoint(pCam, null, 1600, 1400);
    const nominalDown = ctx._projectCamPoint(pCam, null, 800, 700);
    assert.equal(nominalDown.v, nominal.v * 0.5);
    assert.equal(nominalDown.u, nominal.u * 0.5);
});

test('SW-3 overlay canvas follows the contained image rather than stretching into letterbox bars', () => {
    const template = fs.readFileSync(path.join(__dirname, '../templates/board_v4.html'), 'utf8');
    for (const role of ['cam0', 'cam1']) {
        const canvas = template.match(new RegExp(`<canvas id="${role}-focus-canvas"[^>]*>`))[0];
        assert.match(canvas, /w-full/);
        assert.match(canvas, /height:auto/);
        assert.match(canvas, /top:50%; transform:translateY\(-50%\)/);
    }
});

function makeMockEl(initialClasses = []) {
    const cls = new Set(initialClasses);
    const attrs = {};
    return {
        checked: false,
        value: '',
        textContent: '',
        attrs,
        classList: {
            add: c => cls.add(c),
            remove: c => cls.delete(c),
            contains: c => cls.has(c),
            toggle: (c, force) => {
                const on = force === undefined ? !cls.has(c) : Boolean(force);
                if (on) cls.add(c);
                else cls.delete(c);
                return on;
            },
        },
        setAttribute: (k, v) => { attrs[k] = String(v); },
        getAttribute: k => attrs[k],
    };
}

function workspaceFixture(ids) {
    const els = Object.fromEntries(ids.map(id => [id, makeMockEl()]));
    const ctx = vm.createContext({
        document: {visibilityState: 'visible', addEventListener() {}, getElementById: id => els[id] || null},
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);
    for (const refresh of ['refreshBoardStatus', 'refreshCamStatus', 'refreshV4SessionConfig', 'refreshRaw12Status']) {
        ctx[refresh] = async () => {};
    }
    return {ctx, els};
}

test('SW-4 World Pose cannot fire a hidden or revoked flash; World-Only reports the imported solve in mm', async () => {
    const {ctx, els} = workspaceFixture([
        'raw12-use-strobe', 'raw12-strobe-confirm', 'raw12-delay-sec', 'raw12-manual-details',
        'raw12-output', 'guided-solve-summary', 'v4-exp-slider', 'raw12-world-placement',
    ]);
    ctx.setV4ActiveTab('calibration');
    ctx.setV4AdvancedMode(true);
    const calls = [];
    ctx.fetchJson = async (url, opts) => {
        calls.push([url, JSON.parse(opts.body)]);
        if (url.endsWith('/solve-world-only')) {
            return {data: {ok: true, solve: {world_3d_rms_mm: 0.1188}, lm_restart_required: true}};
        }
        return {data: {ok: false, disarmed: true, message: 'test capture'}};
    };
    const armManual = () => {
        els['raw12-manual-details'].open = true;
        els['raw12-use-strobe'].checked = true;
        els['raw12-strobe-confirm'].checked = true;
    };
    armManual();
    els['raw12-manual-details'].open = false;
    await ctx.captureRaw12WorldPose();
    assert.equal(calls.length, 0);
    armManual();
    await ctx.captureRaw12WorldPose();
    assert.equal(calls[0][1].confirm_live_flash, true);
    let tick;
    ctx.setTimeout = fn => { tick = fn; };
    for (const hide of [() => ctx.setV4ActiveTab('session'), () => ctx.setV4AdvancedMode(false)]) {
        armManual();
        els['raw12-delay-sec'].value = '1';
        const pending = ctx.captureRaw12WorldPose();
        hide();
        tick();
        await pending;
        assert.equal(calls.length, 1, 'countdown must not outlive visible confirmation');
        assert.equal(els['raw12-strobe-confirm'].checked, false);
        ctx.setV4ActiveTab('calibration');
    }
    els['v4-exp-slider'].value = '25000';
    await ctx.captureRaw12WorldPose();
    assert.deepEqual(calls[1], ['/api/v2/calibration/raw12/capture-world', {exposure_us: 25000, use_strobe: false}]);
    els['raw12-world-placement'].value = 'mat_flat';
    await ctx.solveRaw12WorldOnly();
    assert.deepEqual(calls[2], ['/api/v2/calibration/raw12/solve-world-only', {board_placement: 'mat_flat'}]);
    assert.match(els['guided-solve-summary'].textContent, /0\.119 mm.*Restart LM/);
    ctx.fetchJson = async () => ({data: {ok: false, error: 'VALIDATION_REJECTED', solve: {world_3d_rms_mm: 4}}});
    await ctx.solveRaw12WorldOnly();
    assert.match(els['guided-solve-summary'].textContent, /World-Only failed: VALIDATION_REJECTED/);
});

test('SW-4 Bench staircase never inherits Session approval or silently substitutes maximum current', async () => {
    const {ctx, els} = workspaceFixture(['v4-cal-confirm', 'v4-cal-amps', 'v4-bench-cal-amps',
        'v4-cal-summary', 'v4-cal-output', 'v4-cal-btn']);
    const calls = [];
    ctx.fetchJson = async (url, opts) => {
        calls.push([url, JSON.parse(opts.body)]);
        return {data: {ok: false, disarmed: false}};
    };
    els['v4-cal-confirm'].checked = true;
    els['v4-cal-amps'].value = '9';
    await ctx.runGuidedStrobeCal();
    els['v4-bench-cal-confirm'] = makeMockEl();
    for (const val of ['', '0', '1.9', '9.1']) {
        els['v4-bench-cal-confirm'].checked = true;
        els['v4-bench-cal-amps'].value = val;
        await ctx.runGuidedStrobeCal();
    }
    assert.equal(calls.length, 0);
    els['v4-bench-cal-confirm'].checked = true;
    els['v4-bench-cal-amps'].value = '4.5';
    await ctx.runGuidedStrobeCal();
    assert.equal(calls[0][0], '/api/v2/board/strobe-cal');
    assert.equal(calls[0][1].target_amps, 4.5);
    assert.equal(els['v4-bench-cal-confirm'].checked, false);
    assert.match(els['v4-cal-summary'].textContent, /DISARM UNVERIFIED/);

    els['v4-live-session-result'] = makeMockEl();
    els['v4-cal-amps'].value = '';
    ctx.setV4AdvancedMode(false);
    await ctx.startLiveContinuousSession();
    assert.equal(calls.length, 1);
    assert.match(els['v4-live-session-result'].textContent, /Target A/);
});

test('SW-4 single Stop LM stays available during Start and a late response cannot replace Stop feedback', async () => {
    const {ctx, els} = workspaceFixture(['v4-lm-start-btn', 'v4-lm-stop-btn', 'v4-sess-msg']);
    let reply;
    let refreshes = 0;
    ctx.refreshV4SessionConfig = async () => { refreshes++; };
    ctx.fetchJson = url => url.endsWith('/start') ? new Promise(resolve => { reply = resolve; })
        : Promise.resolve({data: {status: 'stopped', message: 'stop response'}});
    const starting = ctx.controlPitracLm('start');
    assert.equal(els['v4-lm-stop-btn'].disabled, false);
    await ctx.controlPitracLm('stop');
    reply({data: {status: 'started', message: 'late start response'}});
    await starting;
    assert.equal(refreshes, 2, 'also query actual LM state on late Start completion');
    assert.equal(els['v4-sess-msg'].textContent, 'stop response');
    assert.equal(els['v4-lm-stop-btn'].disabled, false);
});

test('SW-4 status exposes an active sweep on load; tab changes request Stop without hiding it', async () => {
    const {ctx, els} = workspaceFixture(['v4-panel-session', 'v4-panel-calibration', 'guided-stop-btn', 'guided-stream-status']);
    const stops = [];
    let active = true;
    ctx.fetchJson = async (url, opts) => {
        if (url.endsWith('/stop')) {
            stops.push(JSON.parse(opts.body).reason);
            return {data: {ok: !active, disarmed: !active, data: {use_strobe: true}}};
        }
        return {ok: true, data: {ok: true, active, use_strobe: true, disarmed: !active}};
    };
    ctx.setV4ActiveTab('session');
    await ctx.refreshGuidedCalStatus();
    assert.equal(els['v4-panel-calibration'].classList.contains('hidden'), false);
    assert.equal(els['guided-stop-btn'].disabled, false);
    ctx.setV4ActiveTab('session');
    await new Promise(resolve => setImmediate(resolve));
    assert.deepEqual(stops, ['TAB_SWITCH']);
    assert.equal(els['v4-panel-calibration'].classList.contains('hidden'), false);
    assert.equal(els['guided-stop-btn'].disabled, false);
    active = false;
    await ctx.stopGuidedSweep('USER_STOP');
    assert.match(els['guided-stream-status'].textContent, /verified DRY/);
    ctx.setV4ActiveTab('session');
    assert.equal(els['v4-panel-calibration'].classList.contains('hidden'), true);
});

test('SW-4 workspace tabs, persistent Advanced toggle, shared preview toolbar, overlay isolation & auth collapse', async () => {
    const htmlSrc = fs.readFileSync(path.join(__dirname, '../templates/board_v4.html'), 'utf8');
    assert.equal((htmlSrc.match(/id="cam0-img"/g) || []).length, 1);
    assert.equal((htmlSrc.match(/id="cam1-img"/g) || []).length, 1);
    assert.match(htmlSrc, /id="v4-advanced-toggle"/);
    assert.match(htmlSrc, /id="v4-tabs"/);
    assert.match(htmlSrc, /id="raw12-world-only-btn"/);

    const store = new Map();
    const advNodes = [makeMockEl(['v4-advanced-only', 'hidden']), makeMockEl(['v4-advanced-only', 'hidden'])];
    const clearOps = [];
    const mockCtx = {
        clearRect: (...a) => clearOps.push(a),
        save: () => {},
        restore: () => {},
        beginPath: () => {},
        moveTo: () => {},
        lineTo: () => {},
        stroke: () => {},
        setLineDash: () => {},
        fillRect: () => {},
        fillText: () => {},
        measureText: () => ({width: 20}),
    };
    const els = {
        'v4-advanced-toggle': makeMockEl(),
        'v4-tab-btn-session': makeMockEl(['tab-active']),
        'v4-tab-btn-calibration': makeMockEl(),
        'v4-tab-btn-bench': makeMockEl(['hidden']),
        'v4-panel-session': makeMockEl(),
        'v4-panel-calibration': makeMockEl(['hidden']),
        'v4-panel-bench': makeMockEl(['hidden']),
        'v4-preview-card': makeMockEl(),
        'v4-preview-swap-wrap': makeMockEl(['hidden']),
        'v4-preview-nir-wrap': makeMockEl(['hidden']),
        'v4-preview-nir-detail-wrap': makeMockEl(['hidden']),
        'v4-preview-exp-wrap': makeMockEl(['hidden']),
        'v4-preview-flash-wrap': makeMockEl(['v4-advanced-only', 'hidden']),
        'v4-preview-focus-bar': makeMockEl(['hidden']),
        'v4-preview-align-bar': makeMockEl(['hidden']),
        'v4-power-bar': makeMockEl(['hidden']),
        'v4-power-badge': makeMockEl(),
        'v4-focus-toggle': Object.assign(makeMockEl(), {checked: true}),
        'v4-align-toggle': Object.assign(makeMockEl(), {checked: true}),
        'v4-cal-confirm': Object.assign(makeMockEl(), {checked: false}),
        'v4-bench-cal-confirm': Object.assign(makeMockEl(), {checked: false}),
        'v4-auth-bar': makeMockEl(),
        'v4-auth-badge': makeMockEl(),
        'v4-auth-hint': makeMockEl(),
        'v4-auth-input-wrap': makeMockEl(),
        'v4-auth-token-input': Object.assign(makeMockEl(), {value: 'pin-9999'}),
        'v4-auth-expand-btn': makeMockEl(['hidden']),
        'cam0-focus-canvas': {width: 1600, height: 1400, getContext: () => mockCtx},
        'cam1-focus-canvas': {width: 1600, height: 1400, getContext: () => mockCtx},
        'cam0-img': {complete: true, naturalWidth: 1600, naturalHeight: 1400},
        'cam1-img': {complete: true, naturalWidth: 1600, naturalHeight: 1400},
    };
    const replacedHashes = [];
    const ctx = vm.createContext({
        AbortController,
        setTimeout,
        clearTimeout,
        localStorage: {
            getItem: k => (store.has(k) ? store.get(k) : null),
            setItem: (k, v) => store.set(k, String(v)),
        },
        sessionStorage: {getItem: () => '', setItem() {}, removeItem() {}},
        window: {
            location: {hash: ''},
            history: {replaceState: (_s, _t, h) => { ctx.window.location.hash = h; replacedHashes.push(h); }},
            addEventListener() {},
        },
        document: {
            addEventListener() {},
            getElementById: id => els[id] || null,
            querySelectorAll: sel => (sel === '.v4-advanced-only' ? advNodes : []),
            createElement: () => ({width: 0, height: 0, getContext: () => null}),
        },
    });
    vm.runInContext(fs.readFileSync(path.join(__dirname, '../static/js/board_v4.js'), 'utf8'), ctx);

    // 1. Default init: Advanced OFF, Session active, Bench & .v4-advanced-only hidden, minimal preview toolbar
    ctx._initV4Workspace();
    assert.equal(els['v4-advanced-toggle'].checked, false);
    assert.equal(els['v4-tab-btn-bench'].classList.contains('hidden'), true);
    assert.equal(advNodes.every(n => n.classList.contains('hidden')), true);
    assert.equal(els['v4-panel-session'].classList.contains('hidden'), false);
    assert.equal(els['v4-panel-calibration'].classList.contains('hidden'), true);
    assert.equal(els['v4-panel-bench'].classList.contains('hidden'), true);
    assert.equal(els['v4-preview-card'].classList.contains('hidden'), false);
    for (const id of ['v4-preview-swap-wrap', 'v4-preview-nir-wrap', 'v4-preview-exp-wrap',
                      'v4-preview-flash-wrap', 'v4-preview-focus-bar', 'v4-preview-align-bar']) {
        assert.equal(els[id].classList.contains('hidden'), true, `${id} should be hidden on Session (Normal)`);
    }
    // Focus & align overlays must NOT leak onto Session even when their checkboxes are checked
    assert.equal(ctx._isFocusOverlayEnabled(), false);
    assert.equal(ctx._isAlignGuideEnabled(), false);

    // 2. Switch to Calibration (Advanced still OFF): shared preview shows Focus/Align/Swap/NIR/Exposure
    ctx.setV4ActiveTab('calibration');
    assert.equal(els['v4-panel-session'].classList.contains('hidden'), true);
    assert.equal(els['v4-panel-calibration'].classList.contains('hidden'), false);
    assert.equal(els['v4-preview-card'].classList.contains('hidden'), false);
    for (const id of ['v4-preview-swap-wrap', 'v4-preview-nir-wrap', 'v4-preview-exp-wrap',
                      'v4-preview-focus-bar', 'v4-preview-align-bar']) {
        assert.equal(els[id].classList.contains('hidden'), false, `${id} must be visible on Calibration`);
    }
    assert.equal(els['v4-preview-flash-wrap'].classList.contains('hidden'), true);
    assert.equal(ctx._isFocusOverlayEnabled(), true);
    assert.equal(ctx._isAlignGuideEnabled(), true);

    // Returning to Session hides Calibration bars and clears overlay canvases
    clearOps.length = 0;
    ctx.setV4ActiveTab('session');
    assert.equal(els['v4-preview-focus-bar'].classList.contains('hidden'), true);
    assert.equal(ctx._isFocusOverlayEnabled(), false);
    assert.equal(ctx._isAlignGuideEnabled(), false);
    assert.ok(clearOps.length >= 2, 'cam0 and cam1 canvases must be cleared on return to Session');

    // 3. Toggling Advanced ON reveals Bench tab + .v4-advanced-only + Exposure/Flash on Session & persists
    els['v4-advanced-toggle'].checked = true;
    ctx.onV4AdvancedToggle();
    assert.equal(store.get('pitrac_v4_advanced_mode'), '1');
    assert.equal(els['v4-tab-btn-bench'].classList.contains('hidden'), false);
    assert.equal(advNodes.every(n => !n.classList.contains('hidden')), true);
    assert.equal(els['v4-preview-exp-wrap'].classList.contains('hidden'), false);
    assert.equal(els['v4-preview-flash-wrap'].classList.contains('hidden'), false);

    // Switch to Bench & Firmware: hides shared preview card, shows bench panel
    ctx._renderPowerPolicy({pause_reason: 'debug_stay_on', debug_stay_on: true, remaining_sec: 3600});
    vm.runInContext('v4LiveActive = true;', ctx);
    ctx.setV4ActiveTab('bench');
    assert.equal(vm.runInContext('v4LiveActive', ctx), false);
    assert.equal(els['v4-panel-bench'].classList.contains('hidden'), false);
    assert.equal(els['v4-preview-card'].classList.contains('hidden'), true);

    // Turning Advanced OFF while on Bench automatically switches back to Session and persists
    els['v4-advanced-toggle'].checked = false;
    ctx.onV4AdvancedToggle();
    assert.equal(store.get('pitrac_v4_advanced_mode'), '0');
    assert.equal(els['v4-tab-btn-bench'].classList.contains('hidden'), true);
    assert.equal(els['v4-panel-bench'].classList.contains('hidden'), true);
    assert.equal(els['v4-panel-session'].classList.contains('hidden'), false);
    assert.equal(els['v4-preview-card'].classList.contains('hidden'), false);
    assert.equal(els['v4-power-bar'].classList.contains('hidden'), true, 'paused power bar must hide immediately on exit from Bench');

    // 4. Power bar stays hidden in Normal mode when paused, but reveals itself if actively counting down
    ctx._renderPowerPolicy({pause_reason: 'debug_stay_on', debug_stay_on: true, remaining_sec: 3600});
    assert.equal(els['v4-power-bar'].classList.contains('hidden'), true);
    ctx._renderPowerPolicy({pause_reason: null, debug_stay_on: false, remaining_sec: 900});
    assert.equal(els['v4-power-bar'].classList.contains('hidden'), false);
    assert.match(els['v4-power-badge'].textContent, /Off in 15m 00s/);

    // 5. Operator auth bar auto-collapses once unlocked, expands on Lock
    ctx.refreshGuidedCalStatus = async () => {};
    ctx.fetchJson = async () => ({status: 200, ok: true, data: {ok: true}});
    await ctx.applyOperatorToken();
    assert.equal(els['v4-auth-input-wrap'].classList.contains('hidden'), true);
    assert.equal(els['v4-auth-hint'].classList.contains('hidden'), true);
    assert.equal(els['v4-auth-expand-btn'].classList.contains('hidden'), false);
    ctx.clearOperatorToken();
    assert.equal(els['v4-auth-input-wrap'].classList.contains('hidden'), false);
    assert.equal(els['v4-auth-expand-btn'].classList.contains('hidden'), true);
});

test('SW-4 setup.js routes strobe and calibration checklist links to /board-v4 on Board v4 and keeps legacy unchanged', () => {
    const setupSrc = fs.readFileSync(path.join(__dirname, '../static/js/setup.js'), 'utf8');
    const sampleSetup = {
        board_version: 4,
        strobe: {required: true, safe: false, reason: 'Needs strobe'},
        cameras: {
            camera1: {type: 'mira220', lens_calibrated: false, position_calibrated: false},
            camera2: {type: 'mira220', lens_calibrated: false, position_calibrated: false},
        },
    };
    const runRender = (boardV4Attr) => {
        const list = {innerHTML: ''};
        const ctx = vm.createContext({
            escapeHtml: s => String(s),
            api: async () => ({}),
            document: {
                addEventListener() {},
                body: {dataset: boardV4Attr ? {boardV4: boardV4Attr} : {}},
            },
            window: {},
        });
        vm.runInContext(setupSrc, ctx);
        ctx.renderSetupChecklist(list, ctx.setupChecklist(sampleSetup), {base: '/calibration'});
        return {
            checklistHtml: list.innerHTML,
            summaryHtml: ctx.setupSummaryHtml(sampleSetup, {}),
        };
    };

    const v4 = runRender('1');
    assert.match(v4.checklistHtml, /href="\/board-v4"/);
    assert.doesNotMatch(v4.checklistHtml, /href="\/calibration/);
    assert.match(v4.summaryHtml, /href="\/board-v4"/);

    // Non-v4 host preserves /calibration#strobe and /config#setup unchanged
    const legacy = runRender(null);
    assert.match(legacy.checklistHtml, /href="\/calibration#strobe"/);
    assert.match(legacy.summaryHtml, /href="\/config#setup"/);

    // The strobe lock above suppressed both camera actions.
    sampleSetup.strobe.safe = true;
    assert.match(runRender('1').checklistHtml, /href="\/board-v4#calibration"/);
    assert.match(runRender(null).checklistHtml, /href="\/calibration#lens-camera1"/);
});
