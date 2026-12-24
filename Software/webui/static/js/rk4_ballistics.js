// SPDX-FileCopyrightText: 2026 PiTrac contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
/**
 * Pure-JS 3D RK4 Golf Ballistic Flight Calculator (Nathan / Quintavalla model).
 *
 * Right-handed internal frame: +x downrange, +y_L left, +z up.
 * Public output convention matches golf launch monitors:
 *   x_yd >= 0 downrange, y_yd > 0 right of target (fade / push), z_ft >= 0 height.
 */
(function (root, factory) {
  const api = factory();
  if (typeof module === "object" && module.exports) {
    module.exports = api;
  }
  root.PiTracBallistics = api;
})(typeof globalThis !== "undefined" ? globalThis : this, function () {
  "use strict";

  const MASS_KG = 0.0459262;
  const RADIUS_M = 0.021335;
  const DIAMETER_M = 2.0 * RADIUS_M;
  const AREA_M2 = Math.PI * RADIUS_M * RADIUS_M;
  const G_MPS2 = 9.80665;
  const SPIN_TAU_S = 25.0;
  const DT_S = 0.01;
  const MAX_FLIGHT_S = 20.0;

  const MPH_TO_MPS = 0.44704;
  const M_TO_YD = 1.0936132983377078;
  const M_TO_FT = 3.280839895013123;
  const DEG_TO_RAD = Math.PI / 180.0;
  const RAD_TO_DEG = 180.0 / Math.PI;
  const RPM_TO_RAD_S = (2.0 * Math.PI) / 60.0;

  function finiteOr(val, fallback) {
    const n = Number(val);
    return Number.isFinite(n) ? n : fallback;
  }

  function computeAirProperties(altitudeFt, tempF) {
    const altM = Math.max(-500.0, Math.min(10000.0, finiteOr(altitudeFt, 0.0) * 0.3048));
    const tempK = Math.max(220.0, Math.min(335.0, (finiteOr(tempF, 70.0) - 32.0) * (5.0 / 9.0) + 273.15));
    const pressurePa = 101325.0 * Math.pow(Math.max(0.1, 1.0 - 2.25577e-5 * altM), 5.25588);
    const rho = pressurePa / (287.058 * tempK);
    const mu = 1.716e-5 * Math.pow(tempK / 273.15, 1.5) * ((273.15 + 110.4) / (tempK + 110.4));
    return { rho, mu };
  }

  function computeAirDensity(altitudeFt, tempF) {
    return computeAirProperties(altitudeFt, tempF).rho;
  }

  /**
   * Nathan / Quintavalla dimpled golf ball aerodynamic coefficients.
   * Smooth dimple drag crisis across Re in [50k, 100k] plus spin-induced drag and lift.
   */
  function aeroCoeffs(speedMps, omegaMagRadS, rho, mu) {
    if (speedMps <= 1e-4) {
      return { cd: 0.5, cl: 0.0 };
    }
    const re = (rho * speedMps * DIAMETER_M) / mu;
    const s = Math.max(0.0, (omegaMagRadS * RADIUS_M) / speedMps);

    let cd0;
    if (re <= 50000.0) {
      cd0 = 0.50;
    } else if (re < 100000.0) {
      const u = (re - 50000.0) / 50000.0;
      const smooth = u * u * (3.0 - 2.0 * u);
      cd0 = 0.50 - (0.50 - 0.215) * smooth;
    } else {
      // Tour-dimple supercritical drag taper at driver speeds (Re ~150k..220k).
      const excess = Math.min(1.0, (re - 100000.0) / 110000.0);
      cd0 = 0.210 - 0.018 * excess;
    }
    const cd = cd0 + 0.17 * Math.min(s, 0.55);

    // Smooth monotonic Nathan/Quintavalla Magnus lift (0 at S=0, ~0.155 at driver S~0.08, ~0.30 at wedge).
    const cl = s > 1e-6 ? Math.min(0.305, s / (0.31 + 2.45 * s)) : 0.0;
    return { cd, cl };
  }

  function round1(n) {
    const r = Math.round(n * 10.0) / 10.0;
    return Object.is(r, -0) ? 0.0 : r;
  }

  function round2(n) {
    const r = Math.round(n * 100.0) / 100.0;
    return Object.is(r, -0) ? 0.0 : r;
  }

  function computePuttRoll(speedMps, hlaRad) {
    // Standard ~Stimp 10 green effective rolling deceleration (~0.78 m/s^2).
    const decel = 0.78;
    const rollM = (speedMps * speedMps) / (2.0 * decel);
    const totalYd = rollM * M_TO_YD;
    const cosH = Math.cos(hlaRad);
    const sinH = Math.sin(hlaRad);
    const steps = 16;
    const points = [];
    for (let i = 0; i <= steps; i++) {
      const frac = i / steps;
      const dYd = totalYd * frac;
      points.push({
        x_yd: round2(dYd * cosH),
        y_yd: round2(dYd * sinH),
        z_ft: 0.0,
      });
    }
    return {
      carry_yd: 0.0,
      total_yd: round1(totalYd),
      apex_ft: 0.0,
      offline_yd: round1(totalYd * sinH),
      landing_angle_deg: 0.0,
      flight_time_s: 0.0,
      points,
    };
  }

  /**
   * Estimate realistic fairway rollout from landing speed, descent angle, and remaining backspin.
   */
  function estimateRolloutYd(landingSpeedMps, landingAngleDeg, backSpinRpm, flightTimeS) {
    if (landingSpeedMps <= 0.5) return 0.0;
    const decSpin = Math.max(0.0, backSpinRpm) * Math.exp(-flightTimeS / SPIN_TAU_S);
    const vh = landingSpeedMps * Math.cos(landingAngleDeg * DEG_TO_RAD);
    // Shallower descent & lower backspin roll farther; steep high-spin wedges stop quickly.
    const angleFactor = Math.max(0.0, (55.0 - landingAngleDeg) / 30.0);
    const spinBrake = 1.0 / (1.0 + Math.pow(decSpin / 3800.0, 1.6));
    const rollM = Math.max(0.0, Math.min(45.0, 0.42 * vh * angleFactor * spinBrake));
    return rollM * M_TO_YD;
  }

  function computeBallisticFlight(input) {
    const inp = input || {};
    const speedMph = finiteOr(inp.speed_mph, 0.0);
    const vlaDeg = finiteOr(inp.vla_deg, 0.0);
    const hlaDeg = finiteOr(inp.hla_deg, 0.0);
    const backSpinRpm = finiteOr(inp.back_spin_rpm, 0.0);
    const sideSpinRpm = finiteOr(inp.side_spin_rpm, 0.0);
    const altitudeFt = finiteOr(inp.altitude_ft, 0.0);
    const tempF = finiteOr(inp.temp_f, 70.0);

    if (speedMph <= 0.05) {
      return {
        carry_yd: 0.0,
        total_yd: 0.0,
        apex_ft: 0.0,
        offline_yd: 0.0,
        landing_angle_deg: 0.0,
        flight_time_s: 0.0,
        points: [{ x_yd: 0.0, y_yd: 0.0, z_ft: 0.0 }],
      };
    }

    const v0 = speedMph * MPH_TO_MPS;
    const hlaRad = hlaDeg * DEG_TO_RAD;

    // Ground roll / putt path: avoid negative flight times or NaNs.
    if (vlaDeg <= 0.5) {
      return computePuttRoll(v0, hlaRad);
    }

    const vlaRad = Math.min(85.0, vlaDeg) * DEG_TO_RAD;
    const { rho, mu } = computeAirProperties(altitudeFt, tempF);
    const dragFactor = (0.5 * rho * AREA_M2) / MASS_KG;

    // Internal right-handed coordinates: +x downrange, +yL left, +z up.
    // Positive HLA aims right (-yL).
    let x = 0.0;
    let yL = 0.0;
    let z = 0.0;
    let vx = v0 * Math.cos(vlaRad) * Math.cos(hlaRad);
    let vyL = -v0 * Math.cos(vlaRad) * Math.sin(hlaRad);
    let vz = v0 * Math.sin(vlaRad);

    // Initial spin vector in right-handed frame:
    //   Backspin > 0 -> omega along (-sin(hla), -cos(hla), 0) so omega x v lifts +z.
    //   Sidespin > 0 (slice/fade) -> omega along (0, 0, -1) so omega x v curves right (-yL).
    const omegaBack = backSpinRpm * RPM_TO_RAD_S;
    const omegaSide = sideSpinRpm * RPM_TO_RAD_S;
    const wx0 = -omegaBack * Math.sin(hlaRad);
    const wy0 = -omegaBack * Math.cos(hlaRad);
    const wz0 = -omegaSide;
    const omega0Mag = Math.hypot(wx0, wy0, wz0);

    function accel(t, pvx, pvyL, pvz) {
      const v = Math.hypot(pvx, pvyL, pvz);
      if (v <= 1e-6) {
        return [0.0, 0.0, -G_MPS2];
      }
      const decay = Math.exp(-t / SPIN_TAU_S);
      const omegaMag = omega0Mag * decay;
      const { cd, cl } = aeroCoeffs(v, omegaMag, rho, mu);

      // Drag opposes velocity.
      const kDrag = -dragFactor * cd * v;
      let ax = kDrag * pvx;
      let ayL = kDrag * pvyL;
      let az = kDrag * pvz - G_MPS2;

      // Magnus acceleration along unit(omega x v) with magnitude 0.5*rho*A*Cl*v^2 / m.
      if (omegaMag > 1e-6 && cl > 0.0) {
        const wx = wx0 * decay;
        const wy = wy0 * decay;
        const wz = wz0 * decay;
        const cx = wy * pvz - wz * pvyL;
        const cy = wz * pvx - wx * pvz;
        const cz = wx * pvyL - wy * pvx;
        const cMag = Math.hypot(cx, cy, cz);
        if (cMag > 1e-9) {
          const kLift = (dragFactor * cl * v * v) / cMag;
          ax += kLift * cx;
          ayL += kLift * cy;
          az += kLift * cz;
        }
      }
      return [ax, ayL, az];
    }

    let t = 0.0;
    let apexM = 0.0;
    const rawPoints = [{ x_yd: 0.0, y_yd: 0.0, z_ft: 0.0 }];
    let step = 0;

    while (t < MAX_FLIGHT_S) {
      const prevX = x;
      const prevYL = yL;
      const prevZ = z;
      const prevVx = vx;
      const prevVyL = vyL;
      const prevVz = vz;
      const prevT = t;

      const [a1x, a1y, a1z] = accel(t, vx, vyL, vz);

      const vx2 = vx + 0.5 * DT_S * a1x;
      const vy2 = vyL + 0.5 * DT_S * a1y;
      const vz2 = vz + 0.5 * DT_S * a1z;
      const [a2x, a2y, a2z] = accel(t + 0.5 * DT_S, vx2, vy2, vz2);

      const vx3 = vx + 0.5 * DT_S * a2x;
      const vy3 = vyL + 0.5 * DT_S * a2y;
      const vz3 = vz + 0.5 * DT_S * a2z;
      const [a3x, a3y, a3z] = accel(t + 0.5 * DT_S, vx3, vy3, vz3);

      const vx4 = vx + DT_S * a3x;
      const vy4 = vyL + DT_S * a3y;
      const vz4 = vz + DT_S * a3z;
      const [a4x, a4y, a4z] = accel(t + DT_S, vx4, vy4, vz4);

      x += (DT_S / 6.0) * (vx + 2.0 * vx2 + 2.0 * vx3 + vx4);
      yL += (DT_S / 6.0) * (vyL + 2.0 * vy2 + 2.0 * vy3 + vy4);
      z += (DT_S / 6.0) * (vz + 2.0 * vz2 + 2.0 * vz3 + vz4);
      vx += (DT_S / 6.0) * (a1x + 2.0 * a2x + 2.0 * a3x + a4x);
      vyL += (DT_S / 6.0) * (a1y + 2.0 * a2y + 2.0 * a3y + a4y);
      vz += (DT_S / 6.0) * (a1z + 2.0 * a2z + 2.0 * a3z + a4z);
      t += DT_S;
      step += 1;

      if (z > apexM) apexM = z;

      if (z <= 0.0 && step > 0) {
        const dz = prevZ - z;
        const alpha = dz > 1e-12 ? Math.max(0.0, Math.min(1.0, prevZ / dz)) : 1.0;
        x = prevX + alpha * (x - prevX);
        yL = prevYL + alpha * (yL - prevYL);
        z = 0.0;
        vx = prevVx + alpha * (vx - prevVx);
        vyL = prevVyL + alpha * (vyL - prevVyL);
        vz = prevVz + alpha * (vz - prevVz);
        t = prevT + alpha * DT_S;
        rawPoints.push({
          x_yd: round2(x * M_TO_YD),
          y_yd: round2(-yL * M_TO_YD),
          z_ft: 0.0,
        });
        break;
      }

      if (step % 5 === 0) {
        rawPoints.push({
          x_yd: round2(x * M_TO_YD),
          y_yd: round2(-yL * M_TO_YD),
          z_ft: round2(Math.max(0.0, z) * M_TO_FT),
        });
      }
    }

    const carryYd = Math.hypot(x, yL) * M_TO_YD;
    const offlineYd = -yL * M_TO_YD;
    const vh = Math.hypot(vx, vyL);
    const landingAngleDeg = vh > 1e-6 ? Math.atan2(Math.abs(vz), vh) * RAD_TO_DEG : 90.0;
    const landingSpeedMps = Math.hypot(vx, vyL, vz);
    const rolloutYd = estimateRolloutYd(landingSpeedMps, landingAngleDeg, backSpinRpm, t);
    const totalYd = carryYd + rolloutYd;

    return {
      carry_yd: round1(carryYd),
      total_yd: round1(totalYd),
      apex_ft: round1(apexM * M_TO_FT),
      offline_yd: round1(offlineYd),
      landing_angle_deg: round1(landingAngleDeg),
      flight_time_s: round2(Math.max(0.0, t)),
      points: rawPoints,
    };
  }

  // The model's optional zero defaults are for explicit simulations only.
  // Never substitute zero for a missing measurement in Live or History.
  function computeShotFlight(shot) {
    if (!shot || ![shot.speed_mph, shot.vla_deg, shot.hla_deg].every(Number.isFinite)) return null;
    const valid = shot.metric_validity || {};
    if (valid.speed === false || valid.vla === false || valid.hla === false) return null;
    if (shot.vla_deg > 0.5 &&
        (valid.spin === false || ![shot.back_spin, shot.side_spin].every(Number.isFinite))) return null;
    return computeBallisticFlight({
      speed_mph: shot.speed_mph,
      vla_deg: shot.vla_deg,
      hla_deg: shot.hla_deg,
      back_spin_rpm: shot.back_spin,
      side_spin_rpm: shot.side_spin,
    });
  }

  return {
    computeBallisticFlight,
    computeShotFlight,
    computeAirDensity,
  };
});
