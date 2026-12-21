/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_camd_main.cpp -- Least-privilege Board v4 native Mira220 camera service (pitrac-camd).
 *
 * Runs as dedicated `pitrac-cam` user (video, i2c, pitrac-board-ipc, pitrac-web) so
 * `pitrac-web` NEVER needs video, i2c, or sudo access (Rev 3.1 §3).
 *
 * Enforces:
 * - Kernel SO_PEERCRED authorization (allows only pitrac-web, pitrac-cam, or root).
 * - Machine-wide camera lock (/run/pitrac-camera/camera.lock) acquired ONLY during
 *   active capture operations and released immediately when idle so pitrac-lm.service
 *   can claim the cameras cleanly without contention.
 * - Native V4L2/RP1-CFE Mira220 GREY (Y8_1X8) & RAW12 (Y12P / Y12_1X12) capture via
 *   V4L2Mira220Backend + optional warm NCNNDetector (yolo26-ball-detector 736x544).
 */

#include "ncnn_detector.hpp"
#include "v4_hardware_profile.hpp"
#include "v4l2_mira220_backend.hpp"

#include <opencv2/opencv.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <grp.h>
#include <iomanip>
#include <iostream>
#include <locale>
#include <memory>
#include <mutex>
#include <poll.h>
#include <pwd.h>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace golf_sim::v4;

namespace {

std::atomic<bool> g_running{true};

void HandleSignal(int) {
    g_running.store(false);
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string JsonExtractString(const std::string& json, const std::string& key, const std::string& fallback = "") {
    const std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return fallback;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return fallback;
    ++pos;
    std::string val;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) ++pos;
        val.push_back(json[pos++]);
    }
    return val;
}

int64_t JsonExtractInt(const std::string& json, const std::string& key, int64_t fallback) {
    const std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return fallback;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    try {
        return std::stoll(json.substr(pos));
    } catch (...) {
        return fallback;
    }
}

bool JsonExtractBool(const std::string& json, const std::string& key, bool fallback) {
    const std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return fallback;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    return fallback;
}

bool PeerAllowed(int client_fd, std::string& peer_user_out) {
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        peer_user_out = "unknown";
        return false;
    }
    struct passwd* pw = ::getpwuid(cred.uid);
    peer_user_out = pw ? std::string(pw->pw_name) : std::to_string(cred.uid);
    return (peer_user_out == "pitrac-web" || peer_user_out == "pitrac-cam" || cred.uid == 0);
}

struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f = -1) : fd(f) {}
    ~ScopedFd() { Reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    void Reset(int f = -1) {
        if (fd >= 0) ::close(fd);
        fd = f;
    }
};

gid_t LookupGroupGid(const char* name) {
    if (struct group* gr = ::getgrnam(name)) {
        return gr->gr_gid;
    }
    return static_cast<gid_t>(-1);
}

bool SplitSafeRelativeComponents(
    const std::string& path_str,
    const std::vector<std::string>& allowed_roots,
    std::string& matched_root_out,
    std::vector<std::string>& rel_parts_out) {

    matched_root_out.clear();
    rel_parts_out.clear();
    if (path_str.empty() || path_str.find('\0') != std::string::npos) return false;

    for (const auto& raw_root : allowed_roots) {
        std::string root = raw_root;
        while (root.size() > 1 && root.back() == '/') root.pop_back();
        if (path_str == root) {
            matched_root_out = root;
            return true;
        }
        if (path_str.size() > root.size() &&
            path_str.compare(0, root.size(), root) == 0 &&
            path_str[root.size()] == '/') {
            matched_root_out = root;
            std::string rest = path_str.substr(root.size() + 1);
            size_t i = 0;
            while (i < rest.size()) {
                while (i < rest.size() && rest[i] == '/') ++i;
                if (i >= rest.size()) break;
                size_t j = rest.find('/', i);
                if (j == std::string::npos) j = rest.size();
                std::string comp = rest.substr(i, j - i);
                if (comp.empty() || comp == "." || comp == "..") return false;
                rel_parts_out.push_back(std::move(comp));
                i = j;
            }
            return true;
        }
    }
    return false;
}

bool OpenDirNoFollowUnderRoot(
    const std::string& root_path,
    const std::vector<std::string>& rel_dirs,
    bool create_missing,
    mode_t dir_mode,
    gid_t group_gid,
    ScopedFd& dirfd_out) {

    dirfd_out.Reset();
    ScopedFd cur(::open(root_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (cur.fd < 0) return false;

    for (const auto& comp : rel_dirs) {
        bool created = false;
        int next = ::openat(cur.fd, comp.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && create_missing && errno == ENOENT) {
            created = (::mkdirat(cur.fd, comp.c_str(), dir_mode) == 0);
            if (!created && errno != EEXIST) return false;
            next = ::openat(cur.fd, comp.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        if (next < 0) return false;
        cur.Reset(next);
        if (created) {
            if (group_gid != static_cast<gid_t>(-1)) {
                if (::fchown(cur.fd, static_cast<uid_t>(-1), group_gid) != 0) return false;
            }
            if (::fchmod(cur.fd, dir_mode) != 0) return false;
        }
    }
    dirfd_out.Reset(cur.fd);
    cur.fd = -1;
    return true;
}

bool WriteAllFd(int fd, const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool WriteFileAtomicNoFollow(
    int dirfd,
    const std::string& filename,
    const uint8_t* data,
    size_t len,
    mode_t file_mode,
    gid_t group_gid) {

    if (filename.empty() || filename == "." || filename == ".." || filename.find('/') != std::string::npos) {
        return false;
    }
    static std::atomic<uint64_t> tmp_seq{0};
    const std::string tmp_name =
        "." + filename + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(++tmp_seq);

    ScopedFd fd(::openat(dirfd, tmp_name.c_str(),
                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, file_mode));
    if (fd.fd < 0) return false;

    const bool wrote = WriteAllFd(fd.fd, data, len);
    const bool group_ok = group_gid != static_cast<gid_t>(-1) &&
                          ::fchown(fd.fd, static_cast<uid_t>(-1), group_gid) == 0;
    const bool chmod_ok = wrote && group_ok && (::fchmod(fd.fd, file_mode) == 0);
    const bool close_ok = (::close(fd.fd) == 0);
    fd.fd = -1;

    if (!wrote || !chmod_ok || !close_ok) {
        (void)::unlinkat(dirfd, tmp_name.c_str(), 0);
        return false;
    }
    if (::renameat(dirfd, tmp_name.c_str(), dirfd, filename.c_str()) != 0) {
        (void)::unlinkat(dirfd, tmp_name.c_str(), 0);
        return false;
    }
    return true;
}

bool IsPathAllowedUnder(const std::string& path_str, const std::vector<std::string>& roots) {
    std::string matched;
    std::vector<std::string> parts;
    return SplitSafeRelativeComponents(path_str, roots, matched, parts) && !parts.empty();
}

bool ProbeCameraLockBusy(const std::string& lock_path) {
    int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0660);
    if (fd < 0) return true;
    bool busy = (::flock(fd, LOCK_EX | LOCK_NB) != 0);
    if (!busy) {
        ::flock(fd, LOCK_UN);
    }
    ::close(fd);
    return busy;
}

double ComputeLaplacianSharpness(const cv::Mat& gray) {
    cv::Mat small, lap;
    // Downsample 2x for fast (<3ms) focus metric on Pi 5
    cv::resize(gray, small, cv::Size(gray.cols / 2, gray.rows / 2), 0, 0, cv::INTER_AREA);
    cv::Laplacian(small, lap, CV_64F);
    cv::Scalar mean, stddev;
    cv::meanStdDev(lap, mean, stddev);
    return stddev[0] * stddev[0];
}

bool WriteAtomicJpeg(
    const std::string& final_path,
    const std::vector<std::string>& allowed_roots,
    const cv::Mat& img,
    int quality = 85) {

    if (img.empty()) return false;
    std::string root;
    std::vector<std::string> parts;
    if (!SplitSafeRelativeComponents(final_path, allowed_roots, root, parts) || parts.empty()) {
        return false;
    }
    const std::string filename = parts.back();
    parts.pop_back();

    std::vector<uint8_t> encoded;
    std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, quality};
    if (!cv::imencode(".jpg", img, encoded, params) || encoded.empty()) {
        return false;
    }

    const gid_t web_gid = LookupGroupGid("pitrac-web");
    ScopedFd dirfd;
    if (!OpenDirNoFollowUnderRoot(root, parts, /*create_missing=*/true, 0775, web_gid, dirfd)) {
        return false;
    }
    return WriteFileAtomicNoFollow(dirfd.fd, filename, encoded.data(), encoded.size(), 0644, web_gid);
}

bool IsGreyFrameBufferValid(const RawFrame& f) {
    if (!f.valid || f.width == 0 || f.height == 0 || f.bytes_per_line < f.width) return false;
    const uint64_t need = static_cast<uint64_t>(f.bytes_per_line) * static_cast<uint64_t>(f.height);
    return f.data.size() >= need && f.bytes_used <= f.data.size();
}

bool IsRaw12FrameBufferValid(const RawFrame& f) {
    if (!f.valid || f.width == 0 || (f.width % 2u) != 0 || f.height == 0) return false;
    const uint32_t row_bytes = (f.width * 3u) / 2u;
    if (f.bytes_per_line < row_bytes) return false;
    const uint64_t need = static_cast<uint64_t>(f.bytes_per_line) * static_cast<uint64_t>(f.height);
    return f.data.size() >= need && f.bytes_used <= f.data.size();
}

const char* V4L2TstampSrcStr(V4L2TstampSource s) {
    switch (s) {
        case V4L2TstampSource::kSoe: return "soe";
        case V4L2TstampSource::kEof: return "eof";
        case V4L2TstampSource::kUnknown: break;
    }
    return "unknown";
}

bool RepackY12PToTight(const RawFrame& f, std::vector<uint8_t>& tight_out) {
    if (!IsRaw12FrameBufferValid(f)) return false;
    const size_t row_bytes = static_cast<size_t>(f.width) * 3u / 2u;
    tight_out.resize(row_bytes * static_cast<size_t>(f.height));
    for (uint32_t y = 0; y < f.height; ++y) {
        const uint8_t* src = f.data.data() + static_cast<size_t>(y) * static_cast<size_t>(f.bytes_per_line);
        uint8_t* dst = tight_out.data() + static_cast<size_t>(y) * row_bytes;
        std::memcpy(dst, src, row_bytes);
    }
    return true;
}

void ComputeRaw12Stats(
    const RawFrame& f,
    double& max12_out,
    double& mean12_out,
    double& sat_frac_out) {
    max12_out = 0.0;
    mean12_out = 0.0;
    sat_frac_out = 0.0;
    if (!IsRaw12FrameBufferValid(f)) return;
    uint32_t mx = 0;
    uint64_t sum = 0;
    uint64_t sat_count = 0;
    const uint32_t pairs = f.width / 2u;
    for (uint32_t y = 0; y < f.height; ++y) {
        const uint8_t* src = f.data.data() + static_cast<size_t>(y) * static_cast<size_t>(f.bytes_per_line);
        for (uint32_t i = 0; i < pairs; ++i) {
            const uint8_t b0 = src[0], b1 = src[1], b2 = src[2];
            src += 3;
            const uint32_t p0 = (static_cast<uint32_t>(b0) << 4) | (b2 & 0x0Fu);
            const uint32_t p1 = (static_cast<uint32_t>(b1) << 4) | ((b2 >> 4) & 0x0Fu);
            if (p0 > mx) mx = p0;
            if (p1 > mx) mx = p1;
            if (p0 >= 4080u) ++sat_count;
            if (p1 >= 4080u) ++sat_count;
            sum += p0 + p1;
        }
    }
    const double count = static_cast<double>(f.width) * static_cast<double>(f.height);
    max12_out = static_cast<double>(mx);
    mean12_out = count > 0.0 ? (static_cast<double>(sum) / count) : 0.0;
    sat_frac_out = count > 0.0 ? (static_cast<double>(sat_count) / count) : 0.0;
}

void ComputeRaw12PeakAndMean(const RawFrame& f, double& max12_out, double& mean12_out) {
    double sat_unused = 0.0;
    ComputeRaw12Stats(f, max12_out, mean12_out, sat_unused);
}

bool WriteAtomicBytes(
    const std::string& final_path,
    const std::vector<std::string>& allowed_roots,
    const uint8_t* data,
    size_t len,
    mode_t file_mode = 0664) {

    std::string root;
    std::vector<std::string> parts;
    if (!SplitSafeRelativeComponents(final_path, allowed_roots, root, parts) || parts.empty()) {
        return false;
    }
    const std::string filename = parts.back();
    parts.pop_back();
    const gid_t web_gid = LookupGroupGid("pitrac-web");
    ScopedFd dirfd;
    if (!OpenDirNoFollowUnderRoot(root, parts, /*create_missing=*/true, 0775, web_gid, dirfd)) {
        return false;
    }
    return WriteFileAtomicNoFollow(dirfd.fd, filename, data, len, file_mode, web_gid);
}

bool SendAllLine(int fd, const std::string& json_line) {
    std::string framed = json_line;
    framed.push_back('\n');
    size_t off = 0;
    while (off < framed.size()) {
        ssize_t n = ::send(fd, framed.data() + off, framed.size() - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool ReadLineWithWatchdog(
    int fd,
    std::string& carry_buf,
    std::string& line_out,
    std::chrono::steady_clock::time_point deadline,
    size_t max_bytes,
    bool& eof_or_hup_out,
    bool& timed_out_out) {

    line_out.clear();
    eof_or_hup_out = false;
    timed_out_out = false;

    char buf[4096];
    while (g_running.load()) {
        const auto nl = carry_buf.find('\n');
        if (nl != std::string::npos) {
            line_out = carry_buf.substr(0, nl);
            carry_buf.erase(0, nl + 1);
            if (!line_out.empty() && line_out.back() == '\r') {
                line_out.pop_back();
            }
            return true;
        }
        if (carry_buf.size() >= max_bytes) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out_out = true;
            return false;
        }
        const int rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        const int wait_ms = std::clamp(rem_ms, 1, 250);
        struct pollfd pfd{fd, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            eof_or_hup_out = true;
            return false;
        }
        if (pr == 0) {
            continue;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            eof_or_hup_out = true;
            return false;
        }
        if (pfd.revents & POLLIN) {
            const size_t want = std::min<size_t>(sizeof(buf), max_bytes - carry_buf.size());
            ssize_t n = ::recv(fd, buf, want, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                eof_or_hup_out = true;
                return false;
            }
            if (n == 0) {
                eof_or_hup_out = true;
                return false;
            }
            carry_buf.append(buf, static_cast<size_t>(n));
        } else if (pfd.revents & POLLHUP) {
            eof_or_hup_out = true;
            return false;
        }
    }
    return false;
}

struct ScopedBackendClose {
    V4L2Mira220Backend& backend;
    ~ScopedBackendClose() { backend.Close(); }
};

std::string SanitizeTagToken(const std::string& raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 48u));
    for (unsigned char c : raw) {
        if (out.size() >= 48u) break;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? "flash" : out;
}

void GetUtcTimestampsCamd(std::string& iso_utc_out, std::string& compact_utc_out) {
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_utc{};
    ::gmtime_r(&tt, &tm_utc);
    char iso_buf[96];
    std::snprintf(iso_buf, sizeof(iso_buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, static_cast<int>(ms.count()));
    iso_utc_out = iso_buf;
    char compact_buf[96];
    std::snprintf(compact_buf, sizeof(compact_buf), "%04d%02d%02dT%02d%02d%02dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    compact_utc_out = compact_buf;
}

bool BuildGrey8PgmBytes(const RawFrame& f, std::vector<uint8_t>& out) {
    if (!IsGreyFrameBufferValid(f)) return false;
    const std::string header = "P5\n" + std::to_string(f.width) + " " + std::to_string(f.height) + "\n255\n";
    const size_t pixels = static_cast<size_t>(f.width) * static_cast<size_t>(f.height);
    out.resize(header.size() + pixels);
    std::memcpy(out.data(), header.data(), header.size());
    uint8_t* dst = out.data() + header.size();
    if (f.bytes_per_line == f.width) {
        std::memcpy(dst, f.data.data(), pixels);
    } else {
        for (uint32_t y = 0; y < f.height; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * f.width,
                        f.data.data() + static_cast<size_t>(y) * f.bytes_per_line,
                        f.width);
        }
    }
    return true;
}

bool CreateUniqueSubdirNoFollow(
    int parent_fd,
    const std::string& base_name,
    mode_t dir_mode,
    gid_t group_gid,
    std::string& created_name_out,
    ScopedFd& dirfd_out) {
    dirfd_out.Reset();
    created_name_out.clear();
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const std::string candidate = (attempt == 0) ? base_name : (base_name + "_" + std::to_string(attempt));
        if (::mkdirat(parent_fd, candidate.c_str(), dir_mode) == 0) {
            int fd = ::openat(parent_fd, candidate.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0) return false;
            dirfd_out.Reset(fd);
            if (group_gid != static_cast<gid_t>(-1)) {
                if (::fchown(dirfd_out.fd, static_cast<uid_t>(-1), group_gid) != 0) return false;
            }
            if (::fchmod(dirfd_out.fd, dir_mode) != 0) return false;
            created_name_out = candidate;
            return true;
        }
        if (errno != EEXIST) return false;
    }
    return false;
}

cv::Mat UnpackY12PTo8BitPreview(const RawFrame& f, double& min12_out, double& mean12_out, double& max12_out) {
    cv::Mat u16(static_cast<int>(f.height), static_cast<int>(f.width), CV_16UC1);
    for (uint32_t y = 0; y < f.height; ++y) {
        const uint8_t* src = f.data.data() + static_cast<size_t>(y) * static_cast<size_t>(f.bytes_per_line);
        uint16_t* dst = u16.ptr<uint16_t>(static_cast<int>(y));
        for (uint32_t x = 0; x + 1 < f.width; x += 2) {
            const uint8_t b0 = src[0], b1 = src[1], b2 = src[2];
            dst[x]     = static_cast<uint16_t>((static_cast<uint16_t>(b0) << 4) | (b2 & 0x0Fu));
            dst[x + 1] = static_cast<uint16_t>((static_cast<uint16_t>(b1) << 4) | ((b2 >> 4) & 0x0Fu));
            src += 3;
        }
    }
    cv::minMaxLoc(u16, &min12_out, &max12_out);
    mean12_out = cv::mean(u16)[0];
    cv::Mat preview8;
    u16.convertTo(preview8, CV_8UC1, 255.0 / 4095.0);
    return preview8;
}

class CamDaemonService {
public:
    CamDaemonService(std::string lock_path, std::string yolo_dir,
                     uint32_t roi_h = kMira220Height,
                     uint32_t cam0_roi_y = 0,
                     uint32_t cam1_roi_y = 0)
        : lock_path_(std::move(lock_path)),
          yolo_dir_(std::move(yolo_dir)),
          roi_h_(roi_h),
          cam0_roi_y_(cam0_roi_y),
          cam1_roi_y_(cam1_roi_y) {
        InitYoloIfAvailable();
    }

    std::string HandleStatus(const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const bool swap_cameras = JsonExtractBool(req, "swap_cameras", false);
        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        bool discovered = V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err, swap_cameras);
        bool busy = ProbeCameraLockBusy(lock_path_);

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{"
           << "\"discovered\":" << (discovered ? "true" : "false")
           << ",\"lock_busy\":" << (busy ? "true" : "false")
           << ",\"yolo_ready\":" << (yolo_ready_ ? "true" : "false")
           << ",\"swap_cameras\":" << (swap_cameras ? "true" : "false")
           << ",\"roi_height\":" << roi_h_
           << ",\"cam0_roi_y\":" << cam0_roi_y_
           << ",\"cam1_roi_y\":" << cam1_roi_y_
           << ",\"error\":\"" << JsonEscape(discovered ? "" : err) << "\"";
        if (discovered) {
            os << ",\"cam0\":{\"module\":\"" << JsonEscape(cam0.module_id)
               << "\",\"media\":\"" << JsonEscape(cam0.media_device)
               << "\",\"video\":\"" << JsonEscape(cam0.video_device)
               << "\",\"i2c_bus\":" << cam0.i2c_bus
               << ",\"width\":" << kMira220Width
               << ",\"height\":" << roi_h_
               << ",\"roi_y\":" << cam0_roi_y_ << "}"
               << ",\"cam1\":{\"module\":\"" << JsonEscape(cam1.module_id)
               << "\",\"media\":\"" << JsonEscape(cam1.media_device)
               << "\",\"video\":\"" << JsonEscape(cam1.video_device)
               << "\",\"i2c_bus\":" << cam1.i2c_bus
               << ",\"width\":" << kMira220Width
               << ",\"height\":" << roi_h_
               << ",\"roi_y\":" << cam1_roi_y_ << "}";
        }
        os << "}}";
        return os.str();
    }

    std::string HandleSnapshot(const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const std::string which = JsonExtractString(req, "camera", "both");
        const int64_t exp_raw = JsonExtractInt(req, "exposure_us", 25000);
        const uint32_t exp_us = static_cast<uint32_t>(std::clamp<int64_t>(exp_raw, 50, 250000));
        const bool run_yolo = JsonExtractBool(req, "yolo", false);
        const bool full_frame = JsonExtractBool(req, "full_frame", false);
        const int quality = static_cast<int>(std::clamp<int64_t>(JsonExtractInt(req, "quality", 82), 40, 98));
        const std::string out_prefix = JsonExtractString(req, "out_prefix", "/var/lib/pitrac/images/v4_preview");

        if (!IsPathAllowedUnder(out_prefix, {"/var/lib/pitrac/images/", "/var/lib/pitrac/shots/"})) {
            return "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"out_prefix must be under /var/lib/pitrac/images or shots\"}";
        }

        const bool swap_cameras = JsonExtractBool(req, "swap_cameras", false);
        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err, swap_cameras)) {
            return "{\"ok\":false,\"error\":\"CAMERAS_NOT_FOUND\",\"message\":\"" + JsonEscape(err) + "\"}";
        }

        V4L2Mira220Backend backend(nullptr, nullptr, nullptr, lock_path_);
        if (!full_frame && !backend.SetVerticalRoi(cam0_roi_y_, cam1_roi_y_, roi_h_, &err)) {
            return "{\"ok\":false,\"error\":\"INVALID_ROI\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        if (!backend.OpenAndCommission(cam0, cam1, err)) {
            const std::string code = (err.find("held by another") != std::string::npos) ? "CAMERA_BUSY" : "OPEN_FAILED";
            return "{\"ok\":false,\"error\":\"" + code + "\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        if (!backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, exp_us, 0, err)) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"STREAM_FAILED\",\"message\":\"" + JsonEscape(err) + "\"}";
        }

        // Discard 1 warmup frame so new exposure takes effect cleanly
        RawFrame w0{}, w1{}, f0{}, f1{};
        bool want0 = (which == "cam0" || which == "both");
        bool want1 = (which == "cam1" || which == "both");
        if (want0) {
            backend.PollAndDequeue(CameraRole::kCam0, 2000, w0);
            if (!backend.PollAndDequeue(CameraRole::kCam0, 2000, f0) || !IsGreyFrameBufferValid(f0)) {
                backend.Close();
                return "{\"ok\":false,\"error\":\"DEQUEUE_FAILED\",\"message\":\"CAM0 invalid or timed-out frame: " +
                       JsonEscape(f0.error) + "\"}";
            }
        }
        if (want1) {
            backend.PollAndDequeue(CameraRole::kCam1, 2000, w1);
            if (!backend.PollAndDequeue(CameraRole::kCam1, 2000, f1) || !IsGreyFrameBufferValid(f1)) {
                backend.Close();
                return "{\"ok\":false,\"error\":\"DEQUEUE_FAILED\",\"message\":\"CAM1 invalid or timed-out frame: " +
                       JsonEscape(f1.error) + "\"}";
            }
        }
        backend.Close();

        std::string cam0_json, cam1_json;
        if (want0 && !ProcessAndWriteGreyFrame(f0, cam0, out_prefix + "_cam0.jpg", run_yolo, quality, cam0_json)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing CAM0 preview JPEG\"}";
        }
        if (want1 && !ProcessAndWriteGreyFrame(f1, cam1, out_prefix + "_cam1.jpg", run_yolo, quality, cam1_json)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing CAM1 preview JPEG\"}";
        }

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{\"exposure_us\":" << exp_us
           << ",\"swap_cameras\":" << (swap_cameras ? "true" : "false");
        if (want0) os << ",\"cam0\":" << cam0_json;
        if (want1) os << ",\"cam1\":" << cam1_json;
        os << "}}";
        return os.str();
    }

    // Two-stage flash capture: sends {"event":"cameras_ready"}\n ONLY AFTER valid warmup
    // frames arrive from BOTH cameras so pitrac-web never fires a live flash into dead streams.
    // Optional `"raw12": true`, `"digital_gain": 4`, `"dataset_dir": "/var/lib/pitrac/shots/..."`,
    // and `"dataset_tag": "..."` enable lossless static 12-bit dataset capture (Batches 1A/1B-stat).
    std::string HandleFlashCapture(int client_fd, const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const uint32_t exp_us = static_cast<uint32_t>(std::clamp<int64_t>(JsonExtractInt(req, "exposure_us", 120000), 10000, 250000));
        const int nframes = static_cast<int>(std::clamp<int64_t>(JsonExtractInt(req, "nframes", 8), 3, 20));
        const bool run_yolo = JsonExtractBool(req, "yolo", true);
        const bool raw12 = JsonExtractBool(req, "raw12", false);
        const bool full_frame = JsonExtractBool(req, "full_frame", false);
        const uint32_t digital_gain = static_cast<uint32_t>(
            std::clamp<int64_t>(JsonExtractInt(req, "digital_gain", 4), 1, 16));
        const std::string out_prefix = JsonExtractString(req, "out_prefix", "/var/lib/pitrac/images/v4_flash");
        const std::string dataset_dir = JsonExtractString(req, "dataset_dir", "");
        const std::string dataset_tag = JsonExtractString(req, "dataset_tag", "");

        if (!IsPathAllowedUnder(out_prefix, {"/var/lib/pitrac/images/", "/var/lib/pitrac/shots/"})) {
            return "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"out_prefix must be under /var/lib/pitrac/images or shots\"}";
        }
        std::string ds_root;
        std::vector<std::string> ds_parts;
        if (!dataset_dir.empty()) {
            if (!SplitSafeRelativeComponents(dataset_dir, {"/var/lib/pitrac/shots"}, ds_root, ds_parts) ||
                ds_parts.empty()) {
                return "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"dataset_dir must be under /var/lib/pitrac/shots/\"}";
            }
        }

        const bool swap_cameras = JsonExtractBool(req, "swap_cameras", false);
        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err, swap_cameras)) {
            return "{\"ok\":false,\"error\":\"CAMERAS_NOT_FOUND\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        V4L2Mira220Backend backend(nullptr, nullptr, nullptr, lock_path_);
        if (!full_frame && !backend.SetVerticalRoi(cam0_roi_y_, cam1_roi_y_, roi_h_, &err)) {
            return "{\"ok\":false,\"error\":\"INVALID_ROI\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        if (!backend.OpenAndCommission(cam0, cam1, err)) {
            const std::string code = (err.find("held by another") != std::string::npos) ? "CAMERA_BUSY" : "OPEN_FAILED";
            return "{\"ok\":false,\"error\":\"" + code + "\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        const CapturePixelFormat cap_fmt = raw12 ? CapturePixelFormat::kRaw12P : CapturePixelFormat::kGrey8;
        if (!backend.EnterFreeRunningMode(cap_fmt, exp_us, 0, err)) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"STREAM_FAILED\",\"message\":\"" + JsonEscape(err) + "\"}";
        }

        auto is_valid_frame = [raw12](const RawFrame& f) {
            return raw12 ? IsRaw12FrameBufferValid(f) : IsGreyFrameBufferValid(f);
        };
        RawFrame w0{}, w1{};
        const bool ok_w0 = backend.PollAndDequeue(CameraRole::kCam0, 2000, w0) && is_valid_frame(w0);
        const bool ok_w1 = backend.PollAndDequeue(CameraRole::kCam1, 2000, w1) && is_valid_frame(w1);
        if (!ok_w0 || !ok_w1) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"WARMUP_FAILED\",\"message\":\"Failed verifying valid warmup frames from both cameras before flash\"}";
        }

        // Measure pre-flash warmup baseline BEFORE signaling cameras_ready so flash
        // frame selection requires genuine illumination delta over background (immune
        // to single hot-pixel spikes) and lets callers verify both cameras saw the flash.
        auto measure_frame_stats = [raw12](const RawFrame& f, double& mx_out, double& mean_out) {
            if (raw12) {
                ComputeRaw12PeakAndMean(f, mx_out, mean_out);
            } else {
                cv::Mat m(static_cast<int>(f.height), static_cast<int>(f.width), CV_8UC1,
                          const_cast<uint8_t*>(f.data.data()), f.bytes_per_line);
                double mn = 0.0;
                cv::minMaxLoc(m, &mn, &mx_out);
                mean_out = cv::mean(m)[0];
            }
        };
        double base_max0 = 0.0, base_mean0 = 0.0;
        double base_max1 = 0.0, base_mean1 = 0.0;
        measure_frame_stats(w0, base_max0, base_mean0);
        measure_frame_stats(w1, base_max1, base_mean1);

        // Signal caller ONLY after both cameras proved valid active frames!
        const std::string ready_msg = "{\"event\":\"cameras_ready\"}\n";
        if (::send(client_fd, ready_msg.data(), ready_msg.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(ready_msg.size())) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"CLIENT_DISCONNECTED\",\"message\":\"Failed sending cameras_ready event\"}";
        }

        RawFrame best0{}, best1{};
        double best_dmean0 = -1e9, best_dmax0 = -1e9;
        double best_dmean1 = -1e9, best_dmax1 = -1e9;
        auto collect = [&](CameraRole role, double base_mean, double base_max,
                           RawFrame& best, double& bdmean, double& bdmax) {
            for (int i = 0; i < nframes; ++i) {
                RawFrame f{};
                if (!backend.PollAndDequeue(role, 2000, f) || !is_valid_frame(f)) continue;
                double mx = 0.0, mean_v = 0.0;
                measure_frame_stats(f, mx, mean_v);
                const double dmean = mean_v - base_mean;
                const double dmax = mx - base_max;
                // Prefer highest mean-brightness jump over warmup baseline (robust to single hot pixels),
                // breaking ties by peak jump.
                if (dmean > bdmean + 1e-6 || (std::abs(dmean - bdmean) <= 1e-6 && dmax > bdmax)) {
                    bdmean = dmean;
                    bdmax = dmax;
                    best = std::move(f);
                }
            }
        };
        std::thread t0(collect, CameraRole::kCam0, base_mean0, base_max0,
                       std::ref(best0), std::ref(best_dmean0), std::ref(best_dmax0));
        std::thread t1(collect, CameraRole::kCam1, base_mean1, base_max1,
                       std::ref(best1), std::ref(best_dmean1), std::ref(best_dmax1));
        t0.join();
        t1.join();
        backend.Close();

        if (!is_valid_frame(best0) || !is_valid_frame(best1)) {
            return "{\"ok\":false,\"error\":\"CAPTURE_FAILED\",\"message\":\"Failed capturing valid flash frames from both cameras\"}";
        }

        // Cross-camera flash-pair evidence: both cameras must show genuine illumination
        // rise over their own pre-flash warmup baseline AND have strictly overlapping
        // exposure windows (|t0 - t1| < exp_us, using 0.85 * exp_us margin; pitrac-web
        // additionally verifies both timestamps bracket the commanded board pulse window).
        const double pair_skew_ms =
            std::abs(static_cast<double>(best0.timestamp_monotonic_ns - best1.timestamp_monotonic_ns)) / 1e6;
        const double max_pair_skew_ms = std::max(1.0, (static_cast<double>(exp_us) / 1000.0) * 0.85);
        const double min_dmean = raw12 ? 3.0 : 0.4;
        const double min_dmax = raw12 ? 80.0 : 12.0;
        const bool cam0_lit = (best_dmean0 >= min_dmean) && (best_dmax0 >= min_dmax);
        const bool cam1_lit = (best_dmean1 >= min_dmean) && (best_dmax1 >= min_dmax);
        const bool flash_evidence_ok = cam0_lit && cam1_lit && (pair_skew_ms < max_pair_skew_ms);

        std::vector<uint8_t> tight0, tight1;
        RawFrame grey0{}, grey1{};
        if (raw12) {
            if (!RepackY12PToTight(best0, tight0) || !RepackY12PToTight(best1, tight1)) {
                return "{\"ok\":false,\"error\":\"RAW12_FORMAT_ERROR\",\"message\":\"Failed repacking Y12P flash frames\"}";
            }
            auto unpack_one = [digital_gain](const RawFrame& src, RawFrame& dst) -> bool {
                std::vector<uint8_t> g8;
                int ped12 = -1;
                if (!V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                        src.data.data(), src.width, src.height, src.bytes_per_line,
                        digital_gain, g8, &ped12)) {
                    return false;
                }
                dst = src;
                dst.format = CapturePixelFormat::kGrey8;
                dst.bytes_per_line = src.width;
                dst.bytes_used = static_cast<uint32_t>(g8.size());
                dst.data = std::move(g8);
                dst.bit_depth = 12;
                dst.is_linear = true;
                dst.pedestal12 = ped12;
                dst.digital_gain = digital_gain;
                return true;
            };
            if (!unpack_one(best0, grey0) || !unpack_one(best1, grey1)) {
                return "{\"ok\":false,\"error\":\"RAW12_UNPACK_ERROR\",\"message\":\"Failed unpacking Y12P flash frames\"}";
            }
        } else {
            grey0 = std::move(best0);
            grey1 = std::move(best1);
        }

        std::string cam0_json, cam1_json;
        if (!ProcessAndWriteGreyFrame(grey0, cam0, out_prefix + "_cam0.jpg", run_yolo, 90, cam0_json) ||
            !ProcessAndWriteGreyFrame(grey1, cam1, out_prefix + "_cam1.jpg", run_yolo, 90, cam1_json)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing flash capture preview JPEGs\"}";
        }

        std::string staging_dir_full;
        std::string staged_shot_subdir;
        if (!dataset_dir.empty()) {
            const gid_t web_gid = LookupGroupGid("pitrac-web");
            ScopedFd ds_staging_fd, shot_dirfd;
            std::string iso_utc, compact_utc;
            GetUtcTimestampsCamd(iso_utc, compact_utc);
            const std::string base_name = compact_utc + "_" + SanitizeTagToken(dataset_tag);
            // Stage strictly under <dataset_dir>/_staging/<shot_subdir>/ so pitrac-web promotes
            // the sample ONLY AFTER verifying clean board pulse, dual-camera flash evidence,
            // immutable rig binding, and verified strobe disarm!
            std::vector<std::string> staging_parts = ds_parts;
            staging_parts.push_back("_staging");
            if (!OpenDirNoFollowUnderRoot(ds_root, staging_parts, /*create_missing=*/true, 0775, web_gid, ds_staging_fd) ||
                !CreateUniqueSubdirNoFollow(ds_staging_fd.fd, base_name, 0775, web_gid, staged_shot_subdir, shot_dirfd)) {
                return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed creating lossless flash staging directory safely\"}";
            }

            std::vector<uint8_t> pgm0, pgm1;
            if (!BuildGrey8PgmBytes(grey0, pgm0) || !BuildGrey8PgmBytes(grey1, pgm1)) {
                return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed encoding lossless PGM flash frames\"}";
            }
            if (raw12) {
                if (!WriteFileAtomicNoFollow(shot_dirfd.fd, "cam0.raw12", tight0.data(), tight0.size(), 0664, web_gid) ||
                    !WriteFileAtomicNoFollow(shot_dirfd.fd, "cam1.raw12", tight1.data(), tight1.size(), 0664, web_gid)) {
                    return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing flash .raw12 files safely\"}";
                }
            }
            if (!WriteFileAtomicNoFollow(shot_dirfd.fd, "cam0_grey8.pgm", pgm0.data(), pgm0.size(), 0664, web_gid) ||
                !WriteFileAtomicNoFollow(shot_dirfd.fd, "cam1_grey8.pgm", pgm1.data(), pgm1.size(), 0664, web_gid)) {
                return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing flash .pgm files safely\"}";
            }

            auto write_frame_meta = [raw12](std::ostringstream& ms, const RawFrame& f,
                                            const char* raw_fname, const char* grey_fname, size_t raw_bytes) {
                const uint32_t raw_stride = (raw12 && (f.width % 2u) == 0u) ? ((f.width * 3u) / 2u) : 0u;
                ms << "{\"present\":true"
                   << ",\"width\":" << f.width
                   << ",\"height\":" << f.height
                   << ",\"roi_y\":" << f.roi_y
                   << ",\"bit_depth\":" << static_cast<unsigned int>(f.bit_depth)
                   << ",\"is_linear\":" << (f.is_linear ? "true" : "false")
                   << ",\"raw_pixel_format\":" << (raw12 ? "\"Y12P\"" : "null")
                   << ",\"sequence\":" << f.sequence
                   << ",\"timestamp_monotonic_ns\":" << f.timestamp_monotonic_ns
                   << ",\"digital_gain\":" << f.digital_gain
                   << ",\"pedestal12\":";
                if (f.pedestal12 >= 0) ms << f.pedestal12; else ms << "null";
                ms << ",\"raw12_file\":" << (raw12 ? (std::string("\"") + raw_fname + "\"") : std::string("null"))
                   << ",\"raw12_stride_bytes\":" << raw_stride
                   << ",\"raw12_bytes\":" << (raw12 ? raw_bytes : 0u)
                   << ",\"grey8_file\":\"" << grey_fname << "\"}";
            };

            std::ostringstream ms;
            ms.imbue(std::locale::classic());
            ms << std::fixed << std::setprecision(3);
            ms << "{\"schema_version\":1"
               << ",\"capture_source\":\"pitrac-camd:flash_capture\""
               << ",\"admission_state\":\"PENDING_PULSE_VERIFY\""
               << ",\"tag\":\"" << JsonEscape(dataset_tag) << "\""
               << ",\"captured_utc\":\"" << JsonEscape(iso_utc) << "\""
               << ",\"exposure_us\":" << exp_us
               << ",\"shot_analogue_gain\":" << (raw12 ? digital_gain : 1u)
               << ",\"swap_cameras\":" << (swap_cameras ? "true" : "false")
               << ",\"flash_evidence\":{"
               << "\"ok\":" << (flash_evidence_ok ? "true" : "false")
               << ",\"cam0_lit\":" << (cam0_lit ? "true" : "false")
               << ",\"cam1_lit\":" << (cam1_lit ? "true" : "false")
               << ",\"cam0_delta_mean\":" << best_dmean0
               << ",\"cam1_delta_mean\":" << best_dmean1
               << ",\"cam0_delta_max\":" << best_dmax0
               << ",\"cam1_delta_max\":" << best_dmax1
               << ",\"cam0_timestamp_ns\":" << grey0.timestamp_monotonic_ns
               << ",\"cam1_timestamp_ns\":" << grey1.timestamp_monotonic_ns
               << ",\"cam0_v4l2_tstamp_src\":\"" << V4L2TstampSrcStr(grey0.tstamp_src) << "\""
               << ",\"cam1_v4l2_tstamp_src\":\"" << V4L2TstampSrcStr(grey1.tstamp_src) << "\""
               << ",\"pair_skew_ms\":" << pair_skew_ms
               << ",\"max_pair_skew_ms\":" << max_pair_skew_ms
               << "},\"frames\":{\"cam0\":";
            write_frame_meta(ms, grey0, "cam0.raw12", "cam0_grey8.pgm", tight0.size());
            ms << ",\"cam1\":";
            write_frame_meta(ms, grey1, "cam1.raw12", "cam1_grey8.pgm", tight1.size());
            ms << "},\"cam0_preview\":" << cam0_json
               << ",\"cam1_preview\":" << cam1_json
               << "}\n";
            const std::string meta_str = ms.str();
            if (!WriteFileAtomicNoFollow(shot_dirfd.fd, "meta.json",
                                         reinterpret_cast<const uint8_t*>(meta_str.data()),
                                         meta_str.size(), 0664, web_gid)) {
                return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing flash meta.json safely\"}";
            }
            staging_dir_full = ds_root;
            for (const auto& part : staging_parts) {
                staging_dir_full += "/" + part;
            }
            staging_dir_full += "/" + staged_shot_subdir;
        }

        std::ostringstream os;
        os.imbue(std::locale::classic());
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{\"exposure_us\":" << exp_us
           << ",\"raw12\":" << (raw12 ? "true" : "false")
           << ",\"digital_gain\":" << (raw12 ? digital_gain : 1u)
           << ",\"swap_cameras\":" << (swap_cameras ? "true" : "false")
           << ",\"flash_evidence\":{"
           << "\"ok\":" << (flash_evidence_ok ? "true" : "false")
           << ",\"cam0_lit\":" << (cam0_lit ? "true" : "false")
           << ",\"cam1_lit\":" << (cam1_lit ? "true" : "false")
           << ",\"cam0_delta_mean\":" << best_dmean0
           << ",\"cam1_delta_mean\":" << best_dmean1
           << ",\"cam0_delta_max\":" << best_dmax0
           << ",\"cam1_delta_max\":" << best_dmax1
           << ",\"cam0_timestamp_ns\":" << grey0.timestamp_monotonic_ns
           << ",\"cam1_timestamp_ns\":" << grey1.timestamp_monotonic_ns
           << ",\"cam0_v4l2_tstamp_src\":\"" << V4L2TstampSrcStr(grey0.tstamp_src) << "\""
           << ",\"cam1_v4l2_tstamp_src\":\"" << V4L2TstampSrcStr(grey1.tstamp_src) << "\""
           << ",\"pair_skew_ms\":" << pair_skew_ms
           << ",\"max_pair_skew_ms\":" << max_pair_skew_ms
           << "}";
        if (!staging_dir_full.empty()) {
            os << ",\"staging_dir\":\"" << JsonEscape(staging_dir_full) << "\""
               << ",\"shot_subdir\":\"" << JsonEscape(staged_shot_subdir) << "\"";
        }
        os << ",\"cam0\":" << cam0_json
           << ",\"cam1\":" << cam1_json
           << "}}";
        return os.str();
    }

    std::string HandleCaptureRaw12(const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const uint32_t exp_us = static_cast<uint32_t>(std::clamp<int64_t>(JsonExtractInt(req, "exposure_us", 25000), 100, 250000));
        const int frame_idx = static_cast<int>(std::clamp<int64_t>(JsonExtractInt(req, "frame_index", 0), 0, 9999));
        const std::string session_dir = JsonExtractString(req, "session_dir", "/var/lib/pitrac/shots/charuco_v4");

        std::string root;
        std::vector<std::string> session_parts;
        if (!SplitSafeRelativeComponents(session_dir, {"/var/lib/pitrac/shots"}, root, session_parts) ||
            session_parts.empty()) {
            return "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"session_dir must be under /var/lib/pitrac/shots/\"}";
        }
        const gid_t web_gid = LookupGroupGid("pitrac-web");
        std::vector<std::string> cam0_parts = session_parts;
        cam0_parts.push_back("cam0");
        std::vector<std::string> cam1_parts = session_parts;
        cam1_parts.push_back("cam1");
        ScopedFd cam0_dirfd, cam1_dirfd;
        if (!OpenDirNoFollowUnderRoot(root, cam0_parts, /*create_missing=*/true, 0775, web_gid, cam0_dirfd) ||
            !OpenDirNoFollowUnderRoot(root, cam1_parts, /*create_missing=*/true, 0775, web_gid, cam1_dirfd)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed preparing RAW12 session directories without symlinks\"}";
        }

        const bool swap_cameras = JsonExtractBool(req, "swap_cameras", false);
        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err, swap_cameras)) {
            return "{\"ok\":false,\"error\":\"CAMERAS_NOT_FOUND\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        V4L2Mira220Backend backend(nullptr, nullptr, nullptr, lock_path_);
        if (!backend.OpenAndCommission(cam0, cam1, err)) {
            const std::string code = (err.find("held by another") != std::string::npos) ? "CAMERA_BUSY" : "OPEN_FAILED";
            return "{\"ok\":false,\"error\":\"" + code + "\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        if (!backend.EnterFreeRunningMode(CapturePixelFormat::kRaw12P, exp_us, 0, err)) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"RAW12_STREAM_FAILED\",\"message\":\"" + JsonEscape(err) + "\"}";
        }

        RawFrame w0{}, w1{}, f0{}, f1{};
        backend.PollAndDequeue(CameraRole::kCam0, 2000, w0);
        backend.PollAndDequeue(CameraRole::kCam1, 2000, w1);
        bool ok0 = backend.PollAndDequeue(CameraRole::kCam0, 2000, f0);
        bool ok1 = backend.PollAndDequeue(CameraRole::kCam1, 2000, f1);
        backend.Close();

        if (!ok0 || !ok1 || !IsRaw12FrameBufferValid(f0) || !IsRaw12FrameBufferValid(f1)) {
            return "{\"ok\":false,\"error\":\"RAW12_DEQUEUE_FAILED\",\"message\":\"Failed capturing valid RAW12 pair\"}";
        }

        // Repack Y12P rows tightly to (width * 3 / 2) bytes/row so persisted .raw12 files are
        // always stride-canonical even if V4L2 bytes_per_line has alignment padding.
        std::vector<uint8_t> tight0, tight1;
        if (!RepackY12PToTight(f0, tight0) || !RepackY12PToTight(f1, tight1)) {
            return "{\"ok\":false,\"error\":\"RAW12_FORMAT_ERROR\",\"message\":\"Failed repacking Y12P buffers\"}";
        }

        char namebuf[32];
        std::snprintf(namebuf, sizeof(namebuf), "frame_%04d.raw12", frame_idx);
        const std::string raw_fname(namebuf);
        const std::string raw0 = session_dir + "/cam0/" + raw_fname;
        const std::string raw1 = session_dir + "/cam1/" + raw_fname;
        const std::string jpg0 = "/var/lib/pitrac/images/v4_cal_cam0.jpg";
        const std::string jpg1 = "/var/lib/pitrac/images/v4_cal_cam1.jpg";

        if (!WriteFileAtomicNoFollow(cam0_dirfd.fd, raw_fname, tight0.data(), tight0.size(), 0664, web_gid) ||
            !WriteFileAtomicNoFollow(cam1_dirfd.fd, raw_fname, tight1.data(), tight1.size(), 0664, web_gid)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing .raw12 files safely\"}";
        }

        double mn0 = 0, mean0 = 0, mx0 = 0, mn1 = 0, mean1 = 0, mx1 = 0;
        cv::Mat p0 = UnpackY12PTo8BitPreview(f0, mn0, mean0, mx0);
        cv::Mat p1 = UnpackY12PTo8BitPreview(f1, mn1, mean1, mx1);
        const std::vector<std::string> img_roots = {"/var/lib/pitrac/images"};
        if (!WriteAtomicJpeg(jpg0, img_roots, p0, 88) || !WriteAtomicJpeg(jpg1, img_roots, p1, 88)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing RAW12 preview JPEGs\"}";
        }

        const uint32_t tight_stride0 = (f0.width * 3u) / 2u;
        const uint32_t tight_stride1 = (f1.width * 3u) / 2u;
        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{\"frame_index\":" << frame_idx
           << ",\"exposure_us\":" << exp_us
           << ",\"cam0\":{\"raw12_path\":\"" << JsonEscape(raw0)
           << "\",\"preview_path\":\"" << JsonEscape(jpg0)
           << "\",\"bytes_per_line\":" << tight_stride0
           << ",\"stride_bytes\":" << tight_stride0
           << ",\"bytes_used\":" << tight0.size()
           << ",\"min12\":" << mn0 << ",\"mean12\":" << mean0 << ",\"max12\":" << mx0
           << ",\"sharpness\":" << ComputeLaplacianSharpness(p0) << "}"
           << ",\"cam1\":{\"raw12_path\":\"" << JsonEscape(raw1)
           << "\",\"preview_path\":\"" << JsonEscape(jpg1)
           << "\",\"bytes_per_line\":" << tight_stride1
           << ",\"stride_bytes\":" << tight_stride1
           << ",\"bytes_used\":" << tight1.size()
           << ",\"min12\":" << mn1 << ",\"mean12\":" << mean1 << ",\"max12\":" << mx1
           << ",\"sharpness\":" << ComputeLaplacianSharpness(p1) << "}}}";
        return os.str();
    }

    // Persistent dual-camera RAW12 (Y12P) guided calibration stream (6-8 fps strobe / 8-10 fps ambient).
    // Opens both Mira220 cameras ONCE, establishes dark baseline, serves newline-delimited
    // `grab`, `commit_last`, and `stop` commands under strict session-duration and 5s client-idle
    // watchdogs, and unconditionally closes cameras and releases op_mutex_ on exit.
    std::string HandleGuidedCalStream(int client_fd, const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const std::vector<std::string> guided_roots = {
            "/var/lib/pitrac/images",
            "/var/lib/pitrac/shots",
            "/var/lib/pitrac/calibration",
        };
        const uint32_t exp_us = static_cast<uint32_t>(
            std::clamp<int64_t>(JsonExtractInt(req, "exposure_us", 110000), 10000, 200000));
        const uint32_t digital_gain = static_cast<uint32_t>(
            std::clamp<int64_t>(JsonExtractInt(req, "digital_gain", 4), 1, 16));
        const bool swap_cameras = JsonExtractBool(req, "swap_cameras", false);
        const bool strobe_mode = JsonExtractBool(req, "strobe_mode", false);
        const std::string stage_dir = JsonExtractString(req, "stage_dir", "/var/lib/pitrac/images/v4_guided_cal");
        const int64_t dur_ceiling = strobe_mode ? 45 : 60;
        const int64_t max_duration_s = std::clamp<int64_t>(
            JsonExtractInt(req, "max_duration_s", 45), 5, dur_ceiling);
        const auto session_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(max_duration_s);

        std::string stage_root;
        std::vector<std::string> stage_parts;
        if (!SplitSafeRelativeComponents(stage_dir, guided_roots, stage_root, stage_parts) ||
            stage_parts.empty()) {
            return "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"stage_dir must be under /var/lib/pitrac/{images,shots,calibration}/\"}";
        }
        std::string stage_dir_clean = stage_root;
        for (const auto& part : stage_parts) {
            stage_dir_clean += "/" + part;
        }
        const gid_t web_gid = LookupGroupGid("pitrac-web");
        {
            ScopedFd stage_dirfd;
            if (!OpenDirNoFollowUnderRoot(stage_root, stage_parts, /*create_missing=*/true, 0775, web_gid, stage_dirfd)) {
                return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed preparing guided calibration stage_dir without symlinks\"}";
            }
        }

        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err, swap_cameras)) {
            return "{\"ok\":false,\"error\":\"CAMERAS_NOT_FOUND\",\"message\":\"" + JsonEscape(err) + "\"}";
        }

        V4L2Mira220Backend backend(nullptr, nullptr, nullptr, lock_path_);
        ScopedBackendClose close_guard{backend};
        if (!backend.OpenAndCommission(cam0, cam1, err)) {
            const std::string code = (err.find("held by another") != std::string::npos) ? "CAMERA_BUSY" : "OPEN_FAILED";
            return "{\"ok\":false,\"error\":\"" + code + "\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        if (!backend.EnterFreeRunningMode(CapturePixelFormat::kRaw12P, exp_us, 0, err)) {
            return "{\"ok\":false,\"error\":\"RAW12_STREAM_FAILED\",\"message\":\"" + JsonEscape(err) + "\"}";
        }

        // Bound send timeout tightly so a dead/wedged client cannot stall camera release.
        struct timeval stv{3, 0};
        ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

        // Dequeue 1 valid warmup Y12P pair in parallel and measure dark baseline.
        RawFrame w0{}, w1{};
        // Futures join during unwinding and propagate dequeue failures to the
        // request owner (no joinable std::thread destructor on launch failure).
        auto warm0 = std::async(std::launch::async, [&]() {
            return backend.PollAndDequeue(CameraRole::kCam0, 2000, w0) && IsRaw12FrameBufferValid(w0);
        });
        if (!backend.PollAndDequeue(CameraRole::kCam1, 2000, w1) || !IsRaw12FrameBufferValid(w1) ||
            !warm0.get() || std::chrono::steady_clock::now() >= session_deadline) {
            return "{\"ok\":false,\"error\":\"WARMUP_FAILED\",\"message\":\"Failed verifying valid RAW12 warmup pair for guided_cal_stream\"}";
        }

        double base_max0 = 0.0, base_mean0 = 0.0, base_sat0 = 0.0;
        double base_max1 = 0.0, base_mean1 = 0.0, base_sat1 = 0.0;
        ComputeRaw12Stats(w0, base_max0, base_mean0, base_sat0);
        ComputeRaw12Stats(w1, base_max1, base_mean1, base_sat1);

        {
            std::ostringstream ros;
            ros.imbue(std::locale::classic());
            ros << std::fixed << std::setprecision(2)
                << "{\"event\":\"stream_ready\""
                << ",\"exposure_us\":" << exp_us
                << ",\"digital_gain\":" << digital_gain
                << ",\"strobe_mode\":" << (strobe_mode ? "true" : "false")
                << ",\"max_duration_s\":" << max_duration_s
                << ",\"base_mean0\":" << base_mean0
                << ",\"base_mean1\":" << base_mean1
                << ",\"base_max0\":" << base_max0
                << ",\"base_max1\":" << base_max1
                << std::setprecision(6)
                << ",\"base_sat0\":" << base_sat0
                << ",\"base_sat1\":" << base_sat1
                << ",\"cam0\":{\"i2c_bus\":" << cam0.i2c_bus
                << ",\"module\":\"" << JsonEscape(cam0.module_id)
                << "\",\"video\":\"" << JsonEscape(cam0.video_device) << "\"}"
                << ",\"cam1\":{\"i2c_bus\":" << cam1.i2c_bus
                << ",\"module\":\"" << JsonEscape(cam1.module_id)
                << "\",\"video\":\"" << JsonEscape(cam1.video_device) << "\"}}";
            if (!SendAllLine(client_fd, ros.str())) {
                return "{\"ok\":false,\"error\":\"CLIENT_DISCONNECTED\",\"message\":\"Failed sending stream_ready event\"}";
            }
        }

        constexpr auto kClientIdleTimeout = std::chrono::seconds(5);
        constexpr size_t kMaxCmdBytes = 16384u;

        std::string carry_buf;
        bool has_last_pair = false;
        std::vector<uint8_t> last_tight0, last_tight1;
        RawFrame last_grey0{}, last_grey1{};
        std::string close_reason = "stop";

        auto drain = [&](CameraRole role) {
            // The backend requests 16 buffers. At low sweep rates the entire
            // queue can be stale. Allow for replenishment, but bound the work.
            for (int i = 0; i < 32 && std::chrono::steady_clock::now() < session_deadline; ++i) {
                RawFrame stale{};
                if (!backend.PollAndDequeue(role, 0, stale)) return true;
                if (!IsRaw12FrameBufferValid(stale)) return false;
            }
            return false;
        };

        auto unpack_y12p = [digital_gain](const RawFrame& src, RawFrame& dst) -> bool {
            std::vector<uint8_t> g8;
            int ped12 = -1;
            if (!V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
                    src.data.data(), src.width, src.height, src.bytes_per_line,
                    digital_gain, g8, &ped12)) {
                return false;
            }
            dst = src;
            dst.format = CapturePixelFormat::kGrey8;
            dst.bytes_per_line = src.width;
            dst.bytes_used = static_cast<uint32_t>(g8.size());
            dst.data = std::move(g8);
            dst.bit_depth = 12;
            dst.is_linear = true;
            dst.pedestal12 = ped12;
            dst.digital_gain = digital_gain;
            return true;
        };

        while (g_running.load()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= session_deadline) {
                close_reason = "max_duration_expired";
                break;
            }
            const auto cmd_deadline = std::min(session_deadline, now + kClientIdleTimeout);
            std::string line;
            bool eof_or_hup = false;
            bool timed_out = false;
            if (!ReadLineWithWatchdog(
                    client_fd, carry_buf, line, cmd_deadline, kMaxCmdBytes, eof_or_hup, timed_out)) {
                if (!g_running.load()) {
                    close_reason = "signal";
                } else if (eof_or_hup) {
                    close_reason = "client_disconnected";
                } else if (timed_out) {
                    close_reason = (std::chrono::steady_clock::now() >= session_deadline)
                                       ? "max_duration_expired"
                                       : "client_idle_timeout";
                } else {
                    close_reason = "invalid_command_line";
                }
                break;
            }
            if (line.empty()) {
                continue;
            }

            const std::string cmd = JsonExtractString(line, "cmd", "");
            if (cmd == "stop") {
                close_reason = "client_stop";
                break;
            }

            if (cmd == "prepare_strobe") {
                has_last_pair = false;
                auto drained0 = std::async(std::launch::async, drain, CameraRole::kCam0);
                const bool drained1 = drain(CameraRole::kCam1);
                if (!drained0.get() || !drained1 || std::chrono::steady_clock::now() >= session_deadline) {
                    return "{\"ok\":false,\"error\":\"DRAIN_FAILED\"}";
                }
                if (!SendAllLine(client_fd, "{\"ok\":true,\"ready\":true}")) {
                    close_reason = "client_disconnected";
                    break;
                }
                continue;
            }
            if (cmd == "grab") {
                has_last_pair = false;
                const int64_t req_id = JsonExtractInt(line, "id", 0);
                const bool after_strobe = JsonExtractBool(line, "after_strobe", strobe_mode);
                const std::string save_prefix = JsonExtractString(line, "save_raw12_prefix", "");

                std::string prev0_path = stage_dir_clean + "/preview_cam0.jpg";
                std::string prev1_path = stage_dir_clean + "/preview_cam1.jpg";
                if (!save_prefix.empty()) {
                    if (!IsPathAllowedUnder(save_prefix, guided_roots)) {
                        if (!SendAllLine(
                                client_fd,
                                "{\"ok\":false,\"id\":" + std::to_string(req_id) +
                                    ",\"error\":\"INVALID_PATH\",\"message\":\"save_raw12_prefix outside allowed roots\"}")) {
                            close_reason = "client_disconnected";
                            break;
                        }
                        continue;
                    }
                    prev0_path = save_prefix + "_preview_cam0.jpg";
                    prev1_path = save_prefix + "_preview_cam1.jpg";
                }

                struct GrabSide {
                    RawFrame best{};
                    double mean12 = 0.0;
                    double max12 = 0.0;
                    double dmean12 = -1e9;
                    double dmax12 = -1e9;
                    double sat_frac = 0.0;
                    bool valid = false;
                    bool lit = false;
                };
                GrabSide s0{}, s1{};

                auto grab_one = [&](CameraRole role, double base_mean, double base_max, GrabSide& out) {
                    if (after_strobe) {
                        // Dequeue up to 3 recent frames with tight <=250 ms timeout; stop immediately
                        // once the strobe-illuminated frame arrives so steady-state runs at 6-8 fps.
                        for (int i = 0; i < 3; ++i) {
                            RawFrame f{};
                            const int tmo = (i < 2) ? 250 : 200;
                            if (!backend.PollAndDequeue(role, tmo, f) || !IsRaw12FrameBufferValid(f)) {
                                continue;
                            }
                            double mx = 0.0, mv = 0.0, sf = 0.0;
                            ComputeRaw12Stats(f, mx, mv, sf);
                            const double dm = mv - base_mean;
                            const double dx = mx - base_max;
                            // A single hot pixel is not a flash. Bind the flag
                            // to the actual selected buffer, not a later sample.
                            const bool lit = dx >= 120.0 && dm >= 8.0;
                            if (lit || !out.valid || dm > out.dmean12 + 1e-6 ||
                                (std::abs(dm - out.dmean12) <= 1e-6 && dx > out.dmax12)) {
                                out.valid = true;
                                out.mean12 = mv;
                                out.max12 = mx;
                                out.dmean12 = dm;
                                out.dmax12 = dx;
                                out.sat_frac = sf;
                                out.best = std::move(f);
                            }
                            if (lit) {
                                out.lit = true;
                                break;
                            }
                        }
                    } else {
                        // Ambient mode: drain any stale queued buffers quickly, then capture 1 fresh pair.
                        RawFrame latest{};
                        if (drain(role) && backend.PollAndDequeue(role, 500, latest) &&
                            IsRaw12FrameBufferValid(latest)) {
                            double mx = 0.0, mv = 0.0, sf = 0.0;
                            ComputeRaw12Stats(latest, mx, mv, sf);
                            out.valid = true;
                            out.mean12 = mv;
                            out.max12 = mx;
                            out.dmean12 = mv - base_mean;
                            out.dmax12 = mx - base_max;
                            out.sat_frac = sf;
                            out.best = std::move(latest);
                        }
                    }
                };

                auto grab0 = std::async(std::launch::async, grab_one, CameraRole::kCam0,
                                        base_mean0, base_max0, std::ref(s0));
                grab_one(CameraRole::kCam1, base_mean1, base_max1, s1);
                grab0.get();
                if (std::chrono::steady_clock::now() >= session_deadline) {
                    close_reason = "max_duration_expired";
                    break;
                }

                if (!s0.valid || !s1.valid) {
                    if (!SendAllLine(
                            client_fd,
                            "{\"ok\":false,\"id\":" + std::to_string(req_id) +
                                ",\"error\":\"DEQUEUE_FAILED\",\"message\":\"Timed out waiting for dual RAW12 pair\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }

                auto compute_overlap = [&]() -> bool {
                    if (s0.best.timestamp_monotonic_ns <= 0 || s1.best.timestamp_monotonic_ns <= 0) {
                        return false;
                    }
                    const double skew_ns = std::abs(static_cast<double>(s0.best.timestamp_monotonic_ns) -
                                                    static_cast<double>(s1.best.timestamp_monotonic_ns));
                    return skew_ns < static_cast<double>(exp_us) * 1000.0 * 0.85;
                };

                bool overlap = compute_overlap();
                if (!after_strobe && !overlap &&
                    s0.best.timestamp_monotonic_ns > 0 && s1.best.timestamp_monotonic_ns > 0 &&
                    s0.best.timestamp_monotonic_ns != s1.best.timestamp_monotonic_ns &&
                    std::chrono::steady_clock::now() < session_deadline) {
                    // If an ambient grab straddled the two free-running EOFs, advance the
                    // earlier-timestamp camera by one frame so adjacent overlapping frames pair.
                    const bool cam0_earlier = s0.best.timestamp_monotonic_ns < s1.best.timestamp_monotonic_ns;
                    const CameraRole lag_role = cam0_earlier ? CameraRole::kCam0 : CameraRole::kCam1;
                    const double lag_base_mean = cam0_earlier ? base_mean0 : base_mean1;
                    const double lag_base_max = cam0_earlier ? base_max0 : base_max1;
                    GrabSide& lag_side = cam0_earlier ? s0 : s1;
                    RawFrame next_f{};
                    if (backend.PollAndDequeue(lag_role, 500, next_f) && IsRaw12FrameBufferValid(next_f)) {
                        double mx = 0.0, mv = 0.0, sf = 0.0;
                        ComputeRaw12Stats(next_f, mx, mv, sf);
                        lag_side.mean12 = mv;
                        lag_side.max12 = mx;
                        lag_side.dmean12 = mv - lag_base_mean;
                        lag_side.dmax12 = mx - lag_base_max;
                        lag_side.sat_frac = sf;
                        lag_side.best = std::move(next_f);
                        overlap = compute_overlap();
                    }
                    if (std::chrono::steady_clock::now() >= session_deadline) {
                        close_reason = "max_duration_expired";
                        break;
                    }
                }
                if (!after_strobe && !overlap) {
                    if (!SendAllLine(client_fd, "{\"ok\":false,\"id\":" + std::to_string(req_id) +
                                               ",\"error\":\"NO_EXPOSURE_OVERLAP\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }

                std::vector<uint8_t> tight0, tight1;
                RawFrame grey0{}, grey1{};
                if (!RepackY12PToTight(s0.best, tight0) || !RepackY12PToTight(s1.best, tight1) ||
                    !unpack_y12p(s0.best, grey0) || !unpack_y12p(s1.best, grey1)) {
                    if (!SendAllLine(
                            client_fd,
                            "{\"ok\":false,\"id\":" + std::to_string(req_id) +
                                ",\"error\":\"RAW12_UNPACK_ERROR\",\"message\":\"Failed unpacking or repacking RAW12 pair\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }

                auto write_downscaled_preview = [&](const RawFrame& g, const std::string& path) -> bool {
                    cv::Mat full(static_cast<int>(g.height), static_cast<int>(g.width), CV_8UC1,
                                 const_cast<uint8_t*>(g.data.data()), g.bytes_per_line);
                    const int pw = std::min<int>(800, full.cols);
                    const int ph = std::min<int>(700, full.rows);
                    cv::Mat small;
                    if (full.cols != pw || full.rows != ph) {
                        cv::resize(full, small, cv::Size(pw, ph), 0, 0, cv::INTER_AREA);
                    } else {
                        small = full;
                    }
                    return WriteAtomicJpeg(path, guided_roots, small, 80);
                };

                if (!write_downscaled_preview(grey0, prev0_path) ||
                    !write_downscaled_preview(grey1, prev1_path)) {
                    if (!SendAllLine(
                            client_fd,
                            "{\"ok\":false,\"id\":" + std::to_string(req_id) +
                                ",\"error\":\"IO_ERROR\",\"message\":\"Failed writing guided preview JPEGs\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }

                has_last_pair = true;
                last_tight0 = std::move(tight0);
                last_tight1 = std::move(tight1);
                last_grey0 = std::move(grey0);
                last_grey1 = std::move(grey1);

                const bool strobe_detected = after_strobe && s0.lit && s1.lit && overlap;

                auto append_cam_json = [](std::ostringstream& os, const GrabSide& s,
                                          const RawFrame& g, const std::string& ppath) {
                    os << "{\"width\":" << g.width
                       << ",\"height\":" << g.height
                       << ",\"roi_y\":" << g.roi_y
                       << ",\"sequence\":" << g.sequence
                       << ",\"timestamp_ns\":" << g.timestamp_monotonic_ns
                       << ",\"pedestal12\":" << g.pedestal12
                       << std::fixed << std::setprecision(2)
                       << ",\"mean12\":" << s.mean12
                       << ",\"max12\":" << s.max12
                       << ",\"dmean12\":" << s.dmean12
                       << ",\"dmax12\":" << s.dmax12
                       << std::setprecision(6)
                       << ",\"sat_frac\":" << s.sat_frac
                       << ",\"preview_path\":\"" << JsonEscape(ppath) << "\"}";
                };

                std::ostringstream os;
                os.imbue(std::locale::classic());
                os << "{\"ok\":true,\"id\":" << req_id
                   << ",\"strobe_detected\":" << (strobe_detected ? "true" : "false")
                   << ",\"cam0\":";
                append_cam_json(os, s0, last_grey0, prev0_path);
                os << ",\"cam1\":";
                append_cam_json(os, s1, last_grey1, prev1_path);
                os << "}";
                if (!SendAllLine(client_fd, os.str())) {
                    close_reason = "client_disconnected";
                    break;
                }
            } else if (cmd == "commit_last") {
                if (!has_last_pair) {
                    if (!SendAllLine(
                            client_fd,
                            "{\"ok\":false,\"error\":\"NO_FRAME\",\"message\":\"No grabbed RAW12 pair held in memory\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }
                const std::string c0_raw = JsonExtractString(line, "cam0_raw12", "");
                const std::string c1_raw = JsonExtractString(line, "cam1_raw12", "");
                const std::string c0_g8 = JsonExtractString(line, "cam0_grey8", "");
                const std::string c1_g8 = JsonExtractString(line, "cam1_grey8", "");

                if (c0_raw.empty() && c1_raw.empty()) {
                    if (!SendAllLine(
                            client_fd,
                            "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"At least one of cam0_raw12 or cam1_raw12 is required\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }
                const bool paths_ok =
                    (c0_raw.empty() || IsPathAllowedUnder(c0_raw, guided_roots)) &&
                    (c1_raw.empty() || IsPathAllowedUnder(c1_raw, guided_roots)) &&
                    (c0_g8.empty() || IsPathAllowedUnder(c0_g8, guided_roots)) &&
                    (c1_g8.empty() || IsPathAllowedUnder(c1_g8, guided_roots));
                if (!paths_ok) {
                    if (!SendAllLine(
                            client_fd,
                            "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"commit_last output path outside allowed roots\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }

                bool wrote_ok = true;
                if (!c0_raw.empty()) {
                    wrote_ok = wrote_ok && WriteAtomicBytes(
                        c0_raw, guided_roots, last_tight0.data(), last_tight0.size(), 0664);
                }
                if (wrote_ok && !c1_raw.empty()) {
                    wrote_ok = wrote_ok && WriteAtomicBytes(
                        c1_raw, guided_roots, last_tight1.data(), last_tight1.size(), 0664);
                }
                if (wrote_ok && !c0_g8.empty()) {
                    std::vector<uint8_t> pgm0;
                    wrote_ok = BuildGrey8PgmBytes(last_grey0, pgm0) &&
                               WriteAtomicBytes(c0_g8, guided_roots, pgm0.data(), pgm0.size(), 0664);
                }
                if (wrote_ok && !c1_g8.empty()) {
                    std::vector<uint8_t> pgm1;
                    wrote_ok = BuildGrey8PgmBytes(last_grey1, pgm1) &&
                               WriteAtomicBytes(c1_g8, guided_roots, pgm1.data(), pgm1.size(), 0664);
                }

                if (!wrote_ok) {
                    if (!SendAllLine(
                            client_fd,
                            "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing committed RAW12/PGM files safely\"}")) {
                        close_reason = "client_disconnected";
                        break;
                    }
                    continue;
                }

                std::ostringstream os;
                os << "{\"ok\":true,\"committed\":true"
                   << ",\"cam0_raw12_bytes\":" << (c0_raw.empty() ? 0u : last_tight0.size())
                   << ",\"cam1_raw12_bytes\":" << (c1_raw.empty() ? 0u : last_tight1.size()) << "}";
                if (!SendAllLine(client_fd, os.str())) {
                    close_reason = "client_disconnected";
                    break;
                }
            } else {
                if (!SendAllLine(
                        client_fd,
                        "{\"ok\":false,\"error\":\"UNKNOWN_CMD\",\"message\":\"Unknown guided_cal_stream cmd '" +
                            JsonEscape(cmd) + "'\"}")) {
                    close_reason = "client_disconnected";
                    break;
                }
            }
        }

        return "{\"ok\":true,\"event\":\"stream_closed\",\"reason\":\"" + JsonEscape(close_reason) + "\"}";
    }

private:
    void InitYoloIfAvailable() {
        const std::string param = yolo_dir_ + "/best.ncnn.param";
        const std::string bin = yolo_dir_ + "/best.ncnn.bin";
        if (!fs::exists(param) || !fs::exists(bin)) {
            return;
        }
        golf_sim::NCNNDetector::Config cfg;
        cfg.param_path = param;
        cfg.bin_path = bin;
        cfg.confidence_threshold = 0.25f;
        cfg.input_width = 736;
        cfg.input_height = 544;
        cfg.num_threads = 4;
        auto det = std::make_unique<golf_sim::NCNNDetector>(cfg);
        if (det->Initialize()) {
            yolo_ = std::move(det);
            yolo_ready_ = true;
        }
    }

    bool ProcessAndWriteGreyFrame(
        const RawFrame& f,
        const PhysicalCameraWitness& cam,
        const std::string& out_jpg,
        bool run_yolo,
        int quality,
        std::string& json_out) {

        if (!IsGreyFrameBufferValid(f)) return false;
        cv::Mat gray(static_cast<int>(f.height), static_cast<int>(f.width), CV_8UC1,
                     const_cast<uint8_t*>(f.data.data()), f.bytes_per_line);
        double mn = 0, mx = 0;
        cv::minMaxLoc(gray, &mn, &mx);
        const double mean_v = cv::mean(gray)[0];
        const double sharpness = ComputeLaplacianSharpness(gray);
        const std::vector<std::string> allowed_roots = {"/var/lib/pitrac/images", "/var/lib/pitrac/shots"};

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"path\":\"" << JsonEscape(out_jpg)
           << "\",\"i2c_bus\":" << cam.i2c_bus
           << ",\"module\":\"" << JsonEscape(cam.module_id)
           << "\",\"video\":\"" << JsonEscape(cam.video_device)
           << "\",\"width\":" << f.width
           << ",\"height\":" << f.height
           << ",\"roi_y\":" << f.roi_y
           << ",\"sequence\":" << f.sequence
           << ",\"timestamp_ns\":" << f.timestamp_monotonic_ns
           << ",\"min\":" << mn << ",\"mean\":" << mean_v << ",\"max\":" << mx
           << ",\"sharpness\":" << sharpness;

        bool wrote_ok = false;
        if (run_yolo && yolo_ready_ && yolo_) {
            golf_sim::NCNNDetector::PerformanceMetrics m{};
            auto dets = yolo_->DetectGray(gray, &m);
            cv::Mat vis;
            cv::cvtColor(gray, vis, cv::COLOR_GRAY2BGR);
            os << ",\"yolo_ms\":" << m.total_ms << ",\"detections\":[";
            for (size_t i = 0; i < dets.size(); ++i) {
                const auto& d = dets[i];
                float cx = d.bbox.x + d.bbox.width * 0.5f;
                float cy = d.bbox.y + d.bbox.height * 0.5f;
                float r = 0.25f * (d.bbox.width + d.bbox.height);
                if (i > 0) os << ",";
                os << "{\"conf\":" << d.confidence << ",\"cx\":" << cx << ",\"cy\":" << cy << ",\"r\":" << r << "}";
                cv::rectangle(vis, d.bbox, cv::Scalar(0, 255, 0), 3);
                cv::circle(vis, cv::Point2f(cx, cy), static_cast<int>(r), cv::Scalar(0, 200, 255), 2);
                cv::putText(vis, "ball " + std::to_string(int(d.confidence * 100)) + "%",
                            cv::Point(std::max(0, int(d.bbox.x)), std::max(30, int(d.bbox.y) - 8)),
                            cv::FONT_HERSHEY_SIMPLEX, 1.0, cv::Scalar(0, 255, 0), 2);
            }
            os << "]";
            wrote_ok = WriteAtomicJpeg(out_jpg, allowed_roots, vis, quality);
        } else {
            os << ",\"yolo_ms\":0.0,\"detections\":[]";
            wrote_ok = WriteAtomicJpeg(out_jpg, allowed_roots, gray, quality);
        }
        os << "}";
        if (!wrote_ok) return false;
        json_out = os.str();
        return true;
    }

    std::string lock_path_;
    std::string yolo_dir_;
    uint32_t roi_h_ = kMira220Height;
    uint32_t cam0_roi_y_ = 0;
    uint32_t cam1_roi_y_ = 0;
    std::mutex op_mutex_;
    std::unique_ptr<golf_sim::NCNNDetector> yolo_;
    bool yolo_ready_ = false;
};

}  // namespace

int main() {
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);
    std::signal(SIGPIPE, SIG_IGN);

    const char* prof_env = std::getenv("PITRAC_HARDWARE_PROFILE_FILE");
    const std::string prof_path = (prof_env && *prof_env) ? prof_env : "/etc/pitrac/hardware-profile.conf";
    uint32_t roi_h = kMira220Height;
    uint32_t cam0_roi_y = 0;
    uint32_t cam1_roi_y = 0;
    {
        // Strict hardware-profile parser (never substring search that matches comments/junk!).
        const auto hw_prof = golf_sim::v4::ResolveRuntimeHardwareProfile(std::nullopt, prof_path);
        if (!hw_prof.ok || !hw_prof.IsBoardV4()) {
            std::cerr << "pitrac_v4_camd FAIL-CLOSED: "
                      << (hw_prof.error.empty() ? (prof_path + " is not valid board_v4") : hw_prof.error)
                      << "\n";
            return 2;
        }
        std::string roi_err;
        if (!golf_sim::v4::ResolveBoardV4VerticalRoi(
                hw_prof,
                std::getenv("PITRAC_V4_ROI_HEIGHT"),
                std::getenv("PITRAC_V4_CAM0_ROI_Y"),
                std::getenv("PITRAC_V4_CAM1_ROI_Y"),
                roi_h, cam0_roi_y, cam1_roi_y, roi_err)) {
            std::cerr << "pitrac_v4_camd FAIL-CLOSED: " << roi_err << "\n";
            return 2;
        }
    }

    const char* sock_env = std::getenv("PITRAC_CAMD_SOCKET");
    const std::string sock_path = (sock_env && *sock_env) ? sock_env : "/run/pitrac-camd/camd.sock";
    const char* lock_env = std::getenv("PITRAC_CAMERA_LOCK_PATH");
    const std::string lock_path = (lock_env && *lock_env) ? lock_env : "/run/pitrac-camera/camera.lock";
    const char* yolo_env = std::getenv("PITRAC_YOLO_MODEL_DIR");
    const std::string yolo_dir = (yolo_env && *yolo_env) ? yolo_env : "/etc/pitrac/models/yolo26-ball-detector";

    fs::path sp(sock_path);
    std::error_code ec;
    fs::create_directories(sp.parent_path(), ec);
    ::unlink(sock_path.c_str());

    int srv = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) {
        std::cerr << "socket(AF_UNIX) failed: " << std::strerror(errno) << "\n";
        return 1;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock_path.size() >= sizeof(addr.sun_path)) {
        std::cerr << "socket path too long: " << sock_path << "\n";
        ::close(srv);
        return 1;
    }
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(srv, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "bind(" << sock_path << ") failed: " << std::strerror(errno) << "\n";
        ::close(srv);
        return 1;
    }

    const gid_t web_gid = LookupGroupGid("pitrac-web");
    {
        ScopedFd pdir(::open(sp.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        const std::string sock_name = sp.filename().string();
        if (web_gid == static_cast<gid_t>(-1) || pdir.fd < 0 ||
            (sp.parent_path().filename() == "pitrac-camd" &&
             (::fchown(pdir.fd, static_cast<uid_t>(-1), web_gid) != 0 || ::fchmod(pdir.fd, 0750) != 0)) ||
            ::fchownat(pdir.fd, sock_name.c_str(), static_cast<uid_t>(-1), web_gid, AT_SYMLINK_NOFOLLOW) != 0 ||
            ::fchmodat(pdir.fd, sock_name.c_str(), 0660, 0) != 0) {
            std::cerr << "Cannot establish required camd socket ownership/permissions\n";
            ::close(srv);
            return 1;
        }
    }

    if (::listen(srv, 16) < 0) {
        std::cerr << "listen failed: " << std::strerror(errno) << "\n";
        ::close(srv);
        return 1;
    }

    CamDaemonService svc(lock_path, yolo_dir, roi_h, cam0_roi_y, cam1_roi_y);
    std::cout << "pitrac_v4_camd listening on " << sock_path
              << " (roi_h=" << roi_h << " cam0_roi_y=" << cam0_roi_y
              << " cam1_roi_y=" << cam1_roi_y << ")\n" << std::flush;

    struct timeval tv{1, 0};
    ::setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    constexpr size_t kMaxRequestBytes = 16384;
    constexpr auto kRequestReadDeadline = std::chrono::seconds(5);

    while (g_running.load()) {
        int cfd = ::accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            break;
        }

        std::string peer_user;
        if (!PeerAllowed(cfd, peer_user)) {
            const std::string deny = "{\"ok\":false,\"error\":\"PERMISSION_DENIED\",\"message\":\"Unauthorized SO_PEERCRED user\"}\n";
            (void)::send(cfd, deny.data(), deny.size(), MSG_NOSIGNAL);
            ::close(cfd);
            continue;
        }

        struct timeval ctv{15, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &ctv, sizeof(ctv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &ctv, sizeof(ctv));

        // Require '\n'-terminated bounded request within total per-request deadline.
        std::string req;
        bool got_newline = false;
        std::string read_err;
        const auto deadline = std::chrono::steady_clock::now() + kRequestReadDeadline;
        char buf[4096];
        while (true) {
            const auto nl = req.find('\n');
            if (nl != std::string::npos) {
                req.resize(nl);
                if (!req.empty() && req.back() == '\r') req.pop_back();
                got_newline = true;
                break;
            }
            if (req.size() >= kMaxRequestBytes) {
                read_err = "Request exceeds maximum 16 KiB line bound";
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                read_err = "Request read deadline expired before newline";
                break;
            }
            const int rem_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            struct pollfd pfd{cfd, POLLIN, 0};
            const int pr = ::poll(&pfd, 1, std::max(1, rem_ms));
            if (pr < 0) {
                if (errno == EINTR) continue;
                read_err = "Request poll error";
                break;
            }
            if (pr == 0) {
                read_err = "Request read deadline expired before newline";
                break;
            }
            const size_t want = std::min<size_t>(sizeof(buf), kMaxRequestBytes - req.size());
            ssize_t n = ::recv(cfd, buf, want, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                read_err = "Request recv error";
                break;
            }
            if (n == 0) {
                read_err = "EOF before newline-terminated request";
                break;
            }
            req.append(buf, static_cast<size_t>(n));
        }

        std::string resp;
        if (!got_newline || req.empty()) {
            resp = "{\"ok\":false,\"error\":\"INVALID_REQUEST\",\"message\":\"" +
                   JsonEscape(read_err.empty() ? "Empty request line" : read_err) + "\"}";
        } else {
            const std::string op = JsonExtractString(req, "op", "");
            if (op == "status") {
                resp = svc.HandleStatus(req);
            } else if (op == "snapshot") {
                resp = svc.HandleSnapshot(req);
            } else if (op == "flash_capture") {
                resp = svc.HandleFlashCapture(cfd, req);
            } else if (op == "capture_raw12") {
                resp = svc.HandleCaptureRaw12(req);
            } else if (op == "guided_cal_stream") {
                try {
                    resp = svc.HandleGuidedCalStream(cfd, req);
                } catch (const std::exception& e) {
                    resp = "{\"ok\":false,\"error\":\"STREAM_FAILED\",\"message\":\"" +
                           JsonEscape(e.what()) + "\"}";
                }
            } else {
                resp = "{\"ok\":false,\"error\":\"UNKNOWN_OP\",\"message\":\"Unknown op '" + JsonEscape(op) + "'\"}";
            }
        }
        resp.push_back('\n');
        (void)::send(cfd, resp.data(), resp.size(), MSG_NOSIGNAL);
        ::close(cfd);
    }

    ::close(srv);
    ::unlink(sock_path.c_str());
    return 0;
}
