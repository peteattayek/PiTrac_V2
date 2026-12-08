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
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <grp.h>
#include <iomanip>
#include <iostream>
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
    CamDaemonService(std::string lock_path, std::string yolo_dir)
        : lock_path_(std::move(lock_path)), yolo_dir_(std::move(yolo_dir)) {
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
           << ",\"error\":\"" << JsonEscape(discovered ? "" : err) << "\"";
        if (discovered) {
            os << ",\"cam0\":{\"module\":\"" << JsonEscape(cam0.module_id)
               << "\",\"media\":\"" << JsonEscape(cam0.media_device)
               << "\",\"video\":\"" << JsonEscape(cam0.video_device)
               << "\",\"i2c_bus\":" << cam0.i2c_bus << ",\"width\":1600,\"height\":1400}"
               << ",\"cam1\":{\"module\":\"" << JsonEscape(cam1.module_id)
               << "\",\"media\":\"" << JsonEscape(cam1.media_device)
               << "\",\"video\":\"" << JsonEscape(cam1.video_device)
               << "\",\"i2c_bus\":" << cam1.i2c_bus << ",\"width\":1600,\"height\":1400}";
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
    std::string HandleFlashCapture(int client_fd, const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const uint32_t exp_us = static_cast<uint32_t>(std::clamp<int64_t>(JsonExtractInt(req, "exposure_us", 120000), 10000, 250000));
        const int nframes = static_cast<int>(std::clamp<int64_t>(JsonExtractInt(req, "nframes", 8), 3, 20));
        const bool run_yolo = JsonExtractBool(req, "yolo", true);
        const std::string out_prefix = JsonExtractString(req, "out_prefix", "/var/lib/pitrac/images/v4_flash");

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
        if (!backend.OpenAndCommission(cam0, cam1, err)) {
            const std::string code = (err.find("held by another") != std::string::npos) ? "CAMERA_BUSY" : "OPEN_FAILED";
            return "{\"ok\":false,\"error\":\"" + code + "\",\"message\":\"" + JsonEscape(err) + "\"}";
        }
        if (!backend.EnterFreeRunningMode(CapturePixelFormat::kGrey8, exp_us, 0, err)) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"STREAM_FAILED\",\"message\":\"" + JsonEscape(err) + "\"}";
        }

        RawFrame w0{}, w1{};
        const bool ok_w0 = backend.PollAndDequeue(CameraRole::kCam0, 2000, w0) && IsGreyFrameBufferValid(w0);
        const bool ok_w1 = backend.PollAndDequeue(CameraRole::kCam1, 2000, w1) && IsGreyFrameBufferValid(w1);
        if (!ok_w0 || !ok_w1) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"WARMUP_FAILED\",\"message\":\"Failed verifying valid warmup frames from both cameras before flash\"}";
        }

        // Signal caller ONLY after both cameras proved valid active frames!
        const std::string ready_msg = "{\"event\":\"cameras_ready\"}\n";
        if (::send(client_fd, ready_msg.data(), ready_msg.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(ready_msg.size())) {
            backend.Close();
            return "{\"ok\":false,\"error\":\"CLIENT_DISCONNECTED\",\"message\":\"Failed sending cameras_ready event\"}";
        }

        RawFrame best0{}, best1{};
        double best_max0 = -1.0, best_mean0 = -1.0;
        double best_max1 = -1.0, best_mean1 = -1.0;
        auto collect = [&](CameraRole role, RawFrame& best, double& bmax, double& bmean) {
            for (int i = 0; i < nframes; ++i) {
                RawFrame f{};
                if (!backend.PollAndDequeue(role, 2000, f) || !IsGreyFrameBufferValid(f)) continue;
                cv::Mat m(static_cast<int>(f.height), static_cast<int>(f.width), CV_8UC1, f.data.data(), f.bytes_per_line);
                double mn = 0, mx = 0;
                cv::minMaxLoc(m, &mn, &mx);
                double mean_v = cv::mean(m)[0];
                if (mx > bmax || (mx == bmax && mean_v > bmean)) {
                    bmax = mx;
                    bmean = mean_v;
                    best = std::move(f);
                }
            }
        };
        std::thread t0(collect, CameraRole::kCam0, std::ref(best0), std::ref(best_max0), std::ref(best_mean0));
        std::thread t1(collect, CameraRole::kCam1, std::ref(best1), std::ref(best_max1), std::ref(best_mean1));
        t0.join();
        t1.join();
        backend.Close();

        if (!IsGreyFrameBufferValid(best0) || !IsGreyFrameBufferValid(best1)) {
            return "{\"ok\":false,\"error\":\"CAPTURE_FAILED\",\"message\":\"Failed capturing valid flash frames from both cameras\"}";
        }

        std::string cam0_json, cam1_json;
        if (!ProcessAndWriteGreyFrame(best0, cam0, out_prefix + "_cam0.jpg", run_yolo, 90, cam0_json) ||
            !ProcessAndWriteGreyFrame(best1, cam1, out_prefix + "_cam1.jpg", run_yolo, 90, cam1_json)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing flash capture preview JPEGs\"}";
        }

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{\"exposure_us\":" << exp_us
           << ",\"swap_cameras\":" << (swap_cameras ? "true" : "false")
           << ",\"cam0\":" << cam0_json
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
           << ",\"sequence\":" << f.sequence
           << ",\"timestamp_ns\":" << f.timestamp_monotonic_ns
           << ",\"min\":" << mn << ",\"mean\":" << mean_v << ",\"max\":" << mx
           << ",\"sharpness\":" << sharpness;

        bool wrote_ok = false;
        if (run_yolo && yolo_ready_ && yolo_) {
            cv::Mat bgr;
            cv::cvtColor(gray, bgr, cv::COLOR_GRAY2BGR);
            golf_sim::NCNNDetector::PerformanceMetrics m{};
            auto dets = yolo_->Detect(bgr, &m);
            cv::Mat vis = bgr.clone();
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
    {
        // Strict hardware-profile parser (never substring search that matches comments/junk!).
        const auto hw_prof = golf_sim::v4::ResolveRuntimeHardwareProfile(std::nullopt, prof_path);
        if (!hw_prof.ok || !hw_prof.IsBoardV4()) {
            std::cerr << "pitrac_v4_camd FAIL-CLOSED: "
                      << (hw_prof.error.empty() ? (prof_path + " is not valid board_v4") : hw_prof.error)
                      << "\n";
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

    CamDaemonService svc(lock_path, yolo_dir);
    std::cout << "pitrac_v4_camd listening on " << sock_path << "\n" << std::flush;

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
