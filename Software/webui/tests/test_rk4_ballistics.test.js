// SPDX-FileCopyrightText: 2026 PiTrac contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
"use strict";

const test = require("node:test");
const assert = require("node:assert/strict");
const { computeBallisticFlight, computeAirDensity, computeShotFlight } = require("../static/js/rk4_ballistics.js");

test("Live and History do not turn withheld measurements into zero-spin flight or a putt", () => {
  const shot = {speed_mph: 160, vla_deg: 11, hla_deg: 0, back_spin: 2500, side_spin: 0};
  assert.ok(computeShotFlight(shot).carry_yd >= 260);
  for (const field of Object.keys(shot)) {
    assert.equal(computeShotFlight({...shot, [field]: null}), null);
  }
  assert.equal(computeShotFlight({...shot, metric_validity: {spin: false}}), null);
  const roll = computeShotFlight({...shot, speed_mph: 8.5, vla_deg: 0.5, back_spin: null, side_spin: null});
  assertAllFinite(roll);
  assert.equal(roll.carry_yd, 0);
  assert.ok(roll.total_yd > 0);
});

function assertAllFinite(res) {
  for (const key of ["carry_yd", "total_yd", "apex_ft", "offline_yd", "landing_angle_deg", "flight_time_s"]) {
    assert.equal(typeof res[key], "number", `${key} must be a number`);
    assert.ok(Number.isFinite(res[key]), `${key} must be finite (got ${res[key]})`);
  }
  assert.ok(res.flight_time_s >= 0, `flight_time_s must be >= 0 (got ${res.flight_time_s})`);
  assert.ok(Array.isArray(res.points) && res.points.length >= 1, "points must be a non-empty array");
  for (const p of res.points) {
    assert.ok(Number.isFinite(p.x_yd) && Number.isFinite(p.y_yd) && Number.isFinite(p.z_ft));
  }
}

test("Driver (~160 mph / 11 deg / 2500 rpm) carries 260-280 yd", () => {
  const res = computeBallisticFlight({
    speed_mph: 160,
    vla_deg: 11,
    hla_deg: 0,
    back_spin_rpm: 2500,
    side_spin_rpm: 0,
  });
  assertAllFinite(res);
  assert.ok(res.carry_yd >= 260 && res.carry_yd <= 280, `Driver carry ${res.carry_yd} yd outside [260, 280]`);
  assert.ok(res.total_yd >= res.carry_yd, "Total distance must be >= carry");
  assert.ok(res.apex_ft >= 75 && res.apex_ft <= 125, `Driver apex ${res.apex_ft} ft out of bounds`);
  assert.ok(res.flight_time_s >= 5.0 && res.flight_time_s <= 8.0, `Driver hang time ${res.flight_time_s} s`);
  assert.equal(res.offline_yd, 0);
});

test("7-iron (~120 mph / 16 deg / 7000 rpm) carries 165-180 yd", () => {
  const res = computeBallisticFlight({
    speed_mph: 120,
    vla_deg: 16,
    hla_deg: 0,
    back_spin_rpm: 7000,
    side_spin_rpm: 0,
  });
  assertAllFinite(res);
  assert.ok(res.carry_yd >= 165 && res.carry_yd <= 180, `7-iron carry ${res.carry_yd} yd outside [165, 180]`);
  assert.ok(res.apex_ft >= 75 && res.apex_ft <= 115, `7-iron apex ${res.apex_ft} ft`);
  assert.ok(res.landing_angle_deg >= 44 && res.landing_angle_deg <= 58, `7-iron land ${res.landing_angle_deg} deg`);
});

test("Wedge (~95 mph / 26 deg / 9000 rpm) lands steeply with high spin", () => {
  const res = computeBallisticFlight({
    speed_mph: 95,
    vla_deg: 26,
    hla_deg: 0,
    back_spin_rpm: 9000,
    side_spin_rpm: 0,
  });
  assertAllFinite(res);
  assert.ok(res.carry_yd >= 105 && res.carry_yd <= 130, `Wedge carry ${res.carry_yd} yd`);
  assert.ok(res.landing_angle_deg >= 48, `Wedge landing angle ${res.landing_angle_deg} deg should be steep`);
  assert.ok(res.total_yd - res.carry_yd <= 3.0, "High-spin wedge should have minimal rollout");
});

test("Fade (+side spin) curves right (+offline_yd) and Draw (-side spin) curves left (-offline_yd) symmetrically", () => {
  const fade = computeBallisticFlight({
    speed_mph: 150,
    vla_deg: 12,
    hla_deg: 0,
    back_spin_rpm: 3000,
    side_spin_rpm: 1000,
  });
  const draw = computeBallisticFlight({
    speed_mph: 150,
    vla_deg: 12,
    hla_deg: 0,
    back_spin_rpm: 3000,
    side_spin_rpm: -1000,
  });
  assertAllFinite(fade);
  assertAllFinite(draw);
  assert.ok(fade.offline_yd > 10, `Fade should curve right (+), got ${fade.offline_yd}`);
  assert.ok(draw.offline_yd < -10, `Draw should curve left (-), got ${draw.offline_yd}`);
  assert.ok(Math.abs(fade.offline_yd + draw.offline_yd) < 0.2, "Fade and draw should be mirror-symmetric");

  // HLA right (+) and left (-) also preserve sign convention
  const push = computeBallisticFlight({
    speed_mph: 130,
    vla_deg: 14,
    hla_deg: 3.5,
    back_spin_rpm: 5000,
    side_spin_rpm: 0,
  });
  const pull = computeBallisticFlight({
    speed_mph: 130,
    vla_deg: 14,
    hla_deg: -3.5,
    back_spin_rpm: 5000,
    side_spin_rpm: 0,
  });
  assert.ok(push.offline_yd > 5 && pull.offline_yd < -5);
  assert.ok(Math.abs(push.offline_yd + pull.offline_yd) < 0.2);
});

test("Higher altitude lowers air density and increases driver carry", () => {
  const rhoSea = computeAirDensity(0, 70);
  const rhoDenver = computeAirDensity(5280, 70);
  assert.ok(rhoDenver < rhoSea && rhoSea > 1.15 && rhoSea < 1.25);

  const sea = computeBallisticFlight({
    speed_mph: 160,
    vla_deg: 11,
    hla_deg: 0,
    back_spin_rpm: 2500,
    side_spin_rpm: 0,
    altitude_ft: 0,
  });
  const denver = computeBallisticFlight({
    speed_mph: 160,
    vla_deg: 11,
    hla_deg: 0,
    back_spin_rpm: 2500,
    side_spin_rpm: 0,
    altitude_ft: 5280,
  });
  assert.ok(denver.carry_yd > sea.carry_yd + 3.0, `Expected altitude boost: ${denver.carry_yd} vs ${sea.carry_yd}`);
});

test("Putt (VLA = 0 deg, VLA <= 0.5 deg) and degenerate inputs produce zero NaNs and non-negative flight times", () => {
  const putt = computeBallisticFlight({
    speed_mph: 8.5,
    vla_deg: 0,
    hla_deg: 2.0,
    back_spin_rpm: -250,
    side_spin_rpm: 0,
  });
  assertAllFinite(putt);
  assert.equal(putt.carry_yd, 0);
  assert.equal(putt.apex_ft, 0);
  assert.equal(putt.flight_time_s, 0);
  assert.ok(putt.total_yd > 5 && putt.total_yd < 20, `Realistic putt roll: ${putt.total_yd} yd`);
  assert.ok(putt.offline_yd > 0, "Positive HLA putt should roll right (+offline_yd)");

  const lowVla = computeBallisticFlight({ speed_mph: 15, vla_deg: 0.4, hla_deg: -1, back_spin_rpm: 0, side_spin_rpm: 0 });
  assertAllFinite(lowVla);
  assert.equal(lowVla.carry_yd, 0);

  const zeroSpeed = computeBallisticFlight({ speed_mph: 0, vla_deg: 12, hla_deg: 0, back_spin_rpm: 3000, side_spin_rpm: 0 });
  assertAllFinite(zeroSpeed);
  assert.equal(zeroSpeed.carry_yd, 0);

  const nanInput = computeBallisticFlight({ speed_mph: NaN, vla_deg: NaN, hla_deg: undefined, back_spin_rpm: null, side_spin_rpm: NaN });
  assertAllFinite(nanInput);
  assert.equal(nanInput.carry_yd, 0);
});
