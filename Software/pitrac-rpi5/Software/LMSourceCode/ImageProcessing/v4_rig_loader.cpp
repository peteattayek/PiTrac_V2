/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_rig_loader.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <sstream>
#include <vector>

namespace golf_sim::v4 {

namespace {

struct JsonVal {
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
    Type type = Type::kNull;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonVal> arr;
    std::map<std::string, JsonVal> obj;

    const JsonVal* Find(const std::string& key) const {
        if (type != Type::kObject) return nullptr;
        auto it = obj.find(key);
        return (it != obj.end()) ? &it->second : nullptr;
    }

    const JsonVal* FindPath(const std::vector<std::string>& path) const {
        const JsonVal* cur = this;
        for (const auto& k : path) {
            if (!cur) return nullptr;
            cur = cur->Find(k);
        }
        return cur;
    }
};

class MiniJsonParser {
public:
    explicit MiniJsonParser(const std::string& s) : s_(s) {}

    bool Parse(JsonVal& out) {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    void SkipWs() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool ParseValue(JsonVal& out, int depth) {
        if (depth > 32) return false;
        SkipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') return ParseObject(out, depth + 1);
        if (c == '[') return ParseArray(out, depth + 1);
        if (c == '"') {
            out.type = JsonVal::Type::kString;
            return ParseString(out.str);
        }
        if (c == 't' && s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out.type = JsonVal::Type::kBool;
            out.b = true;
            return true;
        }
        if (c == 'f' && s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out.type = JsonVal::Type::kBool;
            out.b = false;
            return true;
        }
        if (c == 'n' && s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out.type = JsonVal::Type::kNull;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return ParseNumber(out);
        }
        return false;
    }

    bool ParseString(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                const char e = s_[pos_++];
                switch (e) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u':
                        if (pos_ + 4 > s_.size()) return false;
                        pos_ += 4;
                        out.push_back('?');
                        break;
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseNumber(JsonVal& out) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        bool digits = false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
            digits = true;
        }
        if (!digits) return false;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        const std::string tok = s_.substr(start, pos_ - start);
        char* endp = nullptr;
        const double val = std::strtod(tok.c_str(), &endp);
        if (endp == tok.c_str() || !std::isfinite(val)) return false;
        out.type = JsonVal::Type::kNumber;
        out.num = val;
        return true;
    }

    bool ParseArray(JsonVal& out, int depth) {
        if (pos_ >= s_.size() || s_[pos_] != '[') return false;
        ++pos_;
        out.type = JsonVal::Type::kArray;
        out.arr.clear();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            JsonVal elem;
            if (!ParseValue(elem, depth)) return false;
            out.arr.push_back(std::move(elem));
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    bool ParseObject(JsonVal& out, int depth) {
        if (pos_ >= s_.size() || s_[pos_] != '{') return false;
        ++pos_;
        out.type = JsonVal::Type::kObject;
        out.obj.clear();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            SkipWs();
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            JsonVal val;
            if (!ParseValue(val, depth)) return false;
            out.obj[std::move(key)] = std::move(val);
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    const std::string& s_;
    size_t pos_ = 0;
};

bool AsDouble(const JsonVal* v, double& out) {
    if (!v) return false;
    if (v->type == JsonVal::Type::kNumber && std::isfinite(v->num)) {
        out = v->num;
        return true;
    }
    if (v->type == JsonVal::Type::kString && !v->str.empty()) {
        char* endp = nullptr;
        const double d = std::strtod(v->str.c_str(), &endp);
        if (endp != v->str.c_str() && *endp == '\0' && std::isfinite(d)) {
            out = d;
            return true;
        }
    }
    return false;
}

bool AsBool(const JsonVal* v, bool& out) {
    if (!v) return false;
    if (v->type == JsonVal::Type::kBool) {
        out = v->b;
        return true;
    }
    if (v->type == JsonVal::Type::kNumber) {
        out = (v->num != 0.0);
        return true;
    }
    if (v->type == JsonVal::Type::kString) {
        std::string lo;
        for (unsigned char c : v->str) lo.push_back(static_cast<char>(std::tolower(c)));
        if (lo == "1" || lo == "true" || lo == "yes" || lo == "on") {
            out = true;
            return true;
        }
        if (lo == "0" || lo == "false" || lo == "no" || lo == "off") {
            out = false;
            return true;
        }
    }
    return false;
}

bool AsString(const JsonVal* v, std::string& out) {
    if (!v || v->type != JsonVal::Type::kString) return false;
    out = v->str;
    return true;
}

bool ReadMat3(const JsonVal* v, Mat3d& out) {
    if (!v || v->type != JsonVal::Type::kArray || v->arr.size() != 3) return false;
    for (size_t r = 0; r < 3; ++r) {
        if (v->arr[r].type != JsonVal::Type::kArray || v->arr[r].arr.size() != 3) return false;
        for (size_t c = 0; c < 3; ++c) {
            if (!AsDouble(&v->arr[r].arr[c], out[r][c])) return false;
        }
    }
    return true;
}

bool ReadVec3(const JsonVal* v, Vec3d& out) {
    if (!v || v->type != JsonVal::Type::kArray || v->arr.size() != 3) return false;
    for (size_t i = 0; i < 3; ++i) {
        if (!AsDouble(&v->arr[i], out[i])) return false;
    }
    return true;
}

bool IsValidRotationMatrix(const Mat3d& R) {
    // Check R^T * R ~ I and det(R) ~ +1 (right-handed proper rotation).
    const Mat3d RtR = MatMul(MatTranspose(R), R);
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const double expected = (r == c) ? 1.0 : 0.0;
            if (std::abs(RtR[r][c] - expected) > 0.05) return false;
        }
    }
    const double det =
        R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) -
        R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
        R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
    return std::isfinite(det) && std::abs(det - 1.0) <= 0.05;
}

bool ParseCameraIntrinsicsObj(
    const JsonVal* obj,
    double max_holdout_rms_px,
    CameraIntrinsics& cam_out,
    double& rms_out) {
    cam_out.validated = false;
    rms_out = -1.0;
    if (!obj || obj->type != JsonVal::Type::kObject) return false;

    std::string status;
    if (!AsString(obj->Find("status"), status)) return false;
    std::string status_lo;
    for (unsigned char c : status) status_lo.push_back(static_cast<char>(std::tolower(c)));
    if (status_lo != "validated") return false;

    double holdout_rms = -1.0;
    if (!AsDouble(obj->Find("holdout_rms_px"), holdout_rms)) {
        const JsonVal* hv = obj->Find("holdout_validation");
        if (!hv || !AsDouble(hv->Find("rms_px"), holdout_rms)) return false;
        bool pose_disjoint = false;
        if (!AsBool(hv->Find("pose_disjoint"), pose_disjoint) || !pose_disjoint) return false;
    }
    if (!std::isfinite(holdout_rms) || holdout_rms < 0.0 || holdout_rms > max_holdout_rms_px) {
        return false;
    }

    const JsonVal* sz = obj->Find("image_size");
    double sw = 0.0;
    double sh = 0.0;
    if (!sz || sz->type != JsonVal::Type::kArray || sz->arr.size() != 2 ||
        !AsDouble(&sz->arr[0], sw) || !AsDouble(&sz->arr[1], sh)) {
        return false;
    }
    if (static_cast<int>(std::llround(sw)) != 1600 || static_cast<int>(std::llround(sh)) != 1400) {
        return false;
    }

    Mat3d K{};
    if (!ReadMat3(obj->Find("camera_matrix"), K)) return false;
    if (K[0][0] <= 0.0 || K[1][1] <= 0.0) return false;

    const JsonVal* dc = obj->Find("dist_coeffs");
    if (!dc || dc->type != JsonVal::Type::kArray || dc->arr.size() < 4) return false;
    std::array<double, 5> dist = {0.0, 0.0, 0.0, 0.0, 0.0};
    for (size_t i = 0; i < std::min<size_t>(5, dc->arr.size()); ++i) {
        if (!AsDouble(&dc->arr[i], dist[i])) return false;
    }

    cam_out.width = 1600;
    cam_out.height = 1400;
    cam_out.fx = K[0][0];
    cam_out.fy = K[1][1];
    cam_out.cx = K[0][2];
    cam_out.cy = K[1][2];
    cam_out.dist = dist;
    cam_out.validated = true;
    rms_out = holdout_rms;
    return true;
}

}  // namespace

BoardV4CalibrationLoadStatus LoadBoardV4CalibrationFromJson(
    const std::string& config_json,
    StereoRigCalibration& rig_out,
    double max_holdout_rms_px) {

    BoardV4CalibrationLoadStatus st{};
    rig_out = StereoRigCalibration{};
    rig_out.cam0.validated = false;
    rig_out.cam1.validated = false;
    rig_out.world_registered = false;

    if (config_json.empty()) {
        st.summary = "Empty config JSON; rig uncalibrated (fail-closed)";
        return st;
    }

    JsonVal root;
    MiniJsonParser parser(config_json);
    if (!parser.Parse(root)) {
        st.summary = "Malformed config JSON; rig uncalibrated (fail-closed)";
        return st;
    }

    const JsonVal* cal = root.FindPath({"gs_config", "board_v4", "calibration"});
    if (!cal || cal->type != JsonVal::Type::kObject) {
        st.summary = "No gs_config.board_v4.calibration section; rig uncalibrated";
        return st;
    }

    st.cam0_loaded = ParseCameraIntrinsicsObj(
        cal->FindPath({"cam0", "intrinsics"}), max_holdout_rms_px, rig_out.cam0, st.cam0_holdout_rms_px);
    st.cam1_loaded = ParseCameraIntrinsicsObj(
        cal->FindPath({"cam1", "intrinsics"}), max_holdout_rms_px, rig_out.cam1, st.cam1_holdout_rms_px);

    // Stereo extrinsics + world registration (requires BOTH validated intrinsics!)
    const JsonVal* stereo = cal->Find("stereo");
    if (st.cam0_loaded && st.cam1_loaded && stereo && stereo->type == JsonVal::Type::kObject) {
        std::string s_status;
        if (AsString(stereo->Find("status"), s_status)) {
            std::string lo;
            for (unsigned char c : s_status) lo.push_back(static_cast<char>(std::tolower(c)));
            double s_rms = 0.0;
            bool rms_ok = true;
            if (AsDouble(stereo->Find("holdout_rms_px"), s_rms)) {
                rms_ok = (s_rms >= 0.0 && s_rms <= max_holdout_rms_px);
                st.stereo_holdout_rms_px = s_rms;
            }
            Mat3d R10{};
            Vec3d t10{};
            Mat3d Rw0{};
            Vec3d tw0{};
            const bool have_rel = ReadMat3(stereo->Find("R_10"), R10) && ReadVec3(stereo->Find("t_10"), t10);
            const bool have_world =
                ReadMat3(stereo->Find("R_world_from_cam0"), Rw0) &&
                ReadVec3(stereo->Find("t_world_cam0"), tw0);
            if (lo == "validated" && rms_ok && have_rel && have_world &&
                IsValidRotationMatrix(R10) && IsValidRotationMatrix(Rw0) &&
                VecNorm(t10) >= 0.02) {
                rig_out.R_10 = R10;
                rig_out.t_10 = t10;
                rig_out.R_world_from_cam0 = Rw0;
                rig_out.t_world_cam0 = tw0;
                rig_out.world_registered = true;
                st.stereo_world_loaded = true;
            }
        }
    }

    std::ostringstream oss;
    oss << "CAM0=" << (st.cam0_loaded ? "VALIDATED" : "uncalibrated")
        << ", CAM1=" << (st.cam1_loaded ? "VALIDATED" : "uncalibrated")
        << ", STEREO_WORLD=" << (st.stereo_world_loaded ? "REGISTERED" : "unregistered");
    st.summary = oss.str();
    return st;
}

bool LoadBoardV4SessionConfigFromJson(
    const std::string& config_json,
    BoardV4SessionConfig& scfg_out) {

    if (config_json.empty()) return false;
    JsonVal root;
    MiniJsonParser parser(config_json);
    if (!parser.Parse(root)) return false;

    bool any_found = false;
    if (const JsonVal* sess = root.FindPath({"gs_config", "board_v4", "session"})) {
        std::string mode_str;
        if (AsString(sess->Find("mode"), mode_str) && !mode_str.empty()) {
            scfg_out.mode = ParseSessionMode(mode_str);
            any_found = true;
        }
        bool req_ready = scfg_out.ready_gate.require_ready_ball;
        if (AsBool(sess->Find("require_ready_ball"), req_ready)) {
            scfg_out.ready_gate.require_ready_ball = req_ready;
            any_found = true;
        }
        double gain_d = 0.0;
        if (AsDouble(sess->Find("shot_analogue_gain"), gain_d)) {
            const int g = std::clamp(static_cast<int>(std::llround(gain_d)), 0, 16);
            scfg_out.shot_analogue_gain = static_cast<uint32_t>(g);
            any_found = true;
        }
        double sheet_x = 0.0;
        if (AsDouble(sess->Find("sheet_x_boundary_px"), sheet_x) && sheet_x >= 0.0 && sheet_x <= 1600.0) {
            scfg_out.ready_gate.sheet_x_boundary_px = sheet_x;
            any_found = true;
        }
        bool tee_left = scfg_out.ready_gate.tee_side_is_left;
        if (AsBool(sess->Find("tee_side_is_left"), tee_left)) {
            scfg_out.ready_gate.tee_side_is_left = tee_left;
            any_found = true;
        }
        double prev_exp = 0.0;
        if (AsDouble(sess->Find("preview_exposure_us"), prev_exp) && prev_exp >= 1000.0 && prev_exp <= 150000.0) {
            scfg_out.ready_gate.preview_exposure_us = static_cast<uint32_t>(std::llround(prev_exp));
            any_found = true;
        }
    }

    // Mirror golfer handedness into horizontal flight direction (+X for RH, -X for LH).
    std::string handed;
    if (AsString(root.FindPath({"gs_config", "player", "kGolferOrientation"}), handed)) {
        std::string lo;
        for (unsigned char c : handed) lo.push_back(static_cast<char>(std::tolower(c)));
        if (lo.find("left") != std::string::npos) {
            scfg_out.pipeline_cfg.flight_dir_horiz_world = {-1.0, 0.0, 0.0};
        } else {
            scfg_out.pipeline_cfg.flight_dir_horiz_world = {1.0, 0.0, 0.0};
        }
        any_found = true;
    }

    return any_found;
}

}  // namespace golf_sim::v4
