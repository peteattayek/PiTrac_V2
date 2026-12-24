/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v2_shot_pipeline.hpp"
#include "v4_ball_refiner.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <exception>
#include <thread>
#ifdef _OPENMP
#include <omp.h>
#endif
#if defined(PITRAC_HAVE_OPENCV)
#include <opencv2/core.hpp>
#include "v4_zero_ml_spin_solver.hpp"
#endif

namespace golf_sim::v4 {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Use the same per-pass decision for convergence, midpoint damping and retry.
// The initial 1.2 px tolerance must not swallow a 1.0..1.2 px second update.
constexpr bool LargeConeStep(int pass, double shift_px, double abs_depth_delta_m) {
    return shift_px > (pass == 0 ? 1.2 : 1.0) || abs_depth_delta_m > 0.0005;
}
static_assert(!LargeConeStep(0, 1.1, 0.0) && LargeConeStep(1, 1.1, 0.0));
static_assert(!LargeConeStep(1, 1.0, 0.0005) && LargeConeStep(1, 0.0, 0.000501));

std::string JsonEscapeStr(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

const char* TriggerKindToStr(TriggerKind k) {
    switch (k) {
        case TriggerKind::kDetected: return "DETECTED";
        case TriggerKind::kTest:     return "TEST";
        case TriggerKind::kDark:     return "DARK";
    }
    return "TEST";
}

const char* StrobeModeToStr(StrobeMode m) {
    return (m == StrobeMode::kLive) ? "LIVE" : "DRY";
}

const char* ReconModeToStr(ReconstructionMode m) {
    return (m == ReconstructionMode::kStereo) ? "STEREO" : "MONO_ESTIMATE";
}

const char* TrajectoryModelToStr(TrajectoryModel m) {
    switch (m) {
        case TrajectoryModel::kAirborneBallistic:     return "AIRBORNE_BALLISTIC";
        case TrajectoryModel::kMatRolling:            return "MAT_ROLLING";
        case TrajectoryModel::kBounceOrImpulse:       return "BOUNCE_OR_IMPULSE";
        case TrajectoryModel::kAmbiguousRollVsFlight: return "AMBIGUOUS_ROLL_VS_FLIGHT";
    }
    return "AIRBORNE_BALLISTIC";
}

bool CheckPhysicalBallRadiusRatio(
    const BallDetection2D& det,
    const CameraIntrinsics& cam,
    const Vec3d& pos_cam_m,
    const V2ShotPipelineConfig& cfg) {
    if (!cfg.enable_physical_radius_gate || det.radius_px <= 0.0 || cam.fx <= 0.0) {
        return true;
    }
    if (!std::isfinite(pos_cam_m[2]) || pos_cam_m[2] <= 0.05) {
        return false;
    }
    constexpr double kGolfBallRadiusM = 0.021335;
    const double r_exp = cam.fx * kGolfBallRadiusM / pos_cam_m[2];
    if (!std::isfinite(r_exp) || r_exp <= 1e-3) return false;
    const double ratio = det.radius_px / r_exp;
    return std::isfinite(ratio) && ratio >= cfg.min_physical_radius_ratio && ratio <= cfg.max_physical_radius_ratio;
}

Vec2d ToNativeUv(const BallDetection2D& d, const CameraIntrinsics& intr) {
    Vec2d uv = {d.cx_px, d.cy_px};
    if (d.display_rotated_180) {
        uv = DisplayRotated180ToNative(uv, intr.width, intr.height);
    }
    return uv;
}

double CircleOverlapFraction(const BallDetection2D& a, const BallDetection2D& b) {
    if (a.frame_index != b.frame_index) return 0.0;
    const double dx = b.cx_px - a.cx_px;
    const double dy = b.cy_px - a.cy_px;
    const double dist = std::hypot(dx, dy);
    const double rsum = a.radius_px + b.radius_px;
    if (rsum <= 1e-6 || dist >= rsum) return 0.0;
    return std::clamp((rsum - dist) / rsum, 0.0, 1.0);
}

// Max 1D overlap of either ball in a same-camera pair (idx1, idx2) against any OTHER
// detection k sharing the SAME frame_index (balls in different frames never overlap).
double MaxSameFrameNeighborOverlap(
    const std::vector<BallDetection2D>& all_dets,
    size_t idx1,
    size_t idx2) {
    double max_ov = 0.0;
    const size_t n = all_dets.size();
    if (idx1 >= n || idx2 >= n) return 0.0;
    for (size_t k = 0; k < n; ++k) {
        if (k == idx1 || k == idx2) continue;
        max_ov = std::max(max_ov, CircleOverlapFraction(all_dets[idx1], all_dets[k]));
        max_ov = std::max(max_ov, CircleOverlapFraction(all_dets[idx2], all_dets[k]));
    }
    return max_ov;
}

struct MatchedStereoObs {
    size_t idx0 = 0;
    size_t idx1 = 0;
    uint8_t frame_index = 0;
    TriangulatedPoint pt{};
};

bool HasValidTightRaw12(const RawFrame& f) {
    if (!f.valid || f.width == 0u || f.height == 0u || (f.width % 2u) != 0u) return false;
    if (f.pedestal12 < 0 || f.pedestal12 > 4095) return false;
    const size_t expected_bytes = ((static_cast<size_t>(f.width) * 3u) / 2u) * static_cast<size_t>(f.height);
    return f.raw12_tight.size() == expected_bytes;
}

struct BipartiteMatchResult {
    size_t cardinality = 0;
    double total_cost = 0.0;
    std::vector<std::pair<size_t, size_t>> pairs;
};

// Exact permutation-invariant maximum-cardinality minimum-cost bipartite matching
// via Successive Shortest Path (Bellman-Ford over residual graph).
// Optionally forbids one specific edge (forbid_i, forbid_j) for Murty 2nd-best ambiguity check.
BipartiteMatchResult SolveMinCostMaxMatching(
    size_t n0,
    size_t n1,
    const std::vector<std::vector<bool>>& valid_edge,
    const std::vector<std::vector<double>>& edge_cost,
    size_t forbid_i = std::numeric_limits<size_t>::max(),
    size_t forbid_j = std::numeric_limits<size_t>::max()) {

    struct Edge {
        int to = 0;
        int rev = 0;
        int cap = 0;
        double cost = 0.0;
    };

    const int src = 0;
    const int left_off = 1;
    const int right_off = 1 + static_cast<int>(n0);
    const int snk = 1 + static_cast<int>(n0 + n1);
    const int num_nodes = snk + 1;

    std::vector<std::vector<Edge>> adj(static_cast<size_t>(num_nodes));
    auto add_edge = [&](int u, int v, int cap, double cost) {
        Edge fwd{v, static_cast<int>(adj[static_cast<size_t>(v)].size()), cap, cost};
        Edge bwd{u, static_cast<int>(adj[static_cast<size_t>(u)].size()), 0, -cost};
        adj[static_cast<size_t>(u)].push_back(fwd);
        adj[static_cast<size_t>(v)].push_back(bwd);
    };

    for (size_t i = 0; i < n0; ++i) {
        add_edge(src, left_off + static_cast<int>(i), 1, 0.0);
    }
    for (size_t i = 0; i < n0; ++i) {
        for (size_t j = 0; j < n1; ++j) {
            if (!valid_edge[i][j]) continue;
            if (i == forbid_i && j == forbid_j) continue;
            add_edge(left_off + static_cast<int>(i), right_off + static_cast<int>(j), 1, edge_cost[i][j]);
        }
    }
    for (size_t j = 0; j < n1; ++j) {
        add_edge(right_off + static_cast<int>(j), snk, 1, 0.0);
    }

    BipartiteMatchResult res{};
    constexpr double kInf = std::numeric_limits<double>::infinity();
    constexpr double kEps = 1e-12;
    std::vector<double> dist(static_cast<size_t>(num_nodes), kInf);
    std::vector<int> prev_node(static_cast<size_t>(num_nodes), -1);
    std::vector<int> prev_edge(static_cast<size_t>(num_nodes), -1);

    while (true) {
        std::fill(dist.begin(), dist.end(), kInf);
        std::fill(prev_node.begin(), prev_node.end(), -1);
        std::fill(prev_edge.begin(), prev_edge.end(), -1);
        dist[static_cast<size_t>(src)] = 0.0;

        for (int iter = 0; iter < num_nodes - 1; ++iter) {
            bool updated = false;
            for (int u = 0; u < num_nodes; ++u) {
                if (!std::isfinite(dist[static_cast<size_t>(u)])) continue;
                const auto& edges = adj[static_cast<size_t>(u)];
                for (size_t ei = 0; ei < edges.size(); ++ei) {
                    const Edge& e = edges[ei];
                    if (e.cap <= 0) continue;
                    const double nd = dist[static_cast<size_t>(u)] + e.cost;
                    if (nd + kEps < dist[static_cast<size_t>(e.to)]) {
                        dist[static_cast<size_t>(e.to)] = nd;
                        prev_node[static_cast<size_t>(e.to)] = u;
                        prev_edge[static_cast<size_t>(e.to)] = static_cast<int>(ei);
                        updated = true;
                    }
                }
            }
            if (!updated) break;
        }

        if (!std::isfinite(dist[static_cast<size_t>(snk)])) {
            break;
        }
        // Augment 1 unit along shortest path
        for (int v = snk; v != src; v = prev_node[static_cast<size_t>(v)]) {
            const int u = prev_node[static_cast<size_t>(v)];
            const int ei = prev_edge[static_cast<size_t>(v)];
            Edge& e = adj[static_cast<size_t>(u)][static_cast<size_t>(ei)];
            e.cap -= 1;
            adj[static_cast<size_t>(v)][static_cast<size_t>(e.rev)].cap += 1;
        }
        res.cardinality += 1;
        res.total_cost += dist[static_cast<size_t>(snk)];
    }

    for (size_t i = 0; i < n0; ++i) {
        const int u = left_off + static_cast<int>(i);
        for (const Edge& e : adj[static_cast<size_t>(u)]) {
            if (e.to >= right_off && e.to < snk && e.cap == 0) {
                res.pairs.emplace_back(i, static_cast<size_t>(e.to - right_off));
                break;
            }
        }
    }
    return res;
}

}  // namespace

double ComputeBgSubtractionScaleRaw(
    uint8_t frame_index,
    uint32_t hold0_us,
    uint32_t hold_rest_us,
    double max_scale) {
    if (frame_index == 0u) {
        if (hold0_us > 0u && hold_rest_us > 0u) {
            const double cap = (std::isfinite(max_scale) && max_scale > 0.0) ? max_scale : 0.0;
            return std::clamp(static_cast<double>(hold0_us) / static_cast<double>(hold_rest_us), 0.0, cap);
        }
        return 0.0;
    }
    return 1.0;
}

double ComputeBgSubtractionScale(uint8_t frame_index, uint32_t hold0_us, uint32_t hold_rest_us) {
    return ComputeBgSubtractionScaleRaw(frame_index, hold0_us, hold_rest_us, 1.0);
}

std::vector<uint8_t> GetStrobeFrameIndices(const JoinedShotBundle& bundle) {
    std::vector<uint8_t> out;
    const size_t n_frames = bundle.FrameCount();
    if (n_frames == 0u) return out;
    const std::optional<uint8_t> bg_idx = bundle.BgFrameIndex();

    if (bundle.report.has_value() && !bundle.report->scheduled_pulses.empty()) {
        std::set<uint8_t> active;
        for (const auto& p : bundle.report->scheduled_pulses) {
            if (static_cast<size_t>(p.frame_index) < n_frames &&
                (!bg_idx.has_value() || p.frame_index != *bg_idx)) {
                active.insert(p.frame_index);
            }
        }
        out.assign(active.begin(), active.end());
        return out;
    }

    out.reserve(n_frames);
    for (size_t fi = 0; fi < n_frames; ++fi) {
        const auto fi_u8 = static_cast<uint8_t>(fi);
        if (bg_idx.has_value() && fi_u8 == *bg_idx) continue;
        out.push_back(fi_u8);
    }
    return out;
}

RawFrame SubtractBackgroundFrame(
    const RawFrame& strobe_frame,
    const RawFrame& bg_frame,
    double scale_f) {

    if (!strobe_frame.valid || !bg_frame.valid ||
        strobe_frame.width == 0u || strobe_frame.height == 0u ||
        strobe_frame.width != bg_frame.width || strobe_frame.height != bg_frame.height ||
        strobe_frame.format != CapturePixelFormat::kGrey8 ||
        bg_frame.format != CapturePixelFormat::kGrey8 ||
        strobe_frame.bytes_per_line < strobe_frame.width ||
        bg_frame.bytes_per_line < bg_frame.width) {
        return strobe_frame;
    }
    const size_t req_f = static_cast<size_t>(strobe_frame.bytes_per_line) * static_cast<size_t>(strobe_frame.height);
    const size_t req_bg = static_cast<size_t>(bg_frame.bytes_per_line) * static_cast<size_t>(bg_frame.height);
    if (strobe_frame.data.size() < req_f || bg_frame.data.size() < req_bg) {
        return strobe_frame;
    }
    const double scale = std::isfinite(scale_f) ? std::clamp(scale_f, 0.0, 25.0) : 0.0;
    if (scale <= 0.0) {
        return strobe_frame;
    }

    RawFrame out = strobe_frame;
    if (HasValidTightRaw12(strobe_frame) && HasValidTightRaw12(bg_frame)) {
        const int ped_f = strobe_frame.pedestal12;
        const int ped_bg = bg_frame.pedestal12;
        // Subtract before the detector's digital gain and 8-bit clipping.
        // Two saturated GREY8 pixels can still differ by hundreds of RAW12
        // counts. The clean image is signal above black (no +12 DN bias).
        const int gain = static_cast<int>(std::clamp<uint32_t>(out.digital_gain, 1u, 16u));
        auto to_grey = [gain, ped_f](uint16_t raw) {
            return static_cast<uint8_t>(std::clamp(((raw - ped_f) * gain + 8) >> 4, 0, 255));
        };
        const size_t row_bytes = (static_cast<size_t>(out.width) * 3u) / 2u;
        const int height_i = static_cast<int>(out.height);
        const bool exact_unit_scale = (scale == 1.0);
        if (exact_unit_scale) {
            // Exact integer fast-path for scale == 1.0 (all f1..fN frames): 100% bit-exact.
            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int yi = 0; yi < height_i; ++yi) {
                const uint32_t y = static_cast<uint32_t>(yi);
                const uint8_t* pf = strobe_frame.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
                const uint8_t* pb = bg_frame.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
                uint8_t* pd = out.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
                uint8_t* grey = out.data.data() + static_cast<size_t>(y) * out.bytes_per_line;
                for (uint32_t x = 0; x < out.width; x += 2u) {
                    const int f0 = (static_cast<int>(pf[0]) << 4) | (pf[2] & 0x0F);
                    const int f1 = (static_cast<int>(pf[1]) << 4) | ((pf[2] >> 4) & 0x0F);
                    const int b0 = (static_cast<int>(pb[0]) << 4) | (pb[2] & 0x0F);
                    const int b1 = (static_cast<int>(pb[1]) << 4) | ((pb[2] >> 4) & 0x0F);
                    const int bd0 = (b0 > ped_bg) ? (b0 - ped_bg) : 0;
                    const int bd1 = (b1 > ped_bg) ? (b1 - ped_bg) : 0;
                    const int c0 = std::max(0, (f0 - ped_f) - bd0);
                    const int c1 = std::max(0, (f1 - ped_f) - bd1);
                    const uint16_t r0 = static_cast<uint16_t>(std::clamp(c0 + ped_f, 0, 4095));
                    const uint16_t r1 = static_cast<uint16_t>(std::clamp(c1 + ped_f, 0, 4095));
                    grey[x] = to_grey(r0);
                    grey[x + 1u] = to_grey(r1);
                    pd[0] = static_cast<uint8_t>(r0 >> 4);
                    pd[1] = static_cast<uint8_t>(r1 >> 4);
                    pd[2] = static_cast<uint8_t>((r0 & 0x0Fu) | ((r1 & 0x0Fu) << 4));
                    pf += 3;
                    pb += 3;
                    pd += 3;
                }
            }
        } else {
            // Exact baseline residual rounding (std::llround on residual, not on scaled BG)
            // so half-integer ties (e.g. scale=50/11400, bg-ped=114 -> 0.5) are 100% bit-exact.
            #ifdef _OPENMP
            #pragma omp parallel for schedule(static)
            #endif
            for (int yi = 0; yi < height_i; ++yi) {
                const uint32_t y = static_cast<uint32_t>(yi);
                const uint8_t* pf = strobe_frame.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
                const uint8_t* pb = bg_frame.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
                uint8_t* pd = out.raw12_tight.data() + static_cast<size_t>(y) * row_bytes;
                uint8_t* grey = out.data.data() + static_cast<size_t>(y) * out.bytes_per_line;
                for (uint32_t x = 0; x < out.width; x += 2u) {
                    const uint16_t f0 = static_cast<uint16_t>((static_cast<uint16_t>(pf[0]) << 4) | (pf[2] & 0x0Fu));
                    const uint16_t f1 = static_cast<uint16_t>((static_cast<uint16_t>(pf[1]) << 4) | ((pf[2] >> 4) & 0x0Fu));
                    const uint16_t b0 = static_cast<uint16_t>((static_cast<uint16_t>(pb[0]) << 4) | (pb[2] & 0x0Fu));
                    const uint16_t b1 = static_cast<uint16_t>((static_cast<uint16_t>(pb[1]) << 4) | ((pb[2] >> 4) & 0x0Fu));
                    const double c0 = std::max(0.0,
                        (static_cast<double>(f0) - static_cast<double>(ped_f)) -
                        scale * std::max(0.0, static_cast<double>(b0) - static_cast<double>(ped_bg)));
                    const double c1 = std::max(0.0,
                        (static_cast<double>(f1) - static_cast<double>(ped_f)) -
                        scale * std::max(0.0, static_cast<double>(b1) - static_cast<double>(ped_bg)));
                    const uint16_t r0 = static_cast<uint16_t>(std::clamp<long long>(std::llround(c0) + ped_f, 0, 4095));
                    const uint16_t r1 = static_cast<uint16_t>(std::clamp<long long>(std::llround(c1) + ped_f, 0, 4095));
                    grey[x] = to_grey(r0);
                    grey[x + 1u] = to_grey(r1);
                    pd[0] = static_cast<uint8_t>(r0 >> 4);
                    pd[1] = static_cast<uint8_t>(r1 >> 4);
                    pd[2] = static_cast<uint8_t>((r0 & 0x0Fu) | ((r1 & 0x0Fu) << 4));
                    pf += 3;
                    pb += 3;
                    pd += 3;
                }
            }
        }
    } else {
        int sub_lut8[256];
        for (int b = 0; b < 256; ++b) {
            sub_lut8[b] = static_cast<int>(std::llround(scale * static_cast<double>(b)));
        }
        const int height_i = static_cast<int>(out.height);
        #ifdef _OPENMP
        #pragma omp parallel for schedule(static)
        #endif
        for (int yi = 0; yi < height_i; ++yi) {
            const uint32_t y = static_cast<uint32_t>(yi);
            const uint8_t* src_bg = bg_frame.data.data() + static_cast<size_t>(y) * bg_frame.bytes_per_line;
            uint8_t* dst = out.data.data() + static_cast<size_t>(y) * out.bytes_per_line;
            for (uint32_t x = 0; x < out.width; ++x) {
                dst[x] = static_cast<uint8_t>(std::clamp(static_cast<int>(dst[x]) - sub_lut8[src_bg[x]], 0, 255));
            }
        }
        // BG frame lacked valid RAW12; drop unsubtracted RAW12 on working copy so refiner/spin
        // consistently consume the BG-subtracted grey8 working buffer.
        out.raw12_tight.clear();
    }
    return out;
}

JoinedShotBundle BuildBgSubtractedBundle(
    const JoinedShotBundle& raw_bundle,
    bool enable_bg_subtraction) {

    JoinedShotBundle work = raw_bundle;
    if (!enable_bg_subtraction || !raw_bundle.HasBgFrame()) {
        return work;
    }
    const uint8_t bg_idx = *raw_bundle.BgFrameIndex();
    const uint32_t hold0_us = raw_bundle.report ? raw_bundle.report->hold0_us : 0u;
    const uint32_t hold_rest_us = raw_bundle.report ? raw_bundle.report->hold_rest_us : 0u;

    auto process_cam = [&](CameraRole role,
                           std::vector<RawFrame>& dst_vec,
                           std::optional<RawFrame>& dst_f0) {
        const RawFrame* bg_f = raw_bundle.GetCamFrame(role, bg_idx);
        if (!bg_f) return;
        for (size_t fi = 0; fi < dst_vec.size(); ++fi) {
            if (fi == static_cast<size_t>(bg_idx)) continue;
            const double scale_f = ComputeBgSubtractionScaleRaw(static_cast<uint8_t>(fi), hold0_us, hold_rest_us, 25.0);
            dst_vec[fi] = SubtractBackgroundFrame(dst_vec[fi], *bg_f, scale_f);
        }
        if (!dst_vec.empty()) {
            dst_f0 = dst_vec[0];
        }
    };

    process_cam(CameraRole::kCam0, work.cam0_frames, work.cam0_frame);
    process_cam(CameraRole::kCam1, work.cam1_frames, work.cam1_frame);
    return work;
}

namespace {

bool IsValidGrey8FrameForHistory(const RawFrame& f) {
    return f.valid &&
           f.width > 0u &&
           f.height > 0u &&
           !f.data.empty() &&
           f.bytes_per_line >= f.width &&
           f.data.size() >= static_cast<size_t>(f.bytes_per_line) * static_cast<size_t>(f.height);
}

}  // namespace

std::string SanitizeShotEventKeyForFilename(const std::string& event_key) {
    std::string safe = event_key;
    for (char& ch : safe) {
        if (ch == ':' || ch == '/' || ch == '\\' || ch == ' ') {
            ch = '_';
        }
    }
    return safe;
}

std::optional<RawFrame> BuildStroboscopicCompositeFrame(
    const JoinedShotBundle& bundle,
    CameraRole role) {

    const size_t n_frames = bundle.FrameCount();
    if (n_frames < 2u) {
        return std::nullopt;
    }
    const std::optional<uint8_t> bg_idx = bundle.BgFrameIndex();

    std::vector<const RawFrame*> strobe_frames;
    strobe_frames.reserve(n_frames);
    uint32_t ref_w = 0u;
    uint32_t ref_h = 0u;

    for (size_t fi = 0; fi < n_frames; ++fi) {
        if (bg_idx.has_value() && fi == static_cast<size_t>(*bg_idx)) {
            continue;
        }
        const RawFrame* f = bundle.GetCamFrame(role, fi);
        if (!f || !IsValidGrey8FrameForHistory(*f)) {
            continue;
        }
        if (strobe_frames.empty()) {
            ref_w = f->width;
            ref_h = f->height;
            strobe_frames.push_back(f);
        } else if (f->width == ref_w && f->height == ref_h) {
            strobe_frames.push_back(f);
        }
    }

    if (strobe_frames.size() < 2u) {
        return std::nullopt;
    }

    RawFrame composite{};
    composite.role = role;
    composite.width = ref_w;
    composite.height = ref_h;
    composite.roi_y = strobe_frames[0]->roi_y;
    composite.bytes_per_line = ref_w;
    composite.bytes_used = ref_w * ref_h;
    composite.format = CapturePixelFormat::kGrey8;
    composite.valid = true;
    composite.data.assign(static_cast<size_t>(ref_w) * static_cast<size_t>(ref_h), 0u);

#if defined(PITRAC_HAVE_OPENCV)
    cv::Mat comp_mat(static_cast<int>(ref_h), static_cast<int>(ref_w), CV_8UC1, composite.data.data());
    for (const RawFrame* f : strobe_frames) {
        cv::Mat frame_mat(
            static_cast<int>(f->height),
            static_cast<int>(f->width),
            CV_8UC1,
            const_cast<uint8_t*>(f->data.data()),
            static_cast<size_t>(f->bytes_per_line));
        cv::max(comp_mat, frame_mat, comp_mat);
    }
#else
    for (const RawFrame* f : strobe_frames) {
        for (uint32_t y = 0; y < ref_h; ++y) {
            const uint8_t* src = f->data.data() + static_cast<size_t>(y) * static_cast<size_t>(f->bytes_per_line);
            uint8_t* dst = composite.data.data() + static_cast<size_t>(y) * static_cast<size_t>(ref_w);
            for (uint32_t x = 0; x < ref_w; ++x) {
                if (src[x] > dst[x]) {
                    dst[x] = src[x];
                }
            }
        }
    }
#endif
    return composite;
}

std::vector<uint8_t> CollectDetectedBallFrameIndices(
    const JoinedShotBundle& bundle,
    const std::vector<BallDetection2D>& cam0_detections,
    const std::vector<BallDetection2D>& cam1_detections) {
    std::vector<uint8_t> indices;
    const size_t n_frames = bundle.FrameCount();
    if (n_frames == 0u) {
        return indices;
    }
    const std::optional<uint8_t> bg_idx = bundle.BgFrameIndex();
    auto collect = [&](const std::vector<BallDetection2D>& dets) {
        for (const auto& d : dets) {
            const size_t fi = static_cast<size_t>(d.frame_index);
            if (fi >= n_frames) {
                continue;
            }
            if (bg_idx.has_value() && d.frame_index == *bg_idx) {
                continue;
            }
            indices.push_back(d.frame_index);
        }
    };
    collect(cam0_detections);
    collect(cam1_detections);
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    return indices;
}

std::vector<ShotHistoryImageEntry> PlanShotHistoryImages(
    const JoinedShotBundle& bundle,
    const std::vector<uint8_t>& detected_frame_indices) {
    std::vector<ShotHistoryImageEntry> plan;
    const size_t n_frames = bundle.FrameCount();
    if (n_frames == 0u) {
        return plan;
    }

    const std::string safe_key = SanitizeShotEventKeyForFilename(bundle.event_key);
    const std::optional<uint8_t> bg_idx = bundle.BgFrameIndex();

    std::vector<uint8_t> selected_frames;
    for (uint8_t fi : detected_frame_indices) {
        if (static_cast<size_t>(fi) >= n_frames) {
            continue;
        }
        if (bg_idx.has_value() && fi == *bg_idx) {
            continue;
        }
        selected_frames.push_back(fi);
    }
    std::sort(selected_frames.begin(), selected_frames.end());
    selected_frames.erase(std::unique(selected_frames.begin(), selected_frames.end()), selected_frames.end());

    // Empty-detection fallback: keep all non-bg strobe frames so rejected/debug shots stay inspectable.
    if (selected_frames.empty()) {
        for (size_t fi = 0; fi < n_frames; ++fi) {
            if (bg_idx.has_value() && fi == static_cast<size_t>(*bg_idx)) {
                continue;
            }
            selected_frames.push_back(static_cast<uint8_t>(fi));
        }
    }

    auto count_valid_selected = [&](CameraRole role) -> size_t {
        size_t cnt = 0u;
        uint32_t ref_w = 0u;
        uint32_t ref_h = 0u;
        for (uint8_t fi : selected_frames) {
            const RawFrame* f = bundle.GetCamFrame(role, static_cast<size_t>(fi));
            if (!f || !IsValidGrey8FrameForHistory(*f)) {
                continue;
            }
            if (cnt == 0u) {
                ref_w = f->width;
                ref_h = f->height;
                ++cnt;
            } else if (f->width == ref_w && f->height == ref_h) {
                ++cnt;
            }
        }
        return cnt;
    };

    const std::array<std::pair<CameraRole, const char*>, 2> roles = {{
        {CameraRole::kCam0, "cam0"},
        {CameraRole::kCam1, "cam1"},
    }};

    // 1. Individual ball-bearing strobe frames f{k} FIRST (ascending k, cam0 then cam1)
    for (uint8_t fi : selected_frames) {
        for (const auto& [role, tag] : roles) {
            const RawFrame* f = bundle.GetCamFrame(role, static_cast<size_t>(fi));
            if (!f || !IsValidGrey8FrameForHistory(*f)) {
                continue;
            }
            ShotHistoryImageEntry e{};
            e.filename = "v4_shot_" + safe_key + "_" + tag + "_f" + std::to_string(fi) + ".jpg";
            e.role = role;
            e.image_type = "f" + std::to_string(fi);
            e.frame_index = fi;
            plan.push_back(std::move(e));
        }
    }

    // 2. Optional trailing dark background frame (if present)
    if (bg_idx.has_value()) {
        const size_t bi = static_cast<size_t>(*bg_idx);
        for (const auto& [role, tag] : roles) {
            const RawFrame* f = bundle.GetCamFrame(role, bi);
            if (!f || !IsValidGrey8FrameForHistory(*f)) {
                continue;
            }
            ShotHistoryImageEntry e{};
            e.filename = "v4_shot_" + safe_key + "_" + tag + "_bg.jpg";
            e.role = role;
            e.image_type = "bg";
            e.frame_index = *bg_idx;
            e.is_bg = true;
            plan.push_back(std::move(e));
        }
    }

    // 3. Optional stroboscopic composite LAST (when >= 2 valid selected frames exist) so it is never hero.
    for (const auto& [role, tag] : roles) {
        if (count_valid_selected(role) >= 2u) {
            ShotHistoryImageEntry e{};
            e.filename = "v4_shot_" + safe_key + "_" + tag + "_composite.jpg";
            e.role = role;
            e.image_type = "composite";
            e.is_composite = true;
            plan.push_back(std::move(e));
        }
    }

    return plan;
}

std::vector<ShotHistoryImageEntry> PlanShotHistoryImages(const JoinedShotBundle& bundle) {
    return PlanShotHistoryImages(bundle, {});
}

bool CheckZeroMlStereoAgreement(V2ProcessedShot& shot, double diff_rpm, double limit_rpm) {
    // The solver returns -1 for an unavailable independent fit. Missing
    // evidence is not a zero difference, even when the joint solver locks.
    const bool measured = std::isfinite(diff_rpm) && diff_rpm >= 0.0;
    if (measured) shot.spin_stereo_diff_3d_rpm = diff_rpm;
    const bool verified = measured && std::isfinite(limit_rpm) && limit_rpm >= 0.0;
    if (verified && diff_rpm <= limit_rpm) return true;
    shot.validity.spin = false;
    shot.spin_source = verified ? "WITHHELD_ZERO_ML_STEREO_CONFLICT" : "WITHHELD_ZERO_ML_STEREO_UNVERIFIED";
    shot.spin_rejection_reasons.push_back(shot.spin_source.substr(9));
    return false;
}

V2ProcessedShot ProcessJoinedShotBundle(
    const JoinedShotBundle& bundle,
    const StereoRigCalibration& rig,
    const std::vector<BallDetection2D>& cam0_detections,
    const std::vector<BallDetection2D>& cam1_detections,
    const V2ShotPipelineConfig& cfg,
    const SameCameraSpinPredictFn& spin_predict_fn,
    const std::vector<std::string>& image_filenames,
    const SameCameraSpinWidePredictFn& spin_wide_fallback_fn,
    const V2SpinExtraCallbacks& spin_extra_cbs) {

    V2ProcessedShot out{};
    out.is_putt_mode = cfg.is_putt_mode;
    out.resting_ball_world_m = cfg.resting_ball_world_m;
    out.event_key = bundle.event_key;
    out.trigger_kind = bundle.trigger_kind;
    out.strobe_mode = bundle.strobe_mode;
    out.images = image_filenames;

    if (bundle.outcome != JoinOutcome::kJoinedClean || !bundle.report.has_value()) {
        out.admissible = false;
        out.reason = "Shot bundle not cleanly joined: " + bundle.reason;
        return out;
    }

    const BoardShotReport& report = *bundle.report;
    if (report.is_probe) {
        out.admissible = false;
        out.publish_eligible = false;
        out.reason = "Ready-ball probe frame (not a golf shot)";
        return out;
    }
    if (report.scheduled_pulses.size() < 2) {
        out.admissible = false;
        out.reason = "Fewer than 2 scheduled pulses in BoardShotReport";
        return out;
    }

    PulseMatchConfig pcfg = cfg.pulse_cfg;
    pcfg.flight_dir_horiz_world = cfg.flight_dir_horiz_world;

    const bool stereo_calibrated = rig.cam0.validated && rig.cam1.validated && rig.world_registered;
    const std::optional<uint8_t> bg_idx = bundle.BgFrameIndex();

    if (stereo_calibrated && cam0_detections.size() >= 2 && cam1_detections.size() >= 2) {
        // Partition detections strictly by frame_index (never cross-frame stereo ghosts,
        // and never include any detection tagged with bg_frame_index).
        std::map<uint8_t, std::vector<size_t>> cam0_by_frame;
        std::map<uint8_t, std::vector<size_t>> cam1_by_frame;
        for (size_t i = 0; i < cam0_detections.size(); ++i) {
            const uint8_t fi = cam0_detections[i].frame_index;
            if (bg_idx.has_value() && fi == *bg_idx) continue;
            cam0_by_frame[fi].push_back(i);
        }
        for (size_t j = 0; j < cam1_detections.size(); ++j) {
            const uint8_t fi = cam1_detections[j].frame_index;
            if (bg_idx.has_value() && fi == *bg_idx) continue;
            cam1_by_frame[fi].push_back(j);
        }

        std::vector<MatchedStereoObs> matched;
        bool any_frame_ambiguous = false;

        for (const auto& [fi, idxs0] : cam0_by_frame) {
            const auto it1 = cam1_by_frame.find(fi);
            if (it1 == cam1_by_frame.end() || it1->second.empty()) continue;
            const auto& idxs1 = it1->second;
            const size_t n0 = idxs0.size();
            const size_t n1 = idxs1.size();

            // Protocol 5 permits 16 flashes per frame. Allow another full burst of distractors,
            // but never allocate a quadratic table for an unbounded cluttered frame.
            if (n0 > 32 || n1 > 32) {
                out.reason = "Too many stereo candidates for bounded assignment";
                return out;
            }

            // Build complete pairwise triangulation & cost table within frame `fi` (100% permutation-invariant)
            std::vector<std::vector<bool>> valid_edge(n0, std::vector<bool>(n1, false));
            std::vector<std::vector<double>> edge_cost(n0, std::vector<double>(n1, 0.0));
            std::vector<std::vector<TriangulatedPoint>> tri_table(n0, std::vector<TriangulatedPoint>(n1));

            for (size_t a = 0; a < n0; ++a) {
                const size_t orig_i = idxs0[a];
                const Vec2d uv0 = ToNativeUv(cam0_detections[orig_i], rig.cam0);
                for (size_t b = 0; b < n1; ++b) {
                    const size_t orig_j = idxs1[b];
                    const Vec2d uv1 = ToNativeUv(cam1_detections[orig_j], rig.cam1);
                    TriangulatedPoint tp = TriangulateStereoPoint(
                        rig, uv0, uv1, cfg.triangulation_mode, cfg.max_sampson_px, cfg.max_reproj_px);
                    if (tp.valid &&
                        CheckPhysicalBallRadiusRatio(cam0_detections[orig_i], rig.cam0, tp.point_cam0_m, cfg) &&
                        CheckPhysicalBallRadiusRatio(cam1_detections[orig_j], rig.cam1, tp.point_cam1_m, cfg)) {
                        valid_edge[a][b] = true;
                        edge_cost[a][b] = tp.sampson_px + 0.5 * (tp.reproj_cam0_px + tp.reproj_cam1_px);
                        tri_table[a][b] = std::move(tp);
                    }
                }
            }

            // Exact maximum-cardinality minimum-cost bipartite matching for frame `fi`
            const BipartiteMatchResult best_match = SolveMinCostMaxMatching(n0, n1, valid_edge, edge_cost);
            if (best_match.cardinality == 0) continue;

            // Murty 1-step second-best check within frame `fi`
            for (const auto& [ma, mb] : best_match.pairs) {
                const BipartiteMatchResult alt =
                    SolveMinCostMaxMatching(n0, n1, valid_edge, edge_cost, ma, mb);
                if (alt.cardinality == best_match.cardinality &&
                    (alt.total_cost - best_match.total_cost) <= cfg.stereo_ambiguity_margin_px) {
                    any_frame_ambiguous = true;
                    break;
                }
            }

            for (const auto& [ma, mb] : best_match.pairs) {
                matched.push_back(MatchedStereoObs{idxs0[ma], idxs1[mb], fi, tri_table[ma][mb]});
            }
        }

        if (matched.size() >= 2) {
            if (any_frame_ambiguous) {
                out.admissible = false;
                out.publish_eligible = false;
                out.matched_stereo_points = 0;
                out.reason = "Ambiguous stereo correspondence (competing 1-to-1 epipolar assignments)";
                return out;
            }

            // Order matched 3D observations by frame_index first, then monotonically along
            // horizontal flight direction (+X for RH, -X for LH), with deterministic tie-breaking.
            std::sort(matched.begin(), matched.end(), [&](const MatchedStereoObs& a, const MatchedStereoObs& b) {
                if (a.frame_index != b.frame_index) return a.frame_index < b.frame_index;
                const double pa = a.pt.point_world_m[0] * cfg.flight_dir_horiz_world[0] +
                                  a.pt.point_world_m[1] * cfg.flight_dir_horiz_world[1];
                const double pb = b.pt.point_world_m[0] * cfg.flight_dir_horiz_world[0] +
                                  b.pt.point_world_m[1] * cfg.flight_dir_horiz_world[1];
                if (pa != pb) return pa < pb;
                if (a.pt.point_world_m[2] != b.pt.point_world_m[2]) {
                    return a.pt.point_world_m[2] < b.pt.point_world_m[2];
                }
                return a.pt.point_world_m[1] < b.pt.point_world_m[1];
            });

            // Working mutable copies of detections so Stage 2 depth-locked stereo cone refinement
            // updates both 3D triangulation / trajectory fitting AND spin crop extraction.
            std::vector<BallDetection2D> work_det0 = cam0_detections;
            std::vector<BallDetection2D> work_det1 = cam1_detections;

            if (cfg.enable_stereo_cone_refinement) {
                const auto t_s2_0 = std::chrono::steady_clock::now();
                ConeRefinerConfig s2_cfg{};
                s2_cfg.bias_px = cfg.cone_refiner_bias_px;
                s2_cfg.use_adaptive_limb_bias = cfg.cone_refiner_adaptive_bias;

                const Mat3d R_wc0 = rig.R_world_from_cam0;
                const Vec3d t_wc0 = rig.t_world_cam0;
                const Mat3d R_wc1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
                const Vec3d R1_t10 = MatMulVec(R_wc1, rig.t_10);
                const Vec3d t_wc1 = {t_wc0[0] - R1_t10[0], t_wc0[1] - R1_t10[1], t_wc0[2] - R1_t10[2]};
                const Mat3d R_c0_from_w = MatTranspose(R_wc0);
                const Mat3d R_c1_from_w = MatTranspose(R_wc1);

                std::optional<double> turf_z_opt = cfg.turf_world_z_m;
                if (!turf_z_opt.has_value() && cfg.resting_ball_world_m.has_value()) {
                    turf_z_opt = (*cfg.resting_ball_world_m)[2] - s2_cfg.ball_radius_m;
                }

                const RawFrame* bg_f0 = (cfg.enable_bg_subtraction && bg_idx.has_value())
                    ? bundle.GetCamFrame(CameraRole::kCam0, *bg_idx) : nullptr;
                const RawFrame* bg_f1 = (cfg.enable_bg_subtraction && bg_idx.has_value())
                    ? bundle.GetCamFrame(CameraRole::kCam1, *bg_idx) : nullptr;
                const uint32_t hold0_us = report.hold0_us;
                const uint32_t hold_rest_us = report.hold_rest_us;

                auto build_frame_neighbors = [](const std::vector<BallDetection2D>& dets) {
                    std::map<uint8_t, std::vector<BallDetection2D>> by_fi;
                    for (const auto& d : dets) by_fi[d.frame_index].push_back(d);
                    return by_fi;
                };

                // Estimate initial per-observation 3D velocity and strobe pulse width for smear weighting.
                struct VelHint {
                    bool valid = false;
                    Vec3d v_world = {0.0, 0.0, 0.0};
                    double width_us = 0.0;
                };
                auto compute_vel_hints = [&]() -> std::vector<VelHint> {
                    std::vector<VelHint> hints(matched.size());
                    std::vector<PulseMatchObservation> coarse_obs;
                    coarse_obs.reserve(matched.size());
                    for (const auto& m : matched) {
                        coarse_obs.push_back(PulseMatchObservation{m.pt.point_world_m, m.frame_index});
                    }
                    const PulseMatchResult cpm = MatchPulsesPhysical3D(
                        coarse_obs, report.scheduled_pulses, pcfg, report.v_beam_mps);
                    if (cpm.kinematics_valid && cpm.relative_dt_us.size() == matched.size()) {
                        for (size_t k = 0; k < matched.size(); ++k) {
                            const double t_s = cpm.relative_dt_us[k] * 1e-6;
                            hints[k].v_world = {
                                cpm.velocity_mps[0],
                                cpm.velocity_mps[1],
                                cpm.velocity_mps[2] - pcfg.gravity_mps2 * t_s,
                            };
                            if (cpm.matched_pulse_indices && k < cpm.matched_pulse_indices->size()) {
                                const size_t pi = (*cpm.matched_pulse_indices)[k];
                                if (pi < report.scheduled_pulses.size()) {
                                    hints[k].width_us = report.scheduled_pulses[pi].width_us;
                                }
                            } else {
                                // Fallback: median scheduled pulse width on this frame
                                for (const auto& sp : report.scheduled_pulses) {
                                    if (sp.frame_index == matched[k].frame_index && sp.width_us > 0.0) {
                                        hints[k].width_us = sp.width_us;
                                        break;
                                    }
                                }
                            }
                            hints[k].valid = (hints[k].width_us > 0.0);
                        }
                    }
                    return hints;
                };

                std::vector<VelHint> vel_hints = compute_vel_hints();
                std::vector<uint8_t> converged(matched.size(), 0u);
                std::vector<double> prev_signed_dd(matched.size(), 0.0);

                struct PassUpdate {
                    bool apply = false;
                    bool large_shift = false;
                    bool is_converged = false;
                    double signed_dd = 0.0;
                    BallDetection2D d0{};
                    BallDetection2D d1{};
                    TriangulatedPoint tp{};
                };

                // Up to 3 outer passes: passes 0..1 handle standard stereo refinement, and
                // adaptive pass 2 runs ONLY on balls whose pass-1 (2nd pass) shift exceeded
                // 1.0 px or |dDepth| > 0.5 mm (0 ms extra cost on normal converged shots).
                for (int pass = 0; pass < 3; ++pass) {
                    const auto nb0_by_fi = build_frame_neighbors(work_det0);
                    const auto nb1_by_fi = build_frame_neighbors(work_det1);
                    std::vector<PassUpdate> updates(matched.size());

                    const int n_pts = static_cast<int>(matched.size());
#if defined(_OPENMP)
                    #pragma omp parallel for schedule(dynamic) if(n_pts >= 3)
#endif
                    for (int ki = 0; ki < n_pts; ++ki) {
                        const size_t k = static_cast<size_t>(ki);
                        if (pass > 0 && converged[k]) continue;
                        const auto& m = matched[k];
                        const auto& d0 = work_det0[m.idx0];
                        const auto& d1 = work_det1[m.idx1];
                        if (d0.display_rotated_180 || d1.display_rotated_180) continue;

                        const RawFrame* f0 = bundle.GetCamFrame(CameraRole::kCam0, m.frame_index);
                        const RawFrame* f1 = bundle.GetCamFrame(CameraRole::kCam1, m.frame_index);
                        if (!f0 || !f0->valid || !f1 || !f1->valid) continue;

                        const double bg_sc = (cfg.enable_bg_subtraction && bg_idx.has_value())
                            ? ComputeBgSubtractionScale(m.frame_index, hold0_us, hold_rest_us)
                            : 0.0;

                        StereoConeContext ctx0{}, ctx1{};
                        ctx0.has_world_pose = rig.world_registered;
                        ctx0.R_world_from_cam = R_wc0;
                        ctx0.t_world_cam = t_wc0;
                        ctx0.turf_world_z_m = turf_z_opt;
                        ctx1.has_world_pose = rig.world_registered;
                        ctx1.R_world_from_cam = R_wc1;
                        ctx1.t_world_cam = t_wc1;
                        ctx1.turf_world_z_m = turf_z_opt;
                        if (k < vel_hints.size() && vel_hints[k].valid) {
                            ctx0.has_velocity = true;
                            ctx0.v_cam_mps = MatMulVec(R_c0_from_w, vel_hints[k].v_world);
                            ctx0.pulse_width_us = vel_hints[k].width_us;
                            ctx1.has_velocity = true;
                            ctx1.v_cam_mps = MatMulVec(R_c1_from_w, vel_hints[k].v_world);
                            ctx1.pulse_width_us = vel_hints[k].width_us;
                        }

                        const auto it_nb0 = nb0_by_fi.find(m.frame_index);
                        const auto it_nb1 = nb1_by_fi.find(m.frame_index);
                        const std::vector<BallDetection2D>* nbs0 = (it_nb0 != nb0_by_fi.end()) ? &it_nb0->second : nullptr;
                        const std::vector<BallDetection2D>* nbs1 = (it_nb1 != nb1_by_fi.end()) ? &it_nb1->second : nullptr;

                        const RefinedBallCircle r0 = RefineBallConeDepthLocked(
                            *f0, d0, rig.cam0, m.pt.point_cam0_m, s2_cfg, nbs0, bg_f0, bg_sc, &ctx0);
                        const RefinedBallCircle r1 = RefineBallConeDepthLocked(
                            *f1, d1, rig.cam1, m.pt.point_cam1_m, s2_cfg, nbs1, bg_f1, bg_sc, &ctx1);

                        if (!r0.refined && !r1.refined) continue;

                        const BallDetection2D cand0 = r0.refined ? r0.detection : d0;
                        const BallDetection2D cand1 = r1.refined ? r1.detection : d1;
                        TriangulatedPoint tp_new = TriangulateStereoPoint(
                            rig, {cand0.cx_px, cand0.cy_px}, {cand1.cx_px, cand1.cy_px},
                            cfg.triangulation_mode, cfg.max_sampson_px, cfg.max_reproj_px);
                        const bool radius_ok = tp_new.valid &&
                            CheckPhysicalBallRadiusRatio(cand0, rig.cam0, tp_new.point_cam0_m, cfg) &&
                            CheckPhysicalBallRadiusRatio(cand1, rig.cam1, tp_new.point_cam1_m, cfg);
                        const bool single_view_safe = (r0.refined && r1.refined) ||
                            (tp_new.sampson_px <= std::max(m.pt.sampson_px + 0.5, 2.0));
                        if (radius_ok && single_view_safe) {
                            BallDetection2D final0 = cand0;
                            BallDetection2D final1 = cand1;
                            TriangulatedPoint final_tp = std::move(tp_new);
                            double signed_dd = VecNorm(final_tp.point_cam0_m) - VecNorm(m.pt.point_cam0_m);
                            const double raw_sh0 = std::hypot(final0.cx_px - d0.cx_px, final0.cy_px - d0.cy_px);
                            const double raw_sh1 = std::hypot(final1.cx_px - d1.cx_px, final1.cy_px - d1.cy_px);
                            const bool large_step = LargeConeStep(pass, std::max(raw_sh0, raw_sh1), std::abs(signed_dd));
                            // On pass == 1 when no pass 3 will run, damp a small sign-reversing
                            // fixed-point depth oscillation to the midpoint (never damp pass 2 or large steps).
                            if (pass == 1 && !large_step && r0.refined && r1.refined &&
                                prev_signed_dd[k] * signed_dd < 0.0 &&
                                std::abs(signed_dd) >= 0.0001 &&
                                std::abs(signed_dd) <= std::abs(prev_signed_dd[k]) * 1.25) {
                                BallDetection2D mid0 = final0;
                                BallDetection2D mid1 = final1;
                                mid0.cx_px = 0.5 * (d0.cx_px + final0.cx_px);
                                mid0.cy_px = 0.5 * (d0.cy_px + final0.cy_px);
                                mid1.cx_px = 0.5 * (d1.cx_px + final1.cx_px);
                                mid1.cy_px = 0.5 * (d1.cy_px + final1.cy_px);
                                TriangulatedPoint tp_mid = TriangulateStereoPoint(
                                    rig, {mid0.cx_px, mid0.cy_px}, {mid1.cx_px, mid1.cy_px},
                                    cfg.triangulation_mode, cfg.max_sampson_px, cfg.max_reproj_px);
                                if (tp_mid.valid &&
                                    CheckPhysicalBallRadiusRatio(mid0, rig.cam0, tp_mid.point_cam0_m, cfg) &&
                                    CheckPhysicalBallRadiusRatio(mid1, rig.cam1, tp_mid.point_cam1_m, cfg)) {
                                    final0 = mid0;
                                    final1 = mid1;
                                    final_tp = std::move(tp_mid);
                                    signed_dd = VecNorm(final_tp.point_cam0_m) - VecNorm(m.pt.point_cam0_m);
                                }
                            }
                            PassUpdate& u = updates[k];
                            u.apply = true;
                            u.signed_dd = signed_dd;
                            u.large_shift = large_step;
                            u.is_converged = !large_step && (pass > 0 || (r0.refined && r1.refined));
                            u.d0 = final0;
                            u.d1 = final1;
                            u.tp = std::move(final_tp);
                        }
                    }

                    bool any_large_shift = false;
                    for (size_t k = 0; k < matched.size(); ++k) {
                        if (!updates[k].apply) continue;
                        if (updates[k].large_shift) any_large_shift = true;
                        if (updates[k].is_converged) converged[k] = 1u;
                        prev_signed_dd[k] = updates[k].signed_dd;
                        work_det0[matched[k].idx0] = updates[k].d0;
                        work_det1[matched[k].idx1] = updates[k].d1;
                        matched[k].pt = std::move(updates[k].tp);
                    }
                    if (pass == 2) break;
                    bool any_remaining = false;
                    for (size_t k = 0; k < matched.size(); ++k) {
                        if (!updates[k].apply && (pass == 1 || !any_large_shift)) {
                            converged[k] = 1u;
                        }
                        if (!converged[k]) any_remaining = true;
                    }
                    if (!any_remaining) break;
                    if (any_large_shift) vel_hints = compute_vel_hints();
                }
                out.refine_stage2_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_s2_0).count();
            }

            out.matched_stereo_points = matched.size();
            std::vector<PulseMatchObservation> match_obs;
            match_obs.reserve(matched.size());
            for (const auto& m : matched) {
                match_obs.push_back(PulseMatchObservation{m.pt.point_world_m, m.frame_index});
            }

            PulseMatchResult pm = MatchPulsesPhysical3D(
                match_obs, report.scheduled_pulses, pcfg, report.v_beam_mps);

            out.refined_points.clear();
            out.refined_points.reserve(matched.size());
            for (size_t k = 0; k < matched.size(); ++k) {
                const auto& m = matched[k];
                const auto& d0 = work_det0[m.idx0];
                const auto& d1 = work_det1[m.idx1];
                V2RefinedStereoPoint rp{};
                rp.pulse_idx = (pm.matched_pulse_indices && k < pm.matched_pulse_indices->size())
                    ? static_cast<int>((*pm.matched_pulse_indices)[k]) : static_cast<int>(k);
                rp.frame_idx = m.frame_index;
                rp.cam0_det_idx = static_cast<int>(m.idx0);
                rp.cam1_det_idx = static_cast<int>(m.idx1);
                rp.cam0_cx = d0.cx_px;
                rp.cam0_cy = d0.cy_px;
                rp.cam0_r = d0.radius_px;
                rp.cam0_refined = d0.refined;
                rp.cam0_refined_stereo = d0.refined_stereo;
                rp.cam0_rms_px = d0.radial_rms_px;
                rp.cam1_cx = d1.cx_px;
                rp.cam1_cy = d1.cy_px;
                rp.cam1_r = d1.radius_px;
                rp.cam1_refined = d1.refined;
                rp.cam1_refined_stereo = d1.refined_stereo;
                rp.cam1_rms_px = d1.radial_rms_px;
                rp.point_world_m = m.pt.point_world_m;
                rp.sampson_px = m.pt.sampson_px;
                rp.reproj_cam0_px = m.pt.reproj_cam0_px;
                rp.reproj_cam1_px = m.pt.reproj_cam1_px;
                out.refined_points.push_back(rp);
            }
            out.pulse_status = pm.status;
            out.trajectory_model = pm.trajectory_model;
            out.absolute_slot_resolved = pm.absolute_slot_resolved;
            out.velocity_reference = pm.velocity_reference;
            out.first_observed_pulse_slot = pm.first_observed_pulse_slot;
            out.first_observed_midpoint_us = pm.first_observed_midpoint_us;
            out.observed_span_us = pm.observed_span_us;
            if (pm.kinematics_valid) {
                out.p0_world_m = pm.p0_m;
            }

            if (!pm.kinematics_valid) {
                // 2-ball stereo launch-angle recovery: when stereo cleanly triangulates exactly 2
                // balls and MatchPulsesPhysical3D rejects as kAmbiguousTiming (all candidate intervals
                // have 0-RMS), HLA is exact and dt-independent, and VLA is tightly bounded when
                // gravity spread across plausible intervals is <= 0.5 deg on clearly airborne shots.
                // Speed and spin stay withheld and publish_eligible is NEVER set true.
                if (matched.size() == 2u && pm.status == PulseMatchStatus::kAmbiguousTiming) {
                    const Vec3d& p0 = matched[0].pt.point_world_m;
                    const Vec3d& p1 = matched[1].pt.point_world_m;
                    const Vec3d dp = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
                    if (std::isfinite(dp[0]) && std::isfinite(dp[1]) && std::isfinite(dp[2])) {
                        const double dh = std::hypot(dp[0], dp[1]);
                        const double dist = VecNorm(dp);
                        double fx = cfg.flight_dir_horiz_world[0];
                        double fy = cfg.flight_dir_horiz_world[1];
                        const double fnorm = std::hypot(fx, fy);
                        if (!std::isfinite(fnorm) || fnorm < 1e-9) {
                            out.admissible = false;
                            out.publish_eligible = false;
                            out.reason = "2-ball stereo recovery requires a valid horizontal flight direction";
                            return out;
                        }
                        fx /= fnorm;
                        fy /= fnorm;
                        const double v_fwd = dp[0] * fx + dp[1] * fy;
                        const double v_right = dp[0] * fy - dp[1] * fx;
                        if (std::isfinite(dh) && std::isfinite(dist) && dh >= 0.015 && v_fwd > 0.0) {
                            const double hla_deg = std::atan2(v_right, v_fwd) * (180.0 / kPi);
                            const size_t n_pulses = report.scheduled_pulses.size();
                            const int max_skips = (pcfg.max_total_interior_skips >= 0)
                                ? std::min(std::max(0, pcfg.max_interior_skips), pcfg.max_total_interior_skips)
                                : std::max(0, pcfg.max_interior_skips);
                            double vla_min = std::numeric_limits<double>::infinity();
                            double vla_max = -std::numeric_limits<double>::infinity();
                            int plausible_pairs = 0;
                            for (size_t a = 0; a < n_pulses; ++a) {
                                if (report.scheduled_pulses[a].frame_index != matched[0].frame_index) continue;
                                const double mid_a = report.scheduled_pulses[a].NominalMidpointUs();
                                for (size_t b = a + 1u; b < n_pulses; ++b) {
                                    if (static_cast<int>(b - a - 1u) > max_skips) break;
                                    if (report.scheduled_pulses[b].frame_index != matched[1].frame_index) continue;
                                    const double mid_b = report.scheduled_pulses[b].NominalMidpointUs();
                                    const double dt_s = (mid_b - mid_a) * 1e-6;
                                    if (!std::isfinite(dt_s) || dt_s <= 1e-6) continue;
                                    const double spd = dist / dt_s;
                                    if (!std::isfinite(spd) || spd <= 0.2 || spd >= 130.0) continue;
                                    const double vz0 = dp[2] / dt_s + 0.5 * pcfg.gravity_mps2 * dt_s;
                                    const double vla_k = std::atan2(vz0, dh / dt_s) * (180.0 / kPi);
                                    if (!std::isfinite(vla_k)) continue;
                                    vla_min = std::min(vla_min, vla_k);
                                    vla_max = std::max(vla_max, vla_k);
                                    ++plausible_pairs;
                                }
                            }
                            const bool airborne_vertical = std::abs(dp[2]) > std::max(0.005, 0.06 * dh);
                            const bool vla_ok = (plausible_pairs > 0) &&
                                                std::isfinite(vla_min) && std::isfinite(vla_max) &&
                                                (vla_max - vla_min) <= 0.5 &&
                                                airborne_vertical;
                            const double vla_mid = vla_ok ? (0.5 * (vla_min + vla_max)) : 0.0;

                            out.admissible = true;
                            out.publish_eligible = false;
                            out.reconstruction_mode = ReconstructionMode::kStereo;
                            out.pulse_status = PulseMatchStatus::kAmbiguousTiming;
                            out.trajectory_model = airborne_vertical
                                ? TrajectoryModel::kAirborneBallistic
                                : TrajectoryModel::kAmbiguousRollVsFlight;
                            out.absolute_slot_resolved = false;
                            out.first_observed_pulse_slot = std::nullopt;
                            out.first_observed_midpoint_us = std::nullopt;
                            out.observed_span_us = 0.0;
                            out.p0_world_m = p0;
                            out.speed_mps = std::nullopt;
                            out.validity.speed = false;
                            out.hla_deg = hla_deg;
                            out.validity.hla = true;
                            out.vla_deg = vla_ok ? std::optional<double>(vla_mid) : std::nullopt;
                            out.validity.vla = vla_ok;
                            out.validity.spin = false;
                            out.spin_source = "";
                            out.reason = vla_ok
                                ? "STEREO_2BALL_ANGLES_ONLY (timing ambiguous; speed & spin withheld)"
                                : "STEREO_2BALL_HLA_ONLY (timing/VLA ambiguous; speed, VLA & spin withheld)";
                            return out;
                        }
                    }
                }
                out.admissible = false;
                out.publish_eligible = false;
                out.reason = "Physical pulse matching rejected shot: " + pm.reason;
                return out;
            }

            out.admissible = true;
            out.reconstruction_mode = ReconstructionMode::kStereo;
            out.v_first_image_mps = pm.speed_mps;
            out.speed_mps = pm.speed_mps;
            out.hla_deg = pm.hla_deg;
            out.validity.speed = true;
            out.validity.hla = true;

            // Finding 10 + F8: Decompose spin along actual measured horizontal flight velocity
            // whenever speed is >= 0.2 m/s so off-axis HLA shots never leak rifle spin into backspin.
            Vec3d spin_flight_dir = cfg.flight_dir_horiz_world;
            std::string spin_basis = "TARGET_HEADING_FALLBACK";
            const double vh_norm = std::hypot(pm.velocity_mps[0], pm.velocity_mps[1]);
            if (std::isfinite(vh_norm) && vh_norm >= 0.2) {
                spin_flight_dir = {pm.velocity_mps[0] / vh_norm, pm.velocity_mps[1] / vh_norm, 0.0};
                spin_basis = "MEASURED_HORIZONTAL_VELOCITY";
            }
            out.spin_projection_basis = spin_basis;

            // SW-1 Putt Metrology: backward-extrapolate v_impact from fitted f0 speed and
            // MAT_ROLLING horizontal deceleration to locked resting-ball position P_rest_world.
            if (out.trajectory_model == TrajectoryModel::kMatRolling) {
                double v_imp = pm.speed_mps;
                if (cfg.resting_ball_world_m.has_value() &&
                    std::isfinite(pm.along_track_accel_mps2) && pm.along_track_accel_mps2 < 0.0 &&
                    std::isfinite(vh_norm) && vh_norm >= 0.2) {
                    const double dx = pm.p0_m[0] - (*cfg.resting_ball_world_m)[0];
                    const double dy = pm.p0_m[1] - (*cfg.resting_ball_world_m)[1];
                    const double raw_d_pre = dx * spin_flight_dir[0] + dy * spin_flight_dir[1];
                    if (std::isfinite(raw_d_pre) && raw_d_pre >= 0.002) {
                        const double d_pre = std::clamp(raw_d_pre, 0.0, 0.25);
                        const double abs_ax = std::clamp(-pm.along_track_accel_mps2, 0.0, 1.5);
                        const double v_sq = pm.speed_mps * pm.speed_mps + 2.0 * abs_ax * d_pre;
                        if (std::isfinite(v_sq) && v_sq > 0.0) {
                            v_imp = std::sqrt(v_sq);
                            out.velocity_reference = "IMPACT_EXTRAPOLATED";
                        }
                    }
                }
                out.v_impact_mps = v_imp;
                out.speed_mps = v_imp;
            }

            // Option 1A: Verified multi-frame stereo MAT_ROLLING putts publish live with vla=0.0
            // while sparse (n < 4), noisy (z_rms_linear > 1 mm), fast (> 8 m/s), non-live, or
            // ambiguous roll trajectories strictly withhold VLA and simulator delivery.
            const bool publishable_mat_rolling_putt =
                bundle.publish_eligible &&
                out.trajectory_model == TrajectoryModel::kMatRolling &&
                out.matched_stereo_points >= 4u &&
                std::isfinite(pm.gravity_drop_mm) && pm.gravity_drop_mm >= 4.0 &&
                std::isfinite(pm.z_rms_linear_mm) && pm.z_rms_linear_mm <= 1.0 &&
                out.validity.speed && out.speed_mps.has_value() && std::isfinite(*out.speed_mps) &&
                out.validity.hla && out.hla_deg.has_value() && std::isfinite(*out.hla_deg) &&
                *out.speed_mps > 0.2 && *out.speed_mps <= 8.0;
            if (pm.vla_supported) {
                out.vla_deg = pm.vla_deg;
                out.validity.vla = true;
            } else if (publishable_mat_rolling_putt) {
                out.vla_deg = 0.0;
                out.validity.vla = true;
            } else {
                out.vla_deg = std::nullopt;
                out.validity.vla = false;
            }

            // Finalize simulator publish eligibility and reason before spin so both
            // `cfg.skip_spin_if` (st==2 hybrid fallback check) and Zero-ML ShotPackV2
            // observe the exact final kinematic decision.
            out.publish_eligible =
                (bundle.publish_eligible &&
                 out.trajectory_model == TrajectoryModel::kAirborneBallistic &&
                 out.validity.speed && out.validity.vla && out.validity.hla) ||
                publishable_mat_rolling_putt;
            if (publishable_mat_rolling_putt) {
                out.reason = "MAT_ROLLING_PUTT_SOLVED";
            } else if (out.trajectory_model == TrajectoryModel::kMatRolling) {
                out.reason = "MAT_ROLLING_VLA_WITHHELD";
            } else if (out.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight) {
                out.reason = "AMBIGUOUS_ROLL_VS_FLIGHT_VLA_WITHHELD";
            } else {
                out.reason = "STEREO_SOLVED";
            }

            const bool skip_spin = !cfg.enable_spin || (cfg.skip_spin_if && cfg.skip_spin_if(out));
            const bool has_legacy_spin_cbs =
                static_cast<bool>(spin_predict_fn) ||
                static_cast<bool>(spin_wide_fallback_fn) ||
                static_cast<bool>(spin_extra_cbs.spin_batch_score_fn);
            const bool run_zero_ml_spin =
                !skip_spin &&
                (cfg.spin_backend == SpinBackend::kZeroMl) &&
                !has_legacy_spin_cbs &&
                matched.size() >= 2 && pm.relative_dt_us.size() == matched.size();
            const bool run_legacy_spin =
                !skip_spin &&
                !run_zero_ml_spin &&
                has_legacy_spin_cbs &&
                matched.size() >= 2 && pm.relative_dt_us.size() == matched.size();

            // Sprint B: Built-in Zero-ML 4-orientation anisotropic DFT dimple-relief 3D spin
            // (`mode = relief_dft_aniso`, `coarse_size = 48`, `fine_size = 80`, `SA_traj` centers,
            // pre-subtraction RAW12 >= 3900 saturation preservation, and >650 RPM stereo-conflict veto).
            if (run_zero_ml_spin) {
#if defined(PITRAC_HAVE_OPENCV)
                const auto t_zspin0 = std::chrono::steady_clock::now();
                const Mat3d R_world_from_cam1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
                const bool rolling = (out.trajectory_model == TrajectoryModel::kMatRolling);
                const double pure_roll_rpm = (pm.speed_mps / 0.021335) * (60.0 / (2.0 * kPi));
                const size_t n_m = matched.size();

                // 1) Exact SA_traj reprojection (n >= 3): ballistic for airborne, fitted along-track
                //    quadratic deceleration for MAT_ROLLING; fall back to Stage-2 rim center when >2.5 px.
                std::vector<std::optional<Vec2d>> traj0(n_m);
                std::vector<std::optional<Vec2d>> traj1(n_m);
                if (n_m >= 3u) {
                    std::vector<size_t> u_idxs;
                    u_idxs.reserve(n_m);
                    for (size_t k = 0; k < n_m; ++k) {
                        const auto& d0 = work_det0[matched[k].idx0];
                        const auto& d1 = work_det1[matched[k].idx1];
                        if (!d0.clipped && !d1.clipped &&
                            !d0.display_rotated_180 && !d1.display_rotated_180 &&
                            std::isfinite(pm.relative_dt_us[k])) {
                            u_idxs.push_back(k);
                        }
                    }
                    if (u_idxs.size() >= 3u) {
                        double a_along = 0.0;
                        if (rolling) {
                            if (std::isfinite(pm.along_track_accel_mps2) && pm.along_track_accel_mps2 != 0.0) {
                                a_along = std::clamp(pm.along_track_accel_mps2, -6.0, 0.5);
                            } else {
                                // Lightweight 3x3 quadratic along-track decel fit for 3-pt / short-span rolls.
                                double ATA[3][3] = {};
                                double ATb[3] = {};
                                for (size_t k : u_idxs) {
                                    const double t = pm.relative_dt_us[k] * 1e-6;
                                    const double phi[3] = {1.0, t, 0.5 * t * t};
                                    const double s_k = matched[k].pt.point_world_m[0] * spin_flight_dir[0] +
                                                       matched[k].pt.point_world_m[1] * spin_flight_dir[1];
                                    for (int r = 0; r < 3; ++r) {
                                        ATb[r] += phi[r] * s_k;
                                        for (int c = 0; c < 3; ++c) ATA[r][c] += phi[r] * phi[c];
                                    }
                                }
                                double M[3][4];
                                for (int r = 0; r < 3; ++r) {
                                    for (int c = 0; c < 3; ++c) M[r][c] = ATA[r][c];
                                    M[r][3] = ATb[r];
                                }
                                bool solved = true;
                                for (int col = 0; col < 3 && solved; ++col) {
                                    int piv = col;
                                    for (int r = col + 1; r < 3; ++r) {
                                        if (std::abs(M[r][col]) > std::abs(M[piv][col])) piv = r;
                                    }
                                    if (std::abs(M[piv][col]) < 1e-18) { solved = false; break; }
                                    if (piv != col) {
                                        for (int c = col; c < 4; ++c) std::swap(M[col][c], M[piv][c]);
                                    }
                                    const double inv = 1.0 / M[col][col];
                                    for (int c = col; c < 4; ++c) M[col][c] *= inv;
                                    for (int r = 0; r < 3; ++r) {
                                        if (r == col) continue;
                                        const double f = M[r][col];
                                        for (int c = col; c < 4; ++c) M[r][c] -= f * M[col][c];
                                    }
                                }
                                if (solved && std::isfinite(M[2][3]) && M[2][3] >= -6.0 && M[2][3] <= 0.5) {
                                    a_along = M[2][3];
                                }
                            }
                        }

                        const Vec3d a_world = rolling
                            ? Vec3d{a_along * spin_flight_dir[0], a_along * spin_flight_dir[1], 0.0}
                            : Vec3d{0.0, 0.0, -pcfg.gravity_mps2};
                        const Vec3d a_cam0 = MatMulVec(MatTranspose(rig.R_world_from_cam0), a_world);

                        const double n_u = static_cast<double>(u_idxs.size());
                        double sum_t = 0.0, sum_t2 = 0.0;
                        Vec3d sum_y = {0.0, 0.0, 0.0};
                        Vec3d sum_ty = {0.0, 0.0, 0.0};
                        for (size_t k : u_idxs) {
                            const double t = pm.relative_dt_us[k] * 1e-6;
                            const double ht2 = 0.5 * t * t;
                            sum_t += t;
                            sum_t2 += t * t;
                            const Vec3d& p = matched[k].pt.point_cam0_m;
                            const Vec3d y = {p[0] - ht2 * a_cam0[0], p[1] - ht2 * a_cam0[1], p[2] - ht2 * a_cam0[2]};
                            for (int a = 0; a < 3; ++a) {
                                sum_y[a] += y[a];
                                sum_ty[a] += t * y[a];
                            }
                        }
                        const double det_m = n_u * sum_t2 - sum_t * sum_t;
                        if (std::isfinite(det_m) && det_m > 1e-12) {
                            Vec3d p0_c0{}, v0_c0{};
                            for (int a = 0; a < 3; ++a) {
                                p0_c0[a] = (sum_t2 * sum_y[a] - sum_t * sum_ty[a]) / det_m;
                                v0_c0[a] = (n_u * sum_ty[a] - sum_t * sum_y[a]) / det_m;
                            }
                            double sq_err = 0.0;
                            for (size_t k : u_idxs) {
                                const double t = pm.relative_dt_us[k] * 1e-6;
                                const double ht2 = 0.5 * t * t;
                                const Vec3d& p = matched[k].pt.point_cam0_m;
                                for (int a = 0; a < 3; ++a) {
                                    const double e = (p0_c0[a] + v0_c0[a] * t + ht2 * a_cam0[a]) - p[a];
                                    sq_err += e * e;
                                }
                            }
                            const double rms_3d_m = std::sqrt(sq_err / n_u);
                            if (std::isfinite(rms_3d_m) && rms_3d_m <= 0.0025) {
                                for (size_t k = 0; k < n_m; ++k) {
                                    if (!std::isfinite(pm.relative_dt_us[k])) continue;
                                    const double t = pm.relative_dt_us[k] * 1e-6;
                                    const double ht2 = 0.5 * t * t;
                                    const Vec3d P0_f = {
                                        p0_c0[0] + v0_c0[0] * t + ht2 * a_cam0[0],
                                        p0_c0[1] + v0_c0[1] * t + ht2 * a_cam0[1],
                                        p0_c0[2] + v0_c0[2] * t + ht2 * a_cam0[2],
                                    };
                                    const Vec3d RP0 = MatMulVec(rig.R_10, P0_f);
                                    const Vec3d P1_f = {RP0[0] + rig.t_10[0], RP0[1] + rig.t_10[1], RP0[2] + rig.t_10[2]};
                                    const auto& d0 = work_det0[matched[k].idx0];
                                    const auto& d1 = work_det1[matched[k].idx1];
                                    if (P0_f[2] > 0.05) {
                                        const Vec2d uv0 = ProjectDistortedPixel(rig.cam0, P0_f);
                                        if (std::isfinite(uv0[0]) && std::isfinite(uv0[1]) &&
                                            std::hypot(uv0[0] - d0.cx_px, uv0[1] - d0.cy_px) <= 2.5) {
                                            traj0[k] = uv0;
                                        }
                                    }
                                    if (P1_f[2] > 0.05) {
                                        const Vec2d uv1 = ProjectDistortedPixel(rig.cam1, P1_f);
                                        if (std::isfinite(uv1[0]) && std::isfinite(uv1[1]) &&
                                            std::hypot(uv1[0] - d1.cx_px, uv1[1] - d1.cy_px) <= 2.5) {
                                            traj1[k] = uv1;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // 2) Rig-parameterized strobe 3D position L_cam (configured world position if present,
                //    else calibrated camera midpoint shifted +27 mm along mean camera +Z optical axis).
                Vec3d L_cam[2] = {{0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
                const std::optional<Vec3d> strobe_w_opt =
                    cfg.strobe_world_m.has_value() ? cfg.strobe_world_m : rig.strobe_world_m;
                const Vec3d c1_in_0 = MatMulVec(MatTranspose(rig.R_10),
                                                {-rig.t_10[0], -rig.t_10[1], -rig.t_10[2]});
                if (rig.world_registered) {
                    const Vec3d& t_w0 = rig.t_world_cam0;
                    const Vec3d rc1 = MatMulVec(rig.R_world_from_cam0, c1_in_0);
                    const Vec3d t_w1 = {rc1[0] + t_w0[0], rc1[1] + t_w0[1], rc1[2] + t_w0[2]};
                    Vec3d L_w{};
                    if (strobe_w_opt.has_value()) {
                        L_w = *strobe_w_opt;
                    } else {
                        const Vec3d mid_w = {0.5 * (t_w0[0] + t_w1[0]),
                                             0.5 * (t_w0[1] + t_w1[1]),
                                             0.5 * (t_w0[2] + t_w1[2])};
                        const Vec3d fwd_raw = {
                            rig.R_world_from_cam0[0][2] + R_world_from_cam1[0][2],
                            rig.R_world_from_cam0[1][2] + R_world_from_cam1[1][2],
                            rig.R_world_from_cam0[2][2] + R_world_from_cam1[2][2],
                        };
                        const double fn = VecNorm(fwd_raw);
                        const Vec3d fwd_w = (fn > 1e-9)
                            ? Vec3d{fwd_raw[0] / fn, fwd_raw[1] / fn, fwd_raw[2] / fn}
                            : Vec3d{0.0, 1.0, 0.0};
                        L_w = {mid_w[0] + 0.027 * fwd_w[0],
                               mid_w[1] + 0.027 * fwd_w[1],
                               mid_w[2] + 0.027 * fwd_w[2]};
                    }
                    L_cam[0] = MatMulVec(MatTranspose(rig.R_world_from_cam0),
                                         {L_w[0] - t_w0[0], L_w[1] - t_w0[1], L_w[2] - t_w0[2]});
                    L_cam[1] = MatMulVec(MatTranspose(R_world_from_cam1),
                                         {L_w[0] - t_w1[0], L_w[1] - t_w1[1], L_w[2] - t_w1[2]});
                } else {
                    const Vec3d mid_0 = {0.5 * c1_in_0[0], 0.5 * c1_in_0[1], 0.5 * c1_in_0[2]};
                    const Vec3d fwd_raw = {rig.R_10[2][0], rig.R_10[2][1], 1.0 + rig.R_10[2][2]};
                    const double fn = VecNorm(fwd_raw);
                    const Vec3d fwd_0 = (fn > 1e-9)
                        ? Vec3d{fwd_raw[0] / fn, fwd_raw[1] / fn, fwd_raw[2] / fn}
                        : Vec3d{0.0, 0.0, 1.0};
                    L_cam[0] = {mid_0[0] + 0.027 * fwd_0[0],
                                mid_0[1] + 0.027 * fwd_0[1],
                                mid_0[2] + 0.027 * fwd_0[2]};
                    const Vec3d rl = MatMulVec(rig.R_10, L_cam[0]);
                    L_cam[1] = {rl[0] + rig.t_10[0], rl[1] + rig.t_10[1], rl[2] + rig.t_10[2]};
                }

                // 3) Clean same-camera pair selection matching extract_crops_v2.py exactly
                struct ZeroMlPairCand {
                    int role_i = 0;
                    size_t obs_i = 0;
                    size_t obs_j = 0;
                    bool consecutive = true;
                    double dt_sec = 0.0;
                    Vec2d c1_uv{};
                    Vec2d c2_uv{};
                    double r1_px = 0.0;
                    double r2_px = 0.0;
                    Vec3d X1{};
                    Vec3d X2{};
                    Mat3d R_c_S1{};
                    Mat3d R_c_S2{};
                    double d1_m = 0.0;
                    double d2_m = 0.0;
                    Mat3d A_left{};
                    Mat3d A_right{};
                };

                const double eff_max_dt_ms = rolling ? 25.0 : 15.0;
                const size_t max_obs_idx = rolling ? std::min<size_t>(n_m, 5u) : n_m;
                std::vector<ZeroMlPairCand> cands;

                auto crop_ray_pose = [](const CameraIntrinsics& cam,
                                        const Vec2d& uv,
                                        const Vec3d& orig_pos_cam_m,
                                        Vec3d& X_aligned_out,
                                        Mat3d& R_c_S_out,
                                        double& dist_m_out) {
                    dist_m_out = VecNorm(orig_pos_cam_m);
                    const Vec2d nd = UndistortToNormalized(cam, uv);
                    const double inv = 1.0 / std::sqrt(nd[0] * nd[0] + nd[1] * nd[1] + 1.0);
                    const Vec3d rc = {nd[0] * inv, nd[1] * inv, inv};
                    X_aligned_out = {dist_m_out * rc[0], dist_m_out * rc[1], dist_m_out * rc[2]};
                    R_c_S_out = BuildCameraFromMidSpinBasis(rc, rc);
                };

                for (size_t i = 0; i < max_obs_idx; ++i) {
                    for (size_t j = i + 1u; j < max_obs_idx; ++j) {
                        const double dt_ms = (pm.relative_dt_us[j] - pm.relative_dt_us[i]) * 1e-3;
                        if (!std::isfinite(dt_ms) || dt_ms <= 1e-3 || dt_ms > eff_max_dt_ms) continue;
                        for (int role_i = 0; role_i < 2; ++role_i) {
                            const auto& all_d = (role_i == 0) ? work_det0 : work_det1;
                            const size_t di = (role_i == 0) ? matched[i].idx0 : matched[i].idx1;
                            const size_t dj = (role_i == 0) ? matched[j].idx0 : matched[j].idx1;
                            const auto& d1 = all_d[di];
                            const auto& d2 = all_d[dj];
                            if (d1.clipped || d2.clipped) continue;
                            if (!std::isfinite(d1.blur_px) || !std::isfinite(d2.blur_px) ||
                                d1.blur_px < 0.0 || d2.blur_px < 0.0 ||
                                std::max(d1.blur_px, d2.blur_px) > 10.0) {
                                continue;
                            }
                            if (!std::isfinite(d1.texture_score) || !std::isfinite(d2.texture_score) ||
                                std::min(d1.texture_score, d2.texture_score) < 0.15) {
                                continue;
                            }
                            const double ov = CircleOverlapFraction(d1, d2);
                            const double nb = MaxSameFrameNeighborOverlap(all_d, di, dj);
                            if (ov > 0.10 || nb > 0.25) continue;

                            const auto& tvec = (role_i == 0) ? traj0 : traj1;
                            const Vec2d c1_uv = tvec[i].value_or(Vec2d{d1.cx_px, d1.cy_px});
                            const Vec2d c2_uv = tvec[j].value_or(Vec2d{d2.cx_px, d2.cy_px});
                            const CameraIntrinsics& cam = (role_i == 0) ? rig.cam0 : rig.cam1;
                            const Vec3d& p1_orig = (role_i == 0) ? matched[i].pt.point_cam0_m : matched[i].pt.point_cam1_m;
                            const Vec3d& p2_orig = (role_i == 0) ? matched[j].pt.point_cam0_m : matched[j].pt.point_cam1_m;
                            const Mat3d& R_wc = (role_i == 0) ? rig.R_world_from_cam0 : R_world_from_cam1;

                            ZeroMlPairCand cand{};
                            cand.role_i = role_i;
                            cand.obs_i = i;
                            cand.obs_j = j;
                            cand.consecutive = (j == i + 1u);
                            cand.dt_sec = dt_ms * 1e-3;
                            cand.c1_uv = c1_uv;
                            cand.c2_uv = c2_uv;
                            cand.r1_px = d1.radius_px;
                            cand.r2_px = d2.radius_px;
                            crop_ray_pose(cam, c1_uv, p1_orig, cand.X1, cand.R_c_S1, cand.d1_m);
                            crop_ray_pose(cam, c2_uv, p2_orig, cand.X2, cand.R_c_S2, cand.d2_m);
                            if (!std::isfinite(cand.d1_m) || !std::isfinite(cand.d2_m) ||
                                cand.d1_m <= 2.0 * 0.021335 || cand.d2_m <= 2.0 * 0.021335) {
                                continue;
                            }
                            const Mat3d R_cm = BuildCameraFromMidSpinBasis(cand.X1, cand.X2);
                            const Mat3d R_v1 = MatMul(MatTranspose(R_cm), cand.R_c_S1);
                            const Mat3d R_v2 = MatMul(MatTranspose(R_cm), cand.R_c_S2);
                            const Mat3d R_wm = MatMul(R_wc, R_cm);
                            cand.A_left = MatMul(MatTranspose(R_v2), MatTranspose(R_wm));
                            cand.A_right = MatMul(R_wm, R_v1);
                            cands.push_back(cand);
                        }
                    }
                }

                std::sort(cands.begin(), cands.end(), [](const ZeroMlPairCand& a, const ZeroMlPairCand& b) {
                    if (a.consecutive != b.consecutive) return a.consecutive > b.consecutive;
                    if (a.dt_sec != b.dt_sec) return a.dt_sec < b.dt_sec;
                    if (a.obs_i != b.obs_i) return a.obs_i < b.obs_i;
                    if (a.obs_j != b.obs_j) return a.obs_j < b.obs_j;
                    return a.role_i < b.role_i;
                });
                if (cands.size() > 20u) cands.resize(20u);

                // 4) Build deduplicated ShotPackV2 with lossless pre-subtraction RAW12 >= 3900 sat crops
                v4_spin::ShotPackV2 pack{};
                pack.shot_id = bundle.event_key;
                pack.publish_eligible = out.publish_eligible;
                pack.is_putt = rolling;
                pack.trajectory_model = TrajectoryModelToStr(out.trajectory_model);
                pack.speed_mps = out.speed_mps.value_or(pm.speed_mps);
                pack.vla_deg = out.vla_deg.value_or(pm.vla_deg);
                pack.hla_deg = out.hla_deg.value_or(pm.hla_deg);
                pack.fdir = {spin_flight_dir[0], spin_flight_dir[1], spin_flight_dir[2]};

                const RawFrame* bg_f0 = (cfg.enable_bg_subtraction && bg_idx.has_value())
                    ? bundle.GetCamFrame(CameraRole::kCam0, *bg_idx) : nullptr;
                const RawFrame* bg_f1 = (cfg.enable_bg_subtraction && bg_idx.has_value())
                    ? bundle.GetCamFrame(CameraRole::kCam1, *bg_idx) : nullptr;
                const uint32_t h0_us = report.hold0_us;
                const uint32_t hr_us = report.hold_rest_us;

                std::map<std::pair<int, size_t>, int> key_to_uid;
                auto get_crop_uid = [&](int role_i, size_t obs_k, const Vec2d& uv, double r_px,
                                        const Vec3d& X_cam, const Mat3d& R_c_S, double dist_m) -> int {
                    const auto key = std::make_pair(role_i, obs_k);
                    const auto it = key_to_uid.find(key);
                    if (it != key_to_uid.end()) return it->second;

                    const CameraRole role = (role_i == 0) ? CameraRole::kCam0 : CameraRole::kCam1;
                    const uint8_t fi = matched[obs_k].frame_index;
                    const RawFrame* raw_f = bundle.GetCamFrame(role, fi);
                    if (!raw_f || !raw_f->valid) return -1;
                    const RawFrame* bg_f = (role_i == 0) ? bg_f0 : bg_f1;
                    const double bg_sc = (bg_f != nullptr)
                        ? ComputeBgSubtractionScale(fi, h0_us, hr_us) : 0.0;

                    int side = 0;
                    float cr = 0.0f;
                    float sat_thresh = 1e9f;
                    std::vector<float> buf;
                    if (!ExtractSquareBallCropLinearWithSat(
                            *raw_f, bg_f, bg_sc, uv[0], uv[1], r_px,
                            side, cr, sat_thresh, buf, 3900u, 1.05)) {
                        return -1;
                    }

                    const CameraIntrinsics& cam = (role_i == 0) ? rig.cam0 : rig.cam1;
                    v4_spin::RawCropV2 rc{};
                    rc.side = side;
                    rc.role = role_i;
                    rc.obs_idx = static_cast<int>(obs_k);
                    rc.radius_px = cr;
                    rc.sat_thresh_dn = sat_thresh;
                    rc.img = cv::Mat(side, side, CV_32FC1);
                    std::copy(buf.begin(), buf.end(), rc.img.ptr<float>(0));

                    auto& op = rc.optics;
                    op.valid = (cam.fx > 1.0 && cam.fy > 1.0 && side >= 8 && dist_m > 2.0 * 0.021335);
                    op.fx = cam.fx; op.fy = cam.fy; op.cx = cam.cx; op.cy = cam.cy;
                    op.k1 = cam.dist[0]; op.k2 = cam.dist[1];
                    op.p1 = cam.dist[2]; op.p2 = cam.dist[3]; op.k3 = cam.dist[4];
                    op.crop_cx_px = uv[0]; op.crop_cy_px = uv[1];
                    op.crop_side_px = static_cast<double>(side);
                    op.ball_dist_m = dist_m;
                    op.ball_radius_m = 0.021335;
                    for (int a = 0; a < 3; ++a) op.X_cam[a] = X_cam[a];
                    for (int r = 0; r < 3; ++r)
                        for (int c = 0; c < 3; ++c)
                            op.R_c_S[r * 3 + c] = R_c_S[static_cast<size_t>(r)][static_cast<size_t>(c)];
                    for (int a = 0; a < 3; ++a) op.L_cam[a] = L_cam[role_i][a];

                    const int uid = static_cast<int>(pack.crops.size());
                    pack.crops.push_back(std::move(rc));
                    key_to_uid[key] = uid;
                    return uid;
                };

                for (const auto& c : cands) {
                    const int u1 = get_crop_uid(c.role_i, c.obs_i, c.c1_uv, c.r1_px, c.X1, c.R_c_S1, c.d1_m);
                    const int u2 = get_crop_uid(c.role_i, c.obs_j, c.c2_uv, c.r2_px, c.X2, c.R_c_S2, c.d2_m);
                    if (u1 < 0 || u2 < 0) continue;
                    v4_spin::ObsMetaV2 om{};
                    om.role = c.role_i;
                    om.u1 = u1;
                    om.u2 = u2;
                    om.obs_idx1 = static_cast<int>(c.obs_i);
                    om.obs_idx2 = static_cast<int>(c.obs_j);
                    om.consecutive = c.consecutive;
                    om.dt_sec = c.dt_sec;
                    for (int r = 0; r < 3; ++r) {
                        for (int col = 0; col < 3; ++col) {
                            om.A_left[r * 3 + col] = c.A_left[static_cast<size_t>(r)][static_cast<size_t>(col)];
                            om.A_right[r * 3 + col] = c.A_right[static_cast<size_t>(r)][static_cast<size_t>(col)];
                        }
                    }
                    pack.obs.push_back(om);
                }

                // 5) Solve with relief_dft_aniso, c48 / f80, max_obs = 8 + stereo-conflict veto (>650 RPM)
                if (pack.obs.empty()) {
                    out.spin_source = "WITHHELD_ZERO_ML_NO_CLEAN_PAIRS";
                    out.spin_rejection_reasons.push_back("ZERO_ML_NO_CLEAN_PAIRS");
                } else {
                    v4_spin::SolveConfigV2 zcfg{};
                    zcfg.mode = v4_spin::FeatureMode::kPinholeReliefDftAniso;
                    zcfg.coarse_size = 48;
                    zcfg.fine_size = 80;
                    zcfg.max_obs = 8;

                    v4_spin::detail::PreparedShot prepped{};
                    const v4_spin::SolveResultV2 zres = v4_spin::solve_shot_v2(pack, zcfg, &prepped);

                    bool stereo_conflict_vetoed = false;
                    if (zres.locked) {
                        const auto sel_obs = v4_spin::select_shot_obs_indices(pack, zcfg);
                        size_t n_c0 = 0u, n_c1 = 0u;
                        for (int oi : sel_obs) {
                            if (pack.obs[static_cast<size_t>(oi)].role == 0) ++n_c0;
                            else ++n_c1;
                        }
                        if (n_c0 > 0u && n_c1 > 0u) {
                            const double sdiff = v4_spin::compute_independent_stereo_diff_rpm(
                                pack, zcfg, nullptr, nullptr, &prepped);
                            stereo_conflict_vetoed = !CheckZeroMlStereoAgreement(
                                out, sdiff, cfg.zero_ml_stereo_conflict_max_rpm);
                        }
                    }

                    if (zres.locked && !stereo_conflict_vetoed) {
                        const bool rpm_ok =
                            std::isfinite(zres.backspin_rpm) && std::abs(zres.backspin_rpm) <= 50000.0 &&
                            std::isfinite(zres.sidespin_rpm) && std::abs(zres.sidespin_rpm) <= 50000.0 &&
                            std::isfinite(zres.riflespin_rpm) && std::abs(zres.riflespin_rpm) <= 50000.0 &&
                            std::isfinite(zres.total_spin_rpm) && zres.total_spin_rpm <= 50000.0 &&
                            (!cfg.is_putt_mode || zres.total_spin_rpm <= cfg.spin_cfg.PuttRpmLimit() + 1e-6);
                        if (rpm_ok) {
                            out.validity.spin = true;
                            out.back_spin_rpm = static_cast<int>(std::llround(zres.backspin_rpm));
                            out.side_spin_rpm = static_cast<int>(std::llround(zres.sidespin_rpm));
                            out.rifle_spin_rpm = static_cast<int>(std::llround(zres.riflespin_rpm));
                            out.total_spin_rpm = zres.total_spin_rpm;
                            out.effective_2d_spin_rpm = std::hypot(zres.backspin_rpm, zres.sidespin_rpm);
                            out.omega_world_rad_s = Vec3d{zres.omega.x, zres.omega.y, zres.omega.z};
                            out.spin_source = (zres.n_cam0_agree >= 1 && zres.n_cam1_agree >= 1)
                                ? "ZERO_ML_RELIEF_STEREO"
                                : "ZERO_ML_RELIEF_SOLO";
                            if (rolling && pm.speed_mps > 0.05 && std::isfinite(pure_roll_rpm)) {
                                const double ratio = -zres.backspin_rpm / pure_roll_rpm;
                                if (std::isfinite(ratio)) out.putt_roll_spin_ratio = ratio;
                            }
                        } else {
                            out.spin_source = "WITHHELD_ZERO_ML_RPM_RANGE";
                            out.spin_rejection_reasons.push_back("ZERO_ML_RPM_RANGE_INVALID");
                        }
                    } else if (!stereo_conflict_vetoed) {
                        std::string src = zres.spin_source;
                        if (src.rfind("WITHHELD_", 0) == 0) {
                            out.spin_source = "WITHHELD_ZERO_ML_" + src.substr(9);
                        } else if (src.empty() || src == "NONE" || src == "NOT_PUBLISHABLE") {
                            out.spin_source = "WITHHELD_ZERO_ML_NO_LOCK";
                        } else {
                            out.spin_source = "WITHHELD_ZERO_ML_" + src;
                        }
                        out.spin_rejection_reasons.push_back(out.spin_source);
                    }
                }
                out.spin_solve_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_zspin0).count();
#endif
            }

            // Legacy opt-in SpinCNN same-camera spin estimation (strictly CAM0-CAM0 or CAM1-CAM1).
            // Strict 3-tier hierarchy (SW-1 / SW-2 / SW-3):
            //   Tier 1: PASS1_STEREO_AGREED / PASS1_INTERVAL_RESOLVED / PASS2_C4_STEREO_{AGREED,SEEDED}
            //   Tier 2: Multi-interval / stereo joint world-omega unwrapper (ONLY tier allowed to unwrap aliases)
            //   Tier 3: Guard-C solo lock (non-aliased dt, score >= 0.52, peak_margin >= 0.10, forward backspin >= 0)
            if (run_legacy_spin) {
                const Mat3d R_world_from_cam1 = MatMul(rig.R_world_from_cam0, MatTranspose(rig.R_10));
                SpinGateConfig eff_spin_cfg = cfg.spin_cfg;
                // Neither a mic trigger nor an optical roll alone proves a low-spin putt.
                // Do not assume the prior if even pure roll at f0 would exceed it.
                const bool rolling = out.trajectory_model == TrajectoryModel::kMatRolling;
                const double pure_roll_rpm = (pm.speed_mps / 0.021335) * (60.0 / (2.0 * kPi));
                eff_spin_cfg.is_putt_mode = cfg.is_putt_mode && rolling &&
                    pure_roll_rpm <= eff_spin_cfg.PuttRpmLimit() + 1e-6;
                const bool allow_wide_forward_roll =
                    rolling ||
                    (out.trajectory_model == TrajectoryModel::kAmbiguousRollVsFlight &&
                     out.validity.speed && out.speed_mps.has_value() &&
                     std::isfinite(*out.speed_mps) && *out.speed_mps < 5.0);
                // 2 m/s pure roll already turns 64.45 degrees in 12 ms. For
                // explicit rolling putts search the same extent in both signs;
                // keep the 55-degree optical-roll and 24-degree flight limits.
                const double reverse_z_deg = eff_spin_cfg.is_putt_mode ? kDefaultSpinForwardZDeg
                    : (allow_wide_forward_roll ? kRollingPuttSpinReverseZDeg : kDefaultSpinReverseZDeg);
                const SpinShotHint spin_hint{
                    out.trajectory_model,
                    allow_wide_forward_roll,
                    reverse_z_deg,
                    kDefaultSpinForwardZDeg,
                };
                const bool is_forward_airborne_shot =
                    (out.trajectory_model == TrajectoryModel::kAirborneBallistic) &&
                    out.validity.vla && out.vla_deg.has_value() &&
                    std::isfinite(*out.vla_deg) && *out.vla_deg >= 0.0 &&
                    out.validity.speed && out.speed_mps.has_value() &&
                    std::isfinite(*out.speed_mps) && *out.speed_mps >= 5.0;
                const bool is_fast_airborne_shot =
                    is_forward_airborne_shot &&
                    out.speed_mps.has_value() && std::isfinite(*out.speed_mps) && *out.speed_mps >= 10.0 &&
                    out.vla_deg.has_value() && std::isfinite(*out.vla_deg) && *out.vla_deg >= 3.0;

                struct CamSpinCand {
                    CameraRole role;
                    size_t idx1;
                    size_t idx2;
                    const std::vector<BallDetection2D>& all_dets;
                    const BallDetection2D& det1;
                    const BallDetection2D& det2;
                    Vec3d pos1_m;
                    Vec3d pos2_m;
                    Mat3d R_world_from_cam;
                };
                auto make_cam_cand = [&](int ci, size_t obs_i, size_t obs_j) -> CamSpinCand {
                    const auto& mA = matched[obs_i];
                    const auto& mB = matched[obs_j];
                    if (ci == 0) {
                        return {CameraRole::kCam0, mA.idx0, mB.idx0, work_det0,
                                work_det0[mA.idx0], work_det0[mB.idx0],
                                mA.pt.point_cam0_m, mB.pt.point_cam0_m, rig.R_world_from_cam0};
                    }
                    return {CameraRole::kCam1, mA.idx1, mB.idx1, work_det1,
                            work_det1[mA.idx1], work_det1[mB.idx1],
                            mA.pt.point_cam1_m, mB.pt.point_cam1_m, R_world_from_cam1};
                };
                auto build_spin_input = [&](const CamSpinCand& c, double dt_sec) {
                    SameCameraSpinInput spin_in{};
                    spin_in.role_1 = c.role;
                    spin_in.role_2 = c.role;
                    spin_in.R_world_from_camera = c.R_world_from_cam;
                    spin_in.ball_pos_cam_1_m = c.pos1_m;
                    spin_in.ball_pos_cam_2_m = c.pos2_m;
                    spin_in.dt_sec = dt_sec;
                    spin_in.flight_dir_horiz_world = spin_flight_dir;
                    spin_in.quality.texture_score =
                        (!std::isfinite(c.det1.texture_score) || !std::isfinite(c.det2.texture_score))
                            ? std::numeric_limits<double>::quiet_NaN()
                            : std::min(c.det1.texture_score, c.det2.texture_score);
                    spin_in.quality.overlap_fraction = CircleOverlapFraction(c.det1, c.det2);
                    spin_in.quality.neighbor_overlap_fraction =
                        MaxSameFrameNeighborOverlap(c.all_dets, c.idx1, c.idx2);
                    spin_in.quality.clipped = c.det1.clipped || c.det2.clipped;
                    // Propagate NaN (unknown blur) fail-closed instead of letting std::max swallow it.
                    spin_in.quality.blur_px =
                        (!std::isfinite(c.det1.blur_px) || !std::isfinite(c.det2.blur_px))
                            ? std::numeric_limits<double>::quiet_NaN()
                            : std::max(c.det1.blur_px, c.det2.blur_px);
                    return spin_in;
                };

                auto stereo_omega_agree = [&](const SpinEstimateResult& a,
                                              const SpinEstimateResult& b,
                                              double& diff_rpm_out) -> bool {
                    diff_rpm_out = SpinOmegaDifferenceRpm3D(a, b);
                    const double max_tot = std::max(a.total_spin_rpm, b.total_spin_rpm);
                    const double tol_rpm = std::max(
                        cfg.spin_stereo_min_diff_rpm,
                        cfg.spin_stereo_rel_diff_frac * max_tot);
                    return std::isfinite(diff_rpm_out) && diff_rpm_out <= tol_rpm;
                };

                struct PairwisePeakSeed {
                    CameraRole role = CameraRole::kCam0;
                    size_t obs_i = 0;
                    size_t obs_j = 0;
                    Mat3d R_mid = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
                    float score = -1.0f;
                };
                struct SoloCandidate {
                    size_t pair_idx = 0;
                    CameraRole role = CameraRole::kCam0;
                    double dt_sec = 0.0;
                    bool aliased_dt = false;
                    float match_score = -2.0f;
                    float peak_margin = std::numeric_limits<float>::quiet_NaN();
                    size_t det_idx1 = 0;
                    size_t det_idx2 = 0;
                    Vec3d v1_deg{};
                    Vec3d v2_deg{};
                    SameCameraSpinInput in{};
                    SpinEstimateResult est{};
                    std::string source;
                };
                struct StereoAgreedCand {
                    bool present = false;
                    float max_score = -2.0f;
                    float min_score = -2.0f;
                    double dt_sec = std::numeric_limits<double>::infinity();
                    double diff_3d = 0.0;
                    bool resolved_prior_conflict = false;
                    SpinEstimateResult est{};
                };

                std::vector<PairwisePeakSeed> pairwise_peak_seeds;
                std::vector<SoloCandidate> pass1_solo_candidates;
                std::vector<SoloCandidate> pass2_solo_candidates;
                StereoAgreedCand best_pass1_stereo{};

                bool have_best = false;
                SpinEstimateResult best_est{};
                bool have_conflict = false;
                bool conflict_aliased = false;
                SpinEstimateResult conflict_a{}, conflict_b{};
                double conflict_diff_rpm = 0.0;
                bool saw_aliased_pass1_unresolved = false;

                // --- Stage A: Pass-1 Stage-1 CNN across ALL consecutive pairs (shortest dt first) ---
                // Never break early on an uncorroborated PASS1_SINGLE_VIEW hit (SW-1):
                // evaluate all consecutive pairs (shortest dt first so PIV pairs run first)
                // so a later PASS1_STEREO_AGREED pair always wins.
                if (spin_predict_fn) {
                    struct Pass1PairOrder {
                        size_t pair_idx = 0;
                        double dt_sec = 0.0;
                    };
                    std::vector<Pass1PairOrder> pass1_pairs;
                    pass1_pairs.reserve(matched.size() - 1u);
                    for (size_t pair_idx = 0; pair_idx + 1 < matched.size(); ++pair_idx) {
                        const double dt_sec = (pm.relative_dt_us[pair_idx + 1] - pm.relative_dt_us[pair_idx]) * 1e-6;
                        if (!std::isfinite(dt_sec) || dt_sec <= 1e-6) continue;
                        pass1_pairs.push_back(Pass1PairOrder{pair_idx, dt_sec});
                    }
                    std::sort(pass1_pairs.begin(), pass1_pairs.end(),
                              [](const Pass1PairOrder& a, const Pass1PairOrder& b) {
                                  if (a.dt_sec != b.dt_sec) return a.dt_sec < b.dt_sec;
                                  return a.pair_idx < b.pair_idx;
                              });

                    for (const auto& p1o : pass1_pairs) {
                        const size_t pair_idx = p1o.pair_idx;
                        const double dt_sec = p1o.dt_sec;
                        const bool aliased_dt = IsSingleIntervalSpinAliased(dt_sec, eff_spin_cfg);

                        const CamSpinCand cands[2] = {
                            make_cam_cand(0, pair_idx, pair_idx + 1),
                            make_cam_cand(1, pair_idx, pair_idx + 1),
                        };

                        bool cam_valid[2] = {false, false};
                        bool pre_ok[2] = {false, false};
                        SameCameraSpinInput ins[2]{};
                        SpinPredictionOutput sps[2]{};
                        SpinEstimateResult ests[2]{};
                        std::pair<Vec3d, Vec3d> views[2]{};
                        for (int ci = 0; ci < 2; ++ci) {
                            ins[ci] = build_spin_input(cands[ci], dt_sec);
                            pre_ok[ci] = PassesSpinPreGates(ins[ci], cfg.spin_cfg);
                            if (pre_ok[ci]) {
                                views[ci] = ComputeContinuousMidpointViewOffsetsDeg(cands[ci].pos1_m, cands[ci].pos2_m);
                            }
                        }
                        if (cfg.enable_parallel_cam_spin && pre_ok[0] && pre_ok[1]) {
                            std::exception_ptr exc0;
                            std::exception_ptr exc1;
                            struct ThreadJoinGuard {
                                std::thread th;
                                ~ThreadJoinGuard() { if (th.joinable()) th.join(); }
                            } guard{std::thread([&]() noexcept {
                                try {
                                    sps[1] = spin_predict_fn(
                                        cands[1].role, cands[1].det1, cands[1].det2,
                                        views[1].first, views[1].second, spin_hint);
                                } catch (...) {
                                    exc1 = std::current_exception();
                                }
                            })};
                            try {
                                sps[0] = spin_predict_fn(
                                    cands[0].role, cands[0].det1, cands[0].det2,
                                    views[0].first, views[0].second, spin_hint);
                            } catch (...) {
                                exc0 = std::current_exception();
                            }
                            if (guard.th.joinable()) guard.th.join();
                            if (exc0) std::rethrow_exception(exc0);
                            if (exc1) std::rethrow_exception(exc1);
                        } else {
                            for (int ci = 0; ci < 2; ++ci) {
                                if (!pre_ok[ci]) continue;
                                sps[ci] = spin_predict_fn(
                                    cands[ci].role, cands[ci].det1, cands[ci].det2,
                                    views[ci].first, views[ci].second, spin_hint);
                            }
                        }
                        for (int ci = 0; ci < 2; ++ci) {
                            if (!pre_ok[ci]) continue;
                            // An out-of-range principal rotation can still seed an aliased
                            // 2*pi*k branch. It must never become a Pass-1 lock.
                            if (aliased_dt) {
                                for (const auto& peak : sps[ci].extra_peaks) {
                                    if (std::isfinite(peak.score) && IsValidProperRotationMatrix(peak.R)) {
                                        pairwise_peak_seeds.push_back(PairwisePeakSeed{
                                            cands[ci].role, pair_idx, pair_idx + 1, peak.R, peak.score});
                                    }
                                }
                            }
                            if (!sps[ci].ok) continue;

                            ins[ci].R_mid = sps[ci].R_mid;
                            ins[ci].quality.match_score = sps[ci].match_score;
                            if (std::isfinite(sps[ci].match_score) &&
                                IsValidProperRotationMatrix(ins[ci].R_mid) &&
                                IsValidProperRotationMatrix(ins[ci].R_world_from_camera)) {
                                pairwise_peak_seeds.push_back(PairwisePeakSeed{
                                    cands[ci].role, pair_idx, pair_idx + 1, ins[ci].R_mid, sps[ci].match_score});
                            }
                            ests[ci] = EstimateSameCameraSpin(ins[ci], eff_spin_cfg);
                            if (ests[ci].valid) {
                                cam_valid[ci] = true;
                                if (aliased_dt) saw_aliased_pass1_unresolved = true;
                            }
                        }

                        if (cam_valid[0] && cam_valid[1]) {
                            double diff_3d = 0.0;
                            const bool agreed = stereo_omega_agree(ests[0], ests[1], diff_3d);
                            if (spin_extra_cbs.trace_pair) {
                                spin_extra_cbs.trace_pair("STAGE1", pair_idx, dt_sec, diff_3d, !agreed);
                            }
                            if (agreed) {
                                if (!aliased_dt) {
                                    const int winner = (sps[0].match_score >= sps[1].match_score) ? 0 : 1;
                                    const float max_sc = std::max(sps[0].match_score, sps[1].match_score);
                                    const float min_sc = std::min(sps[0].match_score, sps[1].match_score);
                                    const bool better = !best_pass1_stereo.present ||
                                        (max_sc > best_pass1_stereo.max_score) ||
                                        (max_sc == best_pass1_stereo.max_score && min_sc > best_pass1_stereo.min_score) ||
                                        (max_sc == best_pass1_stereo.max_score && min_sc == best_pass1_stereo.min_score &&
                                         dt_sec < best_pass1_stereo.dt_sec);
                                    if (better) {
                                        best_pass1_stereo.present = true;
                                        best_pass1_stereo.max_score = max_sc;
                                        best_pass1_stereo.min_score = min_sc;
                                        best_pass1_stereo.dt_sec = dt_sec;
                                        best_pass1_stereo.diff_3d = diff_3d;
                                        best_pass1_stereo.resolved_prior_conflict = have_conflict;
                                        best_pass1_stereo.est = ests[winner];
                                    }
                                }
                            } else if ((!have_conflict || (conflict_aliased && !aliased_dt)) &&
                                       !best_pass1_stereo.present) {
                                have_conflict = true;
                                conflict_aliased = aliased_dt;
                                conflict_a = ests[0];
                                conflict_b = ests[1];
                                conflict_diff_rpm = diff_3d;
                                out.spin_rejection_reasons.push_back("PASS1_STEREO_DISAGREEMENT");
                            }
                        } else if (spin_extra_cbs.trace_pair) {
                            spin_extra_cbs.trace_pair("STAGE1", pair_idx, dt_sec, std::nullopt, false);
                        }
                        if (cam_valid[0] != cam_valid[1]) {
                            const int ci = cam_valid[0] ? 0 : 1;
                            pass1_solo_candidates.push_back(SoloCandidate{
                                pair_idx, cands[ci].role, dt_sec, aliased_dt,
                                sps[ci].match_score, sps[ci].peak_margin,
                                cands[ci].idx1, cands[ci].idx2,
                                views[ci].first, views[ci].second,
                                ins[ci], ests[ci], "PASS1_SINGLE_VIEW"});
                        }
                    }
                }

                // --- Tier 1 (Pass-1 Stereo Agreed / Interval Resolved) ---
                if (best_pass1_stereo.present) {
                    have_best = true;
                    best_est = best_pass1_stereo.est;
                    out.spin_stereo_diff_3d_rpm = best_pass1_stereo.diff_3d;
                    out.spin_source = best_pass1_stereo.resolved_prior_conflict
                        ? "PASS1_INTERVAL_RESOLVED"
                        : "PASS1_STEREO_AGREED";
                } else if (have_conflict && !conflict_aliased) {
                    size_t matches_a = 0, matches_b = 0;
                    const SoloCandidate* best_a = nullptr;
                    const SoloCandidate* best_b = nullptr;
                    double best_da = 0.0, best_db = 0.0;
                    for (const auto& sc : pass1_solo_candidates) {
                        if (sc.aliased_dt) continue;
                        double da = 0.0, db = 0.0;
                        const bool ma = stereo_omega_agree(sc.est, conflict_a, da);
                        const bool mb = stereo_omega_agree(sc.est, conflict_b, db);
                        if (ma && !mb) {
                            ++matches_a;
                            if (!best_a || sc.match_score > best_a->match_score) {
                                best_a = &sc;
                                best_da = da;
                            }
                        } else if (mb && !ma) {
                            ++matches_b;
                            if (!best_b || sc.match_score > best_b->match_score) {
                                best_b = &sc;
                                best_db = db;
                            }
                        }
                    }
                    if (matches_a > 0 && matches_b == 0 && best_a != nullptr) {
                        have_best = true;
                        best_est = best_a->est;
                        out.spin_stereo_diff_3d_rpm = best_da;
                        out.spin_source = "PASS1_INTERVAL_RESOLVED";
                    } else if (matches_b > 0 && matches_a == 0 && best_b != nullptr) {
                        have_best = true;
                        best_est = best_b->est;
                        out.spin_stereo_diff_3d_rpm = best_db;
                        out.spin_source = "PASS1_INTERVAL_RESOLVED";
                    }
                }

                // Aliased observations are seeds only. Even mutually consistent Pass-1
                // rotations must pass Tier 2's measured correlation and distinct-peak gates.
                if (!have_best && have_conflict) {
                    out.spin_stereo_diff_3d_rpm = conflict_diff_rpm;
                    out.spin_source = "WITHHELD_STEREO_DISAGREEMENT";
                }

                // --- Stage C: Pass-2 C4 Wide Fallback (Tier-1 PASS2_C4_STEREO_* + seeding Tier 2/3) ---
                // Evaluates up to cfg.max_c4_stereo_pairs non-aliased stereo pairs (shortest dt first)
                // ahead of at most 1 shortest non-aliased solo pair. Tier-1 stereo agreement wins
                // immediately; solo C4 hits are queued for Tier 3 so Tier 2 runs first.
                // A3-C4: when Pass-1 hit a stereo conflict (have_conflict == true), still allow
                // stereo Pass-2 C4 pairs to resolve it via PASS2_C4_STEREO_{AGREED,SEEDED} while
                // keeping solo C4 evaluation and queueing strictly blocked.
                if (!have_best && spin_wide_fallback_fn) {
                    constexpr float kMinWideMargin = 0.08f;
                    constexpr float kMinCorrobScore = 0.35f;

                    struct Pass2PairEntry {
                        size_t pair_idx = 0;
                        double dt_sec = 0.0;
                        bool pre_ok[2] = {false, false};
                        bool is_stereo = false;
                    };
                    std::vector<Pass2PairEntry> p2_entries;
                    if (matched.size() >= 2u) {
                        p2_entries.reserve(matched.size() - 1u);
                    }
                    for (size_t pair_idx = 0; pair_idx + 1 < matched.size(); ++pair_idx) {
                        const double dt_sec = (pm.relative_dt_us[pair_idx + 1] - pm.relative_dt_us[pair_idx]) * 1e-6;
                        if (!std::isfinite(dt_sec) || dt_sec <= 1e-6) continue;
                        if (IsSingleIntervalSpinAliased(dt_sec, eff_spin_cfg)) continue;

                        const CamSpinCand cands[2] = {
                            make_cam_cand(0, pair_idx, pair_idx + 1),
                            make_cam_cand(1, pair_idx, pair_idx + 1),
                        };

                        Pass2PairEntry entry{};
                        entry.pair_idx = pair_idx;
                        entry.dt_sec = dt_sec;
                        for (int ci = 0; ci < 2; ++ci) {
                            const SameCameraSpinInput spin_in = build_spin_input(cands[ci], dt_sec);
                            entry.pre_ok[ci] = PassesSpinPreGates(spin_in, cfg.spin_cfg);
                        }
                        if (!entry.pre_ok[0] && !entry.pre_ok[1]) continue;
                        entry.is_stereo = entry.pre_ok[0] && entry.pre_ok[1];
                        p2_entries.push_back(entry);
                    }

                    std::sort(p2_entries.begin(), p2_entries.end(),
                              [](const Pass2PairEntry& a, const Pass2PairEntry& b) {
                                  if (a.is_stereo != b.is_stereo) return a.is_stereo && !b.is_stereo;
                                  if (a.dt_sec != b.dt_sec) return a.dt_sec < b.dt_sec;
                                  return a.pair_idx < b.pair_idx;
                              });

                    bool tried_solo_pair = false;
                    size_t tried_stereo_pairs = 0;

                    for (const auto& entry : p2_entries) {
                        if (tried_solo_pair && tried_stereo_pairs >= cfg.max_c4_stereo_pairs) break;
                        const bool is_stereo_pair = entry.is_stereo;
                        if (have_conflict && !is_stereo_pair) continue;
                        if (is_stereo_pair && tried_stereo_pairs >= cfg.max_c4_stereo_pairs) continue;
                        if (!is_stereo_pair && tried_solo_pair) continue;

                        const size_t pair_idx = entry.pair_idx;
                        const double dt_sec = entry.dt_sec;
                        const CamSpinCand cands[2] = {
                            make_cam_cand(0, pair_idx, pair_idx + 1),
                            make_cam_cand(1, pair_idx, pair_idx + 1),
                        };

                        const bool pre_ok[2] = {entry.pre_ok[0], entry.pre_ok[1]};
                        SameCameraSpinInput ins[2]{};
                        for (int ci = 0; ci < 2; ++ci) {
                            if (pre_ok[ci]) {
                                ins[ci] = build_spin_input(cands[ci], dt_sec);
                            }
                        }

                        SpinPredictionOutput sps[2]{};
                        SpinEstimateResult ests[2]{};
                        std::pair<Vec3d, Vec3d> views[2]{};
                        SpinGateConfig corrob_cfg = eff_spin_cfg;
                        corrob_cfg.min_match_score = std::min(cfg.spin_cfg.min_match_score, kMinCorrobScore);
                        auto eval_cam = [&](int ci, const Mat3d* seed_mid) {
                            sps[ci] = spin_wide_fallback_fn(
                                cands[ci].role, cands[ci].det1, cands[ci].det2,
                                views[ci].first, views[ci].second, seed_mid, spin_hint);
                            ests[ci] = {};
                            if (sps[ci].ok) {
                                ins[ci].R_mid = sps[ci].R_mid;
                                ins[ci].quality.match_score = sps[ci].match_score;
                                ests[ci] = EstimateSameCameraSpin(ins[ci], corrob_cfg);

                                // Backfill peak_margin for any unmeasured Pass-1 solo candidate on this pair.
                                if (seed_mid == nullptr && std::isfinite(sps[ci].peak_margin)) {
                                    for (auto& p1 : pass1_solo_candidates) {
                                        if (p1.pair_idx == pair_idx && p1.role == cands[ci].role &&
                                            !std::isfinite(p1.peak_margin)) {
                                            const double separation = So3GeodesicAngleDeg(sps[ci].R_mid, p1.in.R_mid);
                                            // A margin belongs to a specific rotation and score, not
                                            // to every estimate inside its 15-degree exclusion radius.
                                            if (separation < 1e-4 && sps[ci].match_score == p1.match_score) {
                                                p1.peak_margin = sps[ci].peak_margin;
                                            } else if (separation >= 15.0 && (p1.match_score - sps[ci].match_score) <
                                                       cfg.spin_cfg.min_solo_peak_margin) {
                                                p1.peak_margin = p1.match_score - sps[ci].match_score;
                                            }
                                        }
                                    }
                                }
                            }
                        };
                        for (int ci = 0; ci < 2; ++ci) {
                            if (!pre_ok[ci]) continue;
                            views[ci] = ComputeContinuousMidpointViewOffsetsDeg(
                                cands[ci].pos1_m, cands[ci].pos2_m);
                        }
                        if (cfg.enable_parallel_cam_spin && pre_ok[0] && pre_ok[1]) {
                            std::exception_ptr exc0;
                            std::exception_ptr exc1;
                            struct ThreadJoinGuard {
                                std::thread th;
                                ~ThreadJoinGuard() { if (th.joinable()) th.join(); }
                            } guard{std::thread([&]() noexcept {
                                try {
                                    sps[1] = spin_wide_fallback_fn(
                                        cands[1].role, cands[1].det1, cands[1].det2,
                                        views[1].first, views[1].second, nullptr, spin_hint);
                                } catch (...) {
                                    exc1 = std::current_exception();
                                }
                            })};
                            try {
                                sps[0] = spin_wide_fallback_fn(
                                    cands[0].role, cands[0].det1, cands[0].det2,
                                    views[0].first, views[0].second, nullptr, spin_hint);
                            } catch (...) {
                                exc0 = std::current_exception();
                            }
                            if (guard.th.joinable()) guard.th.join();
                            if (exc0) std::rethrow_exception(exc0);
                            if (exc1) std::rethrow_exception(exc1);
                            for (int ci = 0; ci < 2; ++ci) {
                                ests[ci] = {};
                                if (sps[ci].ok) {
                                    ins[ci].R_mid = sps[ci].R_mid;
                                    ins[ci].quality.match_score = sps[ci].match_score;
                                    ests[ci] = EstimateSameCameraSpin(ins[ci], corrob_cfg);
                                    if (std::isfinite(sps[ci].peak_margin)) {
                                        for (auto& p1 : pass1_solo_candidates) {
                                            if (p1.pair_idx == pair_idx && p1.role == cands[ci].role &&
                                                !std::isfinite(p1.peak_margin)) {
                                                const double separation = So3GeodesicAngleDeg(sps[ci].R_mid, p1.in.R_mid);
                                                if (separation < 1e-4 && sps[ci].match_score == p1.match_score) {
                                                    p1.peak_margin = sps[ci].peak_margin;
                                                } else if (separation >= 15.0 && (p1.match_score - sps[ci].match_score) <
                                                           cfg.spin_cfg.min_solo_peak_margin) {
                                                    p1.peak_margin = p1.match_score - sps[ci].match_score;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        } else {
                            for (int ci = 0; ci < 2; ++ci) {
                                if (!pre_ok[ci]) continue;
                                eval_cam(ci, nullptr);
                            }
                        }

                        auto local_rot_deg = [&](int ci) -> double {
                            const Mat3d R_v1 = SpinEulerDegToMatrix(views[ci].first);
                            const Mat3d R_v2 = SpinEulerDegToMatrix(views[ci].second);
                            // Invert ComposeSpinAtMidpoint: R_mid = R_v2 * R_local * R_v1^T
                            const Mat3d R_local = MatMul(MatMul(MatTranspose(R_v2), sps[ci].R_mid), R_v1);
                            return So3GeodesicAngleDeg(R_local, Mat3d{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}});
                        };
                        auto push_stage_c_reason_once = [&](const std::string& r) {
                            if (std::find(out.spin_rejection_reasons.begin(),
                                          out.spin_rejection_reasons.end(), r) ==
                                out.spin_rejection_reasons.end()) {
                                out.spin_rejection_reasons.push_back(r);
                            }
                        };
                        struct StageCGuardFlags {
                            bool reject_g1 = false;
                            bool reject_g2 = false;
                        };
                        auto evaluate_stage_c_guards = [&](int ci, bool stereo_agreed) -> StageCGuardFlags {
                            const auto& est = ests[ci];
                            const bool reject_g1 = is_forward_airborne_shot && est.back_spin_rpm < 0.0;
                            const bool reject_g2 = is_fast_airborne_shot &&
                                (est.total_spin_rpm < 600.0 ||
                                 (est.total_spin_rpm < 1000.0 && local_rot_deg(ci) < 6.0 &&
                                  (!stereo_agreed || local_rot_deg(1 - ci) < 6.0)));
                            return {reject_g1, reject_g2};
                        };
                        // Report actual vetoes, including a single lock blocked from seeding
                        // its peer or entering Tier 3. Only stereo agreement uses both local angles.
                        auto passes_stage_c_guards = [&](int ci, bool stereo_agreed) {
                            const StageCGuardFlags flags = evaluate_stage_c_guards(ci, stereo_agreed);
                            if (flags.reject_g1) push_stage_c_reason_once("PASS2_C4_NEGATIVE_BACKSPIN");
                            if (flags.reject_g2) push_stage_c_reason_once("PASS2_C4_NEAR_IDENTITY_ALIAS");
                            return !flags.reject_g1 && !flags.reject_g2;
                        };

                        bool pair_stereo_agreed = false;
                        if (is_stereo_pair) {
                            ++tried_stereo_pairs;
                            double last_diff_3d = 0.0;
                            bool compared = false;
                            bool used_seed = false;
                            auto check_stereo_agree = [&]() -> bool {
                                const bool both_valid = ests[0].valid && ests[1].valid &&
                                    std::isfinite(sps[0].peak_margin) && sps[0].peak_margin >= kMinWideMargin &&
                                    std::isfinite(sps[1].peak_margin) && sps[1].peak_margin >= kMinWideMargin &&
                                    std::max(sps[0].match_score, sps[1].match_score) >= cfg.spin_cfg.min_match_score;
                                compared = both_valid;
                                if (!both_valid) return false;
                                return stereo_omega_agree(ests[0], ests[1], last_diff_3d);
                            };

                            // Sensor-agnostic 3D stereo seed transfer: if one camera locked a distinct peak
                            // (margin >= 0.08) and the peer camera's coarse grid missed it, project the locked
                            // camera's exact 3D world rotation into the peer camera's midpoint frame as one seed.
                            if (!check_stereo_agree()) {
                                const Mat3d R_wm[2] = {
                                    MatMul(cands[0].R_world_from_cam, BuildCameraFromMidSpinBasis(cands[0].pos1_m, cands[0].pos2_m)),
                                    MatMul(cands[1].R_world_from_cam, BuildCameraFromMidSpinBasis(cands[1].pos1_m, cands[1].pos2_m)),
                                };
                                for (int src = 0; src < 2; ++src) {
                                    const int dst = 1 - src;
                                    if (ests[src].valid && std::isfinite(sps[src].peak_margin) &&
                                        sps[src].peak_margin >= kMinWideMargin &&
                                        (!ests[dst].valid || !std::isfinite(sps[dst].peak_margin) ||
                                         sps[dst].peak_margin < kMinWideMargin) &&
                                        passes_stage_c_guards(src, /*stereo_agreed=*/false)) {
                                        const Mat3d R_world_src = MatMul(MatMul(R_wm[src], sps[src].R_mid), MatTranspose(R_wm[src]));
                                        const Mat3d seed_dst = MatMul(MatMul(MatTranspose(R_wm[dst]), R_world_src), R_wm[dst]);
                                        used_seed = true;
                                        eval_cam(dst, &seed_dst);
                                        if (check_stereo_agree()) break;
                                    }
                                }
                            }

                            pair_stereo_agreed = check_stereo_agree();
                            if (spin_extra_cbs.trace_pair) {
                                spin_extra_cbs.trace_pair("PASS2_C4", pair_idx, dt_sec,
                                    compared ? std::optional<double>(last_diff_3d) : std::nullopt,
                                    compared && !pair_stereo_agreed);
                            }
                            if (pair_stereo_agreed) {
                                const int winner = (sps[0].match_score >= sps[1].match_score) ? 0 : 1;
                                if (passes_stage_c_guards(winner, /*stereo_agreed=*/true)) {
                                    have_best = true;
                                    best_est = ests[winner];
                                    out.spin_stereo_diff_3d_rpm = last_diff_3d;
                                    out.spin_used_peer_seed = used_seed;
                                    out.spin_source = used_seed ? "PASS2_C4_STEREO_SEEDED" : "PASS2_C4_STEREO_AGREED";
                                }
                            } else if (!have_conflict) {
                                // Only queue a single-camera C4 lock for Tier 3 if the peer camera did
                                // NOT also lock a distinct conflicting peak (preserving fail-closed s_dis).
                                const bool locked0 = ests[0].valid && std::isfinite(sps[0].peak_margin) &&
                                                     sps[0].peak_margin >= kMinWideMargin;
                                const bool locked1 = ests[1].valid && std::isfinite(sps[1].peak_margin) &&
                                                     sps[1].peak_margin >= kMinWideMargin;
                                if (locked0 != locked1) {
                                    const int ci = locked0 ? 0 : 1;
                                    if (passes_stage_c_guards(ci, /*stereo_agreed=*/false)) {
                                        pass2_solo_candidates.push_back(SoloCandidate{
                                            pair_idx, cands[ci].role, dt_sec, false,
                                            sps[ci].match_score, sps[ci].peak_margin,
                                            cands[ci].idx1, cands[ci].idx2,
                                            views[ci].first, views[ci].second,
                                            ins[ci], ests[ci], "PASS2_C4_SOLO"});
                                    }
                                }
                            }
                        } else if (!have_conflict) {
                            // Only one camera passed pre-gates: queue for Tier-3 Guard C evaluation.
                            if (spin_extra_cbs.trace_pair) {
                                spin_extra_cbs.trace_pair("PASS2_C4", pair_idx, dt_sec, std::nullopt, false);
                            }
                            tried_solo_pair = true;
                            const int ci = pre_ok[0] ? 0 : 1;
                            if (ests[ci].valid && passes_stage_c_guards(ci, /*stereo_agreed=*/false)) {
                                pass2_solo_candidates.push_back(SoloCandidate{
                                    pair_idx, cands[ci].role, dt_sec, false,
                                    sps[ci].match_score, sps[ci].peak_margin,
                                    cands[ci].idx1, cands[ci].idx2,
                                    views[ci].first, views[ci].second,
                                    ins[ci], ests[ci], "PASS2_C4_SOLO"});
                            }
                        }
                        if (have_best) break;

                        // Forward Stage-C peaks to Tier 2 only after EstimateSameCameraSpin and
                        // Stage-C guard evaluation (B4): block G2 near-identity aliases and
                        // single-cam/stereo-disagreed G1 rejections while preserving stereo-agreed
                        // G1 fallthrough to Tier 2.
                        for (int ci = 0; ci < 2; ++ci) {
                            if (!pre_ok[ci] || !sps[ci].ok || !ests[ci].valid) continue;
                            const StageCGuardFlags flags = evaluate_stage_c_guards(ci, pair_stereo_agreed);
                            if (flags.reject_g2 || (flags.reject_g1 && !pair_stereo_agreed)) continue;
                            if (std::isfinite(sps[ci].match_score) &&
                                IsValidProperRotationMatrix(sps[ci].R_mid)) {
                                pairwise_peak_seeds.push_back(PairwisePeakSeed{
                                    cands[ci].role, pair_idx, pair_idx + 1,
                                    sps[ci].R_mid, sps[ci].match_score});
                            }
                            for (const auto& ep : sps[ci].extra_peaks) {
                                if (std::isfinite(ep.score) && IsValidProperRotationMatrix(ep.R)) {
                                    pairwise_peak_seeds.push_back(PairwisePeakSeed{
                                        cands[ci].role, pair_idx, pair_idx + 1, ep.R, ep.score});
                                }
                            }
                        }
                    }
                }

                // --- Stage D: Tier-2 Multi-Interval + Stereo Joint World-Omega Fallback (SW-3) ---
                // Runs when Tier 1 did not resolve (including when all pairs have dt >= 3.512 ms).
                // Uses E2(omega) = sum max(0, s_p(omega) - 0.45)^2 across clean non-overlapping
                // (cam, i, j) pairs (dt <= 15 ms) with strict corroboration & margin gates.
                if (!have_best && (!have_conflict || conflict_aliased) && spin_extra_cbs.spin_batch_score_fn) {
                    struct Tier2ObsMeta {
                        JointOmegaObservation obs{};
                        size_t det_idx1 = 0;
                        size_t det_idx2 = 0;
                        Vec3d v1_deg{};
                        Vec3d v2_deg{};
                        bool consecutive = false;
                    };
                    std::vector<Tier2ObsMeta> all_t2_obs;
                    const double max_dt_sec = (std::isfinite(cfg.tier2_max_pair_dt_sec) && cfg.tier2_max_pair_dt_sec > 0.0)
                        ? std::min(0.015, cfg.tier2_max_pair_dt_sec)
                        : 0.015;
                    for (size_t i = 0; i < matched.size(); ++i) {
                        for (size_t j = i + 1; j < matched.size(); ++j) {
                            const double dt_sec = (pm.relative_dt_us[j] - pm.relative_dt_us[i]) * 1e-6;
                            if (!std::isfinite(dt_sec) || dt_sec <= 1e-6 || dt_sec > max_dt_sec) continue;
                            for (int ci = 0; ci < 2; ++ci) {
                                const CamSpinCand c = make_cam_cand(ci, i, j);
                                const SameCameraSpinInput spin_in = build_spin_input(c, dt_sec);
                                if (!PassesSpinPreGates(spin_in, cfg.spin_cfg) ||
                                    spin_in.quality.overlap_fraction > 0.0) continue;
                                const Mat3d R_wm = MatMul(
                                    c.R_world_from_cam,
                                    BuildCameraFromMidSpinBasis(c.pos1_m, c.pos2_m));
                                if (!IsValidProperRotationMatrix(R_wm)) continue;
                                const auto [v1_deg, v2_deg] =
                                    ComputeContinuousMidpointViewOffsetsDeg(c.pos1_m, c.pos2_m);
                                Tier2ObsMeta meta{};
                                meta.obs = JointOmegaObservation{c.role, i, j, dt_sec, R_wm};
                                meta.det_idx1 = c.idx1;
                                meta.det_idx2 = c.idx2;
                                meta.v1_deg = v1_deg;
                                meta.v2_deg = v2_deg;
                                meta.consecutive = (j == i + 1);
                                all_t2_obs.push_back(meta);
                            }
                        }
                    }

                    // Prioritize consecutive pairs first, then shortest dt, keeping both cameras interleaved.
                    std::sort(all_t2_obs.begin(), all_t2_obs.end(),
                              [](const Tier2ObsMeta& a, const Tier2ObsMeta& b) {
                                  if (a.consecutive != b.consecutive) return a.consecutive && !b.consecutive;
                                  if (a.obs.dt_sec != b.obs.dt_sec) return a.obs.dt_sec < b.obs.dt_sec;
                                  if (a.obs.idx1 != b.obs.idx1) return a.obs.idx1 < b.obs.idx1;
                                  if (a.obs.idx2 != b.obs.idx2) return a.obs.idx2 < b.obs.idx2;
                                  return static_cast<int>(a.obs.role) < static_cast<int>(b.obs.role);
                              });
                    const size_t obs_cap = std::max<size_t>(2u, cfg.tier2_max_observations);
                    if (all_t2_obs.size() > obs_cap) {
                        all_t2_obs.resize(obs_cap);
                    }

                    if (all_t2_obs.size() >= 2u) {
                        std::vector<JointOmegaObservation> t2_obs;
                        t2_obs.reserve(all_t2_obs.size());
                        for (const auto& m : all_t2_obs) t2_obs.push_back(m.obs);

                        std::vector<JointOmegaSeed> t2_seeds;
                        auto find_obs_idx = [&](CameraRole r, size_t oi, size_t oj) -> std::optional<size_t> {
                            for (size_t k = 0; k < all_t2_obs.size(); ++k) {
                                if (all_t2_obs[k].obs.role == r &&
                                    all_t2_obs[k].obs.idx1 == oi &&
                                    all_t2_obs[k].obs.idx2 == oj) {
                                    return k;
                                }
                            }
                            return std::nullopt;
                        };
                        size_t strong_seeds = 0;
                        for (const auto& pk : pairwise_peak_seeds) {
                            const auto oidx = find_obs_idx(pk.role, pk.obs_i, pk.obs_j);
                            if (!oidx.has_value()) continue;
                            t2_seeds.push_back(JointOmegaSeed{*oidx, pk.R_mid, pk.score});
                            if (pk.score >= 0.45f) ++strong_seeds;
                        }

                        // If all pairs were aliased (so Pass-2 C4 skipped them) and Pass-1 produced
                        // < 2 strong seeds, harvest wide pairwise seeds on up to tier2_max_wide_seed_pairs
                        // shortest clean aliased pairs (at most 4 additional wide calls).
                        if (spin_wide_fallback_fn && strong_seeds < 2u && cfg.tier2_max_wide_seed_pairs > 0u) {
                            std::vector<std::pair<size_t, size_t>> seeded_pairs;
                            size_t wide_seed_calls = 0;
                            for (size_t k = 0; k < all_t2_obs.size() && wide_seed_calls < 4u; ++k) {
                                const auto& m = all_t2_obs[k];
                                if (!IsSingleIntervalSpinAliased(m.obs.dt_sec, eff_spin_cfg)) continue;
                                const std::pair<size_t, size_t> pij{m.obs.idx1, m.obs.idx2};
                                const bool already_pair = std::find(
                                    seeded_pairs.begin(), seeded_pairs.end(), pij) != seeded_pairs.end();
                                if (!already_pair && seeded_pairs.size() >= cfg.tier2_max_wide_seed_pairs) {
                                    continue;
                                }
                                if (!already_pair) seeded_pairs.push_back(pij);
                                const auto& dets = (m.obs.role == CameraRole::kCam0) ? work_det0 : work_det1;
                                const SpinPredictionOutput ws = spin_wide_fallback_fn(
                                    m.obs.role, dets[m.det_idx1], dets[m.det_idx2],
                                    m.v1_deg, m.v2_deg, nullptr, spin_hint);
                                ++wide_seed_calls;
                                if (ws.ok && std::isfinite(ws.match_score) && IsValidProperRotationMatrix(ws.R_mid)) {
                                    t2_seeds.push_back(JointOmegaSeed{k, ws.R_mid, ws.match_score});
                                }
                                for (const auto& ep : ws.extra_peaks) {
                                    if (std::isfinite(ep.score) && IsValidProperRotationMatrix(ep.R)) {
                                        t2_seeds.push_back(JointOmegaSeed{k, ep.R, ep.score});
                                    }
                                }
                            }
                        }

                        JointOmegaConfig jcfg{};
                        jcfg.score_floor = 0.45f;
                        jcfg.min_multi_interval_max_score = cfg.spin_cfg.min_solo_match_score;
                        jcfg.min_dt_ratio = 1.12;
                        jcfg.min_e2_margin = 0.03;
                        jcfg.distinct_omega_rpm = 500.0;
                        jcfg.stereo_min_diff_rpm = cfg.spin_stereo_min_diff_rpm;
                        jcfg.stereo_rel_diff_frac = cfg.spin_stereo_rel_diff_frac;
                        jcfg.max_plausible_spin_rpm = cfg.spin_cfg.max_plausible_spin_rpm;
                        jcfg.forward_airborne_shot = is_forward_airborne_shot;

                        auto obs_score_batch = [&](size_t obs_idx, const std::vector<Mat3d>& R_mid_cands) {
                            const auto& m = all_t2_obs[obs_idx];
                            const auto& dets = (m.obs.role == CameraRole::kCam0) ? work_det0 : work_det1;
                            return spin_extra_cbs.spin_batch_score_fn(
                                m.obs.role, dets[m.det_idx1], dets[m.det_idx2], m.v1_deg, m.v2_deg, R_mid_cands);
                        };

                        const JointOmegaResult t2 = SolveJointWorldOmegaSpin(
                            t2_obs, t2_seeds, spin_flight_dir, eff_spin_cfg, jcfg, obs_score_batch);
                        if (t2.valid) {
                            if (is_fast_airborne_shot && t2.estimate.back_spin_rpm < 0.0) {
                                if (std::find(out.spin_rejection_reasons.begin(),
                                              out.spin_rejection_reasons.end(),
                                              "TIER2_NEGATIVE_BACKSPIN") ==
                                    out.spin_rejection_reasons.end()) {
                                    out.spin_rejection_reasons.push_back("TIER2_NEGATIVE_BACKSPIN");
                                }
                            } else {
                                have_best = true;
                                best_est = t2.estimate;
                                out.spin_stereo_diff_3d_rpm = t2.stereo_diff_rpm;
                                if (t2.unwrapped_aliased) {
                                    out.spin_source = "TIER2_JOINT_OMEGA_UNWRAPPED";
                                } else if (t2.stereo_corroborated) {
                                    out.spin_source = "TIER2_JOINT_OMEGA_STEREO";
                                } else {
                                    out.spin_source = "TIER2_JOINT_OMEGA_MULTI_INTERVAL";
                                }
                            }
                        } else if (!t2.rejection_reason.empty()) {
                            out.spin_rejection_reasons.push_back(t2.rejection_reason);
                        }
                    }
                }

                // --- Stage E: Tier-3 Guarded Solo (Guard C, non-aliased intervals only) ---
                // Requires !aliased_dt, match_score >= 0.52, peak_margin >= 0.10, and
                // back_spin_rpm >= 0 on forward airborne shots (vla >= 0, speed >= 5 m/s).
                if (!have_best && !have_conflict) {
                    std::vector<SoloCandidate> all_solo;
                    all_solo.reserve(pass1_solo_candidates.size() + pass2_solo_candidates.size());
                    for (const auto& c : pass1_solo_candidates) all_solo.push_back(c);
                    for (const auto& c : pass2_solo_candidates) all_solo.push_back(c);

                    std::vector<SoloCandidate> guarded_passing;
                    bool rejected_by_guard_c = false;
                    auto push_reason_once = [&](const std::string& r) {
                        if (std::find(out.spin_rejection_reasons.begin(),
                                      out.spin_rejection_reasons.end(), r) == out.spin_rejection_reasons.end()) {
                            out.spin_rejection_reasons.push_back(r);
                        }
                    };

                    for (auto& c : all_solo) {
                        if (c.aliased_dt || IsSingleIntervalSpinAliased(c.dt_sec, eff_spin_cfg)) {
                            continue;
                        }
                        if (!std::isfinite(c.match_score) || c.match_score < cfg.spin_cfg.min_solo_match_score) {
                            rejected_by_guard_c = true;
                            push_reason_once("SOLO_LOW_MATCH_SCORE");
                            continue;
                        }
                        if (is_forward_airborne_shot && c.est.back_spin_rpm < 0.0) {
                            rejected_by_guard_c = true;
                            push_reason_once("SOLO_NEGATIVE_BACKSPIN");
                            continue;
                        }

                        if (!std::isfinite(c.peak_margin)) {
                            const auto& dets = (c.role == CameraRole::kCam0) ? work_det0 : work_det1;
                            if (spin_extra_cbs.spin_uniqueness_fn) {
                                const SpinUniquenessOutput u = spin_extra_cbs.spin_uniqueness_fn(
                                    c.role, dets[c.det_idx1], dets[c.det_idx2],
                                    c.v1_deg, c.v2_deg, c.in.R_mid, c.match_score, spin_hint);
                                if (u.ok && u.distinct_competitors_evaluated > 0 && std::isfinite(u.peak_margin)) {
                                    c.peak_margin = u.peak_margin;
                                }
                            } else if (spin_wide_fallback_fn) {
                                const SpinPredictionOutput ws = spin_wide_fallback_fn(
                                    c.role, dets[c.det_idx1], dets[c.det_idx2],
                                    c.v1_deg, c.v2_deg, &c.in.R_mid, spin_hint);
                                if (ws.ok && std::isfinite(ws.peak_margin)) {
                                    if (So3GeodesicAngleDeg(ws.R_mid, c.in.R_mid) < 1e-4 &&
                                        ws.match_score == c.match_score) {
                                        c.peak_margin = ws.peak_margin;
                                    } else {
                                        c.peak_margin = -1.0f;
                                    }
                                }
                            }
                        }

                        if (!std::isfinite(c.peak_margin) || c.peak_margin < cfg.spin_cfg.min_solo_peak_margin) {
                            rejected_by_guard_c = true;
                            push_reason_once("SOLO_WEAK_PEAK_MARGIN");
                            continue;
                        }
                        guarded_passing.push_back(c);
                    }

                    if (!guarded_passing.empty()) {
                        std::stable_sort(guarded_passing.begin(), guarded_passing.end(),
                                         [](const SoloCandidate& a, const SoloCandidate& b) {
                                             if (a.match_score != b.match_score) return a.match_score > b.match_score;
                                             if (a.peak_margin != b.peak_margin) return a.peak_margin > b.peak_margin;
                                             if (a.dt_sec != b.dt_sec) return a.dt_sec < b.dt_sec;
                                             return a.pair_idx < b.pair_idx;
                                         });
                        have_best = true;
                        best_est = guarded_passing.front().est;
                        out.spin_source = guarded_passing.front().source;
                    } else if (saw_aliased_pass1_unresolved) {
                        push_reason_once("SINGLE_INTERVAL_SPIN_ALIASED");
                        out.spin_source = "WITHHELD_SPIN_ALIASED";
                    } else if (rejected_by_guard_c && out.spin_source.empty()) {
                        out.spin_source = "WITHHELD_GUARD_C";
                    }
                }

                if (have_best) {
                    const bool rpm_ok =
                        std::isfinite(best_est.back_spin_rpm) && std::abs(best_est.back_spin_rpm) <= 50000.0 &&
                        std::isfinite(best_est.side_spin_rpm) && std::abs(best_est.side_spin_rpm) <= 50000.0 &&
                        std::isfinite(best_est.rifle_spin_rpm) && std::abs(best_est.rifle_spin_rpm) <= 50000.0 &&
                        std::isfinite(best_est.total_spin_rpm) && best_est.total_spin_rpm <= 50000.0 &&
                        (!cfg.is_putt_mode || best_est.total_spin_rpm <= cfg.spin_cfg.PuttRpmLimit() + 1e-6);
                    if (rpm_ok) {
                        out.validity.spin = true;
                        out.back_spin_rpm = static_cast<int>(std::llround(best_est.back_spin_rpm));
                        out.side_spin_rpm = static_cast<int>(std::llround(best_est.side_spin_rpm));
                        out.rifle_spin_rpm = static_cast<int>(std::llround(best_est.rifle_spin_rpm));
                        out.total_spin_rpm = best_est.total_spin_rpm;
                        out.effective_2d_spin_rpm = std::hypot(best_est.back_spin_rpm, best_est.side_spin_rpm);
                        out.omega_world_rad_s = best_est.omega_world_rad_s;
                        // SW-4 diagnostic: pure-roll spin-vs-speed ratio on MAT_ROLLING putts.
                        if (rolling && pm.speed_mps > 0.05 && std::isfinite(pure_roll_rpm)) {
                            const double ratio = -best_est.back_spin_rpm / pure_roll_rpm;
                            if (std::isfinite(ratio)) out.putt_roll_spin_ratio = ratio;
                        }
                    } else {
                        out.spin_rejection_reasons.push_back("SPIN_RPM_RANGE_INVALID");
                        out.spin_source = "WITHHELD_RPM_RANGE";
                    }
                }
            }

            return out;
        }
    }

    // Honest Stage-1 Monocular fallback (when stereo rig uncalibrated or only CAM0 saw >= 2 balls):
    // Order detections spatially on the nominal flight plane and match pulses physically (NEVER pair
    // confidence-sorted NMS directly to pulse k!), reject zero CAM0 origin, NEVER fabricate HLA = 0.0,
    // and NEVER mark publish_eligible = true for simulators!
    if (cam0_detections.size() >= 2 && rig.cam0.validated &&
        rig.cam0.fx > 0.0 && rig.cam0.fy > 0.0 &&
        VecNorm(rig.t_world_cam0) >= 1e-4 &&
        std::abs(cfg.nominal_flight_plane_y_m - rig.t_world_cam0[1]) >= 1e-3) {

        struct MonoPlaneObs {
            Vec2d uv_native{};
            Vec3d pt_world{};
            uint8_t frame_index = 0;
        };
        std::vector<MonoPlaneObs> projected;
        projected.reserve(cam0_detections.size());
        for (const auto& det : cam0_detections) {
            if (bg_idx.has_value() && det.frame_index == *bg_idx) continue;
            const Vec2d uv = ToNativeUv(det, rig.cam0);
            const Vec2d n_ray = UndistortToNormalized(rig.cam0, uv);
            const Vec3d ray_world = MatMulVec(rig.R_world_from_cam0, {n_ray[0], n_ray[1], 1.0});
            if (std::abs(ray_world[1]) < 1e-6) continue;
            const double lam = (cfg.nominal_flight_plane_y_m - rig.t_world_cam0[1]) / ray_world[1];
            if (lam <= 1e-4 || !std::isfinite(lam)) continue;
            const Vec3d pw = {
                rig.t_world_cam0[0] + lam * ray_world[0],
                cfg.nominal_flight_plane_y_m,
                rig.t_world_cam0[2] + lam * ray_world[2],
            };
            projected.push_back(MonoPlaneObs{uv, pw, det.frame_index});
        }

        if (projected.size() >= 2 && projected.size() <= report.scheduled_pulses.size()) {
            // Order by frame_index first, then spatially along horizontal flight direction.
            std::sort(projected.begin(), projected.end(), [&](const MonoPlaneObs& a, const MonoPlaneObs& b) {
                if (a.frame_index != b.frame_index) return a.frame_index < b.frame_index;
                const double pa = a.pt_world[0] * cfg.flight_dir_horiz_world[0] +
                                  a.pt_world[1] * cfg.flight_dir_horiz_world[1];
                const double pb = b.pt_world[0] * cfg.flight_dir_horiz_world[0] +
                                  b.pt_world[1] * cfg.flight_dir_horiz_world[1];
                if (pa != pb) return pa < pb;
                return a.pt_world[2] < b.pt_world[2];
            });

            std::vector<PulseMatchObservation> plane_obs;
            std::vector<Vec2d> uv_obs;
            plane_obs.reserve(projected.size());
            uv_obs.reserve(projected.size());
            for (const auto& p : projected) {
                plane_obs.push_back(PulseMatchObservation{p.pt_world, p.frame_index});
                uv_obs.push_back(p.uv_native);
            }

            PulseMatchResult pm = MatchPulsesPhysical3D(
                plane_obs, report.scheduled_pulses, pcfg, report.v_beam_mps);
            out.pulse_status = pm.status;
            out.trajectory_model = pm.trajectory_model;
            out.absolute_slot_resolved = pm.absolute_slot_resolved;
            out.velocity_reference = pm.velocity_reference;
            out.first_observed_pulse_slot = pm.first_observed_pulse_slot;
            out.first_observed_midpoint_us = pm.first_observed_midpoint_us;
            out.observed_span_us = pm.observed_span_us;
            if (pm.kinematics_valid) {
                out.p0_world_m = pm.p0_m;
            }
            if (!pm.kinematics_valid) {
                out.admissible = false;
                out.reason = "Monocular physical pulse matching rejected shot: " + pm.reason;
                return out;
            }

            MonocularStage1Estimate mono = ReconstructMonocularStage1(
                rig.cam0, rig.R_world_from_cam0, rig.t_world_cam0,
                uv_obs, pm.relative_dt_us, cfg.nominal_flight_plane_y_m, cfg.pulse_cfg.gravity_mps2);
            if (mono.valid) {
                out.admissible = true;
                out.reconstruction_mode = ReconstructionMode::kMonoEstimate;
                out.speed_mps = pm.vla_supported ? mono.speed_mps : pm.speed_mps;
                if (pm.vla_supported && mono.vla_valid) {
                    out.vla_deg = mono.vla_deg;
                    out.validity.vla = true;
                } else {
                    out.vla_deg = std::nullopt;
                    out.validity.vla = false;
                }
                out.hla_deg = std::nullopt;  // Strictly withheld on constant-Y plane!
                out.validity.speed = mono.speed_valid;
                out.validity.hla = false;
                out.validity.spin = false;
                out.publish_eligible = false;  // Simulator firewall blocks uncalibrated MONO_ESTIMATE!
                out.reason = pm.vla_supported
                    ? "MONO_STAGE1_FALLBACK (HLA withheld; stereo calibration required for simulator publish)"
                    : "MONO_STAGE1_FALLBACK (rolling/ambiguous VLA & HLA withheld)";
                return out;
            }
        }
    }

    out.admissible = false;
    out.reason = "Insufficient detections for stereo or Stage-1 monocular reconstruction";
    return out;
}

std::string SerializeShotResultJson(const V2ProcessedShot& shot) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(4);
    os << "{"
       << "\"result_type\":7"
       << ",\"event_key\":\"" << JsonEscapeStr(shot.event_key) << "\""
       << ",\"session_id\":\"" << JsonEscapeStr(shot.session_id) << "\""
       << ",\"captured_unix_ms\":" << shot.captured_unix_ms
       << ",\"captured_utc\":\"" << JsonEscapeStr(shot.captured_utc) << "\""
       << ",\"stale_for_sim\":" << (shot.stale_for_sim ? "true" : "false")
       << ",\"trigger_kind\":\"" << TriggerKindToStr(shot.trigger_kind) << "\""
       << ",\"strobe_mode\":\"" << StrobeModeToStr(shot.strobe_mode) << "\""
       << ",\"reconstruction_mode\":\"" << ReconModeToStr(shot.reconstruction_mode) << "\""
       << ",\"trajectory_model\":\"" << TrajectoryModelToStr(shot.trajectory_model) << "\""
       << ",\"publish_eligible\":" << (shot.publish_eligible ? "true" : "false")
       << ",\"velocity_reference\":\"" << JsonEscapeStr(shot.velocity_reference) << "\""
       << ",\"observed_span_us\":" << shot.observed_span_us;

    if (shot.first_observed_pulse_slot.has_value()) {
        os << ",\"first_observed_pulse_slot\":" << static_cast<unsigned int>(*shot.first_observed_pulse_slot);
    } else {
        os << ",\"first_observed_pulse_slot\":null";
    }
    if (shot.first_observed_midpoint_us.has_value()) {
        os << ",\"first_observed_midpoint_us\":" << *shot.first_observed_midpoint_us;
    } else {
        os << ",\"first_observed_midpoint_us\":null";
    }
    if (shot.p0_world_m.has_value()) {
        os << ",\"p0_world_m\":[" << (*shot.p0_world_m)[0] << ","
           << (*shot.p0_world_m)[1] << "," << (*shot.p0_world_m)[2] << "]";
    } else {
        os << ",\"p0_world_m\":null";
    }

    if (shot.validity.speed && shot.speed_mps.has_value()) {
        os << ",\"speed_mps\":" << *shot.speed_mps;
    } else {
        os << ",\"speed_mps\":null";
    }
    if (shot.validity.speed && shot.v_first_image_mps.has_value()) {
        os << ",\"v_first_image_mps\":" << *shot.v_first_image_mps;
    }
    if (shot.validity.speed && shot.v_impact_mps.has_value()) {
        os << ",\"v_impact_mps\":" << *shot.v_impact_mps;
    }
    if (shot.putt_roll_spin_ratio.has_value()) {
        os << ",\"putt_roll_spin_ratio\":" << *shot.putt_roll_spin_ratio;
    }
    if (shot.validity.vla && shot.vla_deg.has_value()) {
        os << ",\"launch_angle\":" << *shot.vla_deg;
    } else {
        os << ",\"launch_angle\":null";
    }
    if (shot.validity.hla && shot.hla_deg.has_value()) {
        os << ",\"side_angle\":" << *shot.hla_deg;
    } else {
        os << ",\"side_angle\":null";
    }
    if (shot.validity.spin && shot.back_spin_rpm.has_value() && shot.side_spin_rpm.has_value()) {
        os << ",\"back_spin\":" << *shot.back_spin_rpm
           << ",\"side_spin\":" << *shot.side_spin_rpm;
        if (shot.rifle_spin_rpm.has_value()) {
            os << ",\"rifle_spin\":" << *shot.rifle_spin_rpm;
        } else {
            os << ",\"rifle_spin\":null";
        }
        if (shot.total_spin_rpm.has_value()) {
            os << ",\"total_spin\":" << *shot.total_spin_rpm;
        } else {
            os << ",\"total_spin\":null";
        }
        if (shot.effective_2d_spin_rpm.has_value()) {
            os << ",\"effective_2d_spin\":" << *shot.effective_2d_spin_rpm;
        } else {
            os << ",\"effective_2d_spin\":null";
        }
        if (shot.omega_world_rad_s.has_value()) {
            os << ",\"omega_world_rad_s\":[" << (*shot.omega_world_rad_s)[0] << ","
               << (*shot.omega_world_rad_s)[1] << "," << (*shot.omega_world_rad_s)[2] << "]";
        } else {
            os << ",\"omega_world_rad_s\":null";
        }
    } else {
        os << ",\"back_spin\":null,\"side_spin\":null,\"rifle_spin\":null"
           << ",\"total_spin\":null,\"effective_2d_spin\":null,\"omega_world_rad_s\":null";
    }
    os << ",\"spin_projection_basis\":\"" << JsonEscapeStr(shot.spin_projection_basis) << "\""
       << ",\"spin_source\":\"" << JsonEscapeStr(shot.spin_source) << "\"";

    os << ",\"metric_validity\":{"
       << "\"speed\":" << (shot.validity.speed ? "true" : "false")
       << ",\"vla\":" << (shot.validity.vla ? "true" : "false")
       << ",\"hla\":" << (shot.validity.hla ? "true" : "false")
       << ",\"spin\":" << (shot.validity.spin ? "true" : "false")
       << "}";

    os << ",\"images\":[";
    for (size_t i = 0; i < shot.images.size(); ++i) {
        if (i > 0) os << ",";
        os << "\"" << JsonEscapeStr(shot.images[i]) << "\"";
    }
    os << "],\"message\":\"" << JsonEscapeStr(shot.reason) << "\"}";
    return os.str();
}

}  // namespace golf_sim::v4
