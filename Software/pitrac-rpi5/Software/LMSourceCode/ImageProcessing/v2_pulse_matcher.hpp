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
    kNonBallisticBounce = 5,    // Interior upward impulse / bounce incompatible with single ballistic arc
};

enum class TrajectoryModel {
    kAirborneBallistic = 0,     // Single continuous free-flight arc P(t) = p0 + v0*t - 0.5*g*t^2
    kMatRolling = 1,            // Rolling/linear-Z trajectory over measurable gravity-drop span (ballistic VLA withheld; verified stereo multi-frame putts publish vla=0.0 in V2ShotPipeline)
    kBounceOrImpulse = 2,       // Non-ballistic floor/mat bounce or vertical impulse within burst
    kAmbiguousRollVsFlight = 3, // Slow/flat low trajectory where roll vs airborne VLA cannot be separated
};

struct PulseMatchObservation {
    Vec3d world_m = {0.0, 0.0, 0.0};
    uint8_t frame_index = 0;
};

struct PulseMatchCandidate {
    std::vector<size_t> pulse_indices;
    std::vector<double> rel_dt_us;
    double rms_mm = 0.0;
    double speed_mps = 0.0;
    double vla_deg = 0.0;
    double hla_deg = 0.0;
};

struct PulseMatchConfig {
    double gravity_mps2 = 9.80665;
    double max_rms_residual_mm = 4.0;       // Physical 3D ballistic fit residual gate
    double tie_residual_margin_mm = 0.5;    // Base margin for competing assignments
    double position_uncertainty_mm = 1.0;   // Expected 1-sigma 3D stereo observation noise floor (Finding 17)
    double ambiguous_noise_floor_scale_n3 = 1.5;    // Statistical noise floor multiplier for N=3 (1-DoF)
    double ambiguous_noise_floor_scale_n4plus = 1.2; // Statistical noise floor multiplier for N>=4
    double dt_equality_tol_us = 1.0;        // Relative dt_ij considered identical within 1 us
    int max_interior_skips = 2;             // Max missed interior strobe detections between obs
    int max_total_interior_skips = 2;       // Max cumulative interior skips across all gaps (< 0 disables)
    double timing_uncertainty_us = 10.0;    // Nominal scheduled midpoint timing uncertainty
    double min_roll_gravity_drop_mm = 4.0;  // Minimum 0.5*g*T^2 separation before testing linear roll vs flight
    // Target forward unit vector in horizontal world plane (+X for RH, -X for LH)
    Vec3d flight_dir_horiz_world = {1.0, 0.0, 0.0};
};

struct PulseMatchResult {
    PulseMatchStatus status = PulseMatchStatus::kInsufficientData;
    TrajectoryModel trajectory_model = TrajectoryModel::kAirborneBallistic;
    bool kinematics_valid = false;
    bool vla_supported = true;
    bool absolute_slot_resolved = false;

    // Relative timestamps from first matched observation (us): always valid when kinematics_valid
    std::vector<double> relative_dt_us;
    // Nominal scheduled midpoints for each observation (only populated when absolute_slot_resolved)
    std::optional<std::vector<size_t>> matched_pulse_indices;
    std::optional<std::vector<double>> nominal_scheduled_midpoints_us;

    // Explicit launch velocity reference (Finding 21): velocity is instantaneous ballistic
    // derivative evaluated at the first observed pulse nominal midpoint.
    std::string velocity_reference = "FIRST_OBSERVED_PULSE_MIDPOINT";
    std::optional<uint8_t> first_observed_pulse_slot;
    std::optional<double> first_observed_midpoint_us;
    double observed_span_us = 0.0;

    Vec3d p0_m = {0.0, 0.0, 0.0};
    Vec3d velocity_mps = {0.0, 0.0, 0.0};   // World velocity (+X target, +Y depth, +Z up)
    double speed_mps = 0.0;
    double vla_deg = 0.0;
    double hla_deg = 0.0;
    double rms_residual_mm = 0.0;
    double z_rms_ballistic_mm = 0.0;
    double z_rms_linear_mm = 0.0;
    double z_rms_bounce_mm = 0.0;
    double gravity_drop_mm = 0.0;
    double along_track_accel_mps2 = 0.0;
    double max_upward_vz_jump_mps = 0.0;
    std::optional<double> second_best_distinct_rms_mm;
    std::vector<PulseMatchCandidate> competing_candidates;
    double speed_sigma_mps = 0.0;           // Propagated from timing_uncertainty_us
    std::optional<double> v_beam_consistency_ratio;  // Diagnostic ONLY (never ground truth)
    std::string reason;
};

// Match ordered 3D world ball observations (meters, +X target, +Y depth, +Z up) with
// per-observation frame_index (enforcing scheduled_pulses[k].frame_index == obs[i].frame_index).
PulseMatchResult MatchPulsesPhysical3D(
    const std::vector<PulseMatchObservation>& observations,
    const std::vector<ScheduledPulse>& scheduled_pulses,
    const PulseMatchConfig& cfg = {},
    std::optional<double> v_beam_diagnostic_mps = std::nullopt);

// Legacy 1-frame overload (all observations assigned frame_index = 0).
PulseMatchResult MatchPulsesPhysical3D(
    const std::vector<Vec3d>& observations_world_m,
    const std::vector<ScheduledPulse>& scheduled_pulses,
    const PulseMatchConfig& cfg = {},
    std::optional<double> v_beam_diagnostic_mps = std::nullopt);

}  // namespace golf_sim::v4
