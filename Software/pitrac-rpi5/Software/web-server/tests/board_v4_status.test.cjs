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
    ctx.renderLiveOnce(state);
    await ctx.runLiveOnce('confirm');
    assert.equal(calls.length, 0);
    await ctx.runLiveOnce('calibrate');
    assert.equal(calls.length, 1);
    assert.equal(calls[0][1].confirm_live_cal,true);
    assert.equal(elements['v4-cal-confirm'].checked, false);
    ctx.renderLiveOnce({...state, phase:'confirm', request_id:'second'});
    ctx._clearBoardStatusIndicators('stale');
    await ctx.runLiveOnce('confirm');
    assert.equal(calls.length, 1);
    ctx.renderLiveOnce({...state, phase:'confirm', request_id:'second'});
    await ctx.runLiveOnce('confirm');
    await ctx.runLiveOnce('confirm');
    assert.equal(calls.length, 2);
    assert.deepEqual(calls[1], ['/api/v2/board/live-once/confirm', {request_id:'second',confirm_one_shot:true}]);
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
            live_once:{phase:'confirm',request_id:'next',remaining_ms:2000},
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
