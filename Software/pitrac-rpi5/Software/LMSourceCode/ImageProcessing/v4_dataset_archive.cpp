/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_dataset_archive.hpp"
#include "v4l2_mira220_backend.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <sstream>

#ifndef _WIN32
#include <grp.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace golf_sim::v4 {

namespace {

namespace fs = std::filesystem;

#ifndef _WIN32
bool ExpectedSharedGroupId(const fs::path& p, gid_t& gid_out) {
    // Under production /var/lib/pitrac/shots, enforce the pitrac-web shared group when present;
    // otherwise check against parent directory GID when parent has setgid enabled.
    const std::string ps = p.string();
    if (ps.rfind("/var/lib/pitrac/", 0) == 0) {
        if (struct group* gr = ::getgrnam("pitrac-web")) {
            gid_out = gr->gr_gid;
            return true;
        }
    }
    struct stat pst{};
    const fs::path parent = p.parent_path();
    if (!parent.empty() && ::stat(parent.c_str(), &pst) == 0 && (pst.st_mode & S_ISGID) != 0) {
        gid_out = pst.st_gid;
        return true;
    }
    return false;
}
#endif

bool EnsureSharedDirPerms(const fs::path& p, std::string& error_out) {
#ifndef _WIN32
    gid_t exp_gid = 0;
    const bool check_gid = ExpectedSharedGroupId(p, exp_gid);
    if (check_gid) {
        const int chown_rc = ::chown(p.c_str(), static_cast<uid_t>(-1), exp_gid);
        (void)chown_rc;
    }
    (void)::chmod(p.c_str(), 02775);
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) {
        error_out = "Provisioning error: cannot stat shared dataset dir " + p.string();
        return false;
    }
    if (check_gid && st.st_gid != exp_gid) {
        error_out = "Provisioning error: shared dataset dir group GID mismatch (expected shared group): " + p.string();
        return false;
    }
    if (::access(p.c_str(), R_OK | W_OK | X_OK) != 0 ||
        (st.st_mode & (S_IRGRP | S_IWGRP | S_IXGRP)) != (S_IRGRP | S_IWGRP | S_IXGRP)) {
        error_out = "Provisioning error: shared dataset dir lacks group rwx permissions (expected 2775): " + p.string();
        return false;
    }
    return true;
#else
    (void)p;
    (void)error_out;
    return true;
#endif
}

bool EnsureSharedFilePerms(const fs::path& p, std::string& error_out) {
#ifndef _WIN32
    gid_t exp_gid = 0;
    const bool check_gid = ExpectedSharedGroupId(p, exp_gid);
    if (check_gid) {
        const int chown_rc = ::chown(p.c_str(), static_cast<uid_t>(-1), exp_gid);
        (void)chown_rc;
    }
    (void)::chmod(p.c_str(), 0664);
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) {
        error_out = "Provisioning error: cannot stat shared dataset file " + p.string();
        return false;
    }
    if (check_gid && st.st_gid != exp_gid) {
        error_out = "Provisioning error: shared dataset file group GID mismatch (expected shared group): " + p.string();
        return false;
    }
    if (::access(p.c_str(), R_OK | W_OK) != 0 ||
        (st.st_mode & (S_IRGRP | S_IWGRP)) != (S_IRGRP | S_IWGRP)) {
        error_out = "Provisioning error: shared dataset file lacks group rw permissions (expected 0664): " + p.string();
        return false;
    }
    return true;
#else
    (void)p;
    (void)error_out;
    return true;
#endif
}

inline uint32_t RotR32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

const char* JoinOutcomeStr(JoinOutcome o) {
    switch (o) {
        case JoinOutcome::kJoinedClean:               return "JOINED_CLEAN";
        case JoinOutcome::kTimeoutMissingInputs:      return "TIMEOUT_MISSING_INPUTS";
        case JoinOutcome::kCameraTimeoutReported:     return "CAMERA_TIMEOUT_REPORTED";
        case JoinOutcome::kBurstNotComplete:          return "BURST_NOT_COMPLETE";
        case JoinOutcome::kFrameIntegrityError:       return "FRAME_INTEGRITY_ERROR";
        case JoinOutcome::kStaleOrOutOfEpochFrame:    return "STALE_OR_OUT_OF_EPOCH_FRAME";
        case JoinOutcome::kExtraFrameAnomaly:         return "EXTRA_FRAME_ANOMALY";
        case JoinOutcome::kDuplicateReport:           return "DUPLICATE_REPORT";
        case JoinOutcome::kBoardDisarmedWithoutFrames:return "BOARD_DISARMED_WITHOUT_FRAMES";
        case JoinOutcome::kBoardFaultOrSessionReset:  return "BOARD_FAULT_OR_SESSION_RESET";
        case JoinOutcome::kRecoveryRequiredBlocked:   return "RECOVERY_REQUIRED_BLOCKED";
        case JoinOutcome::kIdleWaitSliceExpired:      return "IDLE_WAIT_SLICE_EXPIRED";
        case JoinOutcome::kShotRefusedOrAborted:      return "SHOT_REFUSED_OR_ABORTED";
    }
    return "UNKNOWN";
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

void WriteJsonDouble(std::ostringstream& os, double v, int precision = 6) {
    if (!std::isfinite(v)) {
        os << "null";
        return;
    }
    os << std::fixed << std::setprecision(precision) << v;
}

void WriteJsonDoubleFull(std::ostringstream& os, double v) {
    if (!std::isfinite(v)) {
        os << "null";
        return;
    }
    os << std::setprecision(15) << std::defaultfloat << v << std::fixed;
}

void WriteJsonMat3(std::ostringstream& os, const Mat3d& M) {
    os << "[";
    for (int r = 0; r < 3; ++r) {
        if (r > 0) os << ",";
        os << "[";
        for (int c = 0; c < 3; ++c) {
            if (c > 0) os << ",";
            WriteJsonDoubleFull(os, M[static_cast<size_t>(r)][static_cast<size_t>(c)]);
        }
        os << "]";
    }
    os << "]";
}

void WriteJsonVec3(std::ostringstream& os, const Vec3d& v) {
    os << "[";
    for (int i = 0; i < 3; ++i) {
        if (i > 0) os << ",";
        WriteJsonDoubleFull(os, v[static_cast<size_t>(i)]);
    }
    os << "]";
}

void WriteCaptureSettings(std::ostringstream& os, const JoinedShotBundle& bundle,
                          const DatasetArchiveMetadata& extra) {
    os << ",\"flight_dir_horiz_world\":";
    if (extra.flight_dir_horiz_world) WriteJsonVec3(os, *extra.flight_dir_horiz_world); else os << "null";
    os << ",\"beam_duty_pct\":";
    if (extra.beam_duty_pct) os << *extra.beam_duty_pct; else os << "null";
    os << ",\"live_applied_beam_duty_pct\":";
    if (bundle.live_applied_beam_duty_pct) os << *bundle.live_applied_beam_duty_pct; else os << "null";
    os << ",\"enable_c4\":";
    if (extra.enable_c4.has_value()) os << (*extra.enable_c4 ? "true" : "false"); else os << "null";
    os << ",\"ready_gate\":";
    if (!extra.ready_gate.empty()) os << "\"" << JsonEscape(extra.ready_gate) << "\""; else os << "null";
    os << ",\"require_ready_ball\":";
    if (extra.require_ready_ball.has_value()) os << (*extra.require_ready_ball ? "true" : "false"); else os << "null";
    os << ",\"input_source\":";
    if (!extra.input_source.empty()) os << "\"" << JsonEscape(extra.input_source) << "\""; else os << "null";
    os << ",\"yolo_model_sha256\":";
    if (!extra.yolo_model_sha256.empty()) os << "\"" << JsonEscape(extra.yolo_model_sha256) << "\""; else os << "null";
    os << ",\"spin_model_sha256\":";
    if (!extra.spin_model_sha256.empty()) os << "\"" << JsonEscape(extra.spin_model_sha256) << "\""; else os << "null";
    os << ",\"session_id\":";
    if (!extra.session_id.empty()) os << "\"" << JsonEscape(extra.session_id) << "\""; else os << "null";
    os << ",\"pipeline_config\":";
    if (!extra.pipeline_config_json.empty()) os << extra.pipeline_config_json; else os << "null";
}

template <typename OptIntT>
void WriteOptUIntJson(std::ostringstream& os, const std::optional<OptIntT>& val) {
    if (val.has_value()) {
        os << static_cast<uint64_t>(*val);
    } else {
        os << "null";
    }
}

void WriteShotExtJson(std::ostringstream& os, const std::optional<ShotExtTelemetry>& shot_ext) {
    if (!shot_ext.has_value()) {
        os << "null";
        return;
    }
    const ShotExtTelemetry& e = *shot_ext;
    os << "{"
       << "\"ext_version\":" << static_cast<unsigned int>(e.ext_version)
       << ",\"boot_session_id\":" << e.boot_session_id
       << ",\"sup_session_id\":" << e.sup_session_id
       << ",\"attempt_gen\":" << e.attempt_gen
       << ",\"shot_seq\":" << e.shot_seq
       << ",\"t_ms\":" << e.t_ms
       << ",\"trigger_mode_requested\":";
    WriteOptUIntJson(os, e.trigger_mode_requested);
    os << ",\"trigger_source_actual\":" << static_cast<unsigned int>(e.trigger_source_actual)
       << ",\"trigger_source_name\":\"" << JsonEscape(e.trigger_source_name) << "\""
       << ",\"mic_decision_reason\":" << static_cast<unsigned int>(e.mic_decision_reason)
       << ",\"sat_history\":" << static_cast<unsigned int>(e.sat_history)
       << ",\"sat_history_name\":\"" << JsonEscape(e.sat_history_name) << "\""
       << ",\"sat_samples_truthful\":";
    WriteOptUIntJson(os, e.sat_samples_truthful);
    os << ",\"profile_requested\":";
    WriteOptUIntJson(os, e.profile_requested);
    os << ",\"profile_executed\":" << static_cast<unsigned int>(e.profile_executed)
       << ",\"fallback_reason\":" << static_cast<unsigned int>(e.fallback_reason)
       << ",\"first_delay_time_ref\":" << static_cast<unsigned int>(e.first_delay_time_ref)
       << ",\"evidence_flags\":" << static_cast<unsigned int>(e.evidence_flags)
       << ",\"arm_beam_cfg_duty_pm\":";
    WriteOptUIntJson(os, e.arm_beam_cfg_duty_pm);
    os << ",\"arm_beam_applied_duty_pm\":";
    WriteOptUIntJson(os, e.arm_beam_applied_duty_pm);
    os << ",\"trig_beam_applied_duty_pm\":";
    WriteOptUIntJson(os, e.trig_beam_applied_duty_pm);
    os << ",\"mic_rise_us\":";
    WriteOptUIntJson(os, e.mic_rise_us);
    os << ",\"mic_onset_t_ms\":";
    WriteOptUIntJson(os, e.mic_onset_t_ms);
    os << ",\"warmup_ms\":";
    WriteOptUIntJson(os, e.warmup_ms);
    os << ",\"trigger_latency_us\":";
    WriteOptUIntJson(os, e.trigger_latency_us);
    os << ",\"analysis_us\":";
    WriteOptUIntJson(os, e.analysis_us);
    os << ",\"recovery_ms\":";
    WriteOptUIntJson(os, e.recovery_ms);
    os << ",\"watched_pulse_mask\":" << static_cast<unsigned int>(e.watched_pulse_mask)
       << ",\"unwatched_pulse_mask\":" << static_cast<unsigned int>(e.unwatched_pulse_mask)
       << ",\"n_pulses_programmed\":" << static_cast<unsigned int>(e.n_pulses_programmed)
       << ",\"n_pulses_watched\":" << static_cast<unsigned int>(e.n_pulses_watched)
       << ",\"n_pulses_unwatched\":" << static_cast<unsigned int>(e.n_pulses_unwatched)
       << ",\"hand\":";
    if (e.hand.has_value()) {
        os << "\"" << JsonEscape(*e.hand) << "\"";
    } else {
        os << "null";
    }
    os << ",\"speed_quality_code\":" << static_cast<unsigned int>(e.speed_quality_code)
       << "}";
}

void WriteJsonWitness(std::ostringstream& os, const PhysicalCameraWitness& w) {
    os << "{"
       << "\"role\":\"" << (w.role == CameraRole::kCam0 ? "cam0" : "cam1") << "\""
       << ",\"i2c_bus\":" << w.i2c_bus
       << ",\"i2c_addr\":" << static_cast<unsigned int>(w.i2c_addr)
       << ",\"video_device\":\"" << JsonEscape(w.video_device) << "\""
       << ",\"media_device\":\"" << JsonEscape(w.media_device) << "\""
       << ",\"module_id\":\"" << JsonEscape(w.module_id) << "\""
       << ",\"lens_id\":\"" << JsonEscape(w.lens_id) << "\""
       << ",\"focus_mark\":\"" << JsonEscape(w.focus_mark) << "\""
       << ",\"witness_verified\":" << (w.witness_verified ? "true" : "false")
       << "}";
}

void WriteJsonIntrinsics(std::ostringstream& os, const CameraIntrinsics& cam) {
    os << "{"
       << "\"validated\":" << (cam.validated ? "true" : "false")
       << ",\"image_size\":[" << cam.width << "," << cam.height << "]"
       << ",\"camera_matrix\":";
    WriteJsonMat3(os, cam.K());
    os << ",\"dist_coeffs\":[";
    for (size_t i = 0; i < cam.dist.size(); ++i) {
        if (i > 0) os << ",";
        WriteJsonDoubleFull(os, cam.dist[i]);
    }
    os << "]}";
}

const char* TriggerKindStr(TriggerKind k) {
    switch (k) {
        case TriggerKind::kDetected: return "DETECTED";
        case TriggerKind::kTest:     return "TEST";
        case TriggerKind::kDark:     return "DARK";
    }
    return "TEST";
}

const char* StrobeModeStr(StrobeMode m) {
    return (m == StrobeMode::kLive) ? "LIVE" : "DRY";
}

const char* CamOutcomeStr(CamHandshakeOutcome o) {
    switch (o) {
        case CamHandshakeOutcome::kDone:        return "DONE";
        case CamHandshakeOutcome::kTimeout:     return "TIMEOUT";
        case CamHandshakeOutcome::kAborted:     return "ABORTED";
        case CamHandshakeOutcome::kEngineError: return "ENGINE_ERROR";
        case CamHandshakeOutcome::kUnknown:     return "UNKNOWN";
    }
    return "UNKNOWN";
}

const char* CompletionStateStr(BurstCompletionState s) {
    switch (s) {
        case BurstCompletionState::kComplete: return "COMPLETE";
        case BurstCompletionState::kPartial:  return "PARTIAL";
        case BurstCompletionState::kAborted:  return "ABORTED";
        case BurstCompletionState::kUnknown:  return "UNKNOWN";
    }
    return "UNKNOWN";
}

const char* ReconModeStr(ReconstructionMode m) {
    return (m == ReconstructionMode::kStereo) ? "STEREO" : "MONO_ESTIMATE";
}

const char* PulseStatusStr(PulseMatchStatus s) {
    switch (s) {
        case PulseMatchStatus::kMatchedExact:        return "MATCHED_EXACT";
        case PulseMatchStatus::kMatchedRelativeOnly: return "MATCHED_RELATIVE_ONLY";
        case PulseMatchStatus::kAmbiguousTiming:     return "AMBIGUOUS_TIMING";
        case PulseMatchStatus::kResidualTooHigh:     return "RESIDUAL_TOO_HIGH";
        case PulseMatchStatus::kInsufficientData:    return "INSUFFICIENT_DATA";
        case PulseMatchStatus::kNonBallisticBounce:  return "NON_BALLISTIC_BOUNCE";
    }
    return "INSUFFICIENT_DATA";
}

const char* TrajectoryModelStr(TrajectoryModel m) {
    switch (m) {
        case TrajectoryModel::kAirborneBallistic:     return "AIRBORNE_BALLISTIC";
        case TrajectoryModel::kMatRolling:            return "MAT_ROLLING";
        case TrajectoryModel::kBounceOrImpulse:       return "BOUNCE_OR_IMPULSE";
        case TrajectoryModel::kAmbiguousRollVsFlight: return "AMBIGUOUS_ROLL_VS_FLIGHT";
    }
    return "AIRBORNE_BALLISTIC";
}

void GetUtcTimestamps(std::string& iso_utc_out, std::string& compact_utc_out) {
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch()) %
                    1000;
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_utc{};
#if defined(_WIN32)
    gmtime_s(&tm_utc, &tt);
#else
    gmtime_r(&tt, &tm_utc);
#endif
    char iso_buf[96];
    std::snprintf(iso_buf, sizeof(iso_buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec,
                  static_cast<int>(ms.count()));
    iso_utc_out = iso_buf;

    char compact_buf[96];
    std::snprintf(compact_buf, sizeof(compact_buf), "%04d%02d%02dT%02d%02d%02dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    compact_utc_out = compact_buf;
}

bool WriteBytesAtomic(const fs::path& dest, const void* data, size_t size, std::string& error_out) {
    const fs::path tmp = dest.string() + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            error_out = "Failed to open temp file for writing: " + tmp.string();
            return false;
        }
        if (size > 0) {
            ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        }
        ofs.flush();
        if (!ofs.good()) {
            error_out = "Failed writing bytes to: " + tmp.string();
            ofs.close();
            std::error_code rm_ec;
            fs::remove(tmp, rm_ec);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, dest, ec);
    if (ec) {
        // On Windows, rename over an existing file can fail on some filesystems; remove and retry.
        std::error_code rm_dest_ec;
        fs::remove(dest, rm_dest_ec);
        ec.clear();
        fs::rename(tmp, dest, ec);
    }
    if (ec) {
        error_out = "Failed renaming " + tmp.string() + " -> " + dest.string() + ": " + ec.message();
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        return false;
    }
    if (!EnsureSharedFilePerms(dest, error_out)) {
        return false;
    }
    return true;
}

bool WriteGrey8PgmAtomic(const fs::path& dest, const RawFrame& f, std::string& error_out) {
    if (!f.valid || f.format != CapturePixelFormat::kGrey8 || f.width == 0 || f.height == 0 ||
        f.bytes_per_line < f.width ||
        f.data.size() < static_cast<size_t>(f.bytes_per_line) * static_cast<size_t>(f.height)) {
        error_out = "Invalid kGrey8 RawFrame for PGM archival";
        return false;
    }
    const std::string header = "P5\n" + std::to_string(f.width) + " " + std::to_string(f.height) + "\n255\n";
    const fs::path tmp = dest.string() + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            error_out = "Failed opening PGM temp file: " + tmp.string();
            return false;
        }
        ofs.write(header.data(), static_cast<std::streamsize>(header.size()));
        if (f.bytes_per_line == f.width) {
            const size_t total = static_cast<size_t>(f.width) * static_cast<size_t>(f.height);
            ofs.write(reinterpret_cast<const char*>(f.data.data()), static_cast<std::streamsize>(total));
        } else {
            for (uint32_t y = 0; y < f.height; ++y) {
                const uint8_t* row = f.data.data() + static_cast<size_t>(y) * static_cast<size_t>(f.bytes_per_line);
                ofs.write(reinterpret_cast<const char*>(row), static_cast<std::streamsize>(f.width));
            }
        }
        ofs.flush();
        if (!ofs.good()) {
            error_out = "Failed writing PGM payload: " + tmp.string();
            ofs.close();
            std::error_code rm_ec;
            fs::remove(tmp, rm_ec);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, dest, ec);
    if (ec) {
        std::error_code rm_dest_ec;
        fs::remove(dest, rm_dest_ec);
        ec.clear();
        fs::rename(tmp, dest, ec);
    }
    if (ec) {
        error_out = "Failed renaming PGM temp file: " + ec.message();
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        return false;
    }
    if (!EnsureSharedFilePerms(dest, error_out)) {
        return false;
    }
    return true;
}

void WriteFrameMetaJson(
    std::ostringstream& os,
    const std::optional<RawFrame>& f,
    const std::string& raw12_file,
    const std::string& grey8_file) {
    if (!f.has_value() || !f->valid) {
        os << "{\"present\":false}";
        return;
    }
    const uint32_t raw12_stride = (!raw12_file.empty() && (f->width % 2u) == 0u) ? ((f->width * 3u) / 2u) : 0u;
    const size_t raw12_bytes = (!raw12_file.empty())
                                   ? (static_cast<size_t>(raw12_stride) * static_cast<size_t>(f->height))
                                   : 0u;
    os << "{"
       << "\"present\":true"
       << ",\"width\":" << f->width
       << ",\"height\":" << f->height
       << ",\"roi_y\":" << f->roi_y
       << ",\"bit_depth\":" << static_cast<unsigned int>(f->bit_depth)
       << ",\"is_linear\":" << (f->is_linear ? "true" : "false")
       << ",\"raw_pixel_format\":" << (!raw12_file.empty() ? "\"Y12P\"" : "null")
       << ",\"sequence\":" << f->sequence
       << ",\"timestamp_monotonic_ns\":" << f->timestamp_monotonic_ns
       << ",\"digital_gain\":" << f->digital_gain
       << ",\"pedestal12\":";
    if (f->pedestal12 >= 0) {
        os << f->pedestal12;
    } else {
        os << "null";
    }
    os << ",\"raw12_file\":";
    if (!raw12_file.empty()) {
        os << "\"" << JsonEscape(raw12_file) << "\"";
    } else {
        os << "null";
    }
    os << ",\"raw12_stride_bytes\":" << raw12_stride
       << ",\"raw12_bytes\":" << raw12_bytes
       << ",\"grey8_file\":";
    if (!grey8_file.empty()) {
        os << "\"" << JsonEscape(grey8_file) << "\"";
    } else {
        os << "null";
    }
    os << "}";
}

void WriteDetectionsJson(std::ostringstream& os, const std::vector<BallDetection2D>& dets) {
    os << "[";
    for (size_t i = 0; i < dets.size(); ++i) {
        if (i > 0) os << ",";
        const auto& d = dets[i];
        os << "{\"cx_px\":";
        WriteJsonDouble(os, d.cx_px, 4);
        os << ",\"cy_px\":";
        WriteJsonDouble(os, d.cy_px, 4);
        os << ",\"radius_px\":";
        WriteJsonDouble(os, d.radius_px, 4);
        os << ",\"confidence\":";
        WriteJsonDouble(os, static_cast<double>(d.confidence), 4);
        os << ",\"display_rotated_180\":" << (d.display_rotated_180 ? "true" : "false")
           << ",\"clipped\":" << (d.clipped ? "true" : "false")
           << ",\"border_clipped\":" << (d.border_clipped ? "true" : "false")
           << ",\"saturated\":" << (d.saturated ? "true" : "false")
           << ",\"refined\":" << (d.refined ? "true" : "false")
           << ",\"center_uncertainty_px\":";
        WriteJsonDouble(os, d.center_uncertainty_px, 4);
        os << ",\"radial_rms_px\":";
        WriteJsonDouble(os, d.radial_rms_px, 4);
        os << ",\"inlier_fraction\":";
        WriteJsonDouble(os, d.inlier_fraction, 4);
        os << ",\"saturated_fraction\":";
        WriteJsonDouble(os, d.saturated_fraction, 4);
        os << ",\"texture_score\":";
        WriteJsonDouble(os, d.texture_score, 4);
        os << ",\"blur_px\":";
        WriteJsonDouble(os, d.blur_px, 4);
        os << ",\"frame_index\":" << static_cast<unsigned int>(d.frame_index);
        os << "}";
    }
    os << "]";
}

}  // namespace

std::string ComputeSha256Hex(const void* data, size_t size) {
    static constexpr std::array<uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };

    std::array<uint32_t, 8> h = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    auto process_block = [&](const uint8_t block[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[4 * i]) << 24) |
                   (static_cast<uint32_t>(block[4 * i + 1]) << 16) |
                   (static_cast<uint32_t>(block[4 * i + 2]) << 8) |
                   static_cast<uint32_t>(block[4 * i + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = RotR32(w[i - 15], 7) ^ RotR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = RotR32(w[i - 2], 17) ^ RotR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = RotR32(e, 6) ^ RotR32(e, 11) ^ RotR32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = hh + S1 + ch + kK[static_cast<size_t>(i)] + w[i];
            const uint32_t S0 = RotR32(a, 2) ^ RotR32(a, 13) ^ RotR32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;
            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    size_t off = 0;
    while (off + 64u <= size) {
        process_block(bytes + off);
        off += 64u;
    }
    uint8_t tail[128]{};
    const size_t rem = size - off;
    if (rem > 0 && bytes != nullptr) {
        std::memcpy(tail, bytes + off, rem);
    }
    tail[rem] = 0x80u;
    const size_t pad_blocks = (rem + 1u + 8u <= 64u) ? 1u : 2u;
    const uint64_t bit_len = static_cast<uint64_t>(size) * 8ull;
    const size_t len_off = pad_blocks * 64u - 8u;
    for (int i = 0; i < 8; ++i) {
        tail[len_off + static_cast<size_t>(i)] = static_cast<uint8_t>((bit_len >> (56 - 8 * i)) & 0xFFu);
    }
    process_block(tail);
    if (pad_blocks == 2u) {
        process_block(tail + 64u);
    }

    char hex[65];
    for (int i = 0; i < 8; ++i) {
        std::snprintf(hex + 8 * i, 9, "%08x", h[static_cast<size_t>(i)]);
    }
    hex[64] = '\0';
    return std::string(hex);
}

std::string SanitizeEventKeyForFilename(const std::string& event_key) {
    std::string out;
    out.reserve(event_key.size());
    for (unsigned char c : event_key) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "shot";
    }
    return out;
}

std::string SerializeRigCalibrationJson(
    const StereoRigCalibration& rig,
    const PhysicalCameraWitness& cam0,
    const PhysicalCameraWitness& cam1,
    const BoardV4CalibrationLoadStatus& cal_status) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "{"
       << "\"schema_version\":1"
       << ",\"summary\":\"" << JsonEscape(cal_status.summary) << "\""
       << ",\"world_registered\":" << (rig.world_registered ? "true" : "false")
       << ",\"holdout_rms_px\":{"
       << "\"cam0\":";
    WriteJsonDouble(os, cal_status.cam0_holdout_rms_px, 4);
    os << ",\"cam1\":";
    WriteJsonDouble(os, cal_status.cam1_holdout_rms_px, 4);
    os << ",\"stereo\":";
    WriteJsonDouble(os, cal_status.stereo_holdout_rms_px, 4);
    os << "},\"world_3d_rms_mm\":";
    WriteJsonDouble(os, cal_status.stereo_world_3d_rms_mm, 4);
    os << ",\"cam0\":{\"intrinsics\":";
    WriteJsonIntrinsics(os, rig.cam0);
    os << ",\"physical_witness\":";
    WriteJsonWitness(os, cam0);
    os << "},\"cam1\":{\"intrinsics\":";
    WriteJsonIntrinsics(os, rig.cam1);
    os << ",\"physical_witness\":";
    WriteJsonWitness(os, cam1);
    os << "},\"stereo\":{"
       << "\"R_10\":";
    WriteJsonMat3(os, rig.R_10);
    os << ",\"t_10\":";
    WriteJsonVec3(os, rig.t_10);
    os << ",\"R_world_from_cam0\":";
    WriteJsonMat3(os, rig.R_world_from_cam0);
    os << ",\"t_world_cam0\":";
    WriteJsonVec3(os, rig.t_world_cam0);
    // Keep legacy snapshots byte-identical when the midpoint default is used.
    if (rig.strobe_world_m) {
        os << ",\"strobe_world_m\":";
        WriteJsonVec3(os, *rig.strobe_world_m);
    }
    os << "}}\n";
    return os.str();
}

bool WriteRigSnapshotFile(
    const std::string& dataset_dir,
    const StereoRigCalibration& rig,
    const PhysicalCameraWitness& cam0,
    const PhysicalCameraWitness& cam1,
    const BoardV4CalibrationLoadStatus& cal_status,
    RigSnapshotRef& ref_out,
    std::string& error_out) {
    ref_out = RigSnapshotRef{};
    if (dataset_dir.empty()) {
        error_out = "dataset_dir is empty";
        return false;
    }
    std::error_code ec;
    const fs::path root(dataset_dir);
    const fs::path rigs_dir = root / "rigs";
    fs::create_directories(rigs_dir, ec);
    if (ec) {
        error_out = "Failed creating rigs dir " + rigs_dir.string() + ": " + ec.message();
        return false;
    }
    if (!EnsureSharedDirPerms(root, error_out) || !EnsureSharedDirPerms(rigs_dir, error_out)) {
        return false;
    }
    const std::string json = SerializeRigCalibrationJson(rig, cam0, cam1, cal_status);
    const std::string hash = ComputeSha256Hex(json.data(), json.size());
    const std::string fname = "rig_" + hash.substr(0, 16) + ".json";
    const fs::path dest = rigs_dir / fname;

    ref_out.sha256 = hash;
    ref_out.rel_path = "../rigs/" + fname;
    ref_out.abs_path = dest.string();

    // Immutable content-addressed snapshot: if this filename already exists on disk,
    // read and verify its SHA-256 matches `hash` fail-closed (never trust filename alone!).
    ec.clear();
    if (fs::exists(dest, ec) && !ec) {
        std::ifstream ifs(dest, std::ios::binary);
        if (!ifs.is_open()) {
            error_out = "Failed opening existing rig snapshot for SHA-256 verification: " + dest.string();
            return false;
        }
        std::string existing((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (!ifs.good() && !ifs.eof()) {
            error_out = "Failed reading existing rig snapshot for SHA-256 verification: " + dest.string();
            return false;
        }
        const std::string existing_hash = ComputeSha256Hex(existing.data(), existing.size());
        if (existing_hash != hash) {
            error_out = "Existing rig snapshot SHA-256 mismatch (corrupted or tampered): " + dest.string();
            return false;
        }
        return true;
    }
    return WriteBytesAtomic(dest, json.data(), json.size(), error_out);
}

bool AppendJoinAttemptLedger(
    const std::string& dataset_dir,
    const JoinedShotBundle& bundle,
    const V2ProcessedShot* shot_or_null,
    const std::string& shot_subdir_name,
    const DatasetArchiveMetadata& extra,
    std::string& error_out) {
    if (dataset_dir.empty()) {
        error_out = "dataset_dir is empty";
        return false;
    }
    std::error_code ec;
    const fs::path root(dataset_dir);
    fs::create_directories(root, ec);
    if (ec) {
        error_out = "Failed creating dataset_dir " + dataset_dir + ": " + ec.message();
        return false;
    }

    std::string iso_utc = extra.captured_utc;
    if (iso_utc.empty()) {
        std::string compact_unused;
        GetUtcTimestamps(iso_utc, compact_unused);
    }

    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "{"
       << "\"schema_version\":1"
       << ",\"captured_utc\":\"" << JsonEscape(iso_utc) << "\""
       << ",\"tag\":\"" << JsonEscape(extra.tag) << "\""
       << ",\"event_key\":\"" << JsonEscape(bundle.event_key) << "\""
       << ",\"generation\":" << bundle.generation
       << ",\"outcome\":\"" << JoinOutcomeStr(bundle.outcome) << "\""
       << ",\"trigger_kind\":\"" << TriggerKindStr(bundle.trigger_kind) << "\""
       << ",\"strobe_mode\":\"" << StrobeModeStr(bundle.strobe_mode) << "\""
       << ",\"has_cam0\":" << ((bundle.cam0_frame.has_value() && bundle.cam0_frame->valid) ? "true" : "false")
       << ",\"has_cam1\":" << ((bundle.cam1_frame.has_value() && bundle.cam1_frame->valid) ? "true" : "false")
       << ",\"has_report\":" << (bundle.report.has_value() ? "true" : "false")
       << ",\"admissible\":";
    if (shot_or_null != nullptr) {
        os << (shot_or_null->admissible ? "true" : "false");
    } else {
        os << "null";
    }
    os << ",\"publish_eligible\":"
       << ((shot_or_null != nullptr ? shot_or_null->publish_eligible : false) ? "true" : "false")
       << ",\"shot_dir\":";
    if (!shot_subdir_name.empty()) {
        os << "\"" << JsonEscape(shot_subdir_name) << "\"";
    } else {
        os << "null";
    }
    os << ",\"rig_sha256\":";
    if (!extra.rig_sha256.empty()) {
        os << "\"" << JsonEscape(extra.rig_sha256) << "\"";
    } else {
        os << "null";
    }
    WriteCaptureSettings(os, bundle, extra);
    if (bundle.report.has_value()) {
        const BoardShotReport& r = *bundle.report;
        os << ",\"mcu_end_name\":";
        if (!r.mcu_end_name.empty()) {
            os << "\"" << JsonEscape(r.mcu_end_name) << "\"";
        } else {
            os << "null";
        }
        os << ",\"shot_seq\":" << r.shot_seq
           << ",\"cmp_transit_us\":";
        if (r.cmp_transit_us.has_value()) os << *r.cmp_transit_us; else os << "null";
        os << ",\"v_beam_mps\":";
        if (r.v_beam_mps.has_value()) WriteJsonDouble(os, *r.v_beam_mps, 4); else os << "null";
        os << ",\"detect_quality\":";
        if (r.detect_quality.has_value()) os << *r.detect_quality; else os << "null";
        os << ",\"used_fallback\":" << (r.used_fallback ? "true" : "false");
        if (r.shot_ext.has_value()) {
            os << ",\"profile_executed\":" << static_cast<unsigned int>(r.shot_ext->profile_executed)
               << ",\"fallback_reason\":" << static_cast<unsigned int>(r.shot_ext->fallback_reason);
        }
    }
    const std::string& reason = (shot_or_null != nullptr && !shot_or_null->reason.empty())
                                    ? shot_or_null->reason
                                    : bundle.reason;
    os << ",\"reason\":\"" << JsonEscape(reason) << "\"}\n";

    const std::string line = os.str();
    const fs::path ledger_path = root / "attempts.jsonl";
    std::ofstream ofs(ledger_path, std::ios::binary | std::ios::app);
    if (!ofs.is_open()) {
        error_out = "Failed opening attempt ledger: " + ledger_path.string();
        return false;
    }
    ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
    ofs.flush();
    if (!ofs.good()) {
        error_out = "Failed appending to attempt ledger: " + ledger_path.string();
        return false;
    }
    if (!EnsureSharedDirPerms(root, error_out) || !EnsureSharedFilePerms(ledger_path, error_out)) {
        return false;
    }
    return true;
}

std::string SerializeDatasetShotMetaJson(
    const JoinedShotBundle& bundle,
    const std::vector<BallDetection2D>& det0,
    const std::vector<BallDetection2D>& det1,
    const V2ProcessedShot& shot,
    const DatasetArchiveFileRefs& files,
    const DatasetArchiveMetadata& extra) {
    std::string iso_utc = extra.captured_utc;
    if (iso_utc.empty()) {
        std::string compact_unused;
        GetUtcTimestamps(iso_utc, compact_unused);
    }

    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "{"
       << "\"schema_version\":1"
       << ",\"event_key\":\"" << JsonEscape(bundle.event_key) << "\""
       << ",\"tag\":\"" << JsonEscape(extra.tag) << "\""
       << ",\"captured_utc\":\"" << JsonEscape(iso_utc) << "\""
       << ",\"rig_file\":";
    if (!extra.rig_file.empty()) {
        os << "\"" << JsonEscape(extra.rig_file) << "\"";
    } else {
        os << "null";
    }
    os << ",\"rig_sha256\":";
    if (!extra.rig_sha256.empty()) {
        os << "\"" << JsonEscape(extra.rig_sha256) << "\"";
    } else {
        os << "null";
    }
    WriteCaptureSettings(os, bundle, extra);
    os << ",\"shot_analogue_gain\":" << extra.shot_analogue_gain
       << ",\"swap_cameras\":" << (extra.swap_cameras ? "true" : "false")
       << ",\"join\":{"
       << "\"generation\":" << bundle.generation
       << ",\"outcome\":\"" << JoinOutcomeStr(bundle.outcome) << "\""
       << ",\"trigger_kind\":\"" << TriggerKindStr(bundle.trigger_kind) << "\""
       << ",\"strobe_mode\":\"" << StrobeModeStr(bundle.strobe_mode) << "\""
       << ",\"publish_eligible\":" << (bundle.publish_eligible ? "true" : "false")
       << ",\"reason\":\"" << JsonEscape(bundle.reason) << "\""
       << "}";

    os << ",\"report\":";
    if (!bundle.report.has_value()) {
        os << "null";
    } else {
        const BoardShotReport& r = *bundle.report;
        os << "{"
           << "\"mcu_session\":" << r.mcu_session
           << ",\"shot_seq\":" << r.shot_seq
           << ",\"host_generation\":" << r.host_generation
           << ",\"trigger_kind\":\"" << TriggerKindStr(r.trigger_kind) << "\""
           << ",\"strobe_mode\":\"" << StrobeModeStr(r.strobe_mode) << "\""
           << ",\"cam_outcome\":\"" << CamOutcomeStr(r.cam_outcome) << "\""
           << ",\"mcu_end_name\":";
        if (!r.mcu_end_name.empty()) os << "\"" << JsonEscape(r.mcu_end_name) << "\""; else os << "null";
        os << ",\"completion_state\":\"" << CompletionStateStr(r.completion_state) << "\""
           << ",\"t_cam_combined_us\":";
        WriteJsonDouble(os, r.t_cam_combined_us, 3);
        os << ",\"t_cam0_us\":";
        if (r.t_cam0_us.has_value()) WriteJsonDouble(os, *r.t_cam0_us, 3); else os << "null";
        os << ",\"t_cam1_us\":";
        if (r.t_cam1_us.has_value()) WriteJsonDouble(os, *r.t_cam1_us, 3); else os << "null";
        os << ",\"cam_timeout_mask\":";
        if (r.cam_timeout_mask.has_value()) os << static_cast<unsigned int>(*r.cam_timeout_mask); else os << "null";
        os << ",\"board_uid\":";
        if (r.board_uid.has_value()) os << "\"" << JsonEscape(*r.board_uid) << "\""; else os << "null";
        os << ",\"adc_watch_origin_us\":";
        WriteJsonDouble(os, r.adc_watch_origin_us, 3);
        os << ",\"adc_watch_window_us\":";
        WriteJsonDouble(os, r.adc_watch_window_us, 3);
        os << ",\"overcurrent_or_clamp_fault\":" << (r.overcurrent_or_clamp_fault ? "true" : "false")
           << ",\"v_beam_mps\":";
        if (r.v_beam_mps.has_value()) WriteJsonDouble(os, *r.v_beam_mps, 4); else os << "null";
        os << ",\"cmp_transit_us\":";
        if (r.cmp_transit_us.has_value()) os << *r.cmp_transit_us; else os << "null";
        os << ",\"adc_transit_ns\":";
        if (r.adc_transit_ns.has_value()) os << *r.adc_transit_ns; else os << "null";
        os << ",\"adc_peak\":";
        if (r.adc_peak.has_value()) os << *r.adc_peak; else os << "null";
        os << ",\"adc_baseline\":";
        if (r.adc_baseline.has_value()) os << *r.adc_baseline; else os << "null";
        os << ",\"adc_sat_samples\":";
        if (r.adc_sat_samples.has_value()) os << static_cast<unsigned int>(*r.adc_sat_samples); else os << "null";
        os << ",\"adc_asym_q8\":";
        if (r.adc_asym_q8.has_value()) os << static_cast<int>(*r.adc_asym_q8); else os << "null";
        os << ",\"hand\":";
        if (r.hand) os << "\"" << JsonEscape(*r.hand) << "\""; else os << "null";
        os << ",\"pattern_mode\":";
        if (r.pattern_mode) os << "\"" << JsonEscape(*r.pattern_mode) << "\""; else os << "null";
        os << ",\"first_delay_us\":";
        if (r.first_delay_us) os << *r.first_delay_us; else os << "null";
        os << ",\"detect_quality\":";
        if (r.detect_quality.has_value()) os << *r.detect_quality; else os << "null";
        os << ",\"lut_bin\":";
        if (r.lut_bin.has_value()) os << static_cast<unsigned int>(*r.lut_bin); else os << "null";
        os << ",\"used_fallback\":" << (r.used_fallback ? "true" : "false")
           << ",\"interval_uncertain\":" << (r.interval_uncertain ? "true" : "false")
           << ",\"late_trigger\":" << (r.late_trigger ? "true" : "false")
           << ",\"mic_backup\":" << (r.mic_backup ? "true" : "false")
           << ",\"probe\":" << (r.is_probe ? "true" : "false")
           << ",\"mic\":";
        if (r.mic.has_value()) {
            const auto& m = *r.mic;
            os << "{\"seq\":" << m.seq
               << ",\"valid\":" << (m.valid ? "true" : "false")
               << ",\"onset_valid\":" << (m.onset_valid ? "true" : "false")
               << ",\"conv_err\":" << (m.conv_err ? "true" : "false")
               << ",\"mic_backup\":" << (m.mic_backup ? "true" : "false")
               << ",\"mic_only\":" << (m.mic_only ? "true" : "false")
               << ",\"backup_pat\":\"" << JsonEscape(m.backup_pat) << "\""
               << ",\"baseline\":" << m.baseline
               << ",\"peak_dev\":" << m.peak_dev
               << ",\"rms\":";
            WriteJsonDouble(os, m.rms, 3);
            os << ",\"onset_thresh\":" << m.onset_thresh
               << ",\"mic_onset_lead_us\":" << m.mic_onset_lead_us << "}";
        } else {
            os << "null";
        }
        os << ",\"shot_ext\":";
        WriteShotExtJson(os, r.shot_ext);
        os << ",\"observed_monotonic_ns\":" << r.observed_monotonic_ns
           << ",\"mcu_timestamp_ms\":";
        if (r.mcu_timestamp_ms.has_value()) os << *r.mcu_timestamp_ms; else os << "null";
        os << ",\"scheduled_pulses\":[";
        for (size_t i = 0; i < r.scheduled_pulses.size(); ++i) {
            if (i > 0) os << ",";
            const auto& p = r.scheduled_pulses[i];
            os << "{\"slot_index\":" << static_cast<unsigned int>(p.slot_index)
               << ",\"t_start_us\":";
            WriteJsonDouble(os, p.t_start_us, 3);
            os << ",\"width_us\":";
            WriteJsonDouble(os, p.width_us, 3);
            os << ",\"midpoint_us\":";
            WriteJsonDouble(os, p.NominalMidpointUs(), 3);
            os << ",\"current_verified\":" << (p.current_verified ? "true" : "false")
               << ",\"frame_index\":" << static_cast<unsigned int>(p.frame_index)
               << "}";
        }
        os << "]}";
    }

    os << ",\"frames\":{"
       << "\"cam0\":";
    WriteFrameMetaJson(os, bundle.cam0_frame, files.cam0_raw12_file, files.cam0_grey8_file);
    os << ",\"cam1\":";
    WriteFrameMetaJson(os, bundle.cam1_frame, files.cam1_raw12_file, files.cam1_grey8_file);
    os << "}";

    {
        const size_t actual_n = bundle.FrameCount();
        const uint8_t rep_fc = bundle.report.has_value() ? bundle.report->frame_count : 1u;
        const uint8_t sf_count = static_cast<uint8_t>(std::min<size_t>(
            static_cast<size_t>(kMaxShotBurstFrames),
            std::max<size_t>({static_cast<size_t>(1u), static_cast<size_t>(rep_fc), actual_n, files.frames.size()})));
        const uint8_t sf_strobe = bundle.report.has_value()
            ? std::min<uint8_t>(bundle.report->strobe_frames, sf_count)
            : sf_count;
        const uint8_t sf_flags = bundle.report.has_value() ? bundle.report->frame_flags : 0u;
        const uint16_t sf_gap = bundle.report.has_value() ? bundle.report->frame_gap_us : 0u;
        const uint16_t sf_period = bundle.report.has_value() ? bundle.report->frame_period_us : 0u;
        const uint32_t sf_hold0 = bundle.report.has_value() ? bundle.report->hold0_us : 0u;
        const uint32_t sf_hold_rest = bundle.report.has_value() ? bundle.report->hold_rest_us : 0u;
        const std::optional<uint8_t> sf_bg = bundle.BgFrameIndex();
        const uint16_t sf_refine_reject_mask = bundle.report.has_value() ? bundle.report->refine_reject_mask : 0u;
        const uint16_t sf_mic_stalta_q8 = bundle.report.has_value() ? bundle.report->mic_stalta_q8 : 0u;
        const uint16_t sf_mic_200ms_peak_dev = bundle.report.has_value() ? bundle.report->mic_200ms_peak_dev : 0u;
        const int32_t sf_mic_200ms_lead_us = bundle.report.has_value() ? bundle.report->mic_200ms_lead_us : 0;
        const uint8_t sf_mic_200ms_flags = bundle.report.has_value() ? bundle.report->mic_200ms_flags : 0u;
        const uint16_t sf_reject_peak_dev = bundle.report.has_value() ? bundle.report->reject_peak_dev : 0u;

        auto write_opt_str = [&](const std::string& s) {
            if (!s.empty()) os << "\"" << JsonEscape(s) << "\"";
            else os << "null";
        };

        os << ",\"shot_frames\":{"
           << "\"frame_count\":" << static_cast<unsigned int>(sf_count)
           << ",\"strobe_frames\":" << static_cast<unsigned int>(sf_strobe)
           << ",\"flags\":" << static_cast<unsigned int>(sf_flags)
           << ",\"frame_gap_us\":" << sf_gap
           << ",\"frame_period_us\":" << sf_period
           << ",\"hold0_us\":" << sf_hold0
           << ",\"hold_rest_us\":" << sf_hold_rest
           << ",\"bg_frame_index\":";
        if (sf_bg.has_value()) os << static_cast<unsigned int>(*sf_bg); else os << "null";
        os << ",\"refine_reject_mask\":" << sf_refine_reject_mask
           << ",\"mic_stalta_q8\":" << sf_mic_stalta_q8
           << ",\"mic_200ms_peak_dev\":" << sf_mic_200ms_peak_dev
           << ",\"mic_200ms_lead_us\":" << sf_mic_200ms_lead_us
           << ",\"mic_200ms_flags\":" << static_cast<unsigned int>(sf_mic_200ms_flags)
           << ",\"reject_peak_dev\":" << sf_reject_peak_dev
           << ",\"frames\":[";

        const size_t entry_count = !files.frames.empty()
            ? files.frames.size()
            : std::max<size_t>(actual_n, (!files.cam0_raw12_file.empty() || !files.cam0_grey8_file.empty() ||
                                          !files.cam1_raw12_file.empty() || !files.cam1_grey8_file.empty()) ? 1u : 0u);
        for (size_t k = 0; k < entry_count; ++k) {
            if (k > 0) os << ",";
            const uint8_t fi = (k < files.frames.size()) ? files.frames[k].frame_index : static_cast<uint8_t>(k);
            const std::string& c0_raw = (k < files.frames.size())
                ? files.frames[k].cam0_raw12_file
                : (k == 0 ? files.cam0_raw12_file : std::string{});
            const std::string& c1_raw = (k < files.frames.size())
                ? files.frames[k].cam1_raw12_file
                : (k == 0 ? files.cam1_raw12_file : std::string{});
            const std::string& c0_grey = (k < files.frames.size())
                ? files.frames[k].cam0_grey8_file
                : (k == 0 ? files.cam0_grey8_file : std::string{});
            const std::string& c1_grey = (k < files.frames.size())
                ? files.frames[k].cam1_grey8_file
                : (k == 0 ? files.cam1_grey8_file : std::string{});
            const RawFrame* f0 = bundle.GetCamFrame(CameraRole::kCam0, fi);
            const RawFrame* f1 = bundle.GetCamFrame(CameraRole::kCam1, fi);

            os << "{\"frame_index\":" << static_cast<unsigned int>(fi)
               << ",\"cam0_raw12\":"; write_opt_str(c0_raw);
            os << ",\"cam1_raw12\":"; write_opt_str(c1_raw);
            os << ",\"cam0_grey8\":"; write_opt_str(c0_grey);
            os << ",\"cam1_grey8\":"; write_opt_str(c1_grey);
            os << ",\"cam0_ts_ns\":" << (f0 ? f0->timestamp_monotonic_ns : 0LL)
               << ",\"cam1_ts_ns\":" << (f1 ? f1->timestamp_monotonic_ns : 0LL)
               << ",\"cam0_seq\":" << (f0 ? f0->sequence : 0u)
               << ",\"cam1_seq\":" << (f1 ? f1->sequence : 0u);
            if (f0) {
                os << ",\"cam0_width\":" << f0->width
                   << ",\"cam0_height\":" << f0->height
                   << ",\"cam0_roi_y\":" << f0->roi_y
                   << ",\"cam0_digital_gain\":" << f0->digital_gain
                   << ",\"cam0_pedestal12\":";
                if (f0->pedestal12 >= 0) os << f0->pedestal12; else os << "null";
            }
            if (f1) {
                os << ",\"cam1_width\":" << f1->width
                   << ",\"cam1_height\":" << f1->height
                   << ",\"cam1_roi_y\":" << f1->roi_y
                   << ",\"cam1_digital_gain\":" << f1->digital_gain
                   << ",\"cam1_pedestal12\":";
                if (f1->pedestal12 >= 0) os << f1->pedestal12; else os << "null";
            }
            os << "}";
        }
        os << "]}";
    }

    os << ",\"detections\":{\"cam0\":";
    WriteDetectionsJson(os, det0);
    os << ",\"cam1\":";
    WriteDetectionsJson(os, det1);
    os << "}";

    os << ",\"pipeline_result\":{"
       << "\"admissible\":" << (shot.admissible ? "true" : "false")
       << ",\"publish_eligible\":" << (shot.publish_eligible ? "true" : "false")
       << ",\"stale_for_sim\":" << (shot.stale_for_sim ? "true" : "false")
       << ",\"reconstruction_mode\":\"" << ReconModeStr(shot.reconstruction_mode) << "\""
       << ",\"trajectory_model\":\"" << TrajectoryModelStr(shot.trajectory_model) << "\""
       << ",\"pulse_status\":\"" << PulseStatusStr(shot.pulse_status) << "\""
       << ",\"absolute_slot_resolved\":" << (shot.absolute_slot_resolved ? "true" : "false")
       << ",\"velocity_reference\":\"" << JsonEscape(shot.velocity_reference) << "\""
       << ",\"observed_span_us\":";
    WriteJsonDouble(os, shot.observed_span_us, 3);
    os << ",\"first_observed_pulse_slot\":";
    if (shot.first_observed_pulse_slot.has_value()) os << static_cast<unsigned int>(*shot.first_observed_pulse_slot);
    else os << "null";
    os << ",\"first_observed_midpoint_us\":";
    if (shot.first_observed_midpoint_us.has_value()) WriteJsonDouble(os, *shot.first_observed_midpoint_us, 3);
    else os << "null";
    os << ",\"p0_world_m\":";
    if (shot.p0_world_m.has_value()) WriteJsonVec3(os, *shot.p0_world_m);
    else os << "null";
    os << ",\"is_putt_mode\":" << (shot.is_putt_mode ? "true" : "false")
       << ",\"resting_ball_world_m\":";
    if (shot.resting_ball_world_m) WriteJsonVec3(os, *shot.resting_ball_world_m);
    else os << "null";
    os << ",\"matched_stereo_points\":" << shot.matched_stereo_points
       << ",\"speed_mps\":";
    if (shot.validity.speed && shot.speed_mps.has_value()) WriteJsonDouble(os, *shot.speed_mps, 4); else os << "null";
    os << ",\"v_first_image_mps\":";
    if (shot.validity.speed && shot.v_first_image_mps.has_value()) WriteJsonDouble(os, *shot.v_first_image_mps, 4); else os << "null";
    os << ",\"v_impact_mps\":";
    if (shot.validity.speed && shot.v_impact_mps.has_value()) WriteJsonDouble(os, *shot.v_impact_mps, 4); else os << "null";
    os << ",\"putt_roll_spin_ratio\":";
    if (shot.putt_roll_spin_ratio.has_value()) WriteJsonDouble(os, *shot.putt_roll_spin_ratio, 4); else os << "null";
    os << ",\"vla_deg\":";
    if (shot.validity.vla && shot.vla_deg.has_value()) WriteJsonDouble(os, *shot.vla_deg, 4); else os << "null";
    os << ",\"hla_deg\":";
    if (shot.validity.hla && shot.hla_deg.has_value()) WriteJsonDouble(os, *shot.hla_deg, 4); else os << "null";
    os << ",\"back_spin_rpm\":";
    if (shot.validity.spin && shot.back_spin_rpm.has_value()) os << *shot.back_spin_rpm; else os << "null";
    os << ",\"side_spin_rpm\":";
    if (shot.validity.spin && shot.side_spin_rpm.has_value()) os << *shot.side_spin_rpm; else os << "null";
    os << ",\"rifle_spin_rpm\":";
    if (shot.validity.spin && shot.rifle_spin_rpm.has_value()) os << *shot.rifle_spin_rpm; else os << "null";
    os << ",\"total_spin_rpm\":";
    if (shot.validity.spin && shot.total_spin_rpm.has_value()) WriteJsonDouble(os, *shot.total_spin_rpm, 2); else os << "null";
    os << ",\"effective_2d_spin_rpm\":";
    if (shot.validity.spin && shot.effective_2d_spin_rpm.has_value()) WriteJsonDouble(os, *shot.effective_2d_spin_rpm, 2); else os << "null";
    os << ",\"omega_world_rad_s\":";
    if (shot.validity.spin && shot.omega_world_rad_s.has_value()) WriteJsonVec3(os, *shot.omega_world_rad_s); else os << "null";
    os << ",\"spin_projection_basis\":\"" << JsonEscape(shot.spin_projection_basis) << "\""
       << ",\"spin_source\":\"" << JsonEscape(shot.spin_source) << "\""
       << ",\"metric_validity\":{"
       << "\"speed\":" << (shot.validity.speed ? "true" : "false")
       << ",\"vla\":" << (shot.validity.vla ? "true" : "false")
       << ",\"hla\":" << (shot.validity.hla ? "true" : "false")
       << ",\"spin\":" << (shot.validity.spin ? "true" : "false")
       << "},\"reason\":\"" << JsonEscape(shot.reason) << "\""
       << "}}\n";

    return os.str();
}

bool ArchiveJoinedShotBundle(
    const std::string& dataset_dir,
    const JoinedShotBundle& bundle,
    const std::vector<BallDetection2D>& det0,
    const std::vector<BallDetection2D>& det1,
    const V2ProcessedShot& shot,
    const DatasetArchiveMetadata& extra,
    std::string& shot_dir_out,
    std::string& error_out) {
    shot_dir_out.clear();
    if (dataset_dir.empty()) {
        error_out = "dataset_dir is empty";
        return false;
    }

    std::string iso_utc;
    std::string compact_utc;
    GetUtcTimestamps(iso_utc, compact_utc);
    DatasetArchiveMetadata meta = extra;
    if (meta.captured_utc.empty()) {
        meta.captured_utc = iso_utc;
    }

    std::error_code ec;
    const fs::path root(dataset_dir);
    fs::create_directories(root, ec);
    if (ec) {
        error_out = "Failed creating dataset_dir " + dataset_dir + ": " + ec.message();
        return false;
    }
    if (!EnsureSharedDirPerms(root, error_out)) {
        return false;
    }

    const std::string base_name = compact_utc + "_" + SanitizeEventKeyForFilename(bundle.event_key);
    fs::path shot_dir;
    bool created_unique = false;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const std::string candidate_name =
            (attempt == 0) ? base_name : (base_name + "_" + std::to_string(attempt));
        const fs::path candidate = root / candidate_name;
        ec.clear();
        if (fs::create_directory(candidate, ec)) {
            shot_dir = candidate;
            if (!EnsureSharedDirPerms(shot_dir, error_out)) {
                return false;
            }
            created_unique = true;
            break;
        }
        std::error_code exists_ec;
        if (ec && !fs::exists(candidate, exists_ec)) {
            error_out = "Failed creating shot archive dir " + candidate.string() + ": " + ec.message();
            return false;
        }
    }
    if (!created_unique) {
        error_out = "Exhausted unique shot directory names for " + base_name;
        return false;
    }

    DatasetArchiveFileRefs files{};
    auto write_camera = [&](const RawFrame* f_ptr,
                            const std::string& prefix,
                            std::string& raw12_ref,
                            std::string& grey8_ref) -> bool {
        if (!f_ptr || !f_ptr->valid) {
            return true;
        }
        const RawFrame& f = *f_ptr;
        const size_t expected_raw12_bytes =
            ((f.width % 2u) == 0u)
                ? (static_cast<size_t>((f.width * 3u) / 2u) * static_cast<size_t>(f.height))
                : 0u;

        if (!f.raw12_tight.empty() && expected_raw12_bytes > 0u &&
            f.raw12_tight.size() == expected_raw12_bytes) {
            const std::string fname = prefix + ".raw12";
            if (!WriteBytesAtomic(shot_dir / fname, f.raw12_tight.data(), f.raw12_tight.size(), error_out)) {
                return false;
            }
            raw12_ref = fname;
        } else if (f.format == CapturePixelFormat::kRaw12P && expected_raw12_bytes > 0u) {
            const size_t min_row_bytes = (static_cast<size_t>(f.width) * 3u) / 2u;
            const size_t required_src_bytes =
                static_cast<size_t>(f.bytes_per_line) * static_cast<size_t>(f.height);
            if (f.bytes_per_line < min_row_bytes || f.data.size() < required_src_bytes) {
                error_out = "Truncated kRaw12P RawFrame buffer for archival";
                return false;
            }
            std::vector<uint8_t> tight;
            if (!V4L2Mira220Backend::RepackRaw12PToTight(
                    f.data.data(), f.width, f.height, f.bytes_per_line, tight)) {
                error_out = "Failed repacking raw12 frame for archival";
                return false;
            }
            const std::string fname = prefix + ".raw12";
            if (!WriteBytesAtomic(shot_dir / fname, tight.data(), tight.size(), error_out)) {
                return false;
            }
            raw12_ref = fname;
        }

        if (f.format == CapturePixelFormat::kGrey8) {
            const std::string fname = prefix + "_grey8.pgm";
            if (!WriteGrey8PgmAtomic(shot_dir / fname, f, error_out)) {
                return false;
            }
            grey8_ref = fname;
        }
        return true;
    };

    const size_t n_frames = bundle.FrameCount();
    for (size_t fi = 0; fi < n_frames; ++fi) {
        DatasetArchiveFrameFileRefs fref{};
        fref.frame_index = static_cast<uint8_t>(fi);
        const std::string pfx0 = (fi == 0u) ? "cam0" : ("cam0_f" + std::to_string(fi));
        const std::string pfx1 = (fi == 0u) ? "cam1" : ("cam1_f" + std::to_string(fi));
        if (!write_camera(bundle.GetCamFrame(CameraRole::kCam0, fi), pfx0, fref.cam0_raw12_file, fref.cam0_grey8_file) ||
            !write_camera(bundle.GetCamFrame(CameraRole::kCam1, fi), pfx1, fref.cam1_raw12_file, fref.cam1_grey8_file)) {
            return false;
        }
        if (fi == 0u) {
            files.cam0_raw12_file = fref.cam0_raw12_file;
            files.cam1_raw12_file = fref.cam1_raw12_file;
            files.cam0_grey8_file = fref.cam0_grey8_file;
            files.cam1_grey8_file = fref.cam1_grey8_file;
        }
        files.frames.push_back(std::move(fref));
    }

    const std::string meta_json =
        SerializeDatasetShotMetaJson(bundle, det0, det1, shot, files, meta);
    if (!WriteBytesAtomic(shot_dir / "meta.json", meta_json.data(), meta_json.size(), error_out)) {
        return false;
    }

    shot_dir_out = shot_dir.string();
    return true;
}

namespace {

struct JsonValue {
    enum class Kind { kNull, kBool, kNumber, kString, kArray, kObject };
    Kind kind = Kind::kNull;
    bool bool_val = false;
    bool is_integer_token = false;
    double num_val = 0.0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::map<std::string, JsonValue> obj_val;

    const JsonValue* Find(const std::string& key) const {
        if (kind != Kind::kObject) return nullptr;
        auto it = obj_val.find(key);
        return (it == obj_val.end()) ? nullptr : &it->second;
    }
};

class StrictJsonParser {
public:
    explicit StrictJsonParser(const std::string& src) : s_(src) {}

    bool Parse(JsonValue& out, std::string& err_out) {
        SkipWs();
        if (!ParseValue(out, err_out, 0)) return false;
        SkipWs();
        if (pos_ != s_.size()) {
            err_out = "Trailing characters in JSON at byte " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void SkipWs() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool ParseValue(JsonValue& out, std::string& err, int depth) {
        if (depth > 32) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        SkipWs();
        if (pos_ >= s_.size()) {
            err = "Unexpected end of JSON input";
            return false;
        }
        const char ch = s_[pos_];
        if (ch == 'n') return ParseLiteral("null", JsonValue::Kind::kNull, false, out, err);
        if (ch == 't') return ParseLiteral("true", JsonValue::Kind::kBool, true, out, err);
        if (ch == 'f') return ParseLiteral("false", JsonValue::Kind::kBool, false, out, err);
        if (ch == '"') {
            out = JsonValue{};
            out.kind = JsonValue::Kind::kString;
            return ParseString(out.str_val, err);
        }
        if (ch == '{') return ParseObject(out, err, depth);
        if (ch == '[') return ParseArray(out, err, depth);
        if (ch == '-' || (ch >= '0' && ch <= '9')) return ParseNumber(out, err);
        err = std::string("Unexpected JSON token at byte ") + std::to_string(pos_);
        return false;
    }

    bool ParseLiteral(const char* lit, JsonValue::Kind kind, bool bval, JsonValue& out, std::string& err) {
        const size_t len = std::strlen(lit);
        if (pos_ + len > s_.size() || s_.compare(pos_, len, lit) != 0) {
            err = std::string("Invalid JSON literal expected ") + lit;
            return false;
        }
        pos_ += len;
        out = JsonValue{};
        out.kind = kind;
        out.bool_val = bval;
        return true;
    }

    bool ParseString(std::string& str_out, std::string& err) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            err = "Expected '\"' starting JSON string";
            return false;
        }
        ++pos_;
        str_out.clear();
        while (pos_ < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20u) {
                err = "Unescaped control char inside JSON string";
                return false;
            }
            if (c != '\\') {
                str_out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= s_.size()) {
                err = "Unterminated escape in JSON string";
                return false;
            }
            const char esc = s_[pos_++];
            switch (esc) {
                case '"': str_out.push_back('"'); break;
                case '\\': str_out.push_back('\\'); break;
                case '/': str_out.push_back('/'); break;
                case 'b': str_out.push_back('\b'); break;
                case 'f': str_out.push_back('\f'); break;
                case 'n': str_out.push_back('\n'); break;
                case 'r': str_out.push_back('\r'); break;
                case 't': str_out.push_back('\t'); break;
                case 'u': {
                    if (pos_ + 4u > s_.size()) {
                        err = "Incomplete \\uXXXX escape in JSON string";
                        return false;
                    }
                    uint32_t cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        const char hc = s_[pos_++];
                        cp <<= 4;
                        if (hc >= '0' && hc <= '9') cp |= static_cast<uint32_t>(hc - '0');
                        else if (hc >= 'a' && hc <= 'f') cp |= static_cast<uint32_t>(hc - 'a' + 10);
                        else if (hc >= 'A' && hc <= 'F') cp |= static_cast<uint32_t>(hc - 'A' + 10);
                        else {
                            err = "Invalid hex digit in \\uXXXX escape";
                            return false;
                        }
                    }
                    if (cp <= 0x7Fu) {
                        str_out.push_back(static_cast<char>(cp));
                    } else if (cp <= 0x7FFu) {
                        str_out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                        str_out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    } else {
                        str_out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                        str_out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                        str_out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    }
                    break;
                }
                default:
                    err = "Invalid escape sequence in JSON string";
                    return false;
            }
        }
        err = "Unterminated JSON string";
        return false;
    }

    bool ParseNumber(JsonValue& out, std::string& err) {
        const size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            err = "Invalid JSON number";
            return false;
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        const size_t integer_end = pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                err = "Invalid JSON fractional number";
                return false;
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                err = "Invalid JSON exponent";
                return false;
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        const std::string token = s_.substr(start, pos_ - start);
        char* endp = nullptr;
        errno = 0;
        const double v = std::strtod(token.c_str(), &endp);
        if (errno == ERANGE || endp != token.c_str() + token.size() || !std::isfinite(v)) {
            err = "JSON number out of finite double range";
            return false;
        }
        out = JsonValue{};
        out.kind = JsonValue::Kind::kNumber;
        // Preserve token type even when strtod rounds a fractional value to an integer.
        out.is_integer_token = (pos_ == integer_end);
        out.num_val = v;
        return true;
    }

    bool ParseArray(JsonValue& out, std::string& err, int depth) {
        ++pos_;  // '['
        out = JsonValue{};
        out.kind = JsonValue::Kind::kArray;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            JsonValue elem{};
            if (!ParseValue(elem, err, depth + 1)) return false;
            out.arr_val.push_back(std::move(elem));
            SkipWs();
            if (pos_ >= s_.size()) {
                err = "Unterminated JSON array";
                return false;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') {
                err = "Expected ',' or ']' in JSON array";
                return false;
            }
            ++pos_;
        }
    }

    bool ParseObject(JsonValue& out, std::string& err, int depth) {
        ++pos_;  // '{'
        out = JsonValue{};
        out.kind = JsonValue::Kind::kObject;
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWs();
            std::string key;
            if (!ParseString(key, err)) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                err = "Expected ':' after JSON object key";
                return false;
            }
            ++pos_;
            JsonValue val{};
            if (!ParseValue(val, err, depth + 1)) return false;
            out.obj_val[key] = std::move(val);
            SkipWs();
            if (pos_ >= s_.size()) {
                err = "Unterminated JSON object";
                return false;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') {
                err = "Expected ',' or '}' in JSON object";
                return false;
            }
            ++pos_;
        }
    }
};

std::optional<double> JsonOptDouble(const JsonValue& obj, const std::string& key) {
    const JsonValue* v = obj.Find(key);
    if (!v || v->kind != JsonValue::Kind::kNumber || !std::isfinite(v->num_val)) return std::nullopt;
    return v->num_val;
}

std::optional<int64_t> JsonOptInt64(const JsonValue& obj, const std::string& key) {
    const JsonValue* v = obj.Find(key);
    if (!v || v->kind != JsonValue::Kind::kNumber || !std::isfinite(v->num_val)) return std::nullopt;
    const double d = v->num_val;
    if (d < -9e18 || d > 9e18 || std::floor(d) != d) return std::nullopt;
    return static_cast<int64_t>(d);
}

std::optional<bool> JsonOptBool(const JsonValue& obj, const std::string& key) {
    const JsonValue* v = obj.Find(key);
    if (!v || v->kind != JsonValue::Kind::kBool) return std::nullopt;
    return v->bool_val;
}

std::optional<std::string> JsonOptString(const JsonValue& obj, const std::string& key) {
    const JsonValue* v = obj.Find(key);
    if (!v || v->kind != JsonValue::Kind::kString) return std::nullopt;
    return v->str_val;
}

template <typename UIntT>
bool TryArchiveReqUInt(const JsonValue& obj, const std::string& key, UIntT& out, std::string& err_out) {
    auto v = JsonOptInt64(obj, key);
    if (!v || *v < 0 || *v > static_cast<int64_t>(std::numeric_limits<UIntT>::max())) {
        err_out = "Invalid or missing report.shot_ext." + key + " in meta.json";
        return false;
    }
    out = static_cast<UIntT>(*v);
    return true;
}

template <typename UIntT>
bool TryArchiveOptUIntSentinel(const JsonValue& obj, const std::string& key, UIntT sentinel,
                                 std::optional<UIntT>& out, std::string& err_out) {
    out.reset();
    const JsonValue* node = obj.Find(key);
    if (!node || node->kind == JsonValue::Kind::kNull) return true;
    auto v = JsonOptInt64(obj, key);
    if (!v || *v < 0 || *v > static_cast<int64_t>(std::numeric_limits<UIntT>::max())) {
        err_out = "Invalid report.shot_ext." + key + " in meta.json";
        return false;
    }
    const auto uval = static_cast<UIntT>(*v);
    if (uval != sentinel) {
        out = uval;
    }
    return true;
}

bool TryLoadShotExtJson(const JsonValue& en, ShotExtTelemetry& out, std::string& err_out) {
    if (!TryArchiveReqUInt<uint8_t>(en, "ext_version", out.ext_version, err_out) ||
        out.ext_version != 1) {
        if (err_out.empty()) err_out = "Unsupported report.shot_ext.ext_version in meta.json";
        return false;
    }
    if (!TryArchiveReqUInt<uint32_t>(en, "boot_session_id", out.boot_session_id, err_out) ||
        !TryArchiveReqUInt<uint32_t>(en, "sup_session_id", out.sup_session_id, err_out) ||
        !TryArchiveReqUInt<uint32_t>(en, "attempt_gen", out.attempt_gen, err_out) ||
        !TryArchiveReqUInt<uint32_t>(en, "shot_seq", out.shot_seq, err_out) ||
        !TryArchiveReqUInt<uint32_t>(en, "t_ms", out.t_ms, err_out) ||
        !TryArchiveOptUIntSentinel<uint8_t>(en, "trigger_mode_requested", 0xFFu, out.trigger_mode_requested, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "trigger_source_actual", out.trigger_source_actual, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "mic_decision_reason", out.mic_decision_reason, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "sat_history", out.sat_history, err_out) ||
        !TryArchiveOptUIntSentinel<uint16_t>(en, "sat_samples_truthful", 0xFFFFu, out.sat_samples_truthful, err_out) ||
        !TryArchiveOptUIntSentinel<uint8_t>(en, "profile_requested", 0xFFu, out.profile_requested, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "profile_executed", out.profile_executed, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "fallback_reason", out.fallback_reason, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "first_delay_time_ref", out.first_delay_time_ref, err_out) ||
        !TryArchiveReqUInt<uint16_t>(en, "evidence_flags", out.evidence_flags, err_out) ||
        !TryArchiveOptUIntSentinel<uint16_t>(en, "arm_beam_cfg_duty_pm", 0xFFFFu, out.arm_beam_cfg_duty_pm, err_out) ||
        !TryArchiveOptUIntSentinel<uint16_t>(en, "arm_beam_applied_duty_pm", 0xFFFFu, out.arm_beam_applied_duty_pm, err_out) ||
        !TryArchiveOptUIntSentinel<uint16_t>(en, "trig_beam_applied_duty_pm", 0xFFFFu, out.trig_beam_applied_duty_pm, err_out) ||
        !TryArchiveOptUIntSentinel<uint16_t>(en, "mic_rise_us", 0xFFFFu, out.mic_rise_us, err_out) ||
        !TryArchiveOptUIntSentinel<uint32_t>(en, "mic_onset_t_ms", 0xFFFFFFFFu, out.mic_onset_t_ms, err_out) ||
        !TryArchiveOptUIntSentinel<uint32_t>(en, "warmup_ms", 0xFFFFFFFFu, out.warmup_ms, err_out) ||
        !TryArchiveOptUIntSentinel<uint32_t>(en, "trigger_latency_us", 0xFFFFFFFFu, out.trigger_latency_us, err_out) ||
        !TryArchiveOptUIntSentinel<uint32_t>(en, "analysis_us", 0xFFFFFFFFu, out.analysis_us, err_out) ||
        !TryArchiveOptUIntSentinel<uint32_t>(en, "recovery_ms", 0xFFFFFFFFu, out.recovery_ms, err_out) ||
        !TryArchiveReqUInt<uint16_t>(en, "watched_pulse_mask", out.watched_pulse_mask, err_out) ||
        !TryArchiveReqUInt<uint16_t>(en, "unwatched_pulse_mask", out.unwatched_pulse_mask, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "n_pulses_programmed", out.n_pulses_programmed, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "n_pulses_watched", out.n_pulses_watched, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "n_pulses_unwatched", out.n_pulses_unwatched, err_out) ||
        !TryArchiveReqUInt<uint8_t>(en, "speed_quality_code", out.speed_quality_code, err_out)) {
        return false;
    }
    out.trigger_source_name = JsonOptString(en, "trigger_source_name").value_or("");
    out.sat_history_name = JsonOptString(en, "sat_history_name").value_or("");
    out.hand = JsonOptString(en, "hand");
    return true;
}

bool JsonParseVec3(const JsonValue& arr, Vec3d& out) {
    if (arr.kind != JsonValue::Kind::kArray || arr.arr_val.size() != 3u) return false;
    for (size_t i = 0; i < 3u; ++i) {
        if (arr.arr_val[i].kind != JsonValue::Kind::kNumber || !std::isfinite(arr.arr_val[i].num_val)) return false;
        out[i] = arr.arr_val[i].num_val;
    }
    return true;
}

bool JsonParseMat3(const JsonValue& arr, Mat3d& out) {
    if (arr.kind != JsonValue::Kind::kArray || arr.arr_val.size() != 3u) return false;
    for (size_t r = 0; r < 3u; ++r) {
        if (!JsonParseVec3(arr.arr_val[r], out[r])) return false;
    }
    return true;
}

bool JsonParseIntrinsics(const JsonValue& node, CameraIntrinsics& cam) {
    if (node.kind != JsonValue::Kind::kObject) return false;
    cam = CameraIntrinsics{};
    cam.validated = JsonOptBool(node, "validated").value_or(false);
    if (const JsonValue* sz = node.Find("image_size")) {
        if (sz->kind != JsonValue::Kind::kArray || sz->arr_val.size() != 2u) return false;
        if (sz->arr_val[0].kind != JsonValue::Kind::kNumber || sz->arr_val[1].kind != JsonValue::Kind::kNumber) return false;
        cam.width = static_cast<int>(sz->arr_val[0].num_val);
        cam.height = static_cast<int>(sz->arr_val[1].num_val);
    }
    const JsonValue* k_node = node.Find("camera_matrix");
    Mat3d K{};
    if (!k_node || !JsonParseMat3(*k_node, K)) return false;
    cam.fx = K[0][0];
    cam.fy = K[1][1];
    cam.cx = K[0][2];
    cam.cy = K[1][2];
    if (const JsonValue* d_node = node.Find("dist_coeffs")) {
        if (d_node->kind != JsonValue::Kind::kArray) return false;
        for (size_t i = 0; i < cam.dist.size() && i < d_node->arr_val.size(); ++i) {
            if (d_node->arr_val[i].kind == JsonValue::Kind::kNumber && std::isfinite(d_node->arr_val[i].num_val)) {
                cam.dist[i] = d_node->arr_val[i].num_val;
            }
        }
    }
    return std::isfinite(cam.fx) && std::isfinite(cam.fy) && cam.fx > 0.0 && cam.fy > 0.0;
}

JoinOutcome ParseJoinOutcomeStr(const std::string& s, bool& known) {
    known = true;
    if (s == "JOINED_CLEAN") return JoinOutcome::kJoinedClean;
    if (s == "TIMEOUT_MISSING_INPUTS") return JoinOutcome::kTimeoutMissingInputs;
    if (s == "CAMERA_TIMEOUT_REPORTED") return JoinOutcome::kCameraTimeoutReported;
    if (s == "BURST_NOT_COMPLETE") return JoinOutcome::kBurstNotComplete;
    if (s == "FRAME_INTEGRITY_ERROR") return JoinOutcome::kFrameIntegrityError;
    if (s == "STALE_OR_OUT_OF_EPOCH_FRAME") return JoinOutcome::kStaleOrOutOfEpochFrame;
    if (s == "EXTRA_FRAME_ANOMALY") return JoinOutcome::kExtraFrameAnomaly;
    if (s == "DUPLICATE_REPORT") return JoinOutcome::kDuplicateReport;
    if (s == "BOARD_DISARMED_WITHOUT_FRAMES") return JoinOutcome::kBoardDisarmedWithoutFrames;
    if (s == "BOARD_FAULT_OR_SESSION_RESET") return JoinOutcome::kBoardFaultOrSessionReset;
    if (s == "RECOVERY_REQUIRED_BLOCKED") return JoinOutcome::kRecoveryRequiredBlocked;
    if (s == "IDLE_WAIT_SLICE_EXPIRED") return JoinOutcome::kIdleWaitSliceExpired;
    if (s == "SHOT_REFUSED_OR_ABORTED") return JoinOutcome::kShotRefusedOrAborted;
    known = false;
    return JoinOutcome::kFrameIntegrityError;
}

PulseMatchStatus ParsePulseStatusStr(const std::string& s) {
    if (s == "MATCHED_EXACT") return PulseMatchStatus::kMatchedExact;
    if (s == "MATCHED_RELATIVE_ONLY") return PulseMatchStatus::kMatchedRelativeOnly;
    if (s == "AMBIGUOUS_TIMING") return PulseMatchStatus::kAmbiguousTiming;
    if (s == "RESIDUAL_TOO_HIGH") return PulseMatchStatus::kResidualTooHigh;
    if (s == "NON_BALLISTIC_BOUNCE") return PulseMatchStatus::kNonBallisticBounce;
    return PulseMatchStatus::kInsufficientData;
}

TrajectoryModel ParseTrajectoryModelStr(const std::string& s) {
    if (s == "MAT_ROLLING") return TrajectoryModel::kMatRolling;
    if (s == "BOUNCE_OR_IMPULSE") return TrajectoryModel::kBounceOrImpulse;
    if (s == "AMBIGUOUS_ROLL_VS_FLIGHT") return TrajectoryModel::kAmbiguousRollVsFlight;
    return TrajectoryModel::kAirborneBallistic;
}

std::vector<BallDetection2D> ParseDetectionArray(const JsonValue* arr) {
    std::vector<BallDetection2D> out;
    if (!arr || arr->kind != JsonValue::Kind::kArray) return out;
    for (const auto& item : arr->arr_val) {
        if (item.kind != JsonValue::Kind::kObject) continue;
        BallDetection2D d{};
        d.cx_px = JsonOptDouble(item, "cx_px").value_or(0.0);
        d.cy_px = JsonOptDouble(item, "cy_px").value_or(0.0);
        d.radius_px = JsonOptDouble(item, "radius_px").value_or(0.0);
        d.confidence = static_cast<float>(JsonOptDouble(item, "confidence").value_or(0.0));
        d.display_rotated_180 = JsonOptBool(item, "display_rotated_180").value_or(false);
        d.clipped = JsonOptBool(item, "clipped").value_or(false);
        d.border_clipped = JsonOptBool(item, "border_clipped").value_or(d.clipped);
        d.saturated = JsonOptBool(item, "saturated").value_or(false);
        d.refined = JsonOptBool(item, "refined").value_or(false);
        d.center_uncertainty_px = JsonOptDouble(item, "center_uncertainty_px").value_or(0.0);
        d.radial_rms_px = JsonOptDouble(item, "radial_rms_px").value_or(0.0);
        d.inlier_fraction = JsonOptDouble(item, "inlier_fraction").value_or(0.0);
        d.saturated_fraction = JsonOptDouble(item, "saturated_fraction").value_or(0.0);
        d.texture_score = JsonOptDouble(item, "texture_score")
                              .value_or(std::numeric_limits<double>::quiet_NaN());
        d.blur_px = JsonOptDouble(item, "blur_px")
                        .value_or(std::numeric_limits<double>::quiet_NaN());
        if (auto fi = JsonOptInt64(item, "frame_index")) {
            d.frame_index = static_cast<uint8_t>(std::clamp<int64_t>(*fi, 0, kMaxShotBurstFrames - 1));
        }
        out.push_back(d);
    }
    return out;
}

}  // namespace

bool ParseDatasetShotMetaJson(
    const std::string& meta_json,
    ReplayShotMetadata& out,
    std::string& error_out) {
    out = ReplayShotMetadata{};
    JsonValue root{};
    StrictJsonParser parser(meta_json);
    if (!parser.Parse(root, error_out)) {
        return false;
    }
    if (root.kind != JsonValue::Kind::kObject) {
        error_out = "meta.json root must be a JSON object";
        return false;
    }

    out.bundle.event_key = JsonOptString(root, "event_key").value_or("");
    out.tag = JsonOptString(root, "tag").value_or("");
    out.captured_utc = JsonOptString(root, "captured_utc").value_or("");
    out.session_id = JsonOptString(root, "session_id").value_or("");
    out.rig_file = JsonOptString(root, "rig_file").value_or("");
    out.rig_sha256 = JsonOptString(root, "rig_sha256").value_or("");
    out.shot_analogue_gain = static_cast<uint32_t>(std::max<int64_t>(1, JsonOptInt64(root, "shot_analogue_gain").value_or(1)));
    out.swap_cameras = JsonOptBool(root, "swap_cameras").value_or(false);
    out.beam_duty_pct = [&]() -> std::optional<int> {
        auto v = JsonOptInt64(root, "beam_duty_pct");
        return v ? std::optional<int>(static_cast<int>(*v)) : std::nullopt;
    }();
    out.live_applied_beam_duty_pct = [&]() -> std::optional<int> {
        auto v = JsonOptInt64(root, "live_applied_beam_duty_pct");
        return v ? std::optional<int>(static_cast<int>(*v)) : std::nullopt;
    }();
    out.bundle.live_applied_beam_duty_pct = out.live_applied_beam_duty_pct;

    if (const JsonValue* fd = root.Find("flight_dir_horiz_world"); fd && fd->kind != JsonValue::Kind::kNull) {
        Vec3d vec{};
        if (!JsonParseVec3(*fd, vec)) {
            error_out = "Invalid flight_dir_horiz_world array in meta.json";
            return false;
        }
        out.flight_dir_horiz_world = vec;
    } else {
        out.legacy_missing_fields.push_back("flight_dir_horiz_world");
    }

    if (auto c4 = JsonOptBool(root, "enable_c4")) {
        out.enable_c4 = *c4;
    } else {
        out.legacy_missing_fields.push_back("enable_c4");
    }
    if (const auto* config = root.Find("pipeline_config");
        config && config->kind == JsonValue::Kind::kObject && config->Find("enable_bg_subtraction")) {
        out.enable_bg_subtraction = JsonOptBool(*config, "enable_bg_subtraction");
        if (!out.enable_bg_subtraction.has_value()) {
            error_out = "Invalid pipeline_config.enable_bg_subtraction in meta.json";
            return false;
        }
    }

    if (const JsonValue* rg = root.Find("ready_gate"); rg && rg->kind != JsonValue::Kind::kNull) {
        if (rg->kind != JsonValue::Kind::kString) {
            error_out = "Invalid ready_gate value in meta.json (must be string or null)";
            return false;
        }
        ReadyGateMode parsed_rg = ReadyGateMode::kP6Required;
        if (!TryParseReadyGateMode(rg->str_val, parsed_rg)) {
            error_out = "Unknown ready_gate value in meta.json: " + rg->str_val;
            return false;
        }
        out.ready_gate = ReadyGateModeName(parsed_rg);
    }
    if (const JsonValue* req = root.Find("require_ready_ball"); req && req->kind != JsonValue::Kind::kNull) {
        if (req->kind != JsonValue::Kind::kBool) {
            error_out = "Invalid require_ready_ball value in meta.json (must be bool or null)";
            return false;
        }
        if (!out.ready_gate.empty() && req->bool_val != (out.ready_gate == "p6_required")) {
            error_out = "Contradictory ready_gate and require_ready_ball in meta.json";
            return false;
        }
        out.require_ready_ball = req->bool_val;
    }

    if (auto src = JsonOptString(root, "input_source")) {
        out.input_source = *src;
    } else {
        out.legacy_missing_fields.push_back("input_source");
    }
    out.yolo_model_sha256 = JsonOptString(root, "yolo_model_sha256").value_or("");
    out.spin_model_sha256 = JsonOptString(root, "spin_model_sha256").value_or("");

    if (const JsonValue* jn = root.Find("join"); jn && jn->kind == JsonValue::Kind::kObject) {
        out.bundle.generation = static_cast<uint32_t>(std::max<int64_t>(0, JsonOptInt64(*jn, "generation").value_or(1)));
        out.bundle.publish_eligible = JsonOptBool(*jn, "publish_eligible").value_or(false);
        out.bundle.reason = JsonOptString(*jn, "reason").value_or("");
        if (auto oc = JsonOptString(*jn, "outcome")) {
            bool known = false;
            out.bundle.outcome = ParseJoinOutcomeStr(*oc, known);
            if (!known) {
                error_out = "Unknown join.outcome value in meta.json: " + *oc;
                return false;
            }
        } else {
            out.bundle.outcome = JoinOutcome::kJoinedClean;
            out.legacy_missing_fields.push_back("join.outcome");
        }
        const std::string sm = JsonOptString(*jn, "strobe_mode").value_or("LIVE");
        out.bundle.strobe_mode = (sm == "LIVE") ? StrobeMode::kLive : StrobeMode::kDry;
        const std::string tk = JsonOptString(*jn, "trigger_kind").value_or("DETECTED");
        out.bundle.trigger_kind = (tk == "DETECTED") ? TriggerKind::kDetected
                                                     : (tk == "DARK" ? TriggerKind::kDark : TriggerKind::kTest);
    }

    bool missing_pulse_frame = false;
    if (const JsonValue* rn = root.Find("report"); rn && rn->kind == JsonValue::Kind::kObject) {
        BoardShotReport r{};
        r.mcu_session = static_cast<uint32_t>(std::max<int64_t>(0, JsonOptInt64(*rn, "mcu_session").value_or(0)));
        r.shot_seq = static_cast<uint32_t>(std::max<int64_t>(0, JsonOptInt64(*rn, "shot_seq").value_or(0)));
        r.host_generation = static_cast<uint32_t>(std::max<int64_t>(0, JsonOptInt64(*rn, "host_generation").value_or(out.bundle.generation)));
        r.trigger_kind = out.bundle.trigger_kind;
        r.strobe_mode = out.bundle.strobe_mode;
        const std::string co = JsonOptString(*rn, "cam_outcome").value_or("DONE");
        if (co == "DONE") r.cam_outcome = CamHandshakeOutcome::kDone;
        else if (co == "TIMEOUT") r.cam_outcome = CamHandshakeOutcome::kTimeout;
        else if (co == "ABORTED") r.cam_outcome = CamHandshakeOutcome::kAborted;
        else if (co == "ENGINE_ERROR") r.cam_outcome = CamHandshakeOutcome::kEngineError;
        else r.cam_outcome = CamHandshakeOutcome::kUnknown;
        r.mcu_end_name = JsonOptString(*rn, "mcu_end_name").value_or("");

        const std::string cs = JsonOptString(*rn, "completion_state").value_or("COMPLETE");
        if (cs == "COMPLETE") r.completion_state = BurstCompletionState::kComplete;
        else if (cs == "PARTIAL") r.completion_state = BurstCompletionState::kPartial;
        else if (cs == "ABORTED") r.completion_state = BurstCompletionState::kAborted;
        else r.completion_state = BurstCompletionState::kUnknown;

        r.t_cam_combined_us = JsonOptDouble(*rn, "t_cam_combined_us").value_or(0.0);
        r.t_cam0_us = JsonOptDouble(*rn, "t_cam0_us");
        r.t_cam1_us = JsonOptDouble(*rn, "t_cam1_us");
        if (auto tm = JsonOptInt64(*rn, "cam_timeout_mask")) r.cam_timeout_mask = static_cast<uint8_t>(*tm);
        r.board_uid = JsonOptString(*rn, "board_uid");
        r.adc_watch_origin_us = JsonOptDouble(*rn, "adc_watch_origin_us").value_or(0.0);
        r.adc_watch_window_us = JsonOptDouble(*rn, "adc_watch_window_us").value_or(0.0);
        r.overcurrent_or_clamp_fault = JsonOptBool(*rn, "overcurrent_or_clamp_fault").value_or(false);
        r.v_beam_mps = JsonOptDouble(*rn, "v_beam_mps");
        r.cmp_transit_us = [&]() -> std::optional<uint32_t> {
            auto v = JsonOptInt64(*rn, "cmp_transit_us");
            return v ? std::optional<uint32_t>(static_cast<uint32_t>(std::max<int64_t>(0, *v))) : std::nullopt;
        }();
        r.adc_transit_ns = [&]() -> std::optional<uint32_t> {
            auto v = JsonOptInt64(*rn, "adc_transit_ns");
            return v ? std::optional<uint32_t>(static_cast<uint32_t>(std::max<int64_t>(0, *v))) : std::nullopt;
        }();
        r.adc_peak = [&]() -> std::optional<uint16_t> {
            auto v = JsonOptInt64(*rn, "adc_peak");
            return v ? std::optional<uint16_t>(static_cast<uint16_t>(std::clamp<int64_t>(*v, 0, 65535))) : std::nullopt;
        }();
        r.adc_baseline = [&]() -> std::optional<uint16_t> {
            auto v = JsonOptInt64(*rn, "adc_baseline");
            return v ? std::optional<uint16_t>(static_cast<uint16_t>(std::clamp<int64_t>(*v, 0, 65535))) : std::nullopt;
        }();
        if (const JsonValue* sat_v = rn->Find("adc_sat_samples"); sat_v && sat_v->kind != JsonValue::Kind::kNull) {
            auto sat_i = JsonOptInt64(*rn, "adc_sat_samples");
            if (!sat_i || *sat_i < 0 || *sat_i > 65535) {
                error_out = "adc_sat_samples out of uint16 [0..65535] range in meta.json";
                return false;
            }
            r.adc_sat_samples = static_cast<uint16_t>(*sat_i);
        }
        if (const JsonValue* asym_v = rn->Find("adc_asym_q8"); asym_v && asym_v->kind != JsonValue::Kind::kNull) {
            auto asym_i = JsonOptInt64(*rn, "adc_asym_q8");
            if (!asym_v->is_integer_token || !asym_i ||
                *asym_i < static_cast<int64_t>(std::numeric_limits<int16_t>::min()) ||
                *asym_i > static_cast<int64_t>(std::numeric_limits<int16_t>::max())) {
                error_out = "adc_asym_q8 out of int16 [-32768..32767] range or non-integer in meta.json";
                return false;
            }
            r.adc_asym_q8 = static_cast<int16_t>(*asym_i);
        }
        r.hand = JsonOptString(*rn, "hand");
        r.pattern_mode = JsonOptString(*rn, "pattern_mode");
        if (auto fd_us = JsonOptInt64(*rn, "first_delay_us")) {
            r.first_delay_us = static_cast<uint32_t>(std::max<int64_t>(0, *fd_us));
        }
        if (auto dq = JsonOptInt64(*rn, "detect_quality")) r.detect_quality = static_cast<uint16_t>(*dq);
        if (auto lb = JsonOptInt64(*rn, "lut_bin")) r.lut_bin = static_cast<uint8_t>(*lb);
        r.used_fallback = JsonOptBool(*rn, "used_fallback").value_or(false);
        r.interval_uncertain = JsonOptBool(*rn, "interval_uncertain").value_or(false);
        r.late_trigger = JsonOptBool(*rn, "late_trigger").value_or(false);
        r.mic_backup = JsonOptBool(*rn, "mic_backup").value_or(false);
        r.is_probe = JsonOptBool(*rn, "probe").value_or(false);
        r.observed_monotonic_ns = JsonOptInt64(*rn, "observed_monotonic_ns").value_or(0);
        if (auto mms = JsonOptInt64(*rn, "mcu_timestamp_ms")) r.mcu_timestamp_ms = static_cast<uint32_t>(std::max<int64_t>(0, *mms));

        if (const JsonValue* mn = rn->Find("mic"); mn && mn->kind == JsonValue::Kind::kObject) {
            ShotMicTelemetry m{};
            m.seq = static_cast<uint32_t>(std::max<int64_t>(0, JsonOptInt64(*mn, "seq").value_or(0)));
            m.valid = JsonOptBool(*mn, "valid").value_or(false);
            m.onset_valid = JsonOptBool(*mn, "onset_valid").value_or(false);
            m.conv_err = JsonOptBool(*mn, "conv_err").value_or(false);
            m.mic_backup = JsonOptBool(*mn, "mic_backup").value_or(false);
            m.mic_only = JsonOptBool(*mn, "mic_only").value_or(false);
            m.backup_pat = JsonOptString(*mn, "backup_pat").value_or("");
            m.baseline = static_cast<uint16_t>(std::clamp<int64_t>(JsonOptInt64(*mn, "baseline").value_or(0), 0, 65535));
            m.peak_dev = static_cast<uint16_t>(std::clamp<int64_t>(JsonOptInt64(*mn, "peak_dev").value_or(0), 0, 65535));
            m.rms = JsonOptDouble(*mn, "rms").value_or(0.0);
            m.onset_thresh = static_cast<uint16_t>(std::clamp<int64_t>(JsonOptInt64(*mn, "onset_thresh").value_or(0), 0, 65535));
            m.mic_onset_lead_us = static_cast<int32_t>(JsonOptInt64(*mn, "mic_onset_lead_us").value_or(0));
            r.mic = m;
        }

        if (const JsonValue* en = rn->Find("shot_ext"); en && en->kind != JsonValue::Kind::kNull) {
            if (en->kind != JsonValue::Kind::kObject) {
                error_out = "report.shot_ext must be an object or null in meta.json";
                return false;
            }
            ShotExtTelemetry ext{};
            if (!TryLoadShotExtJson(*en, ext, error_out)) {
                return false;
            }
            r.shot_ext = std::move(ext);
        }

        if (const JsonValue* sp = rn->Find("scheduled_pulses")) {
            if (sp->kind != JsonValue::Kind::kArray) {
                error_out = "scheduled_pulses must be an array";
                return false;
            }
            for (const auto& pv : sp->arr_val) {
                if (pv.kind != JsonValue::Kind::kObject) {
                    error_out = "scheduled_pulses element must be an object";
                    return false;
                }
                auto slot = JsonOptInt64(pv, "slot_index");
                auto t_start = JsonOptDouble(pv, "t_start_us");
                auto width = JsonOptDouble(pv, "width_us");
                if (!slot || *slot < 0 || *slot > 255 || !t_start || !width || *width <= 0.0) {
                    error_out = "Invalid scheduled_pulses entry in meta.json";
                    return false;
                }
                ScheduledPulse p{};
                p.slot_index = static_cast<uint8_t>(*slot);
                p.t_start_us = *t_start;
                p.width_us = *width;
                p.current_verified = JsonOptBool(pv, "current_verified").value_or(false);
                if (const JsonValue* fin = pv.Find("frame_index"); fin && fin->kind != JsonValue::Kind::kNull) {
                    auto fiv = JsonOptInt64(pv, "frame_index");
                    if (!fiv || *fiv < 0 || *fiv >= static_cast<int64_t>(kMaxShotBurstFrames)) {
                        error_out = "Invalid scheduled_pulses.frame_index in meta.json";
                        return false;
                    }
                    p.frame_index = static_cast<uint8_t>(*fiv);
                } else {
                    missing_pulse_frame = true;
                }
                if (!r.scheduled_pulses.empty() &&
                    p.NominalMidpointUs() <= r.scheduled_pulses.back().NominalMidpointUs()) {
                    error_out = "scheduled_pulses midpoints not strictly increasing in meta.json";
                    return false;
                }
                if (!r.scheduled_pulses.empty() &&
                    p.frame_index < r.scheduled_pulses.back().frame_index) {
                    error_out = "scheduled_pulses frame_index not non-decreasing in meta.json";
                    return false;
                }
                r.scheduled_pulses.push_back(p);
            }
        }
        out.bundle.report = std::move(r);
    }

    auto parse_geometry = [&](const JsonValue& obj, const std::string& prefix,
                              uint32_t default_w, uint32_t default_h,
                              uint32_t& w, uint32_t& h, uint32_t& y) -> bool {
        auto read = [&](const std::string& key, uint32_t fallback, uint32_t limit, uint32_t& dst) {
            const JsonValue* node = obj.Find(key);
            if (!node || node->kind == JsonValue::Kind::kNull) {
                dst = fallback;
                return true;
            }
            auto n = JsonOptInt64(obj, key);
            if (!node->is_integer_token || !n || *n < 0 || *n > static_cast<int64_t>(limit)) {
                error_out = "Invalid or out-of-bounds integer " + key + " in meta.json";
                return false;
            }
            dst = static_cast<uint32_t>(*n);
            return true;
        };
        // Never inherit an offset from a different frame. Legacy absent/null
        // offsets mean zero; a mixed archive must trip the consistency check.
        if (!read(prefix + "width", default_w, kMira220Width, w) ||
            !read(prefix + "height", default_h, kMira220Height, h) ||
            !read(prefix + "roi_y", 0u, kMira220Height, y)) return false;
        if (w == kMira220Width) return ValidateMira220VerticalRoi(y, h, &error_out);
        // Keep small, non-sensor fixtures readable, but never apply a sensor
        // row offset in resized coordinates.
        if (!w || !h || y != 0u) {
            error_out = "Invalid " + prefix + "frame geometry in meta.json";
            return false;
        }
        return true;
    };

    if (const JsonValue* fn = root.Find("frames"); fn && fn->kind == JsonValue::Kind::kObject) {
        if (const JsonValue* c0 = fn->Find("cam0"); c0 && c0->kind == JsonValue::Kind::kObject) {
            out.cam0_present = JsonOptBool(*c0, "present").value_or(false);
            if (!parse_geometry(*c0, "", kMira220Width, kMira220Height,
                                out.cam0_width, out.cam0_height, out.cam0_roi_y)) return false;
            out.cam0_digital_gain = static_cast<uint32_t>(std::max<int64_t>(1, JsonOptInt64(*c0, "digital_gain").value_or(out.shot_analogue_gain)));
            if (auto p0 = JsonOptInt64(*c0, "pedestal12")) out.cam0_pedestal12 = static_cast<int>(*p0);
            out.cam0_raw12_file = JsonOptString(*c0, "raw12_file").value_or("");
            out.cam0_grey8_file = JsonOptString(*c0, "grey8_file").value_or("");
        }
        if (const JsonValue* c1 = fn->Find("cam1"); c1 && c1->kind == JsonValue::Kind::kObject) {
            out.cam1_present = JsonOptBool(*c1, "present").value_or(false);
            if (!parse_geometry(*c1, "", kMira220Width, kMira220Height,
                                out.cam1_width, out.cam1_height, out.cam1_roi_y)) return false;
            out.cam1_digital_gain = static_cast<uint32_t>(std::max<int64_t>(1, JsonOptInt64(*c1, "digital_gain").value_or(out.shot_analogue_gain)));
            if (auto p1 = JsonOptInt64(*c1, "pedestal12")) out.cam1_pedestal12 = static_cast<int>(*p1);
            out.cam1_raw12_file = JsonOptString(*c1, "raw12_file").value_or("");
            out.cam1_grey8_file = JsonOptString(*c1, "grey8_file").value_or("");
        }
    }

    if (const JsonValue* sfn = root.Find("shot_frames"); sfn && sfn->kind != JsonValue::Kind::kNull) {
        if (sfn->kind != JsonValue::Kind::kObject) {
            error_out = "shot_frames must be an object or null in meta.json";
            return false;
        }
        auto fc = JsonOptInt64(*sfn, "frame_count");
        if (!fc || *fc < 1 || *fc > static_cast<int64_t>(kMaxShotBurstFrames)) {
            error_out = "Invalid shot_frames.frame_count in meta.json";
            return false;
        }
        const auto frame_count_u8 = static_cast<uint8_t>(*fc);
        if (*fc > 1 && (!out.bundle.report || missing_pulse_frame)) {
            error_out = "Multi-frame archive missing report or pulse frame_index";
            return false;
        }
        auto read_uint = [&]<typename UInt>(const char* key, UInt& dest) {
            if (!sfn->Find(key)) return true;
            const auto value = JsonOptInt64(*sfn, key);
            if (!value || *value < 0 || *value > static_cast<int64_t>(std::numeric_limits<UInt>::max())) {
                error_out = std::string("Invalid shot_frames.") + key + " in meta.json";
                return false;
            }
            dest = static_cast<UInt>(*value);
            return true;
        };
        // The serializer also emits zero placeholders when there is no report.
        // Validate those fields without creating a report or discarding evidence.
        auto read_telemetry = [&]<typename Int>(const char* key, Int BoardShotReport::*member) {
            const JsonValue* node = sfn->Find(key);
            if (!node) return true;
            const auto value = JsonOptInt64(*sfn, key);
            if (!node->is_integer_token || !value ||
                *value < static_cast<int64_t>(std::numeric_limits<Int>::min()) ||
                *value > static_cast<int64_t>(std::numeric_limits<Int>::max()) ||
                (!out.bundle.report && *value != 0)) {
                error_out = std::string("Invalid shot_frames.") + key + " in meta.json";
                return false;
            }
            if (out.bundle.report) (*out.bundle.report).*member = static_cast<Int>(*value);
            return true;
        };
        if (!read_telemetry("refine_reject_mask", &BoardShotReport::refine_reject_mask) ||
            !read_telemetry("mic_stalta_q8", &BoardShotReport::mic_stalta_q8) ||
            !read_telemetry("mic_200ms_peak_dev", &BoardShotReport::mic_200ms_peak_dev) ||
            !read_telemetry("mic_200ms_lead_us", &BoardShotReport::mic_200ms_lead_us) ||
            !read_telemetry("mic_200ms_flags", &BoardShotReport::mic_200ms_flags) ||
            !read_telemetry("reject_peak_dev", &BoardShotReport::reject_peak_dev)) {
            return false;
        }
        std::optional<uint8_t> bg_opt;
        if (const JsonValue* bgn = sfn->Find("bg_frame_index"); bgn && bgn->kind != JsonValue::Kind::kNull) {
            auto bgv = JsonOptInt64(*sfn, "bg_frame_index");
            if (!bgv || *bgv < 0 || *bgv > 255) {
                error_out = "Invalid shot_frames.bg_frame_index in meta.json";
                return false;
            }
            if (*bgv != 0xFF) {
                if (*bgv >= *fc) {
                    error_out = "shot_frames.bg_frame_index out of range in meta.json";
                    return false;
                }
                bg_opt = static_cast<uint8_t>(*bgv);
            }
        }
        if (out.bundle.report.has_value()) {
            auto& r = *out.bundle.report;
            r.frame_count = frame_count_u8;
            r.strobe_frames = frame_count_u8;
            r.bg_frame_index = bg_opt;
            if (!read_uint("strobe_frames", r.strobe_frames) || !read_uint("flags", r.frame_flags) ||
                !read_uint("frame_gap_us", r.frame_gap_us) || !read_uint("frame_period_us", r.frame_period_us) ||
                !read_uint("hold0_us", r.hold0_us) || !read_uint("hold_rest_us", r.hold_rest_us)) {
                return false;
            }
        }
        if (const JsonValue* farr = sfn->Find("frames"); farr && farr->kind != JsonValue::Kind::kNull) {
            if (farr->kind != JsonValue::Kind::kArray || farr->arr_val.size() > static_cast<size_t>(kMaxShotBurstFrames)) {
                error_out = "Invalid shot_frames.frames array in meta.json";
                return false;
            }
            std::array<bool, kMaxShotBurstFrames> seen_fi{};
            for (const auto& fe : farr->arr_val) {
                if (fe.kind != JsonValue::Kind::kObject) {
                    error_out = "shot_frames.frames element must be an object";
                    return false;
                }
                auto fi_opt = JsonOptInt64(fe, "frame_index");
                if (!fi_opt || *fi_opt < 0 || *fi_opt >= *fc) {
                    error_out = "Invalid shot_frames.frames[].frame_index in meta.json";
                    return false;
                }
                if (seen_fi[static_cast<size_t>(*fi_opt)]) {
                    error_out = "Duplicate shot_frames.frames[].frame_index in meta.json";
                    return false;
                }
                seen_fi[static_cast<size_t>(*fi_opt)] = true;
                ReplayFrameEntry ent{};
                ent.frame_index = static_cast<uint8_t>(*fi_opt);
                ent.cam0_raw12_file = JsonOptString(fe, "cam0_raw12").value_or("");
                ent.cam1_raw12_file = JsonOptString(fe, "cam1_raw12").value_or("");
                ent.cam0_grey8_file = JsonOptString(fe, "cam0_grey8").value_or("");
                ent.cam1_grey8_file = JsonOptString(fe, "cam1_grey8").value_or("");
                ent.cam0_present = !ent.cam0_raw12_file.empty() || !ent.cam0_grey8_file.empty();
                ent.cam1_present = !ent.cam1_raw12_file.empty() || !ent.cam1_grey8_file.empty();
                ent.cam0_ts_ns = JsonOptInt64(fe, "cam0_ts_ns").value_or(0);
                ent.cam1_ts_ns = JsonOptInt64(fe, "cam1_ts_ns").value_or(0);
                ent.cam0_seq = static_cast<uint32_t>(std::max<int64_t>(0, JsonOptInt64(fe, "cam0_seq").value_or(0)));
                ent.cam1_seq = static_cast<uint32_t>(std::max<int64_t>(0, JsonOptInt64(fe, "cam1_seq").value_or(0)));
                if (!parse_geometry(fe, "cam0_", out.cam0_width, out.cam0_height,
                                    ent.cam0_width, ent.cam0_height, ent.cam0_roi_y)) return false;
                ent.cam0_digital_gain = static_cast<uint32_t>(std::max<int64_t>(1, JsonOptInt64(fe, "cam0_digital_gain").value_or(out.cam0_digital_gain)));
                if (auto p0 = JsonOptInt64(fe, "cam0_pedestal12")) ent.cam0_pedestal12 = static_cast<int>(*p0);
                else if (ent.frame_index == 0u) ent.cam0_pedestal12 = out.cam0_pedestal12;
                if (!parse_geometry(fe, "cam1_", out.cam1_width, out.cam1_height,
                                    ent.cam1_width, ent.cam1_height, ent.cam1_roi_y)) return false;
                ent.cam1_digital_gain = static_cast<uint32_t>(std::max<int64_t>(1, JsonOptInt64(fe, "cam1_digital_gain").value_or(out.cam1_digital_gain)));
                if (auto p1 = JsonOptInt64(fe, "cam1_pedestal12")) ent.cam1_pedestal12 = static_cast<int>(*p1);
                else if (ent.frame_index == 0u) ent.cam1_pedestal12 = out.cam1_pedestal12;
                out.frames.push_back(std::move(ent));
            }
            std::sort(out.frames.begin(), out.frames.end(),
                      [](const ReplayFrameEntry& a, const ReplayFrameEntry& b) {
                          return a.frame_index < b.frame_index;
                      });
        }
    }

    if (out.frames.empty() && (out.cam0_present || out.cam1_present)) {
        ReplayFrameEntry f0{};
        f0.frame_index = 0;
        f0.cam0_present = out.cam0_present;
        f0.cam0_width = out.cam0_width;
        f0.cam0_height = out.cam0_height;
        f0.cam0_roi_y = out.cam0_roi_y;
        f0.cam0_digital_gain = out.cam0_digital_gain;
        f0.cam0_pedestal12 = out.cam0_pedestal12;
        f0.cam0_raw12_file = out.cam0_raw12_file;
        f0.cam0_grey8_file = out.cam0_grey8_file;
        f0.cam1_present = out.cam1_present;
        f0.cam1_width = out.cam1_width;
        f0.cam1_height = out.cam1_height;
        f0.cam1_roi_y = out.cam1_roi_y;
        f0.cam1_digital_gain = out.cam1_digital_gain;
        f0.cam1_pedestal12 = out.cam1_pedestal12;
        f0.cam1_raw12_file = out.cam1_raw12_file;
        f0.cam1_grey8_file = out.cam1_grey8_file;
        out.frames.push_back(std::move(f0));
    }

    if (out.bundle.report && !out.bundle.report->HasConsistentFrameLayout()) {
        error_out = "Inconsistent shot_frames layout or pulse frame_index in meta.json";
        return false;
    }

    if (const JsonValue* dn = root.Find("detections"); dn && dn->kind == JsonValue::Kind::kObject) {
        out.cam0_detections = ParseDetectionArray(dn->Find("cam0"));
        out.cam1_detections = ParseDetectionArray(dn->Find("cam1"));
    }

    if (const JsonValue* pr = root.Find("pipeline_result"); pr && pr->kind == JsonValue::Kind::kObject) {
        out.has_pipeline_result = true;
        out.live_result.event_key = out.bundle.event_key;
        out.live_result.admissible = JsonOptBool(*pr, "admissible").value_or(false);
        out.live_result.publish_eligible = JsonOptBool(*pr, "publish_eligible").value_or(false);
        out.live_result.stale_for_sim = JsonOptBool(*pr, "stale_for_sim").value_or(false);
        out.live_result.reconstruction_mode =
            (JsonOptString(*pr, "reconstruction_mode").value_or("STEREO") == "STEREO")
                ? ReconstructionMode::kStereo
                : ReconstructionMode::kMonoEstimate;
        out.live_result.trajectory_model =
            ParseTrajectoryModelStr(JsonOptString(*pr, "trajectory_model").value_or("AIRBORNE_BALLISTIC"));
        out.live_result.pulse_status =
            ParsePulseStatusStr(JsonOptString(*pr, "pulse_status").value_or("INSUFFICIENT_DATA"));
        out.live_result.absolute_slot_resolved = JsonOptBool(*pr, "absolute_slot_resolved").value_or(false);
        out.live_result.matched_stereo_points =
            static_cast<size_t>(std::max<int64_t>(0, JsonOptInt64(*pr, "matched_stereo_points").value_or(0)));
        out.live_result.speed_mps = JsonOptDouble(*pr, "speed_mps");
        out.live_result.v_first_image_mps = JsonOptDouble(*pr, "v_first_image_mps");
        out.live_result.v_impact_mps = JsonOptDouble(*pr, "v_impact_mps");
        out.live_result.putt_roll_spin_ratio = JsonOptDouble(*pr, "putt_roll_spin_ratio");
        out.live_result.is_putt_mode = JsonOptBool(*pr, "is_putt_mode").value_or(false);
        if (const auto* rest = pr->Find("resting_ball_world_m"); rest && rest->kind != JsonValue::Kind::kNull) {
            Vec3d point{};
            if (!JsonParseVec3(*rest, point)) {
                error_out = "Invalid resting_ball_world_m in meta.json";
                return false;
            }
            out.live_result.resting_ball_world_m = point;
        }
        out.live_result.vla_deg = JsonOptDouble(*pr, "vla_deg");
        out.live_result.hla_deg = JsonOptDouble(*pr, "hla_deg");
        if (auto bs = JsonOptInt64(*pr, "back_spin_rpm")) out.live_result.back_spin_rpm = static_cast<int>(*bs);
        if (auto ss = JsonOptInt64(*pr, "side_spin_rpm")) out.live_result.side_spin_rpm = static_cast<int>(*ss);
        if (auto rs = JsonOptInt64(*pr, "rifle_spin_rpm")) out.live_result.rifle_spin_rpm = static_cast<int>(*rs);
        out.live_result.total_spin_rpm = JsonOptDouble(*pr, "total_spin_rpm");
        out.live_result.effective_2d_spin_rpm = JsonOptDouble(*pr, "effective_2d_spin_rpm");
        if (const JsonValue* ov = pr->Find("omega_world_rad_s"); ov && ov->kind == JsonValue::Kind::kArray) {
            Vec3d ow{};
            if (JsonParseVec3(*ov, ow)) out.live_result.omega_world_rad_s = ow;
        }
        out.live_result.spin_projection_basis = JsonOptString(*pr, "spin_projection_basis").value_or("");
        out.live_result.spin_source = JsonOptString(*pr, "spin_source").value_or("");
        out.live_result.velocity_reference =
            JsonOptString(*pr, "velocity_reference").value_or("FIRST_OBSERVED_PULSE_MIDPOINT");
        if (auto fslot = JsonOptInt64(*pr, "first_observed_pulse_slot")) {
            out.live_result.first_observed_pulse_slot = static_cast<uint8_t>(*fslot);
        }
        out.live_result.first_observed_midpoint_us = JsonOptDouble(*pr, "first_observed_midpoint_us");
        out.live_result.observed_span_us = JsonOptDouble(*pr, "observed_span_us").value_or(0.0);
        if (const JsonValue* pv = pr->Find("p0_world_m"); pv && pv->kind == JsonValue::Kind::kArray) {
            Vec3d p0{};
            if (JsonParseVec3(*pv, p0)) out.live_result.p0_world_m = p0;
        }
        if (const JsonValue* mv = pr->Find("metric_validity"); mv && mv->kind == JsonValue::Kind::kObject) {
            out.live_result.validity.speed = JsonOptBool(*mv, "speed").value_or(false);
            out.live_result.validity.vla = JsonOptBool(*mv, "vla").value_or(false);
            out.live_result.validity.hla = JsonOptBool(*mv, "hla").value_or(false);
            out.live_result.validity.spin = JsonOptBool(*mv, "spin").value_or(false);
        }
        out.live_result.reason = JsonOptString(*pr, "reason").value_or("");
    }
    return true;
}

bool LoadRigCalibrationSnapshotJson(
    const std::string& rig_json,
    const std::string& expected_sha256,
    StereoRigCalibration& rig_out,
    std::string& actual_sha256_out,
    std::string& error_out) {
    rig_out = StereoRigCalibration{};
    actual_sha256_out = ComputeSha256Hex(rig_json.data(), rig_json.size());
    if (!expected_sha256.empty() && actual_sha256_out != expected_sha256) {
        error_out = "Rig SHA-256 mismatch (expected " + expected_sha256 + ", got " + actual_sha256_out + ")";
        return false;
    }
    JsonValue root{};
    StrictJsonParser parser(rig_json);
    if (!parser.Parse(root, error_out)) return false;
    if (root.kind != JsonValue::Kind::kObject) {
        error_out = "rig.json root must be a JSON object";
        return false;
    }
    rig_out.world_registered = JsonOptBool(root, "world_registered").value_or(false);
    const JsonValue* c0 = root.Find("cam0");
    const JsonValue* c1 = root.Find("cam1");
    if (!c0 || !c1 ||
        !c0->Find("intrinsics") || !c1->Find("intrinsics") ||
        !JsonParseIntrinsics(*c0->Find("intrinsics"), rig_out.cam0) ||
        !JsonParseIntrinsics(*c1->Find("intrinsics"), rig_out.cam1)) {
        error_out = "Failed parsing cam0/cam1 intrinsics from rig JSON";
        return false;
    }
    const JsonValue* st = root.Find("stereo");
    if (!st ||
        !st->Find("R_10") || !JsonParseMat3(*st->Find("R_10"), rig_out.R_10) ||
        !st->Find("t_10") || !JsonParseVec3(*st->Find("t_10"), rig_out.t_10) ||
        !st->Find("R_world_from_cam0") || !JsonParseMat3(*st->Find("R_world_from_cam0"), rig_out.R_world_from_cam0) ||
        !st->Find("t_world_cam0") || !JsonParseVec3(*st->Find("t_world_cam0"), rig_out.t_world_cam0)) {
        error_out = "Failed parsing stereo/world transforms from rig JSON";
        return false;
    }
    if (const auto* light = st->Find("strobe_world_m"); light && light->kind != JsonValue::Kind::kNull) {
        Vec3d position{};
        if (!JsonParseVec3(*light, position)) {
            error_out = "Invalid stereo.strobe_world_m in rig JSON";
            return false;
        }
        rig_out.strobe_world_m = position;
    }
    return true;
}

bool ApplyReplayShotRoiToRig(
    const ReplayShotMetadata& meta,
    StereoRigCalibration& rig_inout,
    std::string& error_out) {

    error_out.clear();
    bool has_c0 = meta.cam0_present;
    uint32_t c0_h = meta.cam0_present ? meta.cam0_height : kMira220Height;
    uint32_t c0_y = meta.cam0_present ? meta.cam0_roi_y : 0u;

    bool has_c1 = meta.cam1_present;
    uint32_t c1_h = meta.cam1_present ? meta.cam1_height : kMira220Height;
    uint32_t c1_y = meta.cam1_present ? meta.cam1_roi_y : 0u;

    auto native_width = [&](const auto& entry) {
        if ((entry.cam0_present && entry.cam0_width != kMira220Width) ||
            (entry.cam1_present && entry.cam1_width != kMira220Width)) {
            error_out = "Mira220 vertical ROI replay requires native 1600-pixel width";
            return false;
        }
        return true;
    };
    if (!native_width(meta)) return false;
    for (const auto& fe : meta.frames) {
        if (!native_width(fe)) return false;
        if (fe.cam0_present) {
            if (!has_c0) {
                has_c0 = true;
                c0_h = fe.cam0_height;
                c0_y = fe.cam0_roi_y;
            } else if (fe.cam0_height != c0_h || fe.cam0_roi_y != c0_y) {
                error_out = "Conflicting CAM0 vertical ROI across frames within shot (frame " +
                            std::to_string(fe.frame_index) + ": h=" + std::to_string(fe.cam0_height) +
                            " roi_y=" + std::to_string(fe.cam0_roi_y) + ", expected h=" +
                            std::to_string(c0_h) + " roi_y=" + std::to_string(c0_y) + ")";
                return false;
            }
        }
        if (fe.cam1_present) {
            if (!has_c1) {
                has_c1 = true;
                c1_h = fe.cam1_height;
                c1_y = fe.cam1_roi_y;
            } else if (fe.cam1_height != c1_h || fe.cam1_roi_y != c1_y) {
                error_out = "Conflicting CAM1 vertical ROI across frames within shot (frame " +
                            std::to_string(fe.frame_index) + ": h=" + std::to_string(fe.cam1_height) +
                            " roi_y=" + std::to_string(fe.cam1_roi_y) + ", expected h=" +
                            std::to_string(c1_h) + " roi_y=" + std::to_string(c1_y) + ")";
                return false;
            }
        }
    }

    if (c0_y == 0u && c0_h == kMira220Height && c1_y == 0u && c1_h == kMira220Height) {
        return true;
    }
    return ApplyRoiToRigCalibration(rig_inout, c0_y, c0_h, c1_y, c1_h, &error_out);
}

bool ResolveReplayInputs(
    const std::string& shot_dir,
    const ReplayShotMetadata& meta,
    const ReplayOverrideOptions& opts,
    ReplayResolvedInputs& out,
    std::string& error_out) {
    out = ReplayResolvedInputs{};
    const fs::path sdir(shot_dir);

    auto has_file = [&](bool present, const std::string& fname) -> bool {
        return present && !fname.empty() && fs::exists(sdir / fname);
    };

    const bool raw0_ok = has_file(meta.cam0_present, meta.cam0_raw12_file);
    const bool raw1_ok = has_file(meta.cam1_present, meta.cam1_raw12_file);
    const bool grey0_ok = has_file(meta.cam0_present, meta.cam0_grey8_file);
    const bool grey1_ok = has_file(meta.cam1_present, meta.cam1_grey8_file);

    // Never replay a partial stereo movie as if all inputs (especially the
    // background) were present. Legacy single-frame mono captures remain valid.
    if (meta.bundle.report && meta.bundle.report->frame_count > 1u) {
        if (meta.frames.size() != meta.bundle.report->frame_count) {
            error_out = "Incomplete shot_frames.frames array in " + shot_dir;
            return false;
        }
        for (size_t k = 0; k < meta.frames.size(); ++k) {
            const auto& fe = meta.frames[k];
            if (fe.frame_index != k || !fe.cam0_present || !fe.cam1_present ||
                fe.cam0_width != meta.cam0_width || fe.cam0_height != meta.cam0_height ||
                fe.cam0_roi_y != meta.cam0_roi_y ||
                fe.cam1_width != meta.cam1_width || fe.cam1_height != meta.cam1_height ||
                fe.cam1_roi_y != meta.cam1_roi_y) {
                error_out = "Incomplete or inconsistent stereo frame " + std::to_string(k) + " in " + shot_dir;
                return false;
            }
        }
    }

    if (opts.use_raw12) {
        if ((meta.cam0_present && !raw0_ok) || (meta.cam1_present && !raw1_ok) ||
            (!meta.cam0_present && !meta.cam1_present)) {
            error_out = "--use-raw12 requested but .raw12 capture file is missing in " + shot_dir;
            return false;
        }
        for (const auto& fe : meta.frames) {
            if ((fe.cam0_present && !has_file(true, fe.cam0_raw12_file)) ||
                (fe.cam1_present && !has_file(true, fe.cam1_raw12_file))) {
                error_out = "--use-raw12 requested but frame " + std::to_string(fe.frame_index) +
                            " .raw12 capture file is missing in " + shot_dir;
                return false;
            }
        }
        out.input_source = "raw12";
        if (!meta.input_source.empty() && meta.input_source != "raw12") {
            out.override_notes.push_back("input_source overridden: " + meta.input_source + " -> raw12 (--use-raw12)");
        }
    } else if (grey0_ok || grey1_ok) {
        for (const auto& fe : meta.frames) {
            if ((fe.cam0_present && !has_file(true, fe.cam0_grey8_file) && !has_file(true, fe.cam0_raw12_file)) ||
                (fe.cam1_present && !has_file(true, fe.cam1_grey8_file) && !has_file(true, fe.cam1_raw12_file))) {
                error_out = "Missing image file for frame " + std::to_string(fe.frame_index) + " in " + shot_dir;
                return false;
            }
        }
        out.input_source = "grey8";
        if (!meta.input_source.empty() && meta.input_source != "grey8") {
            out.override_notes.push_back("input_source resolved as grey8 (archived: " + meta.input_source + ")");
        }
    } else if (raw0_ok || raw1_ok) {
        for (const auto& fe : meta.frames) {
            if ((fe.cam0_present && !has_file(true, fe.cam0_raw12_file)) ||
                (fe.cam1_present && !has_file(true, fe.cam1_raw12_file))) {
                error_out = "Missing .raw12 image file for frame " + std::to_string(fe.frame_index) + " in " + shot_dir;
                return false;
            }
        }
        out.input_source = "raw12";
    } else {
        error_out = "No readable cam0/cam1 image files found in " + shot_dir;
        return false;
    }

    if (opts.flight_dir_override.has_value()) {
        out.flight_dir_horiz_world = *opts.flight_dir_override;
        out.override_notes.push_back("flight_dir_horiz_world explicitly overridden via CLI");
    } else if (meta.flight_dir_horiz_world.has_value()) {
        out.flight_dir_horiz_world = *meta.flight_dir_horiz_world;
    } else {
        out.flight_dir_horiz_world = {1.0, 0.0, 0.0};
        out.override_notes.push_back("flight_dir_horiz_world missing (legacy meta.json); defaulted to {1,0,0}");
    }

    if (opts.enable_c4_override.has_value()) {
        out.enable_c4 = *opts.enable_c4_override;
        out.override_notes.push_back("enable_c4 explicitly overridden via CLI");
    } else if (meta.enable_c4.has_value()) {
        out.enable_c4 = *meta.enable_c4;
    } else {
        out.enable_c4 = false;
        out.override_notes.push_back("enable_c4 missing (legacy meta.json); defaulted to false");
    }

    if (opts.enable_bg_sub_override.has_value()) {
        out.enable_bg_subtraction = *opts.enable_bg_sub_override;
        out.override_notes.push_back(std::string("enable_bg_subtraction explicitly overridden via CLI: ") +
                                     (out.enable_bg_subtraction ? "on (--bg-sub)" : "off (--no-bg-sub)"));
    } else {
        out.enable_bg_subtraction = meta.enable_bg_subtraction.value_or(true);
    }
    return true;
}

bool OverrideReplayPulseTiming(BoardShotReport& report, std::vector<ScheduledPulse> pulses,
                               std::string& error_out) {
    if (report.frame_count > 1u) {
        if (pulses.size() != report.scheduled_pulses.size()) {
            error_out = "--pulses must preserve the archived multi-frame pulse count";
            return false;
        }
        for (size_t k = 0; k < pulses.size(); ++k) {
            const auto& original = report.scheduled_pulses[k];
            auto& replacement = pulses[k];
            replacement.slot_index = original.slot_index;
            replacement.frame_index = original.frame_index;
            replacement.current_verified = original.current_verified &&
                replacement.t_start_us == original.t_start_us && replacement.width_us == original.width_us;
        }
    }
    report.scheduled_pulses = std::move(pulses);
    return true;
}

bool ValidateStandaloneReplayImageArgs(
    const std::string& cam0_path,
    const std::string& cam1_path,
    bool use_raw12,
    std::string& resolved_input_source_out,
    std::string& error_out) {
    auto has_raw12_ext = [](const std::string& p) -> bool {
        if (p.size() < 6u) return false;
        std::string tail = p.substr(p.size() - 6u);
        for (char& ch : tail) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return tail == ".raw12";
    };
    const bool r0 = has_raw12_ext(cam0_path);
    const bool r1 = has_raw12_ext(cam1_path);
    if (use_raw12) {
        if (!r0 || !r1) {
            error_out = "--use-raw12 requires .raw12 input files for both --cam0 and --cam1";
            return false;
        }
        resolved_input_source_out = "raw12";
        return true;
    }
    if (r0 != r1) {
        error_out = "Mismatched image formats between --cam0 and --cam1";
        return false;
    }
    resolved_input_source_out = r0 ? "raw12" : "grey8";
    return true;
}

std::string FormatReplayKinematicsLine(const V2ProcessedShot& shot) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(3);
    os << "kinematics:      ";
    if (shot.validity.speed && shot.speed_mps.has_value()) {
        os << "speed=" << (*shot.speed_mps * 2.23693629) << " mph (" << *shot.speed_mps << " m/s)";
    } else {
        os << "speed=UNAVAILABLE";
    }
    os << "  VLA=";
    if (shot.validity.vla && shot.vla_deg.has_value()) {
        os << *shot.vla_deg << " deg";
    } else {
        os << "UNAVAILABLE";
    }
    os << "  HLA=";
    if (shot.validity.hla && shot.hla_deg.has_value()) {
        os << *shot.hla_deg << " deg";
    } else {
        os << "UNAVAILABLE";
    }
    return os.str();
}

bool CompareReplayParity(
    const V2ProcessedShot& replayed,
    const V2ProcessedShot& live_exp,
    std::string* diff_detail_out) {
    auto opt_double_close = [](const std::optional<double>& a, const std::optional<double>& b, double tol) -> bool {
        if (a.has_value() != b.has_value()) return false;
        return !a.has_value() || (std::isfinite(*a) && std::isfinite(*b) && std::abs(*a - *b) <= tol);
    };
    auto vec3_close = [](const std::optional<Vec3d>& a, const std::optional<Vec3d>& b, double tol) -> bool {
        if (a.has_value() != b.has_value()) return false;
        if (!a.has_value()) return true;
        for (size_t i = 0; i < 3; ++i) {
            if (!std::isfinite((*a)[i]) || !std::isfinite((*b)[i]) || std::abs((*a)[i] - (*b)[i]) > tol) {
                return false;
            }
        }
        return true;
    };

    std::vector<std::string> diffs;
    if (replayed.admissible != live_exp.admissible) diffs.push_back("admissible");
    if (replayed.publish_eligible != live_exp.publish_eligible) diffs.push_back("publish_eligible");
    if (replayed.reconstruction_mode != live_exp.reconstruction_mode) diffs.push_back("reconstruction_mode");
    if (replayed.trajectory_model != live_exp.trajectory_model) diffs.push_back("trajectory_model");
    if (replayed.pulse_status != live_exp.pulse_status) diffs.push_back("pulse_status");
    if (replayed.absolute_slot_resolved != live_exp.absolute_slot_resolved) diffs.push_back("absolute_slot_resolved");
    if (replayed.matched_stereo_points != live_exp.matched_stereo_points) diffs.push_back("matched_stereo_points");
    if (replayed.validity.speed != live_exp.validity.speed ||
        replayed.validity.vla != live_exp.validity.vla ||
        replayed.validity.hla != live_exp.validity.hla ||
        replayed.validity.spin != live_exp.validity.spin) {
        diffs.push_back("metric_validity");
    }
    if (replayed.velocity_reference != live_exp.velocity_reference) diffs.push_back("velocity_reference");
    if (replayed.first_observed_pulse_slot != live_exp.first_observed_pulse_slot) {
        diffs.push_back("first_observed_pulse_slot");
    }
    if (!opt_double_close(replayed.first_observed_midpoint_us, live_exp.first_observed_midpoint_us, 1e-2)) {
        diffs.push_back("first_observed_midpoint_us");
    }
    if (std::abs(replayed.observed_span_us - live_exp.observed_span_us) > 1e-2) {
        diffs.push_back("observed_span_us");
    }
    if (!vec3_close(replayed.p0_world_m, live_exp.p0_world_m, 1e-4)) {
        diffs.push_back("p0_world_m");
    }
    if (!opt_double_close(replayed.speed_mps, live_exp.speed_mps, 1e-2)) diffs.push_back("speed_mps");
    if (live_exp.v_first_image_mps && !opt_double_close(replayed.v_first_image_mps, live_exp.v_first_image_mps, 1e-2)) {
        diffs.push_back("v_first_image_mps");
    }
    if (live_exp.v_impact_mps && !opt_double_close(replayed.v_impact_mps, live_exp.v_impact_mps, 1e-2)) {
        diffs.push_back("v_impact_mps");
    }
    if (live_exp.putt_roll_spin_ratio && !opt_double_close(replayed.putt_roll_spin_ratio, live_exp.putt_roll_spin_ratio, 1e-2)) {
        diffs.push_back("putt_roll_spin_ratio");
    }
    if (!opt_double_close(replayed.vla_deg, live_exp.vla_deg, 1e-2)) diffs.push_back("vla_deg");
    if (!opt_double_close(replayed.hla_deg, live_exp.hla_deg, 1e-2)) diffs.push_back("hla_deg");
    if (replayed.back_spin_rpm != live_exp.back_spin_rpm) diffs.push_back("back_spin_rpm");
    if (replayed.side_spin_rpm != live_exp.side_spin_rpm) diffs.push_back("side_spin_rpm");
    if (replayed.rifle_spin_rpm != live_exp.rifle_spin_rpm) diffs.push_back("rifle_spin_rpm");
    if (!opt_double_close(replayed.total_spin_rpm, live_exp.total_spin_rpm, 1e-1)) diffs.push_back("total_spin_rpm");
    if (!opt_double_close(replayed.effective_2d_spin_rpm, live_exp.effective_2d_spin_rpm, 1e-1)) {
        diffs.push_back("effective_2d_spin_rpm");
    }

    if (diff_detail_out) {
        diff_detail_out->clear();
        for (size_t i = 0; i < diffs.size(); ++i) {
            if (i > 0) *diff_detail_out += ", ";
            *diff_detail_out += diffs[i];
        }
    }
    return diffs.empty();
}

}  // namespace golf_sim::v4
