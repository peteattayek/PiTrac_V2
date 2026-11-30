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
#include "v4l2_mira220_backend.hpp"

#include <opencv2/opencv.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <grp.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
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

bool IsPathAllowedUnder(const std::string& path_str, const std::vector<std::string>& roots) {
    if (path_str.empty() || path_str.find("..") != std::string::npos) return false;
    for (const auto& root : roots) {
        if (path_str.rfind(root, 0) == 0) return true;
    }
    return false;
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

void WriteAtomicJpeg(const std::string& final_path, const cv::Mat& img, int quality = 85) {
    const std::string tmp = final_path + ".tmp.jpg";
    std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, quality};
    cv::imwrite(tmp, img, params);
    ::chmod(tmp.c_str(), 0644);
    std::error_code ec;
    fs::rename(tmp, final_path, ec);
    if (ec) {
        fs::copy_file(tmp, final_path, fs::copy_options::overwrite_existing, ec);
        fs::remove(tmp, ec);
    }
}

cv::Mat UnpackY12PTo8BitPreview(const RawFrame& f, double& min12_out, double& mean12_out, double& max12_out) {
    cv::Mat u16(static_cast<int>(f.height), static_cast<int>(f.width), CV_16UC1);
    for (uint32_t y = 0; y < f.height; ++y) {
        const uint8_t* src = f.data.data() + y * f.bytes_per_line;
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

    std::string HandleStatus() {
        std::lock_guard<std::mutex> lk(op_mutex_);
        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        bool discovered = V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err);
        bool busy = ProbeCameraLockBusy(lock_path_);

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{"
           << "\"discovered\":" << (discovered ? "true" : "false")
           << ",\"lock_busy\":" << (busy ? "true" : "false")
           << ",\"yolo_ready\":" << (yolo_ready_ ? "true" : "false")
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

        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err)) {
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
            if (!backend.PollAndDequeue(CameraRole::kCam0, 2000, f0)) {
                backend.Close();
                return "{\"ok\":false,\"error\":\"DEQUEUE_TIMEOUT\",\"message\":\"CAM0 frame timeout\"}";
            }
        }
        if (want1) {
            backend.PollAndDequeue(CameraRole::kCam1, 2000, w1);
            if (!backend.PollAndDequeue(CameraRole::kCam1, 2000, f1)) {
                backend.Close();
                return "{\"ok\":false,\"error\":\"DEQUEUE_TIMEOUT\",\"message\":\"CAM1 frame timeout\"}";
            }
        }
        backend.Close();

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{\"exposure_us\":" << exp_us;
        if (want0) {
            os << ",\"cam0\":" << ProcessAndWriteGreyFrame(f0, out_prefix + "_cam0.jpg", run_yolo, quality);
        }
        if (want1) {
            os << ",\"cam1\":" << ProcessAndWriteGreyFrame(f1, out_prefix + "_cam1.jpg", run_yolo, quality);
        }
        os << "}}";
        return os.str();
    }

    // Two-stage flash capture: sends {"event":"cameras_ready"}\n once both streams are armed
    // so pitrac-web can trigger ONE guarded Board 5 flash, then returns brightest CAM0 + CAM1 frames.
    std::string HandleFlashCapture(int client_fd, const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const uint32_t exp_us = static_cast<uint32_t>(std::clamp<int64_t>(JsonExtractInt(req, "exposure_us", 120000), 10000, 250000));
        const int nframes = static_cast<int>(std::clamp<int64_t>(JsonExtractInt(req, "nframes", 8), 3, 20));
        const bool run_yolo = JsonExtractBool(req, "yolo", true);
        const std::string out_prefix = JsonExtractString(req, "out_prefix", "/var/lib/pitrac/images/v4_flash");

        if (!IsPathAllowedUnder(out_prefix, {"/var/lib/pitrac/images/", "/var/lib/pitrac/shots/"})) {
            return "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"out_prefix must be under /var/lib/pitrac/images or shots\"}";
        }

        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err)) {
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
        backend.PollAndDequeue(CameraRole::kCam0, 2000, w0);
        backend.PollAndDequeue(CameraRole::kCam1, 2000, w1);

        // Signal caller that both cameras are actively exposing!
        const std::string ready_msg = "{\"event\":\"cameras_ready\"}\n";
        (void)::send(client_fd, ready_msg.data(), ready_msg.size(), MSG_NOSIGNAL);

        RawFrame best0{}, best1{};
        double best_max0 = -1.0, best_mean0 = -1.0;
        double best_max1 = -1.0, best_mean1 = -1.0;
        auto collect = [&](CameraRole role, RawFrame& best, double& bmax, double& bmean) {
            for (int i = 0; i < nframes; ++i) {
                RawFrame f{};
                if (!backend.PollAndDequeue(role, 2000, f)) continue;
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

        if (!best0.valid || !best1.valid) {
            return "{\"ok\":false,\"error\":\"CAPTURE_FAILED\",\"message\":\"Failed capturing flash frames from both cameras\"}";
        }

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{\"exposure_us\":" << exp_us
           << ",\"cam0\":" << ProcessAndWriteGreyFrame(best0, out_prefix + "_cam0.jpg", run_yolo, 90)
           << ",\"cam1\":" << ProcessAndWriteGreyFrame(best1, out_prefix + "_cam1.jpg", run_yolo, 90)
           << "}}";
        return os.str();
    }

    std::string HandleCaptureRaw12(const std::string& req) {
        std::lock_guard<std::mutex> lk(op_mutex_);
        const uint32_t exp_us = static_cast<uint32_t>(std::clamp<int64_t>(JsonExtractInt(req, "exposure_us", 25000), 100, 250000));
        const int frame_idx = static_cast<int>(std::clamp<int64_t>(JsonExtractInt(req, "frame_index", 0), 0, 9999));
        const std::string session_dir = JsonExtractString(req, "session_dir", "/var/lib/pitrac/shots/charuco_v4");

        if (!IsPathAllowedUnder(session_dir, {"/var/lib/pitrac/shots/"})) {
            return "{\"ok\":false,\"error\":\"INVALID_PATH\",\"message\":\"session_dir must be under /var/lib/pitrac/shots/\"}";
        }
        std::error_code ec;
        fs::create_directories(session_dir + "/cam0", ec);
        fs::create_directories(session_dir + "/cam1", ec);
        if (struct group* gr = ::getgrnam("pitrac-web")) {
            (void)::chown(session_dir.c_str(), static_cast<uid_t>(-1), gr->gr_gid);
            (void)::chown((session_dir + "/cam0").c_str(), static_cast<uid_t>(-1), gr->gr_gid);
            (void)::chown((session_dir + "/cam1").c_str(), static_cast<uid_t>(-1), gr->gr_gid);
        }
        ::chmod(session_dir.c_str(), 0775);
        ::chmod((session_dir + "/cam0").c_str(), 0775);
        ::chmod((session_dir + "/cam1").c_str(), 0775);

        PhysicalCameraWitness cam0{}, cam1{};
        std::string err;
        if (!V4L2Mira220Backend::DiscoverDualMira220Witnesses(cam0, cam1, err)) {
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

        if (!ok0 || !ok1 || !f0.valid || !f1.valid) {
            return "{\"ok\":false,\"error\":\"RAW12_DEQUEUE_FAILED\",\"message\":\"Failed capturing RAW12 pair\"}";
        }

        char namebuf[32];
        std::snprintf(namebuf, sizeof(namebuf), "frame_%04d", frame_idx);
        const std::string raw0 = session_dir + "/cam0/" + namebuf + ".raw12";
        const std::string raw1 = session_dir + "/cam1/" + namebuf + ".raw12";
        const std::string jpg0 = "/var/lib/pitrac/images/v4_cal_cam0.jpg";
        const std::string jpg1 = "/var/lib/pitrac/images/v4_cal_cam1.jpg";

        auto write_raw = [](const std::string& p, const RawFrame& f) -> bool {
            std::ofstream ofs(p, std::ios::binary);
            if (!ofs) return false;
            ofs.write(reinterpret_cast<const char*>(f.data.data()), static_cast<std::streamsize>(f.bytes_used));
            ofs.close();
            if (struct group* gr = ::getgrnam("pitrac-web")) {
                (void)::chown(p.c_str(), static_cast<uid_t>(-1), gr->gr_gid);
            }
            ::chmod(p.c_str(), 0664);
            return ofs.good();
        };
        if (!write_raw(raw0, f0) || !write_raw(raw1, f1)) {
            return "{\"ok\":false,\"error\":\"IO_ERROR\",\"message\":\"Failed writing .raw12 files\"}";
        }

        double mn0 = 0, mean0 = 0, mx0 = 0, mn1 = 0, mean1 = 0, mx1 = 0;
        cv::Mat p0 = UnpackY12PTo8BitPreview(f0, mn0, mean0, mx0);
        cv::Mat p1 = UnpackY12PTo8BitPreview(f1, mn1, mean1, mx1);
        WriteAtomicJpeg(jpg0, p0, 88);
        WriteAtomicJpeg(jpg1, p1, 88);

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"ok\":true,\"data\":{\"frame_index\":" << frame_idx
           << ",\"exposure_us\":" << exp_us
           << ",\"cam0\":{\"raw12_path\":\"" << JsonEscape(raw0)
           << "\",\"preview_path\":\"" << JsonEscape(jpg0)
           << "\",\"bytes_per_line\":" << f0.bytes_per_line
           << ",\"bytes_used\":" << f0.bytes_used
           << ",\"min12\":" << mn0 << ",\"mean12\":" << mean0 << ",\"max12\":" << mx0
           << ",\"sharpness\":" << ComputeLaplacianSharpness(p0) << "}"
           << ",\"cam1\":{\"raw12_path\":\"" << JsonEscape(raw1)
           << "\",\"preview_path\":\"" << JsonEscape(jpg1)
           << "\",\"bytes_per_line\":" << f1.bytes_per_line
           << ",\"bytes_used\":" << f1.bytes_used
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

    std::string ProcessAndWriteGreyFrame(const RawFrame& f, const std::string& out_jpg, bool run_yolo, int quality) {
        cv::Mat gray(static_cast<int>(f.height), static_cast<int>(f.width), CV_8UC1,
                     const_cast<uint8_t*>(f.data.data()), f.bytes_per_line);
        double mn = 0, mx = 0;
        cv::minMaxLoc(gray, &mn, &mx);
        const double mean_v = cv::mean(gray)[0];
        const double sharpness = ComputeLaplacianSharpness(gray);

        std::ostringstream os;
        os << std::fixed << std::setprecision(2);
        os << "{\"path\":\"" << JsonEscape(out_jpg)
           << "\",\"width\":" << f.width
           << ",\"height\":" << f.height
           << ",\"sequence\":" << f.sequence
           << ",\"timestamp_ns\":" << f.timestamp_monotonic_ns
           << ",\"min\":" << mn << ",\"mean\":" << mean_v << ",\"max\":" << mx
           << ",\"sharpness\":" << sharpness;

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
            WriteAtomicJpeg(out_jpg, vis, quality);
        } else {
            os << ",\"yolo_ms\":0.0,\"detections\":[]";
            WriteAtomicJpeg(out_jpg, gray, quality);
        }
        os << "}";
        return os.str();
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
        std::ifstream ifs(prof_path);
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (content.find("HARDWARE_PROFILE=board_v4") == std::string::npos) {
            std::cerr << "pitrac_v4_camd FAIL-CLOSED: " << prof_path << " missing or not board_v4\n";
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
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(srv, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "bind(" << sock_path << ") failed: " << std::strerror(errno) << "\n";
        ::close(srv);
        return 1;
    }

    if (struct group* gr = ::getgrnam("pitrac-web")) {
        if (sp.parent_path().filename() == "pitrac-camd") {
            (void)::chown(sp.parent_path().c_str(), static_cast<uid_t>(-1), gr->gr_gid);
            (void)::chmod(sp.parent_path().c_str(), 0750);
        }
        (void)::chown(sock_path.c_str(), static_cast<uid_t>(-1), gr->gr_gid);
    }
    ::chmod(sock_path.c_str(), 0660);

    if (::listen(srv, 16) < 0) {
        std::cerr << "listen failed: " << std::strerror(errno) << "\n";
        ::close(srv);
        return 1;
    }

    CamDaemonService svc(lock_path, yolo_dir);
    std::cout << "pitrac_v4_camd listening on " << sock_path << "\n" << std::flush;

    struct timeval tv{1, 0};
    ::setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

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

        std::string req;
        char buf[4096];
        while (req.find('\n') == std::string::npos && req.size() < 16384) {
            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
        }

        std::string resp;
        const std::string op = JsonExtractString(req, "op", "");
        if (op == "status") {
            resp = svc.HandleStatus();
        } else if (op == "snapshot") {
            resp = svc.HandleSnapshot(req);
        } else if (op == "flash_capture") {
            resp = svc.HandleFlashCapture(cfd, req);
        } else if (op == "capture_raw12") {
            resp = svc.HandleCaptureRaw12(req);
        } else {
            resp = "{\"ok\":false,\"error\":\"UNKNOWN_OP\",\"message\":\"Unknown op '" + JsonEscape(op) + "'\"}";
        }
        resp.push_back('\n');
        (void)::send(cfd, resp.data(), resp.size(), MSG_NOSIGNAL);
        ::close(cfd);
    }

    ::close(srv);
    ::unlink(sock_path.c_str());
    return 0;
}
