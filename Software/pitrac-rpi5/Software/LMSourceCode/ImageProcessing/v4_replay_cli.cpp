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
#include "v4_dataset_archive.hpp"
#include "v4l2_mira220_backend.hpp"

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <opencv2/opencv.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace pt = boost::property_tree;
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

bool ParseMat3(const pt::ptree& node, Mat3d& out) {
    int r = 0;
    for (const auto& row_kv : node) {
        if (r >= 3) return false;
        int c = 0;
        for (const auto& col_kv : row_kv.second) {
            if (c >= 3) return false;
            out[static_cast<size_t>(r)][static_cast<size_t>(c)] = col_kv.second.get_value<double>();
            ++c;
        }
        if (c != 3) return false;
        ++r;
    }
    return r == 3;
}

bool ParseVec3(const pt::ptree& node, Vec3d& out) {
    int i = 0;
    for (const auto& kv : node) {
        if (i >= 3) return false;
        out[static_cast<size_t>(i)] = kv.second.get_value<double>();
        ++i;
    }
    return i == 3;
}

bool ParseIntrinsics(const pt::ptree& node, CameraIntrinsics& cam) {
    cam.validated = node.get<bool>("validated", false);
    auto sz = node.get_child_optional("image_size");
    if (sz) {
        std::vector<int> dims;
        for (const auto& kv : *sz) dims.push_back(kv.second.get_value<int>());
        if (dims.size() == 2) {
            cam.width = dims[0];
            cam.height = dims[1];
        }
    }
    Mat3d K{};
    auto k_node = node.get_child_optional("camera_matrix");
    if (!k_node || !ParseMat3(*k_node, K)) return false;
    cam.fx = K[0][0];
    cam.fy = K[1][1];
    cam.cx = K[0][2];
    cam.cy = K[1][2];

    auto d_node = node.get_child_optional("dist_coeffs");
    if (d_node) {
        size_t i = 0;
        for (const auto& kv : *d_node) {
            if (i < cam.dist.size()) cam.dist[i] = kv.second.get_value<double>();
            ++i;
        }
    }
    return cam.fx > 0.0 && cam.fy > 0.0;
}

bool LoadRigSnapshotFile(
    const fs::path& rig_path,
    const std::string& expected_sha256,
    StereoRigCalibration& rig_out,
    std::string& actual_sha256_out,
    std::string& err_out) {
    bool ok = false;
    const std::string raw = ReadFileBytes(rig_path, ok);
    if (!ok) {
        err_out = "Failed reading rig snapshot: " + rig_path.string();
        return false;
    }
    actual_sha256_out = ComputeSha256Hex(raw.data(), raw.size());
    if (!expected_sha256.empty() && actual_sha256_out != expected_sha256) {
        err_out = "Rig SHA-256 mismatch for " + rig_path.string() +
                  " (expected " + expected_sha256 + ", got " + actual_sha256_out + ")";
        return false;
    }
    try {
        std::istringstream iss(raw);
        pt::ptree root;
        pt::read_json(iss, root);

        rig_out.world_registered = root.get<bool>("world_registered", false);
        auto c0_intr = root.get_child_optional("cam0.intrinsics");
        auto c1_intr = root.get_child_optional("cam1.intrinsics");
        if (!c0_intr || !c1_intr ||
            !ParseIntrinsics(*c0_intr, rig_out.cam0) ||
            !ParseIntrinsics(*c1_intr, rig_out.cam1)) {
            err_out = "Failed parsing cam0/cam1 intrinsics from rig snapshot";
            return false;
        }
        auto st = root.get_child_optional("stereo");
        if (!st ||
            !ParseMat3(st->get_child("R_10"), rig_out.R_10) ||
            !ParseVec3(st->get_child("t_10"), rig_out.t_10) ||
            !ParseMat3(st->get_child("R_world_from_cam0"), rig_out.R_world_from_cam0) ||
            !ParseVec3(st->get_child("t_world_cam0"), rig_out.t_world_cam0)) {
            err_out = "Failed parsing stereo/world transforms from rig snapshot";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        err_out = std::string("Failed parsing rig JSON: ") + e.what();
        return false;
    }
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
        p.current_verified = (p.t_start_us + p.width_us <= 30000.0);
        out.push_back(p);
    }
    return out;
}

bool PrepareEqualSpinCrops(
    const RawFrame& frame,
    const BallDetection2D& d1,
    const BallDetection2D& d2,
    std::vector<uint8_t>& buf1,
    std::vector<uint8_t>& buf2,
    cv::Mat& crop1,
    cv::Mat& crop2,
    float& rad1,
    float& rad2) {
    int side1 = 0, side2 = 0;
    if (!ExtractSquareBallCrop(frame, d1.cx_px, d1.cy_px, d1.radius_px, side1, rad1, buf1) ||
        !ExtractSquareBallCrop(frame, d2.cx_px, d2.cy_px, d2.radius_px, side2, rad2, buf2)) {
        return false;
    }
    crop1 = cv::Mat(side1, side1, CV_8UC1, buf1.data());
    crop2 = cv::Mat(side2, side2, CV_8UC1, buf2.data());
    if (side1 != side2) {
        const int target_side = std::max(side1, side2);
        if (side1 != target_side) {
            rad1 *= static_cast<float>(target_side) / static_cast<float>(side1);
            cv::resize(crop1, crop1, cv::Size(target_side, target_side), 0, 0, cv::INTER_LINEAR);
        }
        if (side2 != target_side) {
            rad2 *= static_cast<float>(target_side) / static_cast<float>(side2);
            cv::resize(crop2, crop2, cv::Size(target_side, target_side), 0, 0, cv::INTER_LINEAR);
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
    for (const auto& other : all_cam_dets) {
        if (&other == &d1 || &other == &d2) continue;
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

struct LiveExpectedResult {
    bool present = false;
    bool admissible = false;
    bool publish_eligible = false;
    size_t matched_stereo_points = 0;
    std::optional<double> speed_mps;
    std::optional<double> vla_deg;
    std::optional<double> hla_deg;
    std::optional<int> back_spin_rpm;
    std::optional<int> side_spin_rpm;
    std::string reason;
};

std::optional<double> OptDouble(const pt::ptree& node, const std::string& key) {
    auto v = node.get_optional<std::string>(key);
    if (!v || v->empty() || *v == "null") return std::nullopt;
    try { return std::stod(*v); } catch (...) { return std::nullopt; }
}

std::optional<int> OptInt(const pt::ptree& node, const std::string& key) {
    auto v = node.get_optional<std::string>(key);
    if (!v || v->empty() || *v == "null") return std::nullopt;
    try { return std::stoi(*v); } catch (...) { return std::nullopt; }
}

void PrintUsage(const char* argv0) {
    std::cerr << "Usage:\n"
              << "  " << argv0 << " <shot_dir> [--runs 5] [--warmup 2] [--use-raw12]\n"
              << "  " << argv0 << " --cam0 <img0> --cam1 <img1> --rig <rig.json> [--pulses \"t0:w0,t1:w1,...\"] [--runs 5] [--warmup 2]\n"
              << "Options:\n"
              << "  --yolo-dir DIR    (default /etc/pitrac/models/yolo26-ball-detector)\n"
              << "  --spin-dir DIR    (default /etc/pitrac/models/spin-predictor)\n"
              << "  --rig PATH        (override rig.json path)\n"
              << "  --use-raw12       (unpack cam0/1.raw12 instead of reading cam0/1_grey8.pgm)\n"
              << "  --c4-fallback     (opt-in C4 Pass-2 stereo-corroborated wide spin fallback)\n"
              << "  --runs N          (timed iterations after warmup, default 5)\n"
              << "  --warmup W        (untimed warmup iterations, default 2)\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string shot_dir_arg;
    std::string cam0_arg, cam1_arg, rig_arg, pulses_arg;
    std::string yolo_dir = "/etc/pitrac/models/yolo26-ball-detector";
    std::string spin_dir = "/etc/pitrac/models/spin-predictor";
    bool use_raw12 = false;
    bool enable_c4_fallback = false;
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
        } else if (a == "--c4-fallback") {
            enable_c4_fallback = true;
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
    uint32_t shot_gain = 1;
    fs::path rig_path;
    LiveExpectedResult live_exp{};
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
        pt::ptree meta;
        try {
            std::istringstream iss(meta_raw);
            pt::read_json(iss, meta);
        } catch (const std::exception& e) {
            std::cerr << "ERROR: invalid meta.json: " << e.what() << "\n";
            return 1;
        }

        bundle.event_key = meta.get<std::string>("event_key", sdir.filename().string());
        tag = meta.get<std::string>("tag", "");
        shot_gain = meta.get<uint32_t>("shot_analogue_gain", 1u);
        expected_rig_sha = meta.get<std::string>("rig_sha256", "");
        if (expected_rig_sha == "null") expected_rig_sha.clear();

        if (!rig_arg.empty()) {
            rig_path = fs::path(rig_arg);
        } else {
            const std::string rel = meta.get<std::string>("rig_file", "../rig.json");
            rig_path = (sdir / rel).lexically_normal();
        }
        if (!LoadRigSnapshotFile(rig_path, expected_rig_sha, rig, actual_rig_sha, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }

        auto load_cam = [&](const char* key, CameraRole role, std::optional<RawFrame>& dst, std::string& parity_out) -> bool {
            auto fnode = meta.get_child_optional(std::string("frames.") + key);
            if (!fnode || !fnode->get<bool>("present", false)) return true;
            const uint32_t w = fnode->get<uint32_t>("width", 1600u);
            const uint32_t h = fnode->get<uint32_t>("height", 1400u);
            const uint32_t dgain = fnode->get<uint32_t>("digital_gain", shot_gain);
            const auto ped_opt = OptInt(*fnode, "pedestal12");
            const std::string gfile = fnode->get<std::string>("grey8_file", "");
            const std::string rfile = fnode->get<std::string>("raw12_file", "");

            RawFrame grey_f{}, raw_f{};
            bool has_grey = (!gfile.empty() && gfile != "null" && fs::exists(sdir / gfile));
            bool has_raw = (!rfile.empty() && rfile != "null" && fs::exists(sdir / rfile));
            if (has_grey && !LoadGreyImageToRawFrame(sdir / gfile, role, grey_f, err)) return false;
            if (has_raw && !LoadRaw12ToRawFrame(sdir / rfile, role, w, h, dgain, raw_f, err)) return false;

            if (has_grey && has_raw) {
                const bool ped_ok = !ped_opt.has_value() || (raw_f.pedestal12 == *ped_opt);
                const bool px_ok = (raw_f.data == grey_f.data);
                parity_out = (ped_ok && px_ok) ? "BIT_EXACT" : "MISMATCH";
                if (!ped_ok || !px_ok) {
                    err = std::string(key) + " .raw12 -> _grey8.pgm parity mismatch!";
                    return false;
                }
            }
            if (use_raw12 && has_raw) {
                dst = std::move(raw_f);
            } else if (has_grey) {
                dst = std::move(grey_f);
            } else if (has_raw) {
                dst = std::move(raw_f);
            }
            return true;
        };

        std::string p0 = "N/A", p1 = "N/A";
        if (!load_cam("cam0", CameraRole::kCam0, bundle.cam0_frame, p0) ||
            !load_cam("cam1", CameraRole::kCam1, bundle.cam1_frame, p1)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        raw12_parity_note = "cam0=" + p0 + " cam1=" + p1;

        if (auto jn = meta.get_child_optional("join")) {
            bundle.generation = jn->get<uint32_t>("generation", 1u);
            bundle.publish_eligible = jn->get<bool>("publish_eligible", false);
            const std::string sm = jn->get<std::string>("strobe_mode", "LIVE");
            bundle.strobe_mode = (sm == "LIVE") ? StrobeMode::kLive : StrobeMode::kDry;
            const std::string tk = jn->get<std::string>("trigger_kind", "DETECTED");
            bundle.trigger_kind = (tk == "DETECTED") ? TriggerKind::kDetected
                                                     : (tk == "DARK" ? TriggerKind::kDark : TriggerKind::kTest);
        }

        if (auto rn = meta.get_child_optional("report")) {
            report.mcu_session = rn->get<uint32_t>("mcu_session", 0u);
            report.shot_seq = rn->get<uint32_t>("shot_seq", 0u);
            report.host_generation = rn->get<uint32_t>("host_generation", bundle.generation);
            report.trigger_kind = bundle.trigger_kind;
            report.strobe_mode = bundle.strobe_mode;
            report.v_beam_mps = OptDouble(*rn, "v_beam_mps");
            if (auto sp = rn->get_child_optional("scheduled_pulses")) {
                for (const auto& kv : *sp) {
                    ScheduledPulse p{};
                    p.slot_index = static_cast<uint8_t>(kv.second.get<unsigned int>("slot_index", 0u));
                    p.t_start_us = kv.second.get<double>("t_start_us", 0.0);
                    p.width_us = kv.second.get<double>("width_us", 0.0);
                    p.current_verified = kv.second.get<bool>("current_verified", false);
                    report.scheduled_pulses.push_back(p);
                }
            }
        }
        if (!pulses_arg.empty()) {
            report.scheduled_pulses = ParsePulsesArg(pulses_arg);
        }
        bundle.report = report;

        if (auto pr = meta.get_child_optional("pipeline_result")) {
            live_exp.present = true;
            live_exp.admissible = pr->get<bool>("admissible", false);
            live_exp.publish_eligible = pr->get<bool>("publish_eligible", false);
            live_exp.matched_stereo_points = pr->get<size_t>("matched_stereo_points", 0u);
            live_exp.speed_mps = OptDouble(*pr, "speed_mps");
            live_exp.vla_deg = OptDouble(*pr, "vla_deg");
            live_exp.hla_deg = OptDouble(*pr, "hla_deg");
            live_exp.back_spin_rpm = OptInt(*pr, "back_spin_rpm");
            live_exp.side_spin_rpm = OptInt(*pr, "side_spin_rpm");
            live_exp.reason = pr->get<std::string>("reason", "");
        }
    } else {
        bundle.event_key = fs::path(cam0_arg).stem().string();
        rig_path = fs::path(rig_arg);
        if (!LoadRigSnapshotFile(rig_path, "", rig, actual_rig_sha, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        RawFrame f0{}, f1{};
        if (!LoadGreyImageToRawFrame(cam0_arg, CameraRole::kCam0, f0, err) ||
            !LoadGreyImageToRawFrame(cam1_arg, CameraRole::kCam1, f1, err)) {
            std::cerr << "ERROR: " << err << "\n";
            return 1;
        }
        bundle.cam0_frame = std::move(f0);
        bundle.cam1_frame = std::move(f1);
        if (!pulses_arg.empty()) {
            report.scheduled_pulses = ParsePulsesArg(pulses_arg);
        }
        bundle.report = report;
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
    if (!detector.Initialize()) {
        std::cerr << "ERROR: failed initializing YOLO26 NCNNDetector from " << yolo_dir << "\n";
        return 1;
    }

    SpinPredictor::Config spcfg{};
    spcfg.param_path = spin_dir + "/best.ncnn.param";
    spcfg.bin_path = spin_dir + "/best.ncnn.bin";
    SpinPredictor spin_predictor(spcfg);
    const bool spin_ok = spin_predictor.Initialize();

    const std::string yolo_sha = FileSha256OrMissing(dcfg.bin_path);
    const std::string spin_sha = FileSha256OrMissing(spcfg.bin_path);

    V2ShotPipelineConfig pcfg{};
    std::vector<double> t_cvt_pre0, t_inf0, t_post0, t_ref0;
    std::vector<double> t_cvt_pre1, t_inf1, t_post1, t_ref1;
    std::vector<double> t_pipe, t_spin, t_total;
    int last_spin_calls = 0;
    int last_spin_pregate_fails = 0;
    std::vector<BallDetection2D> last_det0, last_det1;
    V2ProcessedShot last_shot{};

    auto run_detect_and_refine = [&](const RawFrame& frame,
                                     double& cvt_pre_ms,
                                     double& inf_ms,
                                     double& post_ms,
                                     double& ref_ms) {
        std::vector<BallDetection2D> out;
        cv::Mat gray(static_cast<int>(frame.height), static_cast<int>(frame.width), CV_8UC1,
                     const_cast<uint8_t*>(frame.data.data()), static_cast<size_t>(frame.bytes_per_line));
        NCNNDetector::PerformanceMetrics pm{};
        const auto raw_boxes = detector.DetectGray(gray, &pm);
        cvt_pre_ms = pm.preprocessing_ms;
        inf_ms = pm.inference_ms;
        post_ms = pm.postprocessing_ms;

        auto tr0 = std::chrono::steady_clock::now();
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
        out.reserve(raw_dets.size());
        for (const auto& b : raw_dets) {
            const RefinedBallCircle refined = RefineBallCircleSubpixel(frame, b, {}, &raw_dets);
            out.push_back(refined.detection);
        }
        auto tr1 = std::chrono::steady_clock::now();
        ref_ms = std::chrono::duration<double, std::milli>(tr1 - tr0).count();
        return out;
    };

    const int total_iters = warmup + runs;
    for (int iter = 0; iter < total_iters; ++iter) {
        double cp0 = 0, i0 = 0, po0 = 0, r0 = 0;
        double cp1 = 0, i1 = 0, po1 = 0, r1 = 0;
        double spin_acc_ms = 0.0;
        int spin_calls = 0;
        int spin_pregate_fails = 0;

        auto wall0 = std::chrono::steady_clock::now();
        std::vector<BallDetection2D> det0, det1;
        if (bundle.cam0_frame.has_value() && bundle.cam0_frame->valid) {
            det0 = run_detect_and_refine(*bundle.cam0_frame, cp0, i0, po0, r0);
        }
        if (bundle.cam1_frame.has_value() && bundle.cam1_frame->valid) {
            det1 = run_detect_and_refine(*bundle.cam1_frame, cp1, i1, po1, r1);
        }

        SameCameraSpinPredictFn spin_cb = [&](CameraRole role,
                                              const BallDetection2D& d1,
                                              const BallDetection2D& d2,
                                              const Vec3d& v1_deg,
                                              const Vec3d& v2_deg) -> SpinPredictionOutput {
            ++spin_calls;
            const auto& cam_dets = (role == CameraRole::kCam0) ? det0 : det1;
            if (WouldFailSpinPreGate(role, d1, d2, cam_dets, pcfg.spin_cfg)) {
                ++spin_pregate_fails;
            }
            SpinPredictionOutput sp_out{};
            if (!spin_ok) return sp_out;
            const auto& opt_f = (role == CameraRole::kCam0) ? bundle.cam0_frame : bundle.cam1_frame;
            if (!opt_f.has_value() || !opt_f->valid) return sp_out;

            auto ts0 = std::chrono::steady_clock::now();
            std::vector<uint8_t> buf1, buf2;
            cv::Mat crop1, crop2;
            float rad1 = 0.0f, rad2 = 0.0f;
            if (!PrepareEqualSpinCrops(*opt_f, d1, d2, buf1, buf2, crop1, crop2, rad1, rad2)) {
                return sp_out;
            }
            cv::Matx33d R_mid = cv::Matx33d::eye();
            const SpinPredictor::Result res = spin_predictor.PredictContinuous(
                crop1, rad1, crop2, rad2,
                cv::Vec3d(v1_deg[0], v1_deg[1], v1_deg[2]),
                cv::Vec3d(v2_deg[0], v2_deg[1], v2_deg[2]),
                &R_mid);
            auto ts1 = std::chrono::steady_clock::now();
            spin_acc_ms += std::chrono::duration<double, std::milli>(ts1 - ts0).count();

            sp_out.ok = std::isfinite(res.match_score) && !res.z_used_fallback;
            sp_out.match_score = res.match_score;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    sp_out.R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)] = R_mid(r, c);
            return sp_out;
        };

        SameCameraSpinWidePredictFn spin_wide_cb;
        if (enable_c4_fallback) {
            spin_wide_cb = [&](CameraRole role,
                               const BallDetection2D& d1,
                               const BallDetection2D& d2,
                               const Vec3d& v1_deg,
                               const Vec3d& v2_deg,
                               const Mat3d* seed_R_mid) -> SpinPredictionOutput {
                SpinPredictionOutput sp_out{};
                if (!spin_ok) return sp_out;
                const auto& opt_f = (role == CameraRole::kCam0) ? bundle.cam0_frame : bundle.cam1_frame;
                if (!opt_f.has_value() || !opt_f->valid) return sp_out;
                auto ts0 = std::chrono::steady_clock::now();
                std::vector<uint8_t> buf1, buf2;
                cv::Mat crop1, crop2;
                float rad1 = 0.0f, rad2 = 0.0f;
                if (!PrepareEqualSpinCrops(*opt_f, d1, d2, buf1, buf2, crop1, crop2, rad1, rad2)) {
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
                cv::Matx33d R_mid = cv::Matx33d::eye();
                float margin = 0.0f;
                const SpinPredictor::Result res = spin_predictor.PredictContinuousWideFallback(
                    crop1, rad1, crop2, rad2,
                    cv::Vec3d(v1_deg[0], v1_deg[1], v1_deg[2]),
                    cv::Vec3d(v2_deg[0], v2_deg[1], v2_deg[2]),
                    &R_mid, &margin, seed_ptr);
                auto ts1 = std::chrono::steady_clock::now();
                spin_acc_ms += std::chrono::duration<double, std::milli>(ts1 - ts0).count();
                sp_out.ok = std::isfinite(res.match_score) && !res.z_used_fallback;
                sp_out.match_score = res.match_score;
                sp_out.peak_margin = margin;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c)
                        sp_out.R_mid[static_cast<size_t>(r)][static_cast<size_t>(c)] = R_mid(r, c);
                return sp_out;
            };
        }

        auto tp0 = std::chrono::steady_clock::now();
        V2ProcessedShot shot = ProcessJoinedShotBundle(bundle, rig, det0, det1, pcfg, spin_cb, {}, spin_wide_cb);
        auto wall1 = std::chrono::steady_clock::now();

        if (iter >= warmup) {
            t_cvt_pre0.push_back(cp0); t_inf0.push_back(i0); t_post0.push_back(po0); t_ref0.push_back(r0);
            t_cvt_pre1.push_back(cp1); t_inf1.push_back(i1); t_post1.push_back(po1); t_ref1.push_back(r1);
            t_pipe.push_back(std::chrono::duration<double, std::milli>(wall1 - tp0).count());
            t_spin.push_back(spin_acc_ms);
            t_total.push_back(std::chrono::duration<double, std::milli>(wall1 - wall0).count());
        }
        last_spin_calls = spin_calls;
        last_spin_pregate_fails = spin_pregate_fails;
        last_det0 = std::move(det0);
        last_det1 = std::move(det1);
        last_shot = std::move(shot);
    }

    const auto s_pre0 = Summarize(t_cvt_pre0), s_inf0 = Summarize(t_inf0), s_post0 = Summarize(t_post0), s_ref0 = Summarize(t_ref0);
    const auto s_pre1 = Summarize(t_cvt_pre1), s_inf1 = Summarize(t_inf1), s_post1 = Summarize(t_post1), s_ref1 = Summarize(t_ref1);
    const auto s_pipe = Summarize(t_pipe), s_spin = Summarize(t_spin), s_tot = Summarize(t_total);

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== PiTrac Board v4 Real-Model Offline Replay ===\n";
    std::cout << "event_key:       " << bundle.event_key << (tag.empty() ? "" : ("  tag=" + tag)) << "\n";
    std::cout << "rig:             " << rig_path.string() << "  sha256=" << actual_rig_sha.substr(0, 16) << "\n";
    std::cout << "yolo_bin_sha256: " << yolo_sha.substr(0, 16) << "  spin_bin_sha256=" << spin_sha.substr(0, 16) << "\n";
    std::cout << "gain:            " << shot_gain << "x  raw12_parity: " << raw12_parity_note
              << "  pulses: " << report.scheduled_pulses.size() << "\n";
    std::cout << "detections:      cam0=" << last_det0.size() << "  cam1=" << last_det1.size()
              << "  matched_3d=" << last_shot.matched_stereo_points << "\n";
    std::cout << "result:          admissible=" << (last_shot.admissible ? 1 : 0)
              << " publish_eligible=" << (last_shot.publish_eligible ? 1 : 0)
              << " reason=" << last_shot.reason << "\n";
    if (last_shot.validity.speed && last_shot.speed_mps) {
        std::cout << "kinematics:      speed=" << (*last_shot.speed_mps * 2.23693629) << " mph ("
                  << *last_shot.speed_mps << " m/s)"
                  << "  VLA=" << (last_shot.vla_deg ? *last_shot.vla_deg : 0.0) << " deg"
                  << "  HLA=" << (last_shot.hla_deg ? *last_shot.hla_deg : 0.0) << " deg\n";
    }
    if (last_shot.validity.spin && last_shot.back_spin_rpm && last_shot.side_spin_rpm) {
        std::cout << "spin:            back=" << *last_shot.back_spin_rpm
                  << " RPM  side=" << *last_shot.side_spin_rpm
                  << " RPM  total=" << (last_shot.total_spin_rpm ? *last_shot.total_spin_rpm : 0.0) << " RPM\n";
    } else {
        std::cout << "spin:            UNAVAILABLE (spin_calls=" << last_spin_calls
                  << ", calls_failing_pregate=" << last_spin_pregate_fails << ")\n";
    }

    std::cout << "\n--- Warmed Stage Timings (warmup=" << warmup << ", runs=" << runs << ", ms: median [min..max]) ---\n";
    auto pr_row = [](const char* name, const Stats& st) {
        std::cout << "  " << std::left << std::setw(22) << name << std::right
                  << std::setw(8) << st.med << " ms  [" << st.mn << " .. " << st.mx << "]\n";
    };
    pr_row("cam0_cvt+letterbox", s_pre0);
    pr_row("cam0_yolo_inf",      s_inf0);
    pr_row("cam0_yolo_post",     s_post0);
    pr_row("cam0_refine",        s_ref0);
    pr_row("cam1_cvt+letterbox", s_pre1);
    pr_row("cam1_yolo_inf",      s_inf1);
    pr_row("cam1_yolo_post",     s_post1);
    pr_row("cam1_refine",        s_ref1);
    pr_row("pipeline_total",     s_pipe);
    pr_row("  of_which_spin",    s_spin);
    pr_row("END_TO_END_TOTAL",   s_tot);
    std::cout << "  spin_calls=" << last_spin_calls
              << "  spin_calls_failing_pregate=" << last_spin_pregate_fails << "\n";

    if (live_exp.present) {
        auto opt_close = [](const std::optional<double>& a, const std::optional<double>& b, double tol) {
            if (a.has_value() != b.has_value()) return false;
            return !a.has_value() || std::abs(*a - *b) <= tol;
        };
        const bool parity_ok =
            (last_shot.admissible == live_exp.admissible) &&
            (last_shot.publish_eligible == live_exp.publish_eligible) &&
            (last_shot.matched_stereo_points == live_exp.matched_stereo_points) &&
            opt_close(last_shot.speed_mps, live_exp.speed_mps, 1e-2) &&
            opt_close(last_shot.vla_deg, live_exp.vla_deg, 1e-2) &&
            opt_close(last_shot.hla_deg, live_exp.hla_deg, 1e-2) &&
            (last_shot.back_spin_rpm == live_exp.back_spin_rpm) &&
            (last_shot.side_spin_rpm == live_exp.side_spin_rpm);
        std::cout << "\nLIVE_PARITY: " << (parity_ok ? "EXACT_MATCH" : "DIFF") << "\n";
        if (!parity_ok) {
            std::cout << "  expected: admissible=" << live_exp.admissible
                      << " matched_3d=" << live_exp.matched_stereo_points
                      << " reason=" << live_exp.reason << "\n";
            return 3;
        }
    }
    return 0;
}
