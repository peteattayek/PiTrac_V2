/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_dataset_archive.hpp -- Lossless offline replay & ML benchmark dataset
 * archiver for Board v4 (dual-Mira220 stereo).
 *
 * Opt-in only (enabled when PITRAC_V4_DATASET_DIR is set in pitrac_lm).
 * Archives per-shot bundles strictly AFTER simulator publish so live latency
 * is untouched:
 *   <dataset_dir>/rigs/rig_<sha256_16>.json       (immutable content-addressed rig snapshot)
 *   <dataset_dir>/attempts.jsonl                  (one line per non-idle join, clean or failed)
 *   <dataset_dir>/<utc>_<event_key>/
 *     cam0.raw12 / cam1.raw12                     (tight Y12P, 3,360,000 B when 12-bit active)
 *     cam0_grey8.pgm / cam1_grey8.pgm             (lossless 8-bit P5 PGM fed to vision)
 *     meta.json                                   (rig_sha256, pulse schedule, detections, result)
 *
 * Pure C++20 (zero OpenCV/Boost dependencies) so it compiles and unit-tests
 * identically under MSVC /W4 /WX and Raspberry Pi 5 ARM64 GCC -Werror.
 */

#pragma once

#include "camera_backend.hpp"
#include "shot_joiner.hpp"
#include "stereo_reconstructor.hpp"
#include "v2_shot_pipeline.hpp"
#include "v4_rig_loader.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace golf_sim::v4 {

struct DatasetArchiveMetadata {
    std::string tag;
    std::string captured_utc;      // Optional ISO-8601 UTC override; auto-filled if empty
    uint32_t shot_analogue_gain = 1;
    bool swap_cameras = false;
    std::optional<Vec3d> flight_dir_horiz_world;
    std::optional<int> beam_duty_pct;
    std::optional<bool> enable_c4;
    std::string ready_gate;        // "p6_required" | "mat_mark_bypass" (empty = null)
    std::optional<bool> require_ready_ball;
    std::string rig_file;          // Relative path from shot dir, e.g. "../rigs/rig_<hash16>.json"
    std::string rig_sha256;        // Full 64-hex-char SHA-256 of the immutable rig JSON payload
    // Finding 09 + 14 remaining capture provenance
    std::string input_source;      // e.g. "raw12", "grey8"
    std::string yolo_model_sha256;
    std::string spin_model_sha256;
    std::string pipeline_config_json; // Optional serialized JSON object of active config gates
    std::string session_id;
};

struct ReplayFrameEntry {
    uint8_t frame_index = 0;
    bool cam0_present = false;
    uint32_t cam0_width = 1600;
    uint32_t cam0_height = 1400;
    uint32_t cam0_roi_y = 0;
    uint32_t cam0_digital_gain = 1;
    std::optional<int> cam0_pedestal12;
    uint32_t cam0_seq = 0;
    int64_t cam0_ts_ns = 0;
    std::string cam0_raw12_file;
    std::string cam0_grey8_file;

    bool cam1_present = false;
    uint32_t cam1_width = 1600;
    uint32_t cam1_height = 1400;
    uint32_t cam1_roi_y = 0;
    uint32_t cam1_digital_gain = 1;
    std::optional<int> cam1_pedestal12;
    uint32_t cam1_seq = 0;
    int64_t cam1_ts_ns = 0;
    std::string cam1_raw12_file;
    std::string cam1_grey8_file;
};

struct ReplayShotMetadata {
    JoinedShotBundle bundle{};
    std::optional<Vec3d> flight_dir_horiz_world;
    std::optional<bool> enable_c4;
    std::optional<bool> enable_bg_subtraction;
    std::optional<int> beam_duty_pct;
    std::optional<int> live_applied_beam_duty_pct;
    std::string ready_gate;
    std::optional<bool> require_ready_ball;
    uint32_t shot_analogue_gain = 1;
    bool swap_cameras = false;
    std::string tag;
    std::string captured_utc;
    std::string session_id;
    std::string input_source;
    std::string yolo_model_sha256;
    std::string spin_model_sha256;
    std::string rig_file;
    std::string rig_sha256;

    // Frame 0 metadata from meta.json (preserved for 1-frame backward compatibility)
    bool cam0_present = false;
    uint32_t cam0_width = 1600;
    uint32_t cam0_height = 1400;
    uint32_t cam0_roi_y = 0;
    uint32_t cam0_digital_gain = 1;
    std::optional<int> cam0_pedestal12;
    std::string cam0_raw12_file;
    std::string cam0_grey8_file;

    bool cam1_present = false;
    uint32_t cam1_width = 1600;
    uint32_t cam1_height = 1400;
    uint32_t cam1_roi_y = 0;
    uint32_t cam1_digital_gain = 1;
    std::optional<int> cam1_pedestal12;
    std::string cam1_raw12_file;
    std::string cam1_grey8_file;

    // Per-frame archive entries (size 1 for legacy 1-frame bundles; 1..16 for multi-frame bursts)
    std::vector<ReplayFrameEntry> frames;

    // Archived live detections & pipeline result for parity comparison
    std::vector<BallDetection2D> cam0_detections;
    std::vector<BallDetection2D> cam1_detections;
    bool has_pipeline_result = false;
    V2ProcessedShot live_result{};

    // Legacy bundles missing newer provenance keys report them explicitly instead of silently defaulting
    std::vector<std::string> legacy_missing_fields;
};

struct ReplayOverrideOptions {
    bool use_raw12 = false;
    std::optional<Vec3d> flight_dir_override;
    std::optional<bool> enable_c4_override;
    std::optional<bool> enable_bg_sub_override;
};

struct ReplayResolvedInputs {
    std::string input_source;      // "raw12" or "grey8"
    Vec3d flight_dir_horiz_world = {1.0, 0.0, 0.0};
    bool enable_c4 = false;
    std::vector<std::string> override_notes;
    bool enable_bg_subtraction = true;
};

struct RigSnapshotRef {
    std::string sha256;            // Full 64-hex-char SHA-256 of serialized rig JSON
    std::string rel_path;          // Relative path from per-shot dir ("../rigs/rig_<hash16>.json")
    std::string abs_path;          // Full path on disk
};

struct DatasetArchiveFrameFileRefs {
    uint8_t frame_index = 0;
    std::string cam0_raw12_file;
    std::string cam1_raw12_file;
    std::string cam0_grey8_file;
    std::string cam1_grey8_file;
};

struct DatasetArchiveFileRefs {
    std::string cam0_raw12_file;
    std::string cam1_raw12_file;
    std::string cam0_grey8_file;
    std::string cam1_grey8_file;
    std::vector<DatasetArchiveFrameFileRefs> frames;
};

// Pure C++20 FIPS 180-4 SHA-256 (lowercase 64-char hex).
std::string ComputeSha256Hex(const void* data, size_t size);

// Sanitize an event_key (e.g. "s42:q7:g3") into a safe directory/filename token
// containing only [A-Za-z0-9_-] (no path separators, dots, or colons).
std::string SanitizeEventKeyForFilename(const std::string& event_key);

// Serialize the active Board v4 stereo/world calibration and physical witnesses to JSON.
std::string SerializeRigCalibrationJson(
    const StereoRigCalibration& rig,
    const PhysicalCameraWitness& cam0,
    const PhysicalCameraWitness& cam1,
    const BoardV4CalibrationLoadStatus& cal_status);

// Content-addressed immutable rig snapshot: writes <dataset_dir>/rigs/rig_<sha256_16>.json
// atomically if not already present (never overwrites an existing calibration snapshot).
bool WriteRigSnapshotFile(
    const std::string& dataset_dir,
    const StereoRigCalibration& rig,
    const PhysicalCameraWitness& cam0,
    const PhysicalCameraWitness& cam1,
    const BoardV4CalibrationLoadStatus& cal_status,
    RigSnapshotRef& ref_out,
    std::string& error_out);

// Append one RFC-8259 JSON line to <dataset_dir>/attempts.jsonl for EVERY non-idle join
// outcome (clean or failed/timed-out/ambiguous) so missed joins remain in the denominator.
bool AppendJoinAttemptLedger(
    const std::string& dataset_dir,
    const JoinedShotBundle& bundle,
    const V2ProcessedShot* shot_or_null,
    const std::string& shot_subdir_name,
    const DatasetArchiveMetadata& extra,
    std::string& error_out);

// Serialize full per-shot replay metadata (BoardShotReport + scheduled_pulses +
// frame metadata + live detections + live V2ProcessedShot) to strict RFC-8259 JSON.
std::string SerializeDatasetShotMetaJson(
    const JoinedShotBundle& bundle,
    const std::vector<BallDetection2D>& det0,
    const std::vector<BallDetection2D>& det1,
    const V2ProcessedShot& shot,
    const DatasetArchiveFileRefs& files,
    const DatasetArchiveMetadata& extra);

// Archive one joined shot bundle into <dataset_dir>/<utc>_<safe_event_key>/.
// Saves tight canonical .raw12 (when 12-bit data is present), lossless P5 _grey8.pgm,
// and atomic meta.json. Never throws.
bool ArchiveJoinedShotBundle(
    const std::string& dataset_dir,
    const JoinedShotBundle& bundle,
    const std::vector<BallDetection2D>& det0,
    const std::vector<BallDetection2D>& det1,
    const V2ProcessedShot& shot,
    const DatasetArchiveMetadata& extra,
    std::string& shot_dir_out,
    std::string& error_out);

// Pure C++20 replay metadata & rig parsers (shared by pitrac_v4_replay and MSVC tests).
bool ParseDatasetShotMetaJson(
    const std::string& meta_json,
    ReplayShotMetadata& out,
    std::string& error_out);

bool LoadRigCalibrationSnapshotJson(
    const std::string& rig_json,
    const std::string& expected_sha256,
    StereoRigCalibration& rig_out,
    std::string& actual_sha256_out,
    std::string& error_out);

// Verify all frames within an archived shot agree on vertical ROI and apply
// ApplyRoiToRigCalibration() once to the in-memory runtime rig when any frame
// has roi_y != 0 or height != 1400. Exact no-op for legacy 1600x1400 shots.
bool ApplyReplayShotRoiToRig(
    const ReplayShotMetadata& meta,
    StereoRigCalibration& rig_inout,
    std::string& error_out);

// Byte equality alone does not prove that corresponding pixels have the same (x,y).
inline bool ReplayRaw12MatchesGrey8(const RawFrame& unpacked, const RawFrame& grey,
                                    std::optional<int> archived_pedestal) {
    return unpacked.valid && grey.valid &&
           unpacked.width == grey.width && unpacked.height == grey.height &&
           (!archived_pedestal || unpacked.pedestal12 == *archived_pedestal) &&
           unpacked.data == grey.data;
}

bool ResolveReplayInputs(
    const std::string& shot_dir,
    const ReplayShotMetadata& meta,
    const ReplayOverrideOptions& opts,
    ReplayResolvedInputs& out,
    std::string& error_out);

// --pulses specifies timing only; it has no frame map of its own.
bool OverrideReplayPulseTiming(BoardShotReport& report, std::vector<ScheduledPulse> pulses,
                               std::string& error_out);

// P2-F3 shared replay truthfulness & parity helpers (used by pitrac_v4_replay and tests).
bool ValidateStandaloneReplayImageArgs(
    const std::string& cam0_path,
    const std::string& cam1_path,
    bool use_raw12,
    std::string& resolved_input_source_out,
    std::string& error_out);

std::string FormatReplayKinematicsLine(const V2ProcessedShot& shot);

bool CompareReplayParity(
    const V2ProcessedShot& replayed,
    const V2ProcessedShot& live_exp,
    std::string* diff_detail_out = nullptr);

}  // namespace golf_sim::v4
