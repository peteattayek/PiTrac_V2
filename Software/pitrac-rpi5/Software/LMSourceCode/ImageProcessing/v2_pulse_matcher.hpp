/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v2_pulse_matcher.hpp -- Physical-space strobe pulse timestamp assignment (Rev 3.1 §7 D3).
 *
 * Key invariants:
 * - Uses nominal scheduled midpoints t_nom[k] = t_start[k] + 0.5 * width[k]
 *   (explicitly labelled nominal scheduled midpoint, NOT measured optical center-of-light).
 * - Respects disabled LUT slots (which keep scheduled positions, so intervals can be non-uniform)
 *   and missing leading/trailing detections.
 * - Matches in physical 3D space (meters, seconds) with gravity — never dividing pixels by m/s.
 * - Exact tie rule:
 *   * If competing absolute-slot assignments share IDENTICAL relative intervals dt_ij
 *     (uniform shift invariance), retains observable relative kinematics (v0, speed, VLA, HLA)
 *     with absolute_slot_resolved = false (never fabricating an absolute pulse index k0).
 *   * If competing tied assignments yield DIFFERENT dt_ij with indistinguishable residuals,
 *     rejects as PulseMatchStatus::kAmbiguousTiming!
 */

#pragma once

#include "v4_board_client.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace golf_sim::v4 {

using Vec3d = std::array<double, 3>;

enum class PulseMatchStatus {
    kMatchedExact = 0,          // Unique best slot assignment with low physical residual
    kMatchedRelativeOnly = 1,   // Competing shifts share identical dt_ij; kinematics valid, k0 omitted
    kAmbiguousTiming = 2,       // Competing assignments have DIFFERENT dt_ij within tie tolerance
    kInsufficientData = 3,      // Fewer than 2 observations or fewer scheduled pulses than observations
    kResidualTooHigh = 4,       // Best fit exceeds physical residual gate
};

struct PulseMatchConfig {
    double gravity_mps2 = 9.80665;
    double max_rms_residual_mm = 4.0;       // Physical 3D ballistic fit residual gate
    double tie_residual_margin_mm = 0.5;    // Competing assignments within this margin are tied
    double dt_equality_tol_us = 1.0;        // Relative dt_ij considered identical within 1 us
    int max_interior_skips = 2;             // Max missed interior strobe detections between obs
    double timing_uncertainty_us = 10.0;    // Nominal scheduled midpoint timing uncertainty
    // Target forward unit vector in horizontal world plane (+X for RH, -X for LH)
    Vec3d flight_dir_horiz_world = {1.0, 0.0, 0.0};
};

struct PulseMatchResult {
    PulseMatchStatus status = PulseMatchStatus::kInsufficientData;
    bool kinematics_valid = false;
    bool absolute_slot_resolved = false;

    // Relative timestamps from first matched observation (us): always valid when kinematics_valid
    std::vector<double> relative_dt_us;
    // Nominal scheduled midpoints for each observation (only populated when absolute_slot_resolved)
    std::optional<std::vector<size_t>> matched_pulse_indices;
    std::optional<std::vector<double>> nominal_scheduled_midpoints_us;

    Vec3d p0_m = {0.0, 0.0, 0.0};
    Vec3d velocity_mps = {0.0, 0.0, 0.0};   // World velocity (+X target, +Y depth, +Z up)
    double speed_mps = 0.0;
    double vla_deg = 0.0;
    double hla_deg = 0.0;
    double rms_residual_mm = 0.0;
    double speed_sigma_mps = 0.0;           // Propagated from timing_uncertainty_us
    std::optional<double> v_beam_consistency_ratio;  // Diagnostic ONLY (never ground truth)
    std::string reason;
};

// Match ordered 3D world ball observations (meters, +X target, +Y depth, +Z up) to
// the MCU report's scheduled pulses.
PulseMatchResult MatchPulsesPhysical3D(
    const std::vector<Vec3d>& observations_world_m,
    const std::vector<ScheduledPulse>& scheduled_pulses,
    const PulseMatchConfig& cfg = {},
    std::optional<double> v_beam_diagnostic_mps = std::nullopt);

}  // namespace golf_sim::v4
