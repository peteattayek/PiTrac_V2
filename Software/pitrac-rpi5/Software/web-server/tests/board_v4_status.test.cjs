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

test('configureTriggerMode sends alt_56/t1_a_20us defaults, custom path/gaps/preset selections, and rejects out-of-range path', async () => {
    const elements = {
        'v4-trig-opt-path-mm': {value: '38.0'},
        'v4-trig-opt-gaps': {value: 'alt_56'},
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

    // Defaults: alt_56 + 38.00 mm for 2a, default gaps for 2a-LUT, t1_a_20us for 2b
    await ctx.configureTriggerMode('optical');
    assert.match(elements['v4-diag-output'].textContent, /5×20 µs requested.*alt_56.*38\.00 mm.*scheduled pulses/);
    await ctx.configureTriggerMode('optical_lut');
    await ctx.configureTriggerMode('mic_only');
    assert.match(elements['v4-diag-output'].textContent, /t1_a_20us/);

    // Custom selections: alt_53 + 40.5 mm for 2a, t1_a for 2b
    elements['v4-trig-opt-path-mm'].value = '40.5';
    elements['v4-trig-opt-gaps'].value = 'alt_53';
    elements['v4-trig-mic-preset'].value = 't1_a';
    await ctx.configureTriggerMode('optical');
    await ctx.configureTriggerMode('mic_only');

    // Out-of-range optical path (< 20.0 or > 60.0) must be rejected without posting
    elements['v4-trig-opt-path-mm'].value = '19.5';
    await ctx.configureTriggerMode('optical');
    assert.match(elements['v4-diag-output'].textContent, /between 20\.0 and 60\.0/);
    elements['v4-trig-opt-path-mm'].value = '60.5';
    await ctx.configureTriggerMode('optical_lut');
    assert.match(elements['v4-diag-output'].textContent, /between 20\.0 and 60\.0/);
    for (const value of ['', '38.25']) {
        elements['v4-trig-opt-path-mm'].value = value;
        await ctx.configureTriggerMode('optical');
        assert.match(elements['v4-diag-output'].textContent, /ERROR/);
    }

    assert.equal(calls.length, 5);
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
        '/api/v2/board/configure-optical-pilot',
        {
            confirm_optical_pilot: true,
            path_hundredths_mm: 3800,
            pattern_mode: 'lut',
            gaps_preset: 'default',
        },
    ]);
    assert.deepEqual(calls[2], [
        '/api/v2/board/configure-mic-only',
        {confirm_mic_only: true, preset: 't1_a_20us'},
    ]);
    assert.deepEqual(calls[3], [
        '/api/v2/board/configure-optical-pilot',
        {
            confirm_optical_pilot: true,
            path_hundredths_mm: 4050,
            pattern_mode: 'short',
            short_width_us: 20,
            short_count: 5,
            gaps_preset: 'alt_53',
        },
    ]);
    assert.deepEqual(calls[4], [
        '/api/v2/board/configure-mic-only',
        {confirm_mic_only: true, preset: 't1_a'},
    ]);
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
