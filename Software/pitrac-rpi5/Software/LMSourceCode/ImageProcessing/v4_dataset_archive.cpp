/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_dataset_archive.hpp"
#include "v4l2_mira220_backend.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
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
        (void)::chown(p.c_str(), static_cast<uid_t>(-1), exp_gid);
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
        (void)::chown(p.c_str(), static_cast<uid_t>(-1), exp_gid);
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
    }
    return "INSUFFICIENT_DATA";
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
           << ",\"texture_score\":";
        WriteJsonDouble(os, d.texture_score, 4);
        os << ",\"blur_px\":";
        WriteJsonDouble(os, d.blur_px, 4);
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
    os << ",\"shot_analogue_gain\":" << extra.shot_analogue_gain
       << ",\"swap_cameras\":" << (extra.swap_cameras ? "true" : "false")
       << ",\"join\":{"
       << "\"generation\":" << bundle.generation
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
           << ",\"completion_state\":\"" << CompletionStateStr(r.completion_state) << "\""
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

    os << ",\"detections\":{\"cam0\":";
    WriteDetectionsJson(os, det0);
    os << ",\"cam1\":";
    WriteDetectionsJson(os, det1);
    os << "}";

    os << ",\"pipeline_result\":{"
       << "\"admissible\":" << (shot.admissible ? "true" : "false")
       << ",\"publish_eligible\":" << (shot.publish_eligible ? "true" : "false")
       << ",\"reconstruction_mode\":\"" << ReconModeStr(shot.reconstruction_mode) << "\""
       << ",\"pulse_status\":\"" << PulseStatusStr(shot.pulse_status) << "\""
       << ",\"absolute_slot_resolved\":" << (shot.absolute_slot_resolved ? "true" : "false")
       << ",\"matched_stereo_points\":" << shot.matched_stereo_points
       << ",\"speed_mps\":";
    if (shot.validity.speed && shot.speed_mps.has_value()) WriteJsonDouble(os, *shot.speed_mps, 4); else os << "null";
    os << ",\"vla_deg\":";
    if (shot.validity.vla && shot.vla_deg.has_value()) WriteJsonDouble(os, *shot.vla_deg, 4); else os << "null";
    os << ",\"hla_deg\":";
    if (shot.validity.hla && shot.hla_deg.has_value()) WriteJsonDouble(os, *shot.hla_deg, 4); else os << "null";
    os << ",\"back_spin_rpm\":";
    if (shot.validity.spin && shot.back_spin_rpm.has_value()) os << *shot.back_spin_rpm; else os << "null";
    os << ",\"side_spin_rpm\":";
    if (shot.validity.spin && shot.side_spin_rpm.has_value()) os << *shot.side_spin_rpm; else os << "null";
    os << ",\"total_spin_rpm\":";
    if (shot.validity.spin && shot.total_spin_rpm.has_value()) WriteJsonDouble(os, *shot.total_spin_rpm, 2); else os << "null";
    os << ",\"metric_validity\":{"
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
    auto write_camera = [&](const std::optional<RawFrame>& opt_f,
                            const char* role,
                            std::string& raw12_ref,
                            std::string& grey8_ref) -> bool {
        if (!opt_f.has_value() || !opt_f->valid) {
            return true;
        }
        const RawFrame& f = *opt_f;
        const size_t expected_raw12_bytes =
            ((f.width % 2u) == 0u)
                ? (static_cast<size_t>((f.width * 3u) / 2u) * static_cast<size_t>(f.height))
                : 0u;

        if (!f.raw12_tight.empty() && expected_raw12_bytes > 0u &&
            f.raw12_tight.size() == expected_raw12_bytes) {
            const std::string fname = std::string(role) + ".raw12";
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
            const std::string fname = std::string(role) + ".raw12";
            if (!WriteBytesAtomic(shot_dir / fname, tight.data(), tight.size(), error_out)) {
                return false;
            }
            raw12_ref = fname;
        }

        if (f.format == CapturePixelFormat::kGrey8) {
            const std::string fname = std::string(role) + "_grey8.pgm";
            if (!WriteGrey8PgmAtomic(shot_dir / fname, f, error_out)) {
                return false;
            }
            grey8_ref = fname;
        }
        return true;
    };

    if (!write_camera(bundle.cam0_frame, "cam0", files.cam0_raw12_file, files.cam0_grey8_file) ||
        !write_camera(bundle.cam1_frame, "cam1", files.cam1_raw12_file, files.cam1_grey8_file)) {
        return false;
    }

    const std::string meta_json =
        SerializeDatasetShotMetaJson(bundle, det0, det1, shot, files, meta);
    if (!WriteBytesAtomic(shot_dir / "meta.json", meta_json.data(), meta_json.size(), error_out)) {
        return false;
    }

    shot_dir_out = shot_dir.string();
    return true;
}

}  // namespace golf_sim::v4
