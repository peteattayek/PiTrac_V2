/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_rig_loader.hpp"
#include "v4l2_mira220_backend.hpp"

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
    bool integer_token = false;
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
        const size_t integer_end = pos_;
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
        out.integer_token = pos_ == integer_end;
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
    // Check R^T * R ~ I and det(R) ~ +1 (right-handed proper rotation; Finding 16 tight 1e-3 gate).
    const Mat3d RtR = MatMul(MatTranspose(R), R);
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const double expected = (r == c) ? 1.0 : 0.0;
            if (std::abs(RtR[r][c] - expected) > 1e-3) return false;
        }
    }
    const double det =
        R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) -
        R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
        R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
    return std::isfinite(det) && std::abs(det - 1.0) <= 1e-3;
}

bool ParseWitnessObj(const JsonVal* w, CalibratedCameraWitness& out) {
    out = CalibratedCameraWitness{};
    if (!w || w->type != JsonVal::Type::kObject) return false;
    double bus_d = -1.0;
    if (!AsDouble(w->Find("i2c_bus"), bus_d)) return false;
    const double bus_r = std::round(bus_d);
    if (!std::isfinite(bus_d) || std::abs(bus_d - bus_r) > 1e-6 || bus_r < 0.0 || bus_r > 1024.0) {
        return false;
    }
    std::string mod, lens, focus;
    if (!AsString(w->Find("module_id"), mod) || mod.empty()) return false;
    if (!AsString(w->Find("lens_id"), lens) || lens.empty()) return false;
    (void)AsString(w->Find("focus_mark"), focus);
    out.present = true;
    out.i2c_bus = static_cast<int>(bus_r);
    out.module_id = std::move(mod);
    out.lens_id = std::move(lens);
    out.focus_mark = std::move(focus);
    return true;
}

bool ParseCameraIntrinsicsObj(
    const JsonVal* obj,
    double max_holdout_rms_px,
    CameraIntrinsics& cam_out,
    double& rms_out,
    CalibratedCameraWitness& witness_out) {
    cam_out.validated = false;
    rms_out = -1.0;
    witness_out = CalibratedCameraWitness{};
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
    if (!std::isfinite(K[0][0]) || !std::isfinite(K[1][1]) || K[0][0] <= 0.0 || K[1][1] <= 0.0) {
        return false;
    }
    if (!std::isfinite(K[0][2]) || !std::isfinite(K[1][2]) ||
        K[0][2] <= 0.0 || K[0][2] >= 1600.0 || K[1][2] <= 0.0 || K[1][2] >= 1400.0) {
        return false;
    }
    if (std::abs(K[0][1]) > 1e-9 || std::abs(K[1][0]) > 1e-9 ||
        std::abs(K[2][0]) > 1e-9 || std::abs(K[2][1]) > 1e-9 || std::abs(K[2][2] - 1.0) > 1e-9) {
        return false;
    }

    const JsonVal* dc = obj->Find("dist_coeffs");
    if (!dc || dc->type != JsonVal::Type::kArray || dc->arr.size() < 4 || dc->arr.size() > 5) return false;
    std::array<double, 5> dist = {0.0, 0.0, 0.0, 0.0, 0.0};
    for (size_t i = 0; i < dc->arr.size(); ++i) {
        if (!AsDouble(&dc->arr[i], dist[i]) || !std::isfinite(dist[i])) return false;
    }

    (void)ParseWitnessObj(obj->Find("physical_witness"), witness_out);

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
    double max_holdout_rms_px,
    double max_world_3d_rms_mm) {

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
        cal->FindPath({"cam0", "intrinsics"}), max_holdout_rms_px,
        rig_out.cam0, st.cam0_holdout_rms_px, st.cam0_witness);
    st.cam1_loaded = ParseCameraIntrinsicsObj(
        cal->FindPath({"cam1", "intrinsics"}), max_holdout_rms_px,
        rig_out.cam1, st.cam1_holdout_rms_px, st.cam1_witness);

    // Stereo extrinsics + world registration (requires BOTH validated intrinsics AND
    // finite in-bound stereo holdout_rms_px AND finite in-bound non-provisional world_3d_rms_mm!).
    const JsonVal* stereo = cal->Find("stereo");
    if (st.cam0_loaded && st.cam1_loaded && stereo && stereo->type == JsonVal::Type::kObject) {
        // The importer persists *_physical_witness; standalone solves use *_witness.
        auto read_stereo_witness = [&](const char* stored, const char* raw, CalibratedCameraWitness& w) {
            const auto* canonical = stereo->Find(stored);
            (void)ParseWitnessObj(canonical ? canonical : stereo->Find(raw), w);
        };
        read_stereo_witness("cam0_physical_witness", "cam0_witness", st.stereo_cam0_witness);
        read_stereo_witness("cam1_physical_witness", "cam1_witness", st.stereo_cam1_witness);

        std::string s_status;
        if (AsString(stereo->Find("status"), s_status)) {
            std::string lo;
            for (unsigned char c : s_status) lo.push_back(static_cast<char>(std::tolower(c)));

            // Fail-closed: both stereo holdout RMS and 3D world RMS start false!
            double s_rms = -1.0;
            bool rms_ok = false;
            if (AsDouble(stereo->Find("holdout_rms_px"), s_rms)) {
                rms_ok = std::isfinite(s_rms) && s_rms >= 0.0 && s_rms <= max_holdout_rms_px;
                st.stereo_holdout_rms_px = s_rms;
            } else if (const JsonVal* shv = stereo->Find("stereo_holdout_validation")) {
                bool pd = false;
                bool passed = false;
                (void)AsBool(shv->Find("passed"), passed);
                if (AsBool(shv->Find("pose_disjoint"), pd) && pd && passed &&
                    AsDouble(shv->Find("rms_px"), s_rms)) {
                    rms_ok = std::isfinite(s_rms) && s_rms >= 0.0 && s_rms <= max_holdout_rms_px;
                    st.stereo_holdout_rms_px = s_rms;
                }
            }

            double w_rms = -1.0;
            bool world_rms_ok = false;
            bool provisional = false;
            (void)AsBool(stereo->Find("world_provisional"), provisional);
            std::string w_method;
            (void)AsString(stereo->Find("world_method"), w_method);
            if (const JsonVal* wreg = stereo->Find("world_registration")) {
                bool w_passed = true;
                bool nested_provisional = false;
                (void)AsBool(wreg->Find("provisional"), nested_provisional);
                provisional = provisional || nested_provisional;
                (void)AsBool(wreg->Find("passed"), w_passed);
                if (!w_passed) provisional = true;
                if (w_method.empty()) (void)AsString(wreg->Find("method"), w_method);
            }
            if (w_method == "cam0_pnp" || w_method == "cam0_pnp_provisional") {
                provisional = true;
            }
            if (!provisional) {
                if (AsDouble(stereo->Find("world_3d_rms_mm"), w_rms)) {
                    world_rms_ok = std::isfinite(w_rms) && w_rms >= 0.0 && w_rms <= max_world_3d_rms_mm;
                    st.stereo_world_3d_rms_mm = w_rms;
                } else if (const JsonVal* wreg = stereo->Find("world_registration")) {
                    if (AsDouble(wreg->Find("world_3d_rms_mm"), w_rms)) {
                        world_rms_ok = std::isfinite(w_rms) && w_rms >= 0.0 && w_rms <= max_world_3d_rms_mm;
                        st.stereo_world_3d_rms_mm = w_rms;
                    }
                }
            }

            Mat3d R10{};
            Vec3d t10{};
            Mat3d Rw0{};
            Vec3d tw0{};
            const bool have_rel = ReadMat3(stereo->Find("R_10"), R10) && ReadVec3(stereo->Find("t_10"), t10);
            const bool have_world =
                ReadMat3(stereo->Find("R_world_from_cam0"), Rw0) &&
                ReadVec3(stereo->Find("t_world_cam0"), tw0);
            if (lo == "validated" && rms_ok && world_rms_ok && have_rel && have_world &&
                IsValidRotationMatrix(R10) && IsValidRotationMatrix(Rw0) &&
                VecNorm(t10) >= 0.02) {
                rig_out.R_10 = R10;
                rig_out.t_10 = t10;
                rig_out.R_world_from_cam0 = Rw0;
                rig_out.t_world_cam0 = tw0;
                rig_out.world_registered = true;
                Vec3d st_w{};
                if (ReadVec3(stereo->Find("strobe_world_m"), st_w)) {
                    rig_out.strobe_world_m = st_w;
                }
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

bool VerifyAndApplyPhysicalWitnesses(
    const BoardV4CalibrationLoadStatus& cal_status,
    const PhysicalCameraWitness& discovered_cam0,
    const PhysicalCameraWitness& discovered_cam1,
    StereoRigCalibration& rig_inout,
    std::string& reason_out) {

    reason_out.clear();
    auto matches_one = [](const CalibratedCameraWitness& cal_w,
                          const PhysicalCameraWitness& disc,
                          const char* label,
                          std::string& err) -> bool {
        if (!disc.witness_verified || disc.i2c_bus < 0) {
            err = std::string(label) + ": discovered physical camera witness is not verified";
            return false;
        }
        if (!cal_w.present) {
            err = std::string(label) + ": loaded calibration lacks physical_witness metadata";
            return false;
        }
        if (cal_w.i2c_bus != disc.i2c_bus) {
            err = std::string(label) + ": calibrated i2c_bus=" + std::to_string(cal_w.i2c_bus) +
                  " does not match discovered i2c_bus=" + std::to_string(disc.i2c_bus);
            return false;
        }
        if (cal_w.module_id != disc.module_id ||
            (!disc.lens_id.empty() && cal_w.lens_id != disc.lens_id) ||
            (!disc.focus_mark.empty() && cal_w.focus_mark != disc.focus_mark)) {
            err = std::string(label) + ": calibrated module_id='" + cal_w.module_id +
                  "' does not match discovered module_id='" + disc.module_id + "'";
            return false;
        }
        return true;
    };

    bool all_ok = true;
    std::string err;
    if (cal_status.cam0_loaded && rig_inout.cam0.validated) {
        if (!matches_one(cal_status.cam0_witness, discovered_cam0, "CAM0", err)) {
            rig_inout.cam0.validated = false;
            rig_inout.world_registered = false;
            reason_out = err;
            all_ok = false;
        }
    }
    if (cal_status.cam1_loaded && rig_inout.cam1.validated) {
        if (!matches_one(cal_status.cam1_witness, discovered_cam1, "CAM1", err)) {
            rig_inout.cam1.validated = false;
            rig_inout.world_registered = false;
            if (!reason_out.empty()) reason_out += "; ";
            reason_out += err;
            all_ok = false;
        }
    }
    if (cal_status.stereo_world_loaded && rig_inout.world_registered) {
        if (!rig_inout.cam0.validated || !rig_inout.cam1.validated) {
            rig_inout.world_registered = false;
            all_ok = false;
        } else {
            auto check_binding = [&](const CalibratedCameraWitness& stereo, const CalibratedCameraWitness& mono,
                                     const PhysicalCameraWitness& disc, const char* label) {
                if (matches_one(stereo, disc, label, err) && stereo.lens_id == mono.lens_id &&
                    stereo.focus_mark == mono.focus_mark) return;
                rig_inout.world_registered = false;
                if (!reason_out.empty()) reason_out += "; ";
                reason_out += std::string(label) + ": missing or mismatched stereo/mono physical witness";
                all_ok = false;
            };
            check_binding(cal_status.stereo_cam0_witness, cal_status.cam0_witness, discovered_cam0, "STEREO.CAM0");
            check_binding(cal_status.stereo_cam1_witness, cal_status.cam1_witness, discovered_cam1, "STEREO.CAM1");
        }
    }
    if (cal_status.stereo_world_loaded && !rig_inout.world_registered) {
        // Do not reuse the rejected stereo world pose for a mono-plane fallback.
        rig_inout.t_world_cam0 = {};
    }
    return all_ok;
}

bool LoadBoardV4SessionConfigFromJson(
    const std::string& config_json,
    BoardV4SessionConfig& scfg_out) {

    if (config_json.empty()) return false;
    JsonVal root;
    MiniJsonParser parser(config_json);
    if (!parser.Parse(root)) return false;

    BoardV4SessionConfig tmp = scfg_out;
    tmp.ready_gate.SetMode(tmp.ready_gate.EffectiveMode());
    bool any_found = false;
    if (const JsonVal* sess = root.FindPath({"gs_config", "board_v4", "session"})) {
        std::string mode_str;
        if (AsString(sess->Find("mode"), mode_str) && !mode_str.empty()) {
            tmp.mode = ParseSessionMode(mode_str);
            any_found = true;
        }
        if (const JsonVal* rg_val = sess->Find("ready_gate")) {
            std::string rg_str;
            ReadyGateMode parsed_rg = ReadyGateMode::kP6Required;
            const JsonVal* req = sess->Find("require_ready_ball");
            if (!AsString(rg_val, rg_str) || !TryParseReadyGateMode(rg_str, parsed_rg) ||
                (req && (req->type != JsonVal::Type::kBool ||
                         req->b != (parsed_rg == ReadyGateMode::kP6Required)))) {
                // Never turn a malformed or partially updated policy into bypass.
                scfg_out.ready_gate.SetMode(ReadyGateMode::kP6Required);
                return false;
            }
            tmp.ready_gate.SetMode(parsed_rg);
            any_found = true;
        } else {
            bool req_ready = tmp.ready_gate.require_ready_ball;
            if (AsBool(sess->Find("require_ready_ball"), req_ready)) {
                tmp.ready_gate.SetRequireReadyBall(req_ready);
                any_found = true;
            }
        }
        double min_behind_m = 0.0;
        if (AsDouble(sess->Find("min_behind_sheet_m"), min_behind_m) && std::isfinite(min_behind_m)) {
            tmp.ready_gate.min_behind_sheet_m = std::clamp(min_behind_m, 0.015, 0.12);
            any_found = true;
        }
        double cam0_height_m = 0.0;
        if (AsDouble(sess->Find("cam0_height_above_mat_m"), cam0_height_m) &&
            std::isfinite(cam0_height_m) &&
            cam0_height_m >= ReadyBallGateConfig::kMinCam0HeightAboveMatM &&
            cam0_height_m <= ReadyBallGateConfig::kMaxCam0HeightAboveMatM) {
            tmp.ready_gate.cam0_height_above_mat_m = cam0_height_m;
            any_found = true;
        }
        double gain_d = 0.0;
        if (AsDouble(sess->Find("shot_analogue_gain"), gain_d)) {
            const int g = std::clamp(static_cast<int>(std::llround(gain_d)), 0, 8);
            tmp.shot_analogue_gain = static_cast<uint32_t>(g);
            any_found = true;
        }
        double sheet_x = 0.0;
        if (AsDouble(sess->Find("sheet_x_boundary_px"), sheet_x) && sheet_x >= 0.0 && sheet_x <= 1600.0) {
            tmp.ready_gate.sheet_x_boundary_px = sheet_x;
            any_found = true;
        }
        bool tee_left = tmp.ready_gate.tee_side_is_left;
        if (AsBool(sess->Find("tee_side_is_left"), tee_left)) {
            tmp.ready_gate.tee_side_is_left = tee_left;
            any_found = true;
        }
        double prev_exp = 0.0;
        if (AsDouble(sess->Find("preview_exposure_us"), prev_exp) && prev_exp >= 1000.0 && prev_exp <= 150000.0) {
            tmp.ready_gate.preview_exposure_us = static_cast<uint32_t>(std::llround(prev_exp));
            any_found = true;
        }
        bool swap_cams = tmp.swap_cameras;
        if (AsBool(sess->Find("swap_cameras"), swap_cams)) {
            tmp.swap_cameras = swap_cams;
            any_found = true;
        }
        double beam_duty_d = 0.0;
        if (AsDouble(sess->Find("beam_duty_pct"), beam_duty_d)) {
            tmp.beam_duty_pct = std::clamp(static_cast<int>(std::llround(beam_duty_d)), 2, 25);
            any_found = true;
        }
        double target_a_d = 0.0;
        if ((AsDouble(sess->Find("target_a"), target_a_d) || AsDouble(sess->Find("target_amps"), target_a_d)) &&
            std::isfinite(target_a_d) && target_a_d >= 2.0 && target_a_d <= 9.0) {
            tmp.target_amps = std::round(target_a_d * 10.0) / 10.0;
            any_found = true;
        }
        double idle_sleep_d = 0.0;
        if (AsDouble(sess->Find("idle_sleep_sec"), idle_sleep_d)) {
            tmp.idle_sleep_sec = std::clamp(static_cast<int>(std::llround(idle_sleep_d)), 0, 3600);
            any_found = true;
        }
        double standby_duty_d = 0.0;
        if (AsDouble(sess->Find("standby_beam_duty_pct"), standby_duty_d)) {
            tmp.standby_beam_duty_pct = std::clamp(static_cast<int>(std::llround(standby_duty_d)), 2, 25);
            any_found = true;
        }
        bool wake_prompt = tmp.wake_live_prompt_ui_only;
        if (AsBool(sess->Find("wake_live_prompt_ui_only"), wake_prompt)) {
            tmp.wake_live_prompt_ui_only = wake_prompt;
            any_found = true;
        }
    }

    // Mirror golfer handedness into horizontal flight direction (+X for RH, -X for LH).
    std::string handed;
    if (AsString(root.FindPath({"gs_config", "player", "kGolferOrientation"}), handed)) {
        std::string lo;
        for (unsigned char c : handed) lo.push_back(static_cast<char>(std::tolower(c)));
        if (lo.find("left") != std::string::npos) {
            tmp.pipeline_cfg.flight_dir_horiz_world = {-1.0, 0.0, 0.0};
        } else {
            tmp.pipeline_cfg.flight_dir_horiz_world = {1.0, 0.0, 0.0};
        }
        tmp.pipeline_cfg.pulse_cfg.flight_dir_horiz_world = tmp.pipeline_cfg.flight_dir_horiz_world;
        any_found = true;
    }

    scfg_out = std::move(tmp);
    return any_found;
}

bool LoadCamdStatusRoiFromJson(const std::string& response, uint32_t& height,
                               uint32_t& y0, uint32_t& y1, bool& found, std::string& err) {
    found = false;
    JsonVal root;
    bool ok = false;
    if (!MiniJsonParser(response).Parse(root) || !AsBool(root.Find("ok"), ok) || !ok) {
        err = "Incomplete or unsuccessful camd status response";
        return false;
    }
    const auto* data = root.Find("data");
    if (!data || data->type != JsonVal::Type::kObject) {
        err = "Missing camd status data";
        return false;
    }
    const auto* h = data->Find("roi_height");
    const auto* a = data->Find("cam0_roi_y");
    const auto* b = data->Find("cam1_roi_y");
    if (!h && !a && !b) return true;
    auto valid = [](const JsonVal* v) {
        return v && v->integer_token && v->num >= 0 && v->num <= kMira220Height;
    };
    if (!valid(h) || !valid(a) || !valid(b)) {
        err = "Missing or invalid camd ROI integer";
        return false;
    }
    const auto rh = static_cast<uint32_t>(h->num);
    const auto r0 = static_cast<uint32_t>(a->num);
    const auto r1 = static_cast<uint32_t>(b->num);
    if (!ValidateMira220VerticalRoi(r0, rh, &err) || !ValidateMira220VerticalRoi(r1, rh, &err)) return false;
    height = rh;
    y0 = r0;
    y1 = r1;
    found = true;
    return true;
}

bool ApplyRoiToRigCalibration(
    StereoRigCalibration& rig,
    uint32_t cam0_roi_y,
    uint32_t cam0_roi_h,
    uint32_t cam1_roi_y,
    uint32_t cam1_roi_h,
    std::string* err) {

    constexpr uint32_t kFullHeight = 1400u;
    constexpr uint32_t kMinRoiHeight = 64u;
    auto fail = [&](const std::string& msg) {
        if (err) *err = msg;
        return false;
    };

    if (rig.cam0.height != static_cast<int>(kFullHeight) ||
        rig.cam1.height != static_cast<int>(kFullHeight)) {
        return fail("ApplyRoiToRigCalibration requires raw 1400-row base rig calibration (got cam0.height=" +
                    std::to_string(rig.cam0.height) + ", cam1.height=" +
                    std::to_string(rig.cam1.height) + ")");
    }
    auto check_cam = [&](const char* label, uint32_t roi_y, uint32_t roi_h) -> bool {
        if (roi_h < kMinRoiHeight || roi_h > kFullHeight || (roi_h % 4u) != 0u) {
            return fail(std::string(label) + ": invalid roi_h=" + std::to_string(roi_h) +
                        " (must be in [64, 1400] and divisible by 4)");
        }
        if ((roi_y % 2u) != 0u) {
            return fail(std::string(label) + ": invalid roi_y=" + std::to_string(roi_y) +
                        " (must be even)");
        }
        if (static_cast<uint64_t>(roi_y) + static_cast<uint64_t>(roi_h) > kFullHeight) {
            return fail(std::string(label) + ": roi_y (" + std::to_string(roi_y) +
                        ") + roi_h (" + std::to_string(roi_h) + ") exceeds 1400");
        }
        return true;
    };
    if (!check_cam("cam0", cam0_roi_y, cam0_roi_h) ||
        !check_cam("cam1", cam1_roi_y, cam1_roi_h)) {
        return false;
    }

    if (cam0_roi_y == 0u && cam0_roi_h == kFullHeight &&
        cam1_roi_y == 0u && cam1_roi_h == kFullHeight) {
        return true;
    }

    rig.cam0.cy -= static_cast<double>(cam0_roi_y);
    rig.cam0.height = static_cast<int>(cam0_roi_h);
    rig.cam1.cy -= static_cast<double>(cam1_roi_y);
    rig.cam1.height = static_cast<int>(cam1_roi_h);
    return true;
}

}  // namespace golf_sim::v4
