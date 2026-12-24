/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * v4_replay_cli.cpp -- Minimal Pi 5 production-model offline replay & stage-timing
 * CLI (pitrac_v4_replay).
 *
 * Links the real NCNNDetector (YOLO26), RefineBallCircleSubpixel, SpinPredictor,
 * and V2ShotPipeline so archived Board v4 shot bundles (or raw cam0/cam1/rig
 * inputs) can be replayed identically to pitrac_lm with warmed per-stage timings,
 * provenance hashes, .raw12->.pgm bit-exact checks, and live meta.json parity.
 */

#include "camera_backend.hpp"
#include "ncnn_detector.hpp"
#include "shot_joiner.hpp"
#include "spin_predictor.hpp"
#include "stereo_reconstructor.hpp"
#include "v2_pulse_matcher.hpp"
#include "v2_shot_pipeline.hpp"
#include "v2_spin_estimator.hpp"
#include "v4_ball_refiner.hpp"
#include "v4_board_client.hpp"
#include "v4_classical_ball_detector.hpp"
#include "v4_dataset_archive.hpp"
#include "v4_rig_loader.hpp"
#include "v4l2_mira220_backend.hpp"

#include <opencv2/opencv.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#ifdef _OPENMP
#include <omp.h>
#endif

namespace fs = std::filesystem;
using namespace golf_sim;
using namespace golf_sim::v4;

namespace {

std::string ReadFileBytes(const fs::path& p, bool& ok) {
    ok = false;
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string data((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (!ifs.good() && !ifs.eof()) return {};
    ok = true;
    return data;
}

std::string FileSha256OrMissing(const fs::path& p) {
    bool ok = false;
    const std::string data = ReadFileBytes(p, ok);
    if (!ok) return "MISSING";
    return ComputeSha256Hex(data.data(), data.size());
}

bool LoadGreyImageToRawFrame(const fs::path& img_path, CameraRole role, RawFrame& out, std::string& err_out) {
    cv::Mat gray = cv::imread(img_path.string(), cv::IMREAD_GRAYSCALE);
    if (gray.empty() || gray.type() != CV_8UC1) {
        err_out = "Failed loading 8-bit grayscale image: " + img_path.string();
        return false;
    }
    if (!gray.isContinuous()) {
        gray = gray.clone();
    }
    out = RawFrame{};
    out.role = role;
    out.width = static_cast<uint32_t>(gray.cols);
    out.height = static_cast<uint32_t>(gray.rows);
    out.bytes_per_line = out.width;
    out.bytes_used = out.width * out.height;
    out.format = CapturePixelFormat::kGrey8;
    out.valid = true;
    out.data.assign(gray.data, gray.data + out.bytes_used);
    return true;
}

bool LoadRaw12ToRawFrame(
    const fs::path& raw12_path,
    CameraRole role,
    uint32_t width,
    uint32_t height,
    uint32_t digital_gain,
    RawFrame& out,
    std::string& err_out) {
    if (width == 0u || height == 0u || (width % 2u) != 0u) {
        err_out = "Invalid .raw12 dimensions for " + raw12_path.string();
        return false;
    }
    bool ok = false;
    const std::string bytes = ReadFileBytes(raw12_path, ok);
    const uint32_t stride = (width * 3u) / 2u;
    const size_t expected = static_cast<size_t>(stride) * static_cast<size_t>(height);
    if (!ok || bytes.size() != expected) {
        err_out = "Invalid .raw12 size for " + raw12_path.string() +
                  " (got " + std::to_string(bytes.size()) + ", want " + std::to_string(expected) + ")";
        return false;
    }
    std::vector<uint8_t> grey8;
    int ped12 = -1;
    if (!V4L2Mira220Backend::UnpackRaw12PToScaledGrey8(
            reinterpret_cast<const uint8_t*>(bytes.data()), width, height, stride,
            digital_gain, grey8, &ped12)) {
        err_out = "Failed unpacking .raw12: " + raw12_path.string();
        return false;
    }
    out = RawFrame{};
    out.role = role;
    out.width = width;
    out.height = height;
    out.bytes_per_line = width;
    out.bytes_used = static_cast<uint32_t>(grey8.size());
    out.format = CapturePixelFormat::kGrey8;
    out.bit_depth = 12;
    out.is_linear = true;
    out.pedestal12 = ped12;
    out.digital_gain = digital_gain;
    out.valid = true;
    out.data = std::move(grey8);
    out.raw12_tight.assign(
        reinterpret_cast<const uint8_t*>(bytes.data()),
        reinterpret_cast<const uint8_t*>(bytes.data()) + bytes.size());
    return true;
}

std::vector<ScheduledPulse> ParsePulsesArg(const std::string& spec) {
    std::vector<ScheduledPulse> out;
    std::istringstream ss(spec);
    std::string item;
    uint8_t slot = 0;
    while (std::getline(ss, item, ',')) {
        if (item.empty()) continue;
        const size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        ScheduledPulse p{};
        p.slot_index = slot++;
        p.t_start_us = std::stod(item.substr(0, colon));
        p.width_us = std::stod(item.substr(colon + 1));
        // Standalone --pulses CLI fallback uses FW 1.75+ 28 ms ADC0 watched window
        // (archived meta.json replay reads per-pulse current_verified & adc_watch_window_us verbatim).
        p.current_verified = (p.t_start_us + p.width_us <= kAdcWatchWindowV175Us);
        out.push_back(p);
    }
    return out;
}

bool PrepareEqualSpinCrops(
    const RawFrame& frame1,
    const RawFrame& frame2,
    const BallDetection2D& d1,
    const BallDetection2D& d2,
    std::vector<float>& buf1,
    std::vector<float>& buf2,
    cv::Mat& crop1,
    cv::Mat& crop2,
    float& rad1,
    float& rad2) {
    int side1 = 0, side2 = 0;
    if (!ExtractSquareBallCropLinear(frame1, d1.cx_px, d1.cy_px, d1.radius_px, side1, rad1, buf1) ||
        !ExtractSquareBallCropLinear(frame2, d2.cx_px, d2.cy_px, d2.radius_px, side2, rad2, buf2)) {
        return false;
    }
    crop1 = cv::Mat(side1, side1, CV_32FC1, buf1.data());
    crop2 = cv::Mat(side2, side2, CV_32FC1, buf2.data());
    if (side1 != side2) {
        const int target_side = std::max(side1, side2);
        if (side1 != target_side) {
            rad1 *= static_cast<float>(target_side) / static_cast<float>(side1);
            cv::Mat resized;
            cv::resize(crop1, resized, cv::Size(target_side, target_side), 0, 0, cv::INTER_LINEAR);
            crop1 = std::move(resized);
        }
        if (side2 != target_side) {
            rad2 *= static_cast<float>(target_side) / static_cast<float>(side2);
            cv::Mat resized;
            cv::resize(crop2, resized, cv::Size(target_side, target_side), 0, 0, cv::INTER_LINEAR);
            crop2 = std::move(resized);
        }
    }
    return true;
}

bool WouldFailSpinPreGate(
    CameraRole role,
    const BallDetection2D& d1,
    const BallDetection2D& d2,
    const std::vector<BallDetection2D>& all_cam_dets,
    const SpinGateConfig& g) {
    auto circle_ov = [](const BallDetection2D& a, const BallDetection2D& b) {
        if (a.frame_index != b.frame_index) return 0.0;
        const double dist = std::hypot(b.cx_px - a.cx_px, b.cy_px - a.cy_px);
        const double rsum = a.radius_px + b.radius_px;
        return (rsum > 1e-6 && dist < rsum) ? std::clamp((rsum - dist) / rsum, 0.0, 1.0) : 0.0;
    };
    SameCameraSpinInput in{};
    in.role_1 = role;
    in.role_2 = role;
    in.dt_sec = 0.002;  // Nominal positive dt for pair-quality pre-gate audit
    in.quality.clipped = d1.clipped || d2.clipped;
    in.quality.texture_score =
        (!std::isfinite(d1.texture_score) || !std::isfinite(d2.texture_score))
            ? std::numeric_limits<double>::quiet_NaN()
            : std::min(d1.texture_score, d2.texture_score);
    in.quality.overlap_fraction = circle_ov(d1, d2);
    double max_nb = 0.0;
    // Exclude d1/d2 geometrically rather than by pointer identity because
    // ProcessJoinedShotBundle passes Stage-2 refined work_det0/work_det1 copies.
    auto is_same_det = [](const BallDetection2D& a, const BallDetection2D& b) {
        if (a.frame_index != b.frame_index) return false;
        const double d = std::hypot(b.cx_px - a.cx_px, b.cy_px - a.cy_px);
        const double rmin = std::min(a.radius_px, b.radius_px);
        return rmin > 0.0 && d < 0.45 * rmin;
    };
    for (const auto& other : all_cam_dets) {
        if (is_same_det(other, d1) || is_same_det(other, d2)) continue;
        max_nb = std::max(max_nb, circle_ov(d1, other));
        max_nb = std::max(max_nb, circle_ov(d2, other));
    }
    in.quality.neighbor_overlap_fraction = max_nb;
    in.quality.blur_px =
        (!std::isfinite(d1.blur_px) || !std::isfinite(d2.blur_px))
            ? std::numeric_limits<double>::quiet_NaN()
            : std::max(d1.blur_px, d2.blur_px);
    return !PassesSpinPreGates(in, g);
}

struct Stats {
    double med = 0.0;
    double mn = 0.0;
    double mx = 0.0;
};

Stats Summarize(std::vector<double> vals) {
    if (vals.empty()) return {};
    std::sort(vals.begin(), vals.end());
    const size_t n = vals.size();
    const double med = (n % 2u == 1u) ? vals[n / 2u] : 0.5 * (vals[n / 2u - 1u] + vals[n / 2u]);
    return {med, vals.front(), vals.back()};
}

bool ParseFlightDirArg(const std::string& spec, Vec3d& out) {
    const size_t comma = spec.find(',');
    if (comma == std::string::npos) return false;
    try {
        const double fx = std::stod(spec.substr(0, comma));
        const double fy = std::stod(spec.substr(comma + 1));
        const double norm = std::hypot(fx, fy);
        if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(norm) || norm < 1e-6) return false;
        out = {fx / norm, fy / norm, 0.0};
        return true;
    } catch (...) {
        return false;
    }
}

const char* TrajectoryModelName(TrajectoryModel m) {
    switch (m) {
        case TrajectoryModel::kAirborneBallistic:     return "AIRBORNE_BALLISTIC";
        case TrajectoryModel::kMatRolling:            return "MAT_ROLLING";
        case TrajectoryModel::kBounceOrImpulse:       return "BOUNCE_OR_IMPULSE";
        case TrajectoryModel::kAmbiguousRollVsFlight: return "AMBIGUOUS_ROLL_VS_FLIGHT";
    }
    return "AIRBORNE_BALLISTIC";
}

std::string EscapeJsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8u);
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
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += kHex[(c >> 4) & 0x0Fu];
                    out += kHex[c & 0x0Fu];
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

void WriteJsonNumberOrNull(std::ostringstream& os, double v) {
    if (!std::isfinite(v)) {
        os << "null";
        return;
    }
    if (v == 0.0) v = 0.0;  // normalize -0.0
    os << v;
}

// POSIX paths can contain arbitrary bytes. Reject invalid UTF-8 before opening
// the destination rather than writing invalid JSON or changing a capture path.
bool IsValidUtf8(const std::string& text) {
    for (size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        if (first < 0x80u) continue;
        if (first < 0xc2u || first > 0xf4u) return false;
        const size_t n = first < 0xe0u ? 1u : (first < 0xf0u ? 2u : 3u);
        if (text.size() - i < n) return false;
        const auto second = static_cast<unsigned char>(text[i]);
        if ((first == 0xe0u && second < 0xa0u) || (first == 0xedu && second >= 0xa0u) ||
            (first == 0xf0u && second < 0x90u) || (first == 0xf4u && second >= 0x90u)) return false;
        for (size_t k = 0; k < n; ++k) {
            if ((static_cast<unsigned char>(text[i++]) & 0xc0u) != 0x80u) return false;
        }
    }
    return true;
}

void PrintUsage(const char* argv0) {
    std::cerr << "Usage:\n"
              << "  " << argv0 << " <shot_dir> [--runs 5] [--warmup 2] [--use-raw12]\n"
              << "  " << argv0 << " --cam0 <img0> --cam1 <img1> --rig <rig.json> [--pulses \"t0:w0,t1:w1,...\"] [--runs 5] [--warmup 2]\n"
              << "Options:\n"
              << "  --yolo-dir DIR     (default /etc/pitrac/models/yolo26-ball-detector)\n"
              << "  --spin-dir DIR     (default /etc/pitrac/models/spin-predictor)\n"
              << "  --rig PATH         (override rig.json path)\n"
              << "  --use-raw12        (require & unpack cam0/1.raw12; fails closed if missing)\n"
              << "  --bg-sub           (force +1 BG subtraction on; default: archived setting or on)\n"
              << "  --no-bg-sub        (disable working-frame/refiner subtraction; classical proposals still use BG)\n"
              << "  --no-classical-bg  (disable st>=2 classical strobe_bg; alias for --detector yolo)\n"
              << "  --detector MODE    (hybrid|yolo|classical; default hybrid: classical on st>=2 with YOLO26 fallback)\n"
              << "                     (classical requires >=2 strobed frames + BG in RAW12; no YOLO fallback)\n"
              << "  --spin-backend M   (zero_ml|spincnn; default zero_ml: Zero-ML relief_dft_aniso c48/f80 without loading SpinCNN)\n"
              << "  --no-spin          (disable spin estimation completely)\n"
              << "  --no-parallel-spin (disable A1d 2x2 parallel CAM0||CAM1 SpinPredictor)\n"
              << "  --c4-fallback      (force C4 Pass-2 stereo-corroborated wide spin fallback on)\n"
              << "  --no-c4-fallback   (force C4 Pass-2 wide spin fallback off)\n"
              << "  --verbose-spin     (print per-pair Stage-1 / Pass-2 C4 spin diagnostics)\n"
              << "  --flight-dir FX,FY (override horizontal world target unit vector)\n"
              << "  --roi-height N     (standalone vertical ROI height in [64, 1400], step 4)\n"
              << "  --cam0-roi-y N     (standalone CAM0 vertical ROI top offset, even)\n"
              << "  --cam1-roi-y N     (standalone CAM1 vertical ROI top offset, even)\n"
              << "  --dump-detections-json PATH (write clean-room per-frame detections JSON to PATH)\n"
              << "  --runs N           (timed iterations after warmup, default 5)\n"
              << "  --warmup W         (untimed warmup iterations, default 2)\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string shot_dir_arg;
    std::string cam0_arg, cam1_arg, rig_arg, pulses_arg;
    std::string dump_detections_json_path;
    std::string yolo_dir = "/etc/pitrac/models/yolo26-ball-detector";
    std::string spin_dir = "/etc/pitrac/models/spin-predictor";
    bool use_raw12 = false;
    bool verbose_spin = false;
    bool enable_parallel_spin = true;
    bool enable_spin = true;
    std::string detector_mode = "hybrid";
    std::string spin_backend = "zero_ml";
    std::optional<bool> enable_c4_override;
    std::optional<bool> enable_bg_sub_override;
    std::optional<Vec3d> flight_dir_override;
    std::optional<uint32_t> standalone_roi_h;
    uint32_t standalone_cam0_roi_y = 0u;
    uint32_t standalone_cam1_roi_y = 0u;
    int runs = 5;
    int warmup = 2;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need_val = [&](std::string& dst) -> bool {
            if (i + 1 >= argc) return false;
            dst = argv[++i];
            return true;
        };
        if (a == "-h" || a == "--help") {
            PrintUsage(argv[0]);
            return 0;
        } else if (a == "--cam0") {
            if (!need_val(cam0_arg)) { PrintUsage(argv[0]); return 2; }
        } else if (a == "--cam1") {
            if (!need_val(cam1_arg)) { PrintUsage(argv[0]); return 2; }
        } else if (a == "--rig") {
            if (!need_val(rig_arg)) { PrintUsage(argv[0]); return 2; }
        } else if (a == "--pulses") {
            if (!need_val(pulses_arg)) { PrintUsage(argv[0]); return 2; }
        } else if (a == "--yolo-dir") {
            if (!need_val(yolo_dir)) { PrintUsage(argv[0]); return 2; }
        } else if (a == "--spin-dir") {
            if (!need_val(spin_dir)) { PrintUsage(argv[0]); return 2; }
        } else if (a == "--use-raw12") {
            use_raw12 = true;
        } else if (a == "--bg-sub") {
            enable_bg_sub_override = true;
        } else if (a == "--no-bg-sub") {
            enable_bg_sub_override = false;
        } else if (a == "--no-classical-bg") {
            detector_mode = "yolo";
        } else if (a == "--detector") {
            if (!need_val(detector_mode) ||
                (detector_mode != "hybrid" && detector_mode != "yolo" && detector_mode != "classical")) {
                std::cerr << "Invalid --detector (expected hybrid|yolo|classical)\n";
                return 2;
            }
        } else if (a == "--spin-backend") {
            if (!need_val(spin_backend) ||
                (spin_backend != "zero_ml" && spin_backend != "spincnn")) {
                std::cerr << "Invalid --spin-backend (expected zero_ml|spincnn)\n";
                return 2;
            }
        } else if (a == "--no-spin") {
            enable_spin = false;
        } else if (a == "--c4-fallback") {
            enable_c4_override = true;
        } else if (a == "--no-c4-fallback") {
            enable_c4_override = false;
        } else if (a == "--verbose-spin") {
            verbose_spin = true;
        } else if (a == "--no-parallel-spin") {
            enable_parallel_spin = false;
        } else if (a == "--flight-dir") {
            std::string s;
            Vec3d fd{};
            if (!need_val(s) || !ParseFlightDirArg(s, fd)) {
                std::cerr << "Invalid --flight-dir (expected FX,FY)\n";
                return 2;
            }
            flight_dir_override = fd;
        } else if (a == "--roi-height" || a == "--cam0-roi-y" || a == "--cam1-roi-y") {
            std::string s;
            if (!need_val(s) || s.empty()) {
                PrintUsage(argv[0]);
                return 2;
            }
            long long parsed = -1;
            try {
                size_t idx = 0;
                parsed = std::stoll(s, &idx);
                if (idx != s.size() || parsed < 0 || parsed > 1400) {
                    std::cerr << "Invalid " << a << " value: " << s << "\n";
                    return 2;
                }
            } catch (...) {
                std::cerr << "Invalid " << a << " value: " << s << "\n";
                return 2;
            }
            if (a == "--roi-height") standalone_roi_h = static_cast<uint32_t>(parsed);
            else if (a == "--cam0-roi-y") standalone_cam0_roi_y = static_cast<uint32_t>(parsed);
            else standalone_cam1_roi_y = static_cast<uint32_t>(parsed);
        } else if (a == "--dump-detections-json") {
            if (!need_val(dump_detections_json_path) || dump_detections_json_path.empty() ||
                dump_detections_json_path.starts_with("--") || dump_detections_json_path == "-h") {
                PrintUsage(argv[0]);
                return 2;
            }
        } else if (a == "--runs") {
            std::string s;
            if (!need_val(s)) { PrintUsage(argv[0]); return 2; }
            runs = std::max(1, std::stoi(s));
        } else if (a == "--warmup") {
            std::string s;
            if (!need_val(s)) { PrintUsage(argv[0]); return 2; }
            warmup = std::max(0, std::stoi(s));
        } else if (!a.empty() && a[0] != '-' && shot_dir_arg.empty()) {
            shot_dir_arg = a;
        } else {
            std::cerr << "Unknown argument: " << a << "\n";
            PrintUsage(argv[0]);
            return 2;
        }
    }

    if (shot_dir_arg.empty() && (cam0_arg.empty() || cam1_arg.empty() || rig_arg.empty())) {
        PrintUsage(argv[0]);
        return 2;
    }

    JoinedShotBundle bundle{};
    bundle.outcome = JoinOutcome::kJoinedClean;
    bundle.generation = 1;
    bundle.trigger_kind = TriggerKind::kDetected;
    bundle.strobe_mode = StrobeMode::kLive;
    bundle.publish_eligible = true;

    BoardShotReport report{};
    report.trigger_kind = TriggerKind::kDetected;
    report.strobe_mode = StrobeMode::kLive;
    report.cam_outcome = CamHandshakeOutcome::kDone;
    report.completion_state = BurstCompletionState::kComplete;

    StereoRigCalibration rig{};
    std::string expected_rig_sha, actual_rig_sha, tag;
    std::string archived_yolo_sha, archived_spin_sha;
    uint32_t shot_gain = 1;
    fs::path rig_path;
    ReplayShotMetadata shot_meta{};
    ReplayResolvedInputs resolved{};
    std::string raw12_parity_note = "N/A";
    std::string err;

    if (!shot_dir_arg.empty()) {
        const fs::path sdir(shot_dir_arg);
        const fs::path meta_path = sdir / "meta.json";
        bool ok_meta = false;
        const std::string meta_raw = ReadFileBytes(meta_path, ok_meta);
        if (!ok_meta) {
            std::cerr << "ERROR: cannot read " << meta_path << "\n";
            return 1;
        }
        if (!ParseDatasetShotMetaJson(meta_raw, shot_meta, err)) {
            std::cerr << "ERROR: invalid meta.json: " << err << "\n";
            return 1;
        }

        ReplayOverrideOptions overrides{};
        overrides.use_raw12 = use_raw12;
        overrides.flight_dir_override = flight_dir_override;
        overrides.enable_c4_override = enable_c4_override;
        overrides.enable_bg_sub_override = enable_bg_sub_override;
        if (!ResolveReplayInputs(sdir.string(), shot_meta, overrides, resolved, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }

        bundle = shot_meta.bundle;
        if (bundle.event_key.empty()) bundle.event_key = sdir.filename().string();
        tag = shot_meta.tag;
        shot_gain = shot_meta.shot_analogue_gain;
        expected_rig_sha = shot_meta.rig_sha256;
        archived_yolo_sha = shot_meta.yolo_model_sha256;
        archived_spin_sha = shot_meta.spin_model_sha256;
        if (bundle.report.has_value()) {
            report = *bundle.report;
        }

        if (!rig_arg.empty()) {
            rig_path = fs::path(rig_arg);
            expected_rig_sha.clear();
            resolved.override_notes.push_back("rig overridden via --rig: " + rig_arg);
        } else {
            const std::string rel = shot_meta.rig_file.empty() ? "../rig.json" : shot_meta.rig_file;
            rig_path = (sdir / rel).lexically_normal();
        }
        bool ok_rig = false;
        const std::string rig_raw = ReadFileBytes(rig_path, ok_rig);
        if (!ok_rig) {
            std::cerr << "ERROR: failed reading rig snapshot " << rig_path << "\n";
            return 1;
        }
        if (!LoadRigCalibrationSnapshotJson(rig_raw, expected_rig_sha, rig, actual_rig_sha, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        if (!ApplyReplayShotRoiToRig(shot_meta, rig, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }

        auto load_cam = [&](const std::string& key,
                            CameraRole role,
                            bool present,
                            uint32_t w,
                            uint32_t h,
                            uint32_t roi_y,
                            uint32_t dgain,
                            std::optional<int> ped_opt,
                            uint32_t seq_num,
                            int64_t ts_ns,
                            const std::string& rfile,
                            const std::string& gfile,
                            std::optional<RawFrame>& dst,
                            std::string& parity_out) -> bool {
            if (!present) return true;
            RawFrame grey_f{}, raw_f{};
            const bool has_grey = !gfile.empty() && fs::exists(sdir / gfile);
            const bool has_raw = !rfile.empty() && fs::exists(sdir / rfile);
            if (has_grey && !LoadGreyImageToRawFrame(sdir / gfile, role, grey_f, err)) return false;
            if (has_grey && (grey_f.width != w || grey_f.height != h)) {
                err = key + " grey8 dimensions differ from archived frame ROI metadata";
                return false;
            }
            if (has_raw && !LoadRaw12ToRawFrame(sdir / rfile, role, w, h, dgain, raw_f, err)) return false;
            grey_f.roi_y = roi_y;
            raw_f.roi_y = roi_y;

            if (has_grey && has_raw) {
                const bool match = ReplayRaw12MatchesGrey8(raw_f, grey_f, ped_opt);
                parity_out = match ? "BIT_EXACT" : "MISMATCH";
                if (!match) {
                    err = key + " .raw12 -> _grey8.pgm parity mismatch!";
                    return false;
                }
            }
            if (resolved.input_source == "raw12") {
                if (!has_raw) {
                    err = key + " raw12 input requested but missing";
                    return false;
                }
                raw_f.sequence = seq_num;
                raw_f.timestamp_monotonic_ns = ts_ns;
                dst = std::move(raw_f);
            } else if (has_grey) {
                if (has_raw) {
                    // Retain bit-exact verified native linear RAW12 alongside grey8 so
                    // ball refinement and spin use unclipped 12-bit DN while YOLO26 stays
                    // bit-exact on frame.data (kGrey8, CV_8UC1).
                    grey_f.raw12_tight = std::move(raw_f.raw12_tight);
                    grey_f.pedestal12 = raw_f.pedestal12;
                    grey_f.digital_gain = raw_f.digital_gain;
                    grey_f.bit_depth = raw_f.bit_depth;
                    grey_f.is_linear = raw_f.is_linear;
                }
                grey_f.sequence = seq_num;
                grey_f.timestamp_monotonic_ns = ts_ns;
                dst = std::move(grey_f);
            } else if (has_raw) {
                raw_f.sequence = seq_num;
                raw_f.timestamp_monotonic_ns = ts_ns;
                dst = std::move(raw_f);
            }
            return true;
        };

        std::string p0 = "N/A", p1 = "N/A";
        const size_t n_meta_frames = shot_meta.frames.size();
        if (n_meta_frames > 0u) {
            size_t max_fi = 0u;
            for (const auto& fe : shot_meta.frames) {
                max_fi = std::max<size_t>(max_fi, static_cast<size_t>(fe.frame_index));
            }
            bundle.cam0_frames.resize(max_fi + 1u);
            bundle.cam1_frames.resize(max_fi + 1u);
            for (const auto& fe : shot_meta.frames) {
                std::optional<RawFrame> f0_opt, f1_opt;
                std::string fp0 = "N/A", fp1 = "N/A";
                const std::string k0 = (fe.frame_index == 0u) ? "cam0" : ("cam0_f" + std::to_string(fe.frame_index));
                const std::string k1 = (fe.frame_index == 0u) ? "cam1" : ("cam1_f" + std::to_string(fe.frame_index));
                if (!load_cam(k0, CameraRole::kCam0, fe.cam0_present, fe.cam0_width,
                              fe.cam0_height, fe.cam0_roi_y, fe.cam0_digital_gain, fe.cam0_pedestal12,
                              fe.cam0_seq, fe.cam0_ts_ns, fe.cam0_raw12_file, fe.cam0_grey8_file, f0_opt, fp0) ||
                    !load_cam(k1, CameraRole::kCam1, fe.cam1_present, fe.cam1_width,
                              fe.cam1_height, fe.cam1_roi_y, fe.cam1_digital_gain, fe.cam1_pedestal12,
                              fe.cam1_seq, fe.cam1_ts_ns, fe.cam1_raw12_file, fe.cam1_grey8_file, f1_opt, fp1)) {
                    std::cerr << "ERROR: " << err << "\n";
                    return 1;
                }
                if (f0_opt.has_value()) bundle.cam0_frames[fe.frame_index] = std::move(*f0_opt);
                if (f1_opt.has_value()) bundle.cam1_frames[fe.frame_index] = std::move(*f1_opt);
                if (fe.frame_index == 0u) {
                    p0 = fp0;
                    p1 = fp1;
                } else {
                    if (p0 != fp0) p0 = "PARTIAL";
                    if (p1 != fp1) p1 = "PARTIAL";
                }
            }
            if (!bundle.cam0_frames.empty() && bundle.cam0_frames[0].valid) {
                bundle.cam0_frame = bundle.cam0_frames[0];
            }
            if (!bundle.cam1_frames.empty() && bundle.cam1_frames[0].valid) {
                bundle.cam1_frame = bundle.cam1_frames[0];
            }
        }
        raw12_parity_note = "cam0=" + p0 + " cam1=" + p1;

        if (!pulses_arg.empty()) {
            if (!OverrideReplayPulseTiming(report, ParsePulsesArg(pulses_arg), err)) {
                std::cerr << "ERROR: " << err << "\n";
                return 2;
            }
            resolved.override_notes.push_back("scheduled_pulses overridden via --pulses");
        }
        bundle.report = report;
    } else {
        bundle.event_key = fs::path(cam0_arg).stem().string();
        rig_path = fs::path(rig_arg);
        bool ok_rig = false;
        const std::string rig_raw = ReadFileBytes(rig_path, ok_rig);
        if (!ok_rig || !LoadRigCalibrationSnapshotJson(rig_raw, "", rig, actual_rig_sha, err)) {
            std::cerr << "ERROR: " << (ok_rig ? err : ("cannot read " + rig_path.string())) << "\n";
            return 1;
        }
        if (!ValidateStandaloneReplayImageArgs(
                cam0_arg, cam1_arg, use_raw12, resolved.input_source, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        resolved.flight_dir_horiz_world = flight_dir_override.value_or(Vec3d{1.0, 0.0, 0.0});
        resolved.enable_c4 = enable_c4_override.value_or(false);
        resolved.enable_bg_subtraction = enable_bg_sub_override.value_or(true);
        RawFrame f0{}, f1{};
        if (resolved.input_source == "raw12") {
            const uint32_t w0 = rig.cam0.width > 0 ? static_cast<uint32_t>(rig.cam0.width) : 1600u;
            const uint32_t h0 = standalone_roi_h.value_or(
                rig.cam0.height > 0 ? static_cast<uint32_t>(rig.cam0.height) : 1400u);
            const uint32_t w1 = rig.cam1.width > 0 ? static_cast<uint32_t>(rig.cam1.width) : 1600u;
            const uint32_t h1 = standalone_roi_h.value_or(
                rig.cam1.height > 0 ? static_cast<uint32_t>(rig.cam1.height) : 1400u);
            shot_gain = 4u;
            if (!LoadRaw12ToRawFrame(cam0_arg, CameraRole::kCam0, w0, h0, shot_gain, f0, err) ||
                !LoadRaw12ToRawFrame(cam1_arg, CameraRole::kCam1, w1, h1, shot_gain, f1, err)) {
                std::cerr << "ERROR: " << err << "\n";
                return 1;
            }
        } else {
            if (!LoadGreyImageToRawFrame(cam0_arg, CameraRole::kCam0, f0, err) ||
                !LoadGreyImageToRawFrame(cam1_arg, CameraRole::kCam1, f1, err)) {
                std::cerr << "ERROR: " << err << "\n";
                return 1;
            }
            if (standalone_roi_h.has_value() &&
                (f0.height != *standalone_roi_h || f1.height != *standalone_roi_h)) {
                std::cerr << "ERROR: standalone image height disagrees with --roi-height\n";
                return 1;
            }
        }
        f0.roi_y = standalone_cam0_roi_y;
        f1.roi_y = standalone_cam1_roi_y;
        if (standalone_cam0_roi_y != 0u || standalone_cam1_roi_y != 0u ||
            f0.height != kMira220Height || f1.height != kMira220Height) {
            if (f0.width != kMira220Width || f1.width != kMira220Width) {
                std::cerr << "ERROR: standalone vertical ROI requires native 1600-pixel width\n";
                return 1;
            }
            if (!ApplyRoiToRigCalibration(
                    rig, standalone_cam0_roi_y, f0.height, standalone_cam1_roi_y, f1.height, &err)) {
                std::cerr << "ERROR: " << err << "\n";
                return 1;
            }
        }
        bundle.cam0_frames = {f0};
        bundle.cam1_frames = {f1};
        bundle.cam0_frame = std::move(f0);
        bundle.cam1_frame = std::move(f1);
        if (!pulses_arg.empty()) {
            report.scheduled_pulses = ParsePulsesArg(pulses_arg);
        }
        bundle.report = report;
    }
    const bool want_spincnn = enable_spin && (spin_backend == "spincnn");
    const bool enable_c4_fallback = want_spincnn && resolved.enable_c4;
    const bool classical_only = detector_mode == "classical";
    if (classical_only && !CanRunClassicalStrobeBg(bundle)) {
        std::cerr << "ERROR: --detector classical requires >=2 strobed frames and a valid RAW12 background in both cameras\n";
        return 1;
    }

    // Initialize production NCNNDetector + SpinPredictor matching lm_main.cpp identically!
    NCNNDetector::Config dcfg{};
    dcfg.param_path = yolo_dir + "/best.ncnn.param";
    dcfg.bin_path = yolo_dir + "/best.ncnn.bin";
    dcfg.confidence_threshold = 0.45f;
    dcfg.input_width = 736;
    dcfg.input_height = 544;
    dcfg.num_threads = 4;
    dcfg.is_single_class_model = true;
    dcfg.num_classes = 1;
    NCNNDetector detector(dcfg);
    if (!classical_only && !detector.Initialize()) {
        std::cerr << "ERROR: failed initializing YOLO26 NCNNDetector from " << yolo_dir << "\n";
        return 1;
    }

    SpinPredictor::Config spcfg{};
    spcfg.param_path = spin_dir + "/best.ncnn.param";
    spcfg.bin_path = spin_dir + "/best.ncnn.bin";
    spcfg.num_threads = enable_parallel_spin ? 2 : 3;
    std::unique_ptr<SpinPredictor> spin_predictor_cam0;
    std::unique_ptr<SpinPredictor> spin_predictor_cam1;
    bool spin_ok = false;
    if (want_spincnn) {
        spin_predictor_cam0 = std::make_unique<SpinPredictor>(spcfg);
        const bool spin_ok0 = spin_predictor_cam0->Initialize();
        bool spin_ok1 = spin_ok0;
        if (enable_parallel_spin && spin_ok0) {
            spin_predictor_cam1 = std::make_unique<SpinPredictor>(spcfg);
            spin_ok1 = spin_predictor_cam1->Initialize();
            if (!spin_ok1) {
                spin_predictor_cam1.reset();
                enable_parallel_spin = false;
                spin_ok1 = spin_ok0;
            }
        }
        spin_ok = spin_ok0 && spin_ok1;
    }
    auto get_spin_predictor = [&](CameraRole role) -> SpinPredictor& {
        if (enable_parallel_spin && spin_predictor_cam1 && role == CameraRole::kCam1) {
            return *spin_predictor_cam1;
        }
        return *spin_predictor_cam0;
    };

    const std::string yolo_sha = classical_only ? "none" : FileSha256OrMissing(dcfg.bin_path);
    const std::string spin_sha = want_spincnn ? FileSha256OrMissing(spcfg.bin_path) : std::string();

    V2ShotPipelineConfig pcfg{};
    pcfg.flight_dir_horiz_world = resolved.flight_dir_horiz_world;
    pcfg.enable_bg_subtraction = resolved.enable_bg_subtraction;
    pcfg.enable_classical_strobe_bg = (detector_mode != "yolo");
    pcfg.detector_mode = (detector_mode == "yolo") ? DetectorMode::kYolo
                       : (detector_mode == "classical") ? DetectorMode::kClassical
                       : DetectorMode::kHybrid;
    pcfg.spin_backend = want_spincnn ? SpinBackend::kSpinCnn : SpinBackend::kZeroMl;
    pcfg.enable_spin = enable_spin;
    pcfg.enable_parallel_cam_spin = want_spincnn && enable_parallel_spin && spin_ok;
    pcfg.is_putt_mode = shot_meta.live_result.is_putt_mode;
    pcfg.resting_ball_world_m = shot_meta.live_result.resting_ball_world_m;
    std::vector<double> t_cvt_pre0, t_inf0, t_post0, t_ref0;
    std::vector<double> t_cvt_pre1, t_inf1, t_post1, t_ref1;
    std::vector<double> t_cls_bg, t_cls_prop, t_cls_ref, t_cls_stereo;
    std::vector<double> t_pipe, t_spin, t_s2ref, t_ref_all, t_total;
    int last_spin_calls = 0;
    int last_spin_pregate_fails = 0;
    bool last_classical_attempted = false;
    bool last_yolo_invoked = false;
    std::string last_detector_used = "yolo";
    std::vector<BallDetection2D> last_det0, last_det1;
    V2ProcessedShot last_shot{};

    auto run_detect_and_refine = [&](const RawFrame& frame,
                                     const CameraIntrinsics& cam_intr,
                                     const RawFrame* raw_frame,
                                     const RawFrame* bg_frame,
                                     double bg_scale,
                                     double& cvt_pre_ms,
                                     double& inf_ms,
                                     double& post_ms,
                                     double& ref_ms) {
        std::vector<BallDetection2D> out;
        cv::Mat gray(static_cast<int>(frame.height), static_cast<int>(frame.width), CV_8UC1,
                     const_cast<uint8_t*>(frame.data.data()), static_cast<size_t>(frame.bytes_per_line));
        NCNNDetector::PerformanceMetrics pm{};
        last_yolo_invoked = true;
        const auto raw_boxes = detector.DetectGray(gray, &pm);
        cvt_pre_ms = pm.preprocessing_ms;
        inf_ms = pm.inference_ms;
        post_ms = pm.postprocessing_ms;

        std::vector<BallDetection2D> raw_dets;
        raw_dets.reserve(raw_boxes.size());
        for (const auto& d : raw_boxes) {
            BallDetection2D b{};
            b.cx_px = static_cast<double>(d.bbox.x) + 0.5 * static_cast<double>(d.bbox.width);
            b.cy_px = static_cast<double>(d.bbox.y) + 0.5 * static_cast<double>(d.bbox.height);
            b.radius_px = 0.25 * (static_cast<double>(d.bbox.width) + static_cast<double>(d.bbox.height));
            b.confidence = d.confidence;
            raw_dets.push_back(b);
        }
        const auto tr0 = std::chrono::steady_clock::now();
        const size_t n_raw = raw_dets.size();
        out.resize(n_raw);
        const bool can_raw_bg =
            (raw_frame != nullptr && bg_frame != nullptr && raw_frame->valid && bg_frame->valid &&
             (!HasValidRaw12(*raw_frame) || HasValidRaw12(*bg_frame)));
        const RawFrame& ref_src = can_raw_bg ? *raw_frame : frame;
        const RawFrame* ref_bg = can_raw_bg ? bg_frame : nullptr;
        const double ref_sc = can_raw_bg ? bg_scale : 0.0;
#if defined(_OPENMP)
        #pragma omp parallel for schedule(dynamic) if(n_raw >= 2u)
#endif
        for (int bi = 0; bi < static_cast<int>(n_raw); ++bi) {
            const RefinedBallCircle refined = RefineBallCircleSubpixel(
                ref_src, raw_dets[static_cast<size_t>(bi)], {}, &raw_dets, &cam_intr, ref_bg, ref_sc);
            out[static_cast<size_t>(bi)] = refined.detection;
        }
        auto tr1 = std::chrono::steady_clock::now();
        ref_ms = std::chrono::duration<double, std::milli>(tr1 - tr0).count();
        return out;
    };

    const std::vector<uint8_t> strobe_frames = GetStrobeFrameIndices(bundle);
    std::string source0, source1;
    std::vector<std::string> verbose_spin_lines;
    const int total_iters = warmup + runs;
    for (int iter = 0; iter < total_iters; ++iter) {
        last_yolo_invoked = false;
        const bool capture_verbose_spin = verbose_spin && (iter == total_iters - 1);
        if (capture_verbose_spin) verbose_spin_lines.clear();
        double cp0 = 0, i0 = 0, po0 = 0, r0 = 0;
        double cp1 = 0, i1 = 0, po1 = 0, r1 = 0;
        struct SpinWallTimer {
            std::mutex mu;
            int active = 0;
            std::chrono::steady_clock::time_point t0{};
            double total_ms = 0.0;
            struct Guard {
                SpinWallTimer& t;
                explicit Guard(SpinWallTimer& timer) : t(timer) {
                    std::lock_guard<std::mutex> lk(t.mu);
                    if (t.active++ == 0) t.t0 = std::chrono::steady_clock::now();
                }
                ~Guard() {
                    std::lock_guard<std::mutex> lk(t.mu);
                    if (--t.active == 0) {
                        t.total_ms += std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t.t0).count();
                    }
                }
            };
        };
        struct ScopedOmpThreads {
            int prev = 0;
            bool active = false;
            explicit ScopedOmpThreads(bool en, int n) : active(en && n > 0) {
                #ifdef _OPENMP
                if (active) {
                    prev = omp_get_max_threads();
                    omp_set_num_threads(n);
                }
                #else
                (void)n;
                #endif
            }
            ~ScopedOmpThreads() {
                #ifdef _OPENMP
                if (active && prev > 0) omp_set_num_threads(prev);
                #endif
            }
        };
        SpinWallTimer spin_timer;
        std::mutex verbose_mu;
        std::atomic<int> spin_calls{0};
        std::atomic<int> spin_pregate_fails{0};

        auto wall0 = std::chrono::steady_clock::now();
        std::optional<JoinedShotBundle> clean_bundle_storage;
        if (pcfg.enable_bg_subtraction && bundle.HasBgFrame()) {
            clean_bundle_storage = BuildBgSubtractedBundle(bundle, true);
        }
        const JoinedShotBundle& work_bundle = clean_bundle_storage ? *clean_bundle_storage : bundle;

        // A missing RAW12 background can force a grey8 working copy even
        // when the original frame 0 has RAW12. Report what the callbacks see.
        auto record_source = [](std::string& source, const RawFrame& frame) {
            const char* actual = HasValidRaw12(frame) ? "raw12" : "grey8";
            if (source.empty()) source = actual;
            else if (source != actual) source = "mixed";
        };
        std::vector<BallDetection2D> det0, det1;
        ClassicalDetectTimings ctim{};
        std::string detector_used = "yolo";
        const bool classical_eligible =
            pcfg.enable_classical_strobe_bg && CanRunClassicalStrobeBg(bundle);
        bool run_yolo = !classical_only;
        if (classical_eligible) {
            if (iter == 0) {
                for (uint8_t fi : strobe_frames) {
                    if (const RawFrame* f0 = work_bundle.GetCamFrame(CameraRole::kCam0, fi)) record_source(source0, *f0);
                    if (const RawFrame* f1 = work_bundle.GetCamFrame(CameraRole::kCam1, fi)) record_source(source1, *f1);
                }
            }
            std::vector<ClassicalDetRecord> rec0, rec1;
            DetectBallsClassicalStrobeBg(
                bundle, work_bundle, rig, ClassicalDetectorConfig{},
                det0, det1, rec0, rec1, ctim);
            const size_t stereo_frames = CountStereoConsistentBallFrames(det0, det1);
            if (detector_mode == "hybrid" && stereo_frames < 2u) {
                if (iter == total_iters - 1) {
                    std::cerr << "classical strobe_bg found <2 stereo frames ("
                              << stereo_frames << "); falling back to YOLO26\n";
                }
                det0.clear();
                det1.clear();
                detector_used = "yolo_fallback";
                run_yolo = true;
            } else {
                detector_used = "classical_strobe_bg";
                run_yolo = false;
            }
        }
        auto run_yolo_on_strobe = [&](std::vector<BallDetection2D>& out0,
                                      std::vector<BallDetection2D>& out1) {
            const std::optional<uint8_t> rbg_idx = pcfg.enable_bg_subtraction ? bundle.BgFrameIndex() : std::nullopt;
            const RawFrame* rbg0 = rbg_idx ? bundle.GetCamFrame(CameraRole::kCam0, *rbg_idx) : nullptr;
            const RawFrame* rbg1 = rbg_idx ? bundle.GetCamFrame(CameraRole::kCam1, *rbg_idx) : nullptr;
            const uint32_t rh0 = bundle.report ? bundle.report->hold0_us : 0u;
            const uint32_t rhr = bundle.report ? bundle.report->hold_rest_us : 0u;
            for (uint8_t fi : strobe_frames) {
                const double rsc = rbg_idx ? ComputeBgSubtractionScale(fi, rh0, rhr) : 0.0;
                if (const RawFrame* f0 = work_bundle.GetCamFrame(CameraRole::kCam0, fi)) {
                    if (iter == 0) record_source(source0, *f0);
                    double fcp = 0, fi_ms = 0, fpo = 0, fr = 0;
                    const RawFrame* rf0 = bundle.GetCamFrame(CameraRole::kCam0, fi);
                    auto fd0 = run_detect_and_refine(*f0, rig.cam0, rf0, rbg0, rsc, fcp, fi_ms, fpo, fr);
                    cp0 += fcp; i0 += fi_ms; po0 += fpo; r0 += fr;
                    for (auto& d : fd0) {
                        d.frame_index = fi;
                        out0.push_back(std::move(d));
                    }
                }
                if (const RawFrame* f1 = work_bundle.GetCamFrame(CameraRole::kCam1, fi)) {
                    if (iter == 0) record_source(source1, *f1);
                    double fcp = 0, fi_ms = 0, fpo = 0, fr = 0;
                    const RawFrame* rf1 = bundle.GetCamFrame(CameraRole::kCam1, fi);
                    auto fd1 = run_detect_and_refine(*f1, rig.cam1, rf1, rbg1, rsc, fcp, fi_ms, fpo, fr);
                    cp1 += fcp; i1 += fi_ms; po1 += fpo; r1 += fr;
                    for (auto& d : fd1) {
                        d.frame_index = fi;
                        out1.push_back(std::move(d));
                    }
                }
            }
        };
        if (run_yolo) {
            run_yolo_on_strobe(det0, det1);
        }

        const std::vector<BallDetection2D>* active_det0 = &det0;
        const std::vector<BallDetection2D>* active_det1 = &det1;

        auto camera_spin_z_range = [&](CameraRole role, const SpinShotHint& spin_hint) -> SpinZRangeDeg {
            const Mat3d R_wc = (role == CameraRole::kCam0)
                ? rig.R_world_from_cam0
                : MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
            const double fwd = (std::isfinite(spin_hint.forward_z_deg) && spin_hint.forward_z_deg >= 0.0)
                ? spin_hint.forward_z_deg
                : kDefaultSpinForwardZDeg;
            if (!rig.world_registered || !IsValidProperRotationMatrix(R_wc)) {
                return SpinZRangeDeg{-fwd, fwd};
            }
            return ComputeCameraSpinZRangeDeg(
                MatMul(R_wc, SpinSurfaceToOpticalBasis()),
                pcfg.flight_dir_horiz_world,
                spin_hint.reverse_z_deg,
                fwd);
        };

        SameCameraSpinPredictFn spin_cb = [&](CameraRole role,
                                              const BallDetection2D& d1,
                                              const BallDetection2D& d2,
                                              const Vec3d& v1_deg,
                                              const Vec3d& v2_deg,
                                              const SpinShotHint& spin_hint) -> SpinPredictionOutput {
            spin_calls.fetch_add(1, std::memory_order_relaxed);
            const auto& cam_dets = (role == CameraRole::kCam0) ? *active_det0 : *active_det1;
            if (WouldFailSpinPreGate(role, d1, d2, cam_dets, pcfg.spin_cfg)) {
                spin_pregate_fails.fetch_add(1, std::memory_order_relaxed);
            }
            SpinPredictionOutput sp_out{};
            if (!spin_ok) return sp_out;
            const RawFrame* f1 = work_bundle.GetCamFrame(role, d1.frame_index);
            const RawFrame* f2 = work_bundle.GetCamFrame(role, d2.frame_index);
            if (!f1 || !f2) return sp_out;

            ScopedOmpThreads omp_guard(pcfg.enable_parallel_cam_spin, spcfg.num_threads);
            SpinWallTimer::Guard wall_guard(spin_timer);
            std::vector<float> buf1, buf2;
            cv::Mat crop1, crop2;
            float rad1 = 0.0f, rad2 = 0.0f;
            if (!PrepareEqualSpinCrops(*f1, *f2, d1, d2, buf1, buf2, crop1, crop2, rad1, rad2)) {
                return sp_out;
            }
            const SpinZRangeDeg z_range = camera_spin_z_range(role, spin_hint);
            cv::Matx33d R_mid = cv::Matx33d::eye();
            const SpinPredictor::Result res = get_spin_predictor(role).PredictContinuous(
                crop1, rad1, crop2, rad2,
                cv::Vec3d(v1_deg[0], v1_deg[1], v1_deg[2]),
                cv::Vec3d(v2_deg[0], v2_deg[1], v2_deg[2]),
                &R_mid, z_range.z_min_deg, z_range.z_max_deg);

            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    sp_out.R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)] = R_mid(r, c);
            sp_out.ok = std::isfinite(res.match_score) && !res.z_used_fallback &&
                        IsValidProperRotationMatrix(sp_out.R_mid);
            sp_out.match_score = res.match_score;
            if (res.z_used_fallback && std::isfinite(res.match_score) && res.match_score > -1.0f &&
                IsValidProperRotationMatrix(sp_out.R_mid)) {
                sp_out.extra_peaks.push_back(WidePeakCandidate{sp_out.R_mid, res.match_score, false});
            }
            if (capture_verbose_spin) {
                const Vec3d eul = SpinMatrixToEulerDeg(sp_out.R_mid);
                const Vec3d rv = RodriguesLog(sp_out.R_mid);
                const double step_deg = std::sqrt(rv[0] * rv[0] + rv[1] * rv[1] + rv[2] * rv[2]) * (180.0 / 3.14159265358979323846);
                std::ostringstream vs;
                vs << std::fixed << std::setprecision(2)
                   << "  [STAGE1] " << (role == CameraRole::kCam0 ? "CAM0" : "CAM1")
                   << " f" << static_cast<unsigned>(d1.frame_index) << "->f" << static_cast<unsigned>(d2.frame_index)
                   << " ok=" << (sp_out.ok ? 1 : 0)
                   << " score=" << sp_out.match_score
                   << " margin=unmeasured"
                   << " euler=(" << eul[0] << "," << eul[1] << "," << eul[2] << ")deg"
                   << " step=" << step_deg << "deg"
                   << " z_range=[" << z_range.z_min_deg << "," << z_range.z_max_deg << "]"
                   << " z_fb=" << (res.z_used_fallback ? 1 : 0);
                std::lock_guard<std::mutex> lk(verbose_mu);
                verbose_spin_lines.push_back(vs.str());
            }
            return sp_out;
        };

        V2SpinExtraCallbacks spin_extra_cbs{};
        if (capture_verbose_spin) {
            spin_extra_cbs.trace_pair = [&](const char* stage, size_t pair, double dt_sec,
                                            std::optional<double> diff, bool conflict) {
                std::ostringstream vs;
                vs << std::fixed << std::setprecision(2)
                   << "  [" << stage << "] pair=" << pair << "->" << (pair + 1)
                   << " dt_us=" << dt_sec * 1e6;
                if (diff) {
                    vs << " stereo_diff_3d_rpm=" << *diff << " conflict=" << (conflict ? 1 : 0);
                } else {
                    vs << " conflict=not_compared";
                }
                verbose_spin_lines.push_back(vs.str());
            };
        }
        spin_extra_cbs.spin_uniqueness_fn = [&](CameraRole role,
                                                const BallDetection2D& d1,
                                                const BallDetection2D& d2,
                                                const Vec3d& v1_deg,
                                                const Vec3d& v2_deg,
                                                const Mat3d& cand_R_mid,
                                                float cand_score,
                                                const SpinShotHint& spin_hint) -> SpinUniquenessOutput {
            SpinUniquenessOutput u_out{};
            if (!spin_ok) return u_out;
            const RawFrame* f1 = work_bundle.GetCamFrame(role, d1.frame_index);
            const RawFrame* f2 = work_bundle.GetCamFrame(role, d2.frame_index);
            if (!f1 || !f2) return u_out;
            SpinWallTimer::Guard wall_guard(spin_timer);
            std::vector<float> buf1, buf2;
            cv::Mat crop1, crop2;
            float rad1 = 0.0f, rad2 = 0.0f;
            if (!PrepareEqualSpinCrops(*f1, *f2, d1, d2, buf1, buf2, crop1, crop2, rad1, rad2)) {
                return u_out;
            }
            cv::Matx33d cand_cv = cv::Matx33d::eye();
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    cand_cv(r, c) = cand_R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)];
            const SpinZRangeDeg z_range = camera_spin_z_range(role, spin_hint);
            float margin = 0.0f;
            int n_comp = 0;
            u_out.ok = get_spin_predictor(role).EvaluateContinuousWideUniqueness(
                crop1, rad1, crop2, rad2,
                cv::Vec3d(v1_deg[0], v1_deg[1], v1_deg[2]),
                cv::Vec3d(v2_deg[0], v2_deg[1], v2_deg[2]),
                cand_cv, cand_score, &margin, &n_comp, z_range.z_min_deg, z_range.z_max_deg);
            u_out.peak_margin = margin;
            u_out.distinct_competitors_evaluated = n_comp;
            if (capture_verbose_spin) {
                std::ostringstream vs;
                vs << "  [SOLO_UNIQUENESS] " << (role == CameraRole::kCam0 ? "CAM0" : "CAM1")
                   << " f" << static_cast<unsigned>(d1.frame_index) << "->f" << static_cast<unsigned>(d2.frame_index)
                   << " score=" << cand_score << " comp=" << n_comp << " margin="
                   << (u_out.ok && n_comp > 0 ? std::to_string(margin) : "unmeasured");
                verbose_spin_lines.push_back(vs.str());
            }
            return u_out;
        };
        spin_extra_cbs.spin_batch_score_fn = [&](CameraRole role,
                                                 const BallDetection2D& d1,
                                                 const BallDetection2D& d2,
                                                 const Vec3d& v1_deg,
                                                 const Vec3d& v2_deg,
                                                 const std::vector<Mat3d>& R_mid_cands) -> std::vector<float> {
            std::vector<float> scores(R_mid_cands.size(), -1.0f);
            if (!spin_ok || R_mid_cands.empty()) return scores;
            const RawFrame* f1 = work_bundle.GetCamFrame(role, d1.frame_index);
            const RawFrame* f2 = work_bundle.GetCamFrame(role, d2.frame_index);
            if (!f1 || !f2) return scores;
            SpinWallTimer::Guard wall_guard(spin_timer);
            std::vector<float> buf1, buf2;
            cv::Mat crop1, crop2;
            float rad1 = 0.0f, rad2 = 0.0f;
            if (!PrepareEqualSpinCrops(*f1, *f2, d1, d2, buf1, buf2, crop1, crop2, rad1, rad2)) {
                return scores;
            }
            std::vector<cv::Matx33d> cv_cands;
            cv_cands.reserve(R_mid_cands.size());
            for (const auto& rm : R_mid_cands) {
                cv::Matx33d m = cv::Matx33d::eye();
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        m(r, c) = rm[static_cast<size_t>(r)][static_cast<size_t>(c)];
                cv_cands.push_back(m);
            }
            scores = get_spin_predictor(role).ScoreRotationsAtMidpointBatch(
                crop1, rad1, crop2, rad2,
                cv::Vec3d(v1_deg[0], v1_deg[1], v1_deg[2]),
                cv::Vec3d(v2_deg[0], v2_deg[1], v2_deg[2]),
                cv_cands);
            return scores;
        };

        SameCameraSpinWidePredictFn spin_wide_cb;
        if (enable_c4_fallback) {
            spin_wide_cb = [&](CameraRole role,
                               const BallDetection2D& d1,
                               const BallDetection2D& d2,
                               const Vec3d& v1_deg,
                               const Vec3d& v2_deg,
                               const Mat3d* seed_R_mid,
                               const SpinShotHint& spin_hint) -> SpinPredictionOutput {
                SpinPredictionOutput sp_out{};
                if (!spin_ok) return sp_out;
                const RawFrame* f1 = work_bundle.GetCamFrame(role, d1.frame_index);
                const RawFrame* f2 = work_bundle.GetCamFrame(role, d2.frame_index);
                if (!f1 || !f2) return sp_out;
                ScopedOmpThreads omp_guard(pcfg.enable_parallel_cam_spin, spcfg.num_threads);
                SpinWallTimer::Guard wall_guard(spin_timer);
                std::vector<float> buf1, buf2;
                cv::Mat crop1, crop2;
                float rad1 = 0.0f, rad2 = 0.0f;
                if (!PrepareEqualSpinCrops(*f1, *f2, d1, d2, buf1, buf2, crop1, crop2, rad1, rad2)) {
                    return sp_out;
                }
                cv::Matx33d seed_cv = cv::Matx33d::eye();
                const cv::Matx33d* seed_ptr = nullptr;
                if (seed_R_mid != nullptr) {
                    for (int r = 0; r < 3; ++r)
                        for (int c = 0; c < 3; ++c)
                            seed_cv(r, c) = (*seed_R_mid)[static_cast<size_t>(r)][static_cast<size_t>(c)];
                    seed_ptr = &seed_cv;
                }
                const SpinZRangeDeg z_range = camera_spin_z_range(role, spin_hint);
                cv::Matx33d R_mid = cv::Matx33d::eye();
                float margin = 0.0f;
                const SpinPredictor::Result res = get_spin_predictor(role).PredictContinuousWideFallback(
                    crop1, rad1, crop2, rad2,
                    cv::Vec3d(v1_deg[0], v1_deg[1], v1_deg[2]),
                    cv::Vec3d(v2_deg[0], v2_deg[1], v2_deg[2]),
                    &R_mid, &margin, seed_ptr, z_range.z_min_deg, z_range.z_max_deg);
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        sp_out.R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)] = R_mid(r, c);
                sp_out.ok = std::isfinite(res.match_score) && !res.z_used_fallback &&
                            IsValidProperRotationMatrix(sp_out.R_mid);
                sp_out.match_score = res.match_score;
                sp_out.peak_margin = margin;
                sp_out.distinct_competitors_evaluated = res.distinct_competitors_evaluated;
                sp_out.used_extra_seed = res.used_extra_seed;
                sp_out.winner_from_extra_seed = res.winner_from_extra_seed;
                sp_out.extra_peaks.reserve(res.extra_peaks_mid.size());
                for (const auto& pk : res.extra_peaks_mid) {
                    Mat3d pm{};
                    for (int r = 0; r < 3; ++r)
                        for (int c = 0; c < 3; ++c)
                            pm[static_cast<size_t>(r)][static_cast<size_t>(c)] = pk.first(r, c);
                    sp_out.extra_peaks.push_back(WidePeakCandidate{pm, pk.second, false});
                }
                if (capture_verbose_spin) {
                    const Vec3d eul = SpinMatrixToEulerDeg(sp_out.R_mid);
                    const Vec3d rv = RodriguesLog(sp_out.R_mid);
                    const double step_deg = std::sqrt(rv[0] * rv[0] + rv[1] * rv[1] + rv[2] * rv[2]) * (180.0 / 3.14159265358979323846);
                    std::ostringstream vs;
                    vs << std::fixed << std::setprecision(2)
                       << "  [PASS2_C4] " << (role == CameraRole::kCam0 ? "CAM0" : "CAM1")
                       << " f" << static_cast<unsigned>(d1.frame_index) << "->f" << static_cast<unsigned>(d2.frame_index)
                       << " ok=" << (sp_out.ok ? 1 : 0)
                       << " score=" << sp_out.match_score
                       << " margin=" << sp_out.peak_margin
                       << " comp=" << sp_out.distinct_competitors_evaluated
                       << " euler=(" << eul[0] << "," << eul[1] << "," << eul[2] << ")deg"
                       << " step=" << step_deg << "deg"
                       << " z_range=[" << z_range.z_min_deg << "," << z_range.z_max_deg << "]"
                       << " seed=" << (seed_R_mid != nullptr ? 1 : 0)
                       << " win_seed=" << (sp_out.winner_from_extra_seed ? 1 : 0);
                    std::lock_guard<std::mutex> lk(verbose_mu);
                    verbose_spin_lines.push_back(vs.str());
                }
                return sp_out;
            };
        }

        const size_t n_sched_pulses = bundle.report ? bundle.report->scheduled_pulses.size() : 0u;
        // Pass SpinCNN callbacks ONLY when --spin-backend spincnn is active; in default
        // zero_ml mode (or --no-spin), ProcessJoinedShotBundle runs the built-in Zero-ML
        // relief_dft_aniso solver without ever loading SpinPredictor.
        SameCameraSpinPredictFn active_spin_cb = want_spincnn ? spin_cb : SameCameraSpinPredictFn{};
        SameCameraSpinWidePredictFn active_wide_cb = want_spincnn ? spin_wide_cb : SameCameraSpinWidePredictFn{};
        V2SpinExtraCallbacks active_extra_cbs = want_spincnn ? spin_extra_cbs : V2SpinExtraCallbacks{};

        // On st==2 hybrid classical shots, evaluate fallback eligibility right after Stage-2
        // and kinematics via skip_spin_if so normal shots run Stage-2 + spin ONCE while
        // uncertain/bounce trajectories skip spin BEFORE falling back to YOLO26.
        bool skipped_classical_spin = false;
        V2ShotPipelineConfig pass_pcfg = pcfg;
        if (detector_mode == "hybrid" && !run_yolo && strobe_frames.size() == 2u) {
            pass_pcfg.skip_spin_if = [&](const V2ProcessedShot& s) {
                const bool need_fb = ShouldAttemptPostPipelineYoloFallback(
                    s, strobe_frames.size(), n_sched_pulses);
                if (need_fb) skipped_classical_spin = true;
                return need_fb;
            };
        }

        auto tp0 = std::chrono::steady_clock::now();
        V2ProcessedShot shot = ProcessJoinedShotBundle(
            bundle, rig, det0, det1, pass_pcfg, active_spin_cb, {}, active_wide_cb, active_extra_cbs);
        double pipe_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp0).count();
        // Honest fallback latency accounting: accumulate Stage-2 refiner and Zero-ML spin ms
        // across ALL attempted detector passes (including early & unsuccessful fallbacks).
        double s2_ref_acc_ms = shot.refine_stage2_ms;
        double zspin_acc_ms = shot.spin_solve_ms;

        // Post-pipeline Hybrid safety net (aligned with v4_shot_session.cpp; hybrid mode only).
        if (detector_mode == "hybrid" && !run_yolo &&
            ShouldAttemptPostPipelineYoloFallback(shot, strobe_frames.size(), n_sched_pulses)) {
            if (iter == total_iters - 1) {
                std::cerr << "classical strobe_bg post-pipeline fallback triggered (admissible="
                          << (shot.admissible ? 1 : 0)
                          << " publish_eligible=" << (shot.publish_eligible ? 1 : 0)
                          << " matched_3d=" << shot.matched_stereo_points
                          << "); running YOLO26\n";
            }
            std::vector<BallDetection2D> yolo_det0, yolo_det1;
            run_yolo_on_strobe(yolo_det0, yolo_det1);
            const size_t verbose_before = verbose_spin_lines.size();
            if (capture_verbose_spin) {
                verbose_spin_lines.push_back("  [POST_PIPELINE_YOLO_FALLBACK]");
            }
            active_det0 = &yolo_det0;
            active_det1 = &yolo_det1;
            const auto tp_fb0 = std::chrono::steady_clock::now();
            V2ProcessedShot yolo_shot = ProcessJoinedShotBundle(
                bundle, rig, yolo_det0, yolo_det1, pcfg, active_spin_cb, {}, active_wide_cb, active_extra_cbs);
            pipe_ms += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tp_fb0).count();
            s2_ref_acc_ms += yolo_shot.refine_stage2_ms;
            zspin_acc_ms += yolo_shot.spin_solve_ms;
            if (ShouldPromoteYoloFallbackShot(shot, yolo_shot, strobe_frames.size(), n_sched_pulses)) {
                det0 = std::move(yolo_det0);
                det1 = std::move(yolo_det1);
                shot = std::move(yolo_shot);
                detector_used = "yolo_fallback";
            } else {
                if (skipped_classical_spin && shot.admissible) {
                    const auto tp_cs0 = std::chrono::steady_clock::now();
                    active_det0 = &det0;
                    active_det1 = &det1;
                    shot = ProcessJoinedShotBundle(
                        bundle, rig, det0, det1, pcfg, active_spin_cb, {}, active_wide_cb, active_extra_cbs);
                    pipe_ms += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - tp_cs0).count();
                    s2_ref_acc_ms += shot.refine_stage2_ms;
                    zspin_acc_ms += shot.spin_solve_ms;
                } else if (capture_verbose_spin) {
                    verbose_spin_lines.resize(verbose_before);
                }
            }
            active_det0 = &det0;
            active_det1 = &det1;
        }
        auto wall1 = std::chrono::steady_clock::now();

        if (iter >= warmup) {
            t_cvt_pre0.push_back(cp0); t_inf0.push_back(i0); t_post0.push_back(po0); t_ref0.push_back(r0);
            t_cvt_pre1.push_back(cp1); t_inf1.push_back(i1); t_post1.push_back(po1); t_ref1.push_back(r1);
            t_cls_bg.push_back(ctim.bg_unpack_ms);
            t_cls_prop.push_back(ctim.propose_ms);
            t_cls_ref.push_back(ctim.refine_ms);
            t_cls_stereo.push_back(ctim.stereo_filt_ms);
            t_pipe.push_back(pipe_ms);
            t_s2ref.push_back(s2_ref_acc_ms);
            t_ref_all.push_back(ctim.refine_ms + r0 + r1 + s2_ref_acc_ms);
            t_spin.push_back(spin_timer.total_ms + zspin_acc_ms);
            t_total.push_back(std::chrono::duration<double, std::milli>(wall1 - wall0).count());
        }
        last_spin_calls = spin_calls.load();
        last_spin_pregate_fails = spin_pregate_fails.load();
        last_classical_attempted = classical_eligible;
        last_detector_used = detector_used;
        last_det0 = std::move(det0);
        last_det1 = std::move(det1);
        last_shot = std::move(shot);
    }

    const auto s_pre0 = Summarize(t_cvt_pre0), s_inf0 = Summarize(t_inf0), s_post0 = Summarize(t_post0), s_ref0 = Summarize(t_ref0);
    const auto s_pre1 = Summarize(t_cvt_pre1), s_inf1 = Summarize(t_inf1), s_post1 = Summarize(t_post1), s_ref1 = Summarize(t_ref1);
    const auto s_cls_bg = Summarize(t_cls_bg), s_cls_prop = Summarize(t_cls_prop), s_cls_ref = Summarize(t_cls_ref), s_cls_st = Summarize(t_cls_stereo);
    const auto s_pipe = Summarize(t_pipe), s_s2ref = Summarize(t_s2ref), s_ref_all = Summarize(t_ref_all), s_spin = Summarize(t_spin), s_tot = Summarize(t_total);

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== PiTrac Board v4 Real-Model Offline Replay ===\n";
    std::cout << "event_key:       " << bundle.event_key << (tag.empty() ? "" : ("  tag=" + tag)) << "\n";
    std::cout << "rig:             " << rig_path.string() << "  sha256=" << actual_rig_sha.substr(0, 16) << "\n";
    std::cout << "yolo_bin_sha256: " << yolo_sha.substr(0, 16)
              << (classical_only || archived_yolo_sha.empty() ? "" : (" (archived=" + archived_yolo_sha.substr(0, std::min<size_t>(16, archived_yolo_sha.size())) +
                  (archived_yolo_sha == yolo_sha ? " MATCH" : " DIFF") + ")"))
              << "  spin_bin_sha256=" << (spin_sha.empty() ? std::string("none") : spin_sha.substr(0, 16))
              << ((!spin_sha.empty() && !archived_spin_sha.empty()) ? (" (archived=" + archived_spin_sha.substr(0, std::min<size_t>(16, archived_spin_sha.size())) +
                  (archived_spin_sha == spin_sha ? " MATCH" : " DIFF") + ")") : "") << "\n";
    std::cout << "input_source:    " << resolved.input_source
              << "  gain: " << shot_gain << "x  spin_backend=" << (enable_spin ? spin_backend : "disabled")
              << "  c4_fallback=" << (enable_c4_fallback ? 1 : 0)
              << "  bg_sub=" << (pcfg.enable_bg_subtraction ? 1 : 0)
              << "  frames=" << bundle.FrameCount()
              << " (bg=" << (bundle.BgFrameIndex() ? std::to_string(*bundle.BgFrameIndex()) : "none") << ")"
              << "  flight_dir=[" << pcfg.flight_dir_horiz_world[0] << "," << pcfg.flight_dir_horiz_world[1] << "]"
              << "  raw12_parity: " << raw12_parity_note
              << "  pulses: " << report.scheduled_pulses.size() << "\n";
    std::cout << "refiner_spin:    cam0=" << (source0.empty() ? "absent" : source0)
              << " cam1=" << (source1.empty() ? "absent" : source1)
              << "  detector=" << last_detector_used << " (mode=" << detector_mode << ")\n";
    if (!shot_meta.legacy_missing_fields.empty()) {
        std::cout << "legacy_missing: ";
        for (size_t i = 0; i < shot_meta.legacy_missing_fields.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << shot_meta.legacy_missing_fields[i];
        }
        std::cout << "\n";
    }
    for (const auto& note : resolved.override_notes) {
        std::cout << "override_note:   " << note << "\n";
    }
    size_t refined_cam0 = 0u;
    size_t refined_cam1 = 0u;
    for (const auto& d : last_det0) {
        if (d.refined) ++refined_cam0;
    }
    for (const auto& d : last_det1) {
        if (d.refined) ++refined_cam1;
    }
    const size_t refined_balls = refined_cam0 + refined_cam1;
    const size_t total_balls = last_det0.size() + last_det1.size();
    std::cout << "detections:      cam0=" << last_det0.size()
              << "  cam1=" << last_det1.size()
              << "  refined=" << refined_balls << "/" << total_balls
              << "  matched_3d=" << last_shot.matched_stereo_points << "\n";
    std::cout << "result:          admissible=" << (last_shot.admissible ? 1 : 0)
              << " publish_eligible=" << (last_shot.publish_eligible ? 1 : 0)
              << " trajectory_model=" << TrajectoryModelName(last_shot.trajectory_model)
              << " reason=" << last_shot.reason << "\n";
    std::cout << "velocity_ref:    " << last_shot.velocity_reference
              << "  first_slot=" << (last_shot.first_observed_pulse_slot ? std::to_string(*last_shot.first_observed_pulse_slot) : "null")
              << "  span_us=" << last_shot.observed_span_us << "\n";
    if (last_shot.validity.speed || last_shot.validity.vla || last_shot.validity.hla) {
        std::cout << FormatReplayKinematicsLine(last_shot) << "\n";
    }
    if (last_shot.validity.spin && last_shot.back_spin_rpm && last_shot.side_spin_rpm) {
        std::cout << "spin:            back=" << *last_shot.back_spin_rpm
                  << " RPM  side=" << *last_shot.side_spin_rpm
                  << " RPM  rifle=" << (last_shot.rifle_spin_rpm ? std::to_string(*last_shot.rifle_spin_rpm) : "null")
                  << " RPM  total=" << (last_shot.total_spin_rpm ? std::to_string(*last_shot.total_spin_rpm) : "UNAVAILABLE")
                  << " RPM  source=" << last_shot.spin_source << "\n";
    } else {
        std::cout << "spin:            UNAVAILABLE (spin_calls=" << last_spin_calls
                  << ", calls_failing_pregate=" << last_spin_pregate_fails
                  << ", source=" << last_shot.spin_source << ")\n";
    }
    for (const auto& reason : last_shot.spin_rejection_reasons) {
        std::cout << "spin_rejection:  " << reason << "\n";
    }
    if (verbose_spin) {
        std::cout << "\n--- Verbose Spin Diagnostics (last timed run includes trace overhead) ---\n";
        std::cout << "  spin_reason: source=" << (last_shot.spin_source.empty() ? "NONE" : last_shot.spin_source)
                  << " stereo_diff_3d_rpm="
                  << (last_shot.spin_stereo_diff_3d_rpm ? std::to_string(*last_shot.spin_stereo_diff_3d_rpm) : "none")
                  << " peer_seed=" << (last_shot.spin_used_peer_seed ? 1 : 0)
                  << " rejections=" << last_shot.spin_rejection_reasons.size() << "\n";
        for (const auto& line : verbose_spin_lines) {
            std::cout << line << "\n";
        }
    }

    std::cout << "\n--- Warmed Stage Timings (warmup=" << warmup << ", runs=" << runs << ", ms: median [min..max]) ---\n";
    auto pr_row = [](const char* name, const Stats& st) {
        std::cout << "  " << std::left << std::setw(22) << name << std::right
                  << std::setw(8) << st.med << " ms  [" << st.mn << " .. " << st.mx << "]\n";
    };
    if (last_classical_attempted || last_detector_used != "yolo") {
        std::cout << "  classical_propose and classical_refine are active wall times and may overlap\n";
        pr_row("classical_bg_unpack", s_cls_bg);
        pr_row("classical_propose",   s_cls_prop);
        pr_row("classical_refine",    s_cls_ref);
        pr_row("classical_stereo",    s_cls_st);
    }
    pr_row("cam0_cvt+letterbox", s_pre0);
    pr_row("cam0_yolo_inf",      s_inf0);
    pr_row("cam0_yolo_post",     s_post0);
    pr_row("cam0_refine",        s_ref0);
    pr_row("cam1_cvt+letterbox", s_pre1);
    pr_row("cam1_yolo_inf",      s_inf1);
    pr_row("cam1_yolo_post",     s_post1);
    pr_row("cam1_refine",        s_ref1);
    pr_row("pipeline_total",     s_pipe);
    pr_row("  of_which_s2_ref",  s_s2ref);
    pr_row("  of_which_spin",    s_spin);
    pr_row("refiner_s1_plus_s2", s_ref_all);
    pr_row("END_TO_END_TOTAL",   s_tot);
    std::cout << "  spin_calls=" << last_spin_calls
              << "  spin_calls_failing_pregate=" << last_spin_pregate_fails << "\n";

    int exit_code = 0;
    if (shot_meta.has_pipeline_result) {
        const V2ProcessedShot& live_exp = shot_meta.live_result;
        std::string diff_detail;
        const bool parity_ok = CompareReplayParity(last_shot, live_exp, &diff_detail);
        std::cout << "\nLIVE_PARITY: " << (parity_ok ? "EXACT_MATCH" : "DIFF") << "\n";
        if (!parity_ok) {
            std::cout << "  diff_fields: " << diff_detail
                      << " | expected: admissible=" << live_exp.admissible
                      << " matched_3d=" << live_exp.matched_stereo_points
                      << " reason=" << live_exp.reason << "\n";
            exit_code = 3;
        }
    }

    if (!dump_detections_json_path.empty()) {
        std::set<size_t> matched_det0_idxs;
        std::set<size_t> matched_det1_idxs;
        for (const auto& rp : last_shot.refined_points) {
            if (rp.cam0_det_idx >= 0) matched_det0_idxs.insert(static_cast<size_t>(rp.cam0_det_idx));
            if (rp.cam1_det_idx >= 0) matched_det1_idxs.insert(static_cast<size_t>(rp.cam1_det_idx));
        }

        auto lookup_raw12_path = [&](int cam, uint8_t fi) -> std::string {
            if (!shot_dir_arg.empty()) {
                for (const auto& fe : shot_meta.frames) {
                    if (fe.frame_index == fi) {
                        return (cam == 0) ? fe.cam0_raw12_file : fe.cam1_raw12_file;
                    }
                }
                if (fi == 0u) {
                    return (cam == 0) ? shot_meta.cam0_raw12_file : shot_meta.cam1_raw12_file;
                }
                return {};
            }
            if (resolved.input_source == "raw12" && fi == 0u) {
                // No shot_dir to resolve against; the two inputs may even share a basename.
                return (cam == 0) ? cam0_arg : cam1_arg;
            }
            return {};
        };

        const uint32_t dump_hold0_us = bundle.report ? bundle.report->hold0_us : 0u;
        const uint32_t dump_hold_rest_us = bundle.report ? bundle.report->hold_rest_us : 0u;
        const std::optional<uint8_t> dump_bg_idx = bundle.BgFrameIndex();
        const bool dump_used_classical = (last_detector_used == "classical_strobe_bg");
        // Classical proposals always consume the native RAW12 pair, even if
        // the loader selected verified grey8 or --no-bg-sub disabled the working copy.
        const bool dump_use_raw12 = dump_used_classical || resolved.input_source == "raw12";
        const bool detector_uses_bg = dump_bg_idx.has_value() && (dump_used_classical || pcfg.enable_bg_subtraction);

        std::ostringstream jos;
        jos.imbue(std::locale::classic());
        jos << std::setprecision(std::numeric_limits<double>::max_digits10);
        jos << "{\n";
        jos << "  \"shot_dir\": \"" << EscapeJsonString(shot_dir_arg) << "\",\n";
        jos << "  \"event_key\": \"" << EscapeJsonString(bundle.event_key) << "\",\n";
        jos << "  \"detector_mode\": \"" << EscapeJsonString(detector_mode) << "\",\n";
        jos << "  \"used_classical_primary\": " << (dump_used_classical ? "true" : "false") << ",\n";
        jos << "  \"yolo_invoked\": " << (last_yolo_invoked ? "true" : "false") << ",\n";
        jos << "  \"input_source\": \"" << EscapeJsonString(resolved.input_source) << "\",\n";
        jos << "  \"use_raw12\": " << (dump_use_raw12 ? "true" : "false") << ",\n";
        jos << "  \"bg_sub_enabled\": " << (pcfg.enable_bg_subtraction ? "true" : "false") << ",\n";
        jos << "  \"bg_frame_index\": ";
        if (dump_bg_idx.has_value()) {
            jos << static_cast<unsigned>(*dump_bg_idx);
        } else {
            jos << "null";
        }
        jos << ",\n";
        jos << "  \"hold0_us\": " << dump_hold0_us << ",\n";
        jos << "  \"hold_rest_us\": " << dump_hold_rest_us << ",\n";
        jos << "  \"frame_count\": " << bundle.FrameCount() << ",\n";
        jos << "  \"admissible\": " << (last_shot.admissible ? "true" : "false") << ",\n";
        jos << "  \"publish_eligible\": " << (last_shot.publish_eligible ? "true" : "false") << ",\n";
        jos << "  \"trajectory_model\": \"" << TrajectoryModelName(last_shot.trajectory_model) << "\",\n";
        jos << "  \"reason\": \"" << EscapeJsonString(last_shot.reason) << "\",\n";
        jos << "  \"matched_3d_count\": " << last_shot.matched_stereo_points << ",\n";
        jos << "  \"frames\": [\n";

        bool first_frame = true;
        for (uint8_t fi : strobe_frames) {
            const double bg_scale_raw = detector_uses_bg
                ? ComputeBgSubtractionScaleRaw(fi, dump_hold0_us, dump_hold_rest_us, 25.0)
                : 0.0;
            for (int cam = 0; cam < 2; ++cam) {
                const CameraRole role = (cam == 0) ? CameraRole::kCam0 : CameraRole::kCam1;
                const RawFrame* rf = bundle.GetCamFrame(role, fi);
                const uint32_t fw = rf ? rf->width : 0u;
                const uint32_t fh = rf ? rf->height : 0u;
                // A grey8 replay can succeed with stale raw12 filenames in meta.json.
                const std::string raw12_path = rf && HasValidRaw12(*rf) ? lookup_raw12_path(cam, fi) : std::string{};
                const auto& cam_dets = (cam == 0) ? last_det0 : last_det1;
                const auto& matched_idxs = (cam == 0) ? matched_det0_idxs : matched_det1_idxs;

                if (!first_frame) jos << ",\n";
                first_frame = false;
                jos << "    {\n";
                jos << "      \"cam\": " << cam << ",\n";
                jos << "      \"frame_index\": " << static_cast<unsigned>(fi) << ",\n";
                jos << "      \"width\": " << fw << ",\n";
                jos << "      \"height\": " << fh << ",\n";
                jos << "      \"raw12_path\": ";
                if (!raw12_path.empty()) {
                    jos << "\"" << EscapeJsonString(raw12_path) << "\"";
                } else {
                    jos << "null";
                }
                jos << ",\n";
                jos << "      \"bg_scale_raw\": ";
                WriteJsonNumberOrNull(jos, bg_scale_raw);
                jos << ",\n";
                jos << "      \"detections\": [";

                bool first_det = true;
                for (size_t di = 0; di < cam_dets.size(); ++di) {
                    const auto& d = cam_dets[di];
                    if (d.frame_index != fi) continue;
                    if (!first_det) jos << ",";
                    first_det = false;
                    const bool is_matched_3d = (matched_idxs.count(di) != 0u);
                    jos << "\n        {\n";
                    jos << "          \"cx_px\": "; WriteJsonNumberOrNull(jos, d.cx_px); jos << ",\n";
                    jos << "          \"cy_px\": "; WriteJsonNumberOrNull(jos, d.cy_px); jos << ",\n";
                    jos << "          \"radius_px\": "; WriteJsonNumberOrNull(jos, d.radius_px); jos << ",\n";
                    jos << "          \"confidence\": "; WriteJsonNumberOrNull(jos, static_cast<double>(d.confidence)); jos << ",\n";
                    jos << "          \"refined\": " << (d.refined ? "true" : "false") << ",\n";
                    jos << "          \"matched_3d\": " << (is_matched_3d ? "true" : "false") << ",\n";
                    jos << "          \"source\": \"" << EscapeJsonString(last_detector_used) << "\"\n";
                    jos << "        }";
                }
                if (!first_det) jos << "\n      ";
                jos << "]\n";
                jos << "    }";
            }
        }
        if (!first_frame) jos << "\n";
        jos << "  ]\n";
        jos << "}\n";

        const std::string payload = jos.str();
        if (!jos || !IsValidUtf8(payload)) {
            std::cerr << "ERROR: cannot encode --dump-detections-json as UTF-8\n";
            return 1;
        }
        // Do not truncate a capture, its calibration, or its metadata, even via an alias.
        const fs::path dest(dump_detections_json_path);
        const fs::path dir(shot_dir_arg);
        const auto aliases = [&](const fs::path& input) {
            std::error_code ec;
            return !input.empty() && fs::equivalent(dest, input, ec);
        };
        if (aliases(rig_path) || aliases(cam0_arg) || aliases(cam1_arg) ||
            (!dir.empty() && aliases(dir / "meta.json")) ||
            std::any_of(shot_meta.frames.begin(), shot_meta.frames.end(), [&](const auto& fe) {
                return aliases(dir / fe.cam0_raw12_file) || aliases(dir / fe.cam1_raw12_file) ||
                       aliases(dir / fe.cam0_grey8_file) || aliases(dir / fe.cam1_grey8_file);
            })) {
            std::cerr << "ERROR: --dump-detections-json would overwrite a replay input: " << dest << "\n";
            return 1;
        }
        std::ofstream jofs(dest, std::ios::binary | std::ios::trunc);
        if (!jofs.is_open()) {
            std::cerr << "ERROR: cannot open --dump-detections-json output file: "
                      << dump_detections_json_path << "\n";
            return 1;
        }
        jofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        jofs.close();  // Flush and check deferred write/close errors before returning parity.
        if (!jofs.good()) {
            std::cerr << "ERROR: failed writing --dump-detections-json output file: "
                      << dump_detections_json_path << "\n";
            return 1;
        }
    }

    return exit_code;
}
