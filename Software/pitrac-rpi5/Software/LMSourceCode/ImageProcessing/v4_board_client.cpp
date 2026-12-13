/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_board_client.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>

#ifdef __linux__
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace golf_sim::v4 {

namespace {

struct RpcJsonVal {
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
    Type type = Type::kNull;
    bool b = false;
    double num = 0.0;
    int64_t i64 = 0;
    bool is_int = false;
    std::string str;
    std::vector<RpcJsonVal> arr;
    std::map<std::string, RpcJsonVal> obj;

    const RpcJsonVal* Find(const std::string& key) const {
        if (type != Type::kObject) return nullptr;
        auto it = obj.find(key);
        return (it != obj.end()) ? &it->second : nullptr;
    }

    const RpcJsonVal* FindPath(const std::vector<std::string>& path) const {
        const RpcJsonVal* cur = this;
        for (const auto& k : path) {
            if (!cur) return nullptr;
            cur = cur->Find(k);
        }
        return cur;
    }
};

class RpcJsonParser {
public:
    explicit RpcJsonParser(const std::string& s) : s_(s) {}

    bool Parse(RpcJsonVal& out) {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    void SkipWs() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }

    bool ParseValue(RpcJsonVal& out, int depth) {
        if (depth > 32) return false;
        SkipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') return ParseObject(out, depth + 1);
        if (c == '[') return ParseArray(out, depth + 1);
        if (c == '"') {
            out.type = RpcJsonVal::Type::kString;
            return ParseString(out.str);
        }
        if (c == 't' && s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out.type = RpcJsonVal::Type::kBool;
            out.b = true;
            return true;
        }
        if (c == 'f' && s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out.type = RpcJsonVal::Type::kBool;
            out.b = false;
            return true;
        }
        if (c == 'n' && s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out.type = RpcJsonVal::Type::kNull;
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
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u':
                        if (pos_ + 4 > s_.size()) return false;
                        pos_ += 4;
                        out.push_back('?');
                        break;
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseNumber(RpcJsonVal& out) {
        const size_t start = pos_;
        bool has_float = false;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        bool digits = false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
            digits = true;
        }
        if (!digits) return false;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            has_float = true;
            ++pos_;
            bool frac = false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                ++pos_;
                frac = true;
            }
            if (!frac) return false;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            has_float = true;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            bool exp_d = false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                ++pos_;
                exp_d = true;
            }
            if (!exp_d) return false;
        }
        const std::string tok = s_.substr(start, pos_ - start);
        char* endp = nullptr;
        const double dval = std::strtod(tok.c_str(), &endp);
        if (endp != tok.c_str() + tok.size() || !std::isfinite(dval)) return false;
        out.type = RpcJsonVal::Type::kNumber;
        out.num = dval;
        out.is_int = false;
        if (!has_float) {
            char* iend = nullptr;
            const long long iv = std::strtoll(tok.c_str(), &iend, 10);
            if (iend == tok.c_str() + tok.size()) {
                out.i64 = static_cast<int64_t>(iv);
                out.is_int = true;
            }
        }
        return true;
    }

    bool ParseArray(RpcJsonVal& out, int depth) {
        if (pos_ >= s_.size() || s_[pos_] != '[') return false;
        ++pos_;
        out.type = RpcJsonVal::Type::kArray;
        out.arr.clear();
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            RpcJsonVal elem;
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

    bool ParseObject(RpcJsonVal& out, int depth) {
        if (pos_ >= s_.size() || s_[pos_] != '{') return false;
        ++pos_;
        out.type = RpcJsonVal::Type::kObject;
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
            RpcJsonVal val;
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

bool GetBoolVal(const RpcJsonVal* v, bool fallback = false) {
    if (!v || v->type != RpcJsonVal::Type::kBool) return fallback;
    return v->b;
}

std::string GetStringVal(const RpcJsonVal* v, const std::string& fallback = "") {
    if (!v || v->type != RpcJsonVal::Type::kString) return fallback;
    return v->str;
}

bool TryGetInt64Val(const RpcJsonVal* v, int64_t& out) {
    if (!v || v->type != RpcJsonVal::Type::kNumber) return false;
    if (v->is_int) {
        out = v->i64;
        return true;
    }
    if (!std::isfinite(v->num)) return false;
    const double r = std::round(v->num);
    if (std::abs(v->num - r) > 1e-6) return false;
    if (r < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
        r > static_cast<double>(std::numeric_limits<int64_t>::max())) {
        return false;
    }
    out = static_cast<int64_t>(r);
    return true;
}

int64_t GetInt64Val(const RpcJsonVal* v, int64_t fallback = 0) {
    int64_t out = fallback;
    return TryGetInt64Val(v, out) ? out : fallback;
}

double GetDoubleVal(const RpcJsonVal* v, double fallback = 0.0) {
    if (!v || v->type != RpcJsonVal::Type::kNumber || !std::isfinite(v->num)) return fallback;
    return v->num;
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

const RpcJsonVal* DataOrRoot(const RpcJsonVal& root) {
    const RpcJsonVal* d = root.Find("data");
    return (d && d->type == RpcJsonVal::Type::kObject) ? d : &root;
}

bool ParsePulsesArray(const RpcJsonVal* pulses_val, bool live_mode, std::vector<ScheduledPulse>& out) {
    out.clear();
    if (!pulses_val || pulses_val->type != RpcJsonVal::Type::kArray || pulses_val->arr.size() > 16) {
        return false;
    }
    double previous_end_us = 0.0;
    for (const auto& elem : pulses_val->arr) {
        if (elem.type != RpcJsonVal::Type::kObject) return false;
        ScheduledPulse p{};
        p.slot_index = static_cast<uint8_t>(out.size());
        p.t_start_us = GetDoubleVal(elem.Find("t_rise_us"), -1.0);
        p.width_us = GetDoubleVal(elem.Find("width_us"), -1.0);
        // Protocol 5 encodes rise and width as unsigned integer microseconds (IHH).
        if (p.t_start_us < previous_end_us || p.t_start_us > std::numeric_limits<uint32_t>::max() ||
            p.width_us <= 0.0 || p.width_us > std::numeric_limits<uint16_t>::max() ||
            std::trunc(p.t_start_us) != p.t_start_us || std::trunc(p.width_us) != p.width_us) {
            return false;
        }
        previous_end_us = p.t_start_us + p.width_us;
        const double peak_ma = GetDoubleVal(elem.Find("peak_ma"), 0.0);
        // Pulses in dry mode (live_mode == false), unwatched sentinel (0xFFFF), or
        // extending past the 30 ms ADC0 watch window are never marked current_verified.
        p.current_verified = live_mode && peak_ma > 0 && peak_ma < 0xFFFF &&
                             std::trunc(peak_ma) == peak_ma && previous_end_us <= 30000.0;
        out.push_back(p);
    }
    return true;
}

}  // namespace

RpcFrameExtractStatus ExtractBoundedRpcLine(
    std::string& rx_buffer,
    std::string& line_out,
    size_t max_bytes) {

    line_out.clear();
    const size_t nl = rx_buffer.find('\n');
    if (nl == std::string::npos) {
        if (rx_buffer.size() > max_bytes) {
            return RpcFrameExtractStatus::kOversize;
        }
        return RpcFrameExtractStatus::kIncomplete;
    }
    if (nl > max_bytes) {
        return RpcFrameExtractStatus::kOversize;
    }
    line_out = rx_buffer.substr(0, nl);
    if (!line_out.empty() && line_out.back() == '\r') {
        line_out.pop_back();
    }
    rx_buffer.erase(0, nl + 1);
    return RpcFrameExtractStatus::kComplete;
}

bool ParseBoardStatusResponseJson(const std::string& resp_json, BoardStatusSnapshot& status_out) {
    status_out = BoardStatusSnapshot{};
    RpcJsonVal root;
    RpcJsonParser parser(resp_json);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        status_out.reachable = false;
        status_out.stale = true;
        status_out.error = "Malformed JSON from pitrac-boardd get_status";
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        status_out.reachable = false;
        status_out.stale = true;
        status_out.error = GetStringVal(root.Find("message"), "get_status rejected");
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    const RpcJsonVal* gates = data->Find("gates");
    const RpcJsonVal* caps = data->Find("capabilities");

    status_out.reachable = GetBoolVal(data->Find("reachable"), false);
    status_out.stale = GetBoolVal(data->Find("stale"), true);
    status_out.observed_monotonic_ms = GetInt64Val(data->Find("observed_monotonic_ms"), 0);
    status_out.age_ms = GetInt64Val(data->Find("age_ms"), -1);
    int64_t epoch = -1;
    if (!TryGetInt64Val(data->Find("transport_epoch"), epoch) || epoch < 0 ||
        epoch > std::numeric_limits<uint32_t>::max()) {
        status_out.reachable = false;
        status_out.stale = true;
        status_out.error = "Missing or invalid transport epoch";
        return false;
    }
    status_out.transport_epoch = static_cast<uint32_t>(epoch);
    int64_t tsess = 0;
    if (TryGetInt64Val(data->Find("ticket_session"), tsess) && tsess >= 0 &&
        tsess <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        status_out.ticket_session = static_cast<uint32_t>(tsess);
    }
    status_out.fault_code = static_cast<int>(GetInt64Val(data->Find("fault_code"), -1));
    status_out.mcu_armed = GetBoolVal(data->Find("shot_armed"), false);

    status_out.can_arm_dry = GetBoolVal(
        gates ? gates->Find("can_arm_dry") : data->Find("can_arm_dry"), false);
    status_out.can_arm_live = GetBoolVal(
        gates ? gates->Find("can_arm_live") : data->Find("can_arm_live"), false);
    status_out.reconcile_required = GetBoolVal(
        gates ? gates->Find("reconcile_required") : data->Find("reconcile_required"), false);

    status_out.detected_dry_pass_arm = GetBoolVal(
        caps ? caps->Find("detected_dry_pass_arm") : data->Find("detected_dry_pass_arm"), false);
    status_out.live_strobe_attestation = GetBoolVal(
        caps ? caps->Find("live_strobe_attestation") : data->Find("live_strobe_attestation"), false);
    status_out.binary_shot_report = GetBoolVal(
        caps ? caps->Find("binary_shot_report") : data->Find("binary_shot_report"), false);
    status_out.shot_mic_telemetry = GetBoolVal(
        caps ? caps->Find("shot_mic_telemetry") : data->Find("shot_mic_telemetry"), false);
    int64_t tap_seq = 0;
    if (TryGetInt64Val(data->Find("mic_tap_seq"), tap_seq) && tap_seq >= 0 &&
        tap_seq <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        status_out.mic_tap_seq = static_cast<uint32_t>(tap_seq);
    }
    int64_t tap_ms = 0;
    if (TryGetInt64Val(data->Find("last_tap_ms"), tap_ms) && tap_ms >= 0 &&
        tap_ms <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        status_out.last_tap_ms = static_cast<uint32_t>(tap_ms);
    }
    int64_t duty_pct = 0;
    if (TryGetInt64Val(data->Find("beam_duty_pct"), duty_pct) && duty_pct >= 2 && duty_pct <= 25) {
        status_out.beam_duty_pct = static_cast<int>(duty_pct);
    }
    if (TryGetInt64Val(data->Find("live_applied_beam_duty_pct"), duty_pct) && duty_pct >= 1 && duty_pct <= 25) {
        status_out.live_applied_beam_duty_pct = static_cast<int>(duty_pct);
    }
    status_out.fw_version_str = GetStringVal(
        caps ? caps->Find("fw_version_str") : data->Find("fw_version_str"), "");
    if (const auto* run = data->Find("live_once"); run && run->type == RpcJsonVal::Type::kObject) {
        status_out.live_once_phase = GetStringVal(run->Find("phase"));
    }

    return status_out.reachable;
}

bool ParseShotReportResponseJson(
    const std::string& resp_json,
    std::optional<BoardShotReport>& report_out,
    std::string& err_out) {

    report_out.reset();
    err_out.clear();
    RpcJsonVal root;
    RpcJsonParser parser(resp_json);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from pitrac-boardd get_shot_report";
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        const std::string code = GetStringVal(root.Find("error"), "");
        err_out = code + ": " + GetStringVal(root.Find("message"), "get_shot_report rejected");
        return false;
    }

    const RpcJsonVal* data = DataOrRoot(root);
    int64_t seq = -1;
    if (!TryGetInt64Val(data->Find("seq"), seq)) {
        err_out = "Missing or invalid shot report seq";
        return false;
    }
    const std::string end_name = GetStringVal(data->Find("end_name"), "");
    if (seq == 0 && end_name == "NONE") {
        return true;
    }
    if (end_name.empty() || seq <= 0 || seq > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        err_out = "Out-of-range shot report seq";
        return false;
    }

    BoardShotReport rep{};
    int64_t sess = -1;
    const auto* live = data->Find("live");
    const auto* test = data->Find("test");
    if (!TryGetInt64Val(data->Find("mcu_session"), sess) || sess < 0 ||
        sess > std::numeric_limits<uint32_t>::max() || !live || live->type != RpcJsonVal::Type::kBool ||
        !test || test->type != RpcJsonVal::Type::kBool) {
        err_out = "Shot report missing session, strobe mode or trigger identity";
        return false;
    }
    rep.mcu_session = static_cast<uint32_t>(sess);
    rep.shot_seq = static_cast<uint32_t>(seq);
    rep.host_generation = static_cast<uint32_t>(
        std::max<int64_t>(0, GetInt64Val(data->Find("host_generation"), 0)));
    int64_t t_ms = 0;
    if (TryGetInt64Val(data->Find("t_ms"), t_ms) && t_ms >= 0 &&
        t_ms <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        rep.mcu_timestamp_ms = static_cast<uint32_t>(t_ms);
    }
    rep.trigger_kind = GetBoolVal(data->Find("test"), false) ? TriggerKind::kTest : TriggerKind::kDetected;
    const bool live_mode = GetBoolVal(data->Find("live"), false);
    rep.strobe_mode = live_mode ? StrobeMode::kLive : StrobeMode::kDry;

    if (end_name == "FIRED") {
        rep.cam_outcome = CamHandshakeOutcome::kDone;
        rep.completion_state = BurstCompletionState::kComplete;
    } else if (end_name == "HANDSHAKE") {
        rep.cam_outcome = CamHandshakeOutcome::kDone;
        rep.completion_state = BurstCompletionState::kUnknown;
    } else if (end_name == "CAM_TIMEOUT") {
        rep.cam_outcome = CamHandshakeOutcome::kTimeout;
        rep.completion_state = BurstCompletionState::kAborted;
    } else if (end_name == "ABORTED" || end_name == "REFUSED") {
        rep.cam_outcome = CamHandshakeOutcome::kAborted;
        rep.completion_state = BurstCompletionState::kAborted;
    } else if (end_name == "ENGINE") {
        rep.cam_outcome = CamHandshakeOutcome::kEngineError;
        rep.completion_state = BurstCompletionState::kAborted;
    } else {
        rep.cam_outcome = CamHandshakeOutcome::kUnknown;
        rep.completion_state = BurstCompletionState::kUnknown;
    }

    rep.t_cam_combined_us = GetDoubleVal(data->Find("t_cam_ns"), 0.0) / 1000.0;
    if (GetBoolVal(data->Find("speed_valid"), false)) {
        rep.v_beam_mps = GetDoubleVal(data->Find("speed_mps"), 0.0);
    }

    int64_t opt_val = 0;
    if (TryGetInt64Val(data->Find("cmp_transit_us"), opt_val) && opt_val >= 0 &&
        opt_val <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        rep.cmp_transit_us = static_cast<uint32_t>(opt_val);
    }
    if (TryGetInt64Val(data->Find("adc_transit_ns"), opt_val) && opt_val >= 0 &&
        opt_val <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        rep.adc_transit_ns = static_cast<uint32_t>(opt_val);
    }
    if (TryGetInt64Val(data->Find("adc_peak"), opt_val) && opt_val >= 0 &&
        opt_val <= static_cast<int64_t>(std::numeric_limits<uint16_t>::max())) {
        rep.adc_peak = static_cast<uint16_t>(opt_val);
    }
    if (TryGetInt64Val(data->Find("adc_baseline"), opt_val) && opt_val >= 0 &&
        opt_val <= static_cast<int64_t>(std::numeric_limits<uint16_t>::max())) {
        rep.adc_baseline = static_cast<uint16_t>(opt_val);
    }
    if (TryGetInt64Val(data->Find("adc_sat_samples"), opt_val) && opt_val >= 0 &&
        opt_val <= std::numeric_limits<uint16_t>::max()) {
        rep.adc_sat_samples = static_cast<uint16_t>(opt_val);
    }
    if (const auto* hand = data->Find("hand"); hand && hand->type == RpcJsonVal::Type::kString) {
        rep.hand = hand->str;
    }
    if (const auto* mode = data->Find("pattern_mode"); mode && mode->type == RpcJsonVal::Type::kString) {
        rep.pattern_mode = mode->str;
    }
    if (TryGetInt64Val(data->Find("first_delay_us"), opt_val) && opt_val >= 0 &&
        opt_val <= std::numeric_limits<uint32_t>::max()) {
        rep.first_delay_us = static_cast<uint32_t>(opt_val);
    }
    if (TryGetInt64Val(data->Find("quality"), opt_val) && opt_val >= 0 &&
        opt_val <= static_cast<int64_t>(std::numeric_limits<uint16_t>::max())) {
        rep.detect_quality = static_cast<uint16_t>(opt_val);
    }
    if (TryGetInt64Val(data->Find("lut_bin"), opt_val) && opt_val >= 0 && opt_val < 255) {
        rep.lut_bin = static_cast<uint8_t>(opt_val);
    }
    rep.used_fallback = GetBoolVal(data->Find("used_fallback"), false);
    rep.interval_uncertain = GetBoolVal(data->Find("interval_uncertain"), false);
    rep.late_trigger = GetBoolVal(data->Find("late"), false);
    rep.mic_backup = GetBoolVal(data->Find("mic_backup"), false);
    rep.is_probe = GetBoolVal(data->Find("probe"), false);

    if (const auto* mic_node = data->Find("mic"); mic_node && mic_node->type == RpcJsonVal::Type::kObject) {
        ShotMicTelemetry mt{};
        int64_t mv = 0;
        if (TryGetInt64Val(mic_node->Find("seq"), mv) && mv >= 0 &&
            mv <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            mt.seq = static_cast<uint32_t>(mv);
        }
        mt.valid = GetBoolVal(mic_node->Find("valid"), false);
        mt.onset_valid = GetBoolVal(mic_node->Find("onset_valid"), false);
        mt.conv_err = GetBoolVal(mic_node->Find("conv_err"), false);
        mt.mic_backup = GetBoolVal(mic_node->Find("mic_backup"), false);
        mt.backup_pat = GetStringVal(mic_node->Find("backup_pat"), "");
        if (TryGetInt64Val(mic_node->Find("baseline"), mv) && mv >= 0 && mv <= 65535) {
            mt.baseline = static_cast<uint16_t>(mv);
        }
        if (TryGetInt64Val(mic_node->Find("peak_dev"), mv) && mv >= 0 && mv <= 65535) {
            mt.peak_dev = static_cast<uint16_t>(mv);
        }
        mt.rms = GetDoubleVal(mic_node->Find("rms"), 0.0);
        if (TryGetInt64Val(mic_node->Find("onset_thresh"), mv) && mv >= 0 && mv <= 65535) {
            mt.onset_thresh = static_cast<uint16_t>(mv);
        }
        if (TryGetInt64Val(mic_node->Find("mic_onset_lead_us"), mv) &&
            mv >= std::numeric_limits<int32_t>::min() &&
            mv <= std::numeric_limits<int32_t>::max()) {
            mt.mic_onset_lead_us = static_cast<int32_t>(mv);
        }
        rep.mic = std::move(mt);
    }

    rep.observed_monotonic_ns = GetInt64Val(data->Find("observed_monotonic_ns"), 0);
    if (!ParsePulsesArray(data->Find("pulses"), live_mode, rep.scheduled_pulses) ||
        (end_name == "FIRED" && rep.scheduled_pulses.empty())) {
        err_out = "Missing or invalid shot report pulses (expected ordered rises and positive widths in us)";
        return false;
    }

    // Optional fields (t_cam0_us, t_cam1_us, cam_timeout_mask, board_uid,
    // echoed_host_generation) remain std::nullopt because Protocol 5 does not emit them.
    report_out = std::move(rep);
    return true;
}

UnixSocketBoardClient::UnixSocketBoardClient(std::string socket_path)
    : socket_path_(std::move(socket_path)) {}

UnixSocketBoardClient::~UnixSocketBoardClient() {
    lease_held_ = false;
    Disconnect();
}

void UnixSocketBoardClient::Disconnect() {
#ifdef __linux__
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
    rx_buffer_.clear();
}

void UnixSocketBoardClient::HandleTransportDrop() {
    if (lease_held_) {
        lease_held_ = false;
        lease_lost_ = true;
    }
    Disconnect();
}

bool UnixSocketBoardClient::EnsureConnected(std::string& err_out) {
#ifdef __linux__
    if (lease_lost_) {
        err_out = "SHOT_SESSION lease lost on pitrac-boardd socket disconnect; refusing silent reconnect";
        return false;
    }
    if (fd_ >= 0) return true;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        err_out = "socket(AF_UNIX) failed: " + std::string(std::strerror(errno));
        return false;
    }
    struct timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socket_path_.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        err_out = "pitrac-boardd socket path too long";
        return false;
    }
    std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        err_out = "Cannot connect to pitrac-boardd at " + socket_path_ + ": " + std::strerror(errno);
        ::close(fd);
        return false;
    }
    fd_ = fd;
    rx_buffer_.clear();
    return true;
#else
    err_out = "AF_UNIX pitrac-boardd client requires Linux";
    return false;
#endif
}

bool UnixSocketBoardClient::SendRpc(const std::string& request_json, std::string& response_json, std::string& err_out) {
#ifdef __linux__
    response_json.clear();
    err_out.clear();
    if (!EnsureConnected(err_out)) return false;

    std::string line = request_json + "\n";
    if (line.size() > kMaxBoardRpcFrameBytes) {
        err_out = "RPC request exceeds maximum frame size";
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    size_t sent = 0;
    while (sent < line.size()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            err_out = "Timed out sending RPC to pitrac-boardd";
            HandleTransportDrop();
            return false;
        }
        const int rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd{fd_, POLLOUT, 0};
        const int pr = ::poll(&pfd, 1, std::max(1, rem_ms));
        if (pr < 0) {
            if (errno == EINTR) continue;
            err_out = "poll(POLLOUT) to pitrac-boardd failed: " + std::string(std::strerror(errno));
            HandleTransportDrop();
            return false;
        }
        if (pr == 0) {
            err_out = "Timed out waiting to send RPC to pitrac-boardd";
            HandleTransportDrop();
            return false;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            err_out = "pitrac-boardd socket closed during send";
            HandleTransportDrop();
            return false;
        }
        ssize_t wr = ::send(fd_, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
        if (wr < 0) {
            if (errno == EINTR) continue;
            err_out = "send to pitrac-boardd failed: " + std::string(std::strerror(errno));
            HandleTransportDrop();
            return false;
        }
        if (wr == 0) {
            err_out = "Short send to pitrac-boardd";
            HandleTransportDrop();
            return false;
        }
        sent += static_cast<size_t>(wr);
    }

    char buf[4096];
    while (true) {
        const RpcFrameExtractStatus st = ExtractBoundedRpcLine(rx_buffer_, response_json, kMaxBoardRpcFrameBytes);
        if (st == RpcFrameExtractStatus::kComplete) {
            if (response_json.empty()) {
                err_out = "Empty RPC line from pitrac-boardd";
                HandleTransportDrop();
                return false;
            }
            return true;
        }
        if (st == RpcFrameExtractStatus::kOversize) {
            err_out = "Oversize RPC response from pitrac-boardd (missing newline within bound)";
            HandleTransportDrop();
            return false;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            err_out = "Timed out waiting for '\\n'-terminated RPC response from pitrac-boardd";
            HandleTransportDrop();
            return false;
        }
        const int rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd{fd_, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, std::max(1, rem_ms));
        if (pr < 0) {
            if (errno == EINTR) continue;
            err_out = "poll(POLLIN) from pitrac-boardd failed: " + std::string(std::strerror(errno));
            HandleTransportDrop();
            return false;
        }
        if (pr == 0) {
            err_out = "Timed out waiting for pitrac-boardd RPC response";
            HandleTransportDrop();
            return false;
        }
        const size_t cap = std::min<size_t>(
            sizeof(buf), (kMaxBoardRpcFrameBytes + 1u) - std::min(rx_buffer_.size(), kMaxBoardRpcFrameBytes));
        ssize_t n = ::recv(fd_, buf, cap, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            err_out = "recv from pitrac-boardd failed: " + std::string(std::strerror(errno));
            HandleTransportDrop();
            return false;
        }
        if (n == 0) {
            err_out = "pitrac-boardd socket EOF before '\\n'-terminated RPC frame";
            HandleTransportDrop();
            return false;
        }
        rx_buffer_.append(buf, static_cast<size_t>(n));
    }
#else
    (void)request_json;
    response_json.clear();
    err_out = "AF_UNIX pitrac-boardd client requires Linux";
    return false;
#endif
}

bool UnixSocketBoardClient::AcquireShotSessionLease(std::string& lease_id_out, std::string& err_out) {
    lease_id_out.clear();
    // Explicit re-acquire resets any prior lost-lease latch on a fresh connection.
    if (lease_lost_) {
        Disconnect();
        lease_lost_ = false;
    }
    std::string resp;
    if (!SendRpc("{\"op\":\"acquire_lease\",\"params\":{\"kind\":\"SHOT_SESSION\"}}", resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from acquire_lease";
        Disconnect();
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        err_out = GetStringVal(root.Find("message"), "acquire_lease rejected");
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    lease_id_out = GetStringVal(data->Find("lease_id"), "");
    if (lease_id_out.empty()) {
        err_out = "acquire_lease succeeded without lease_id";
        Disconnect();
        return false;
    }
    lease_held_ = true;
    lease_lost_ = false;
    return true;
}

bool UnixSocketBoardClient::ReleaseShotSessionLease(const std::string& lease_id, std::string& err_out) {
    lease_held_ = false;
    if (lease_lost_) {
        Disconnect();
        err_out = "Lease already lost on prior socket disconnect";
        return false;
    }
    std::string resp;
    bool ok = SendRpc(
        "{\"op\":\"release_lease\",\"params\":{\"lease_id\":\"" + JsonEscape(lease_id) + "\"}}",
        resp, err_out);
    Disconnect();
    if (!ok) return false;
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || !GetBoolVal(root.Find("ok"), false)) {
        err_out = GetStringVal(root.Find("message"), "release_lease rejected");
        return false;
    }
    return true;
}

bool UnixSocketBoardClient::SetCamerasReady(bool ready, std::string& err_out) {
    std::string resp;
    const std::string ready_str = ready ? "true" : "false";
    if (!SendRpc("{\"op\":\"set_cameras_ready\",\"params\":{\"ready\":" + ready_str + "}}", resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || !GetBoolVal(root.Find("ok"), false)) {
        err_out = GetStringVal(root.Find("message"), "set_cameras_ready rejected");
        return false;
    }
    return true;
}

bool UnixSocketBoardClient::VerifyLiveReadiness(bool& attested_out, std::string& detail_out) {
    attested_out = false;
    detail_out.clear();
    std::string resp;
    if (!SendRpc("{\"op\":\"verify_live_readiness\",\"params\":{}}", resp, detail_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        detail_out = "Malformed JSON from verify_live_readiness";
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        detail_out = GetStringVal(root.Find("error"), "") + ": " + GetStringVal(root.Find("message"), "");
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    attested_out = GetBoolVal(data->Find("attested"), false);
    if (!attested_out) {
        detail_out = GetStringVal(data->Find("reason"), "");
        if (detail_out.empty()) detail_out = "Board strobe live readiness not attested";
    }
    return true;
}

bool UnixSocketBoardClient::RegisterLiveOnce(int duty_pct, bool require_ready_ball, std::string& err_out) {
    const std::string req = "{\"op\":\"register_live_once\",\"params\":{\"beam_duty_pct\":" +
        std::to_string(duty_pct) + ",\"require_ready_ball\":" + (require_ready_ball ? "true" : "false") + "}}";
    std::string resp;
    if (!SendRpc(req, resp, err_out)) return false;
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || !GetBoolVal(root.Find("ok")) || !GetBoolVal(DataOrRoot(root)->Find("waiting"))) {
        err_out = GetStringVal(root.Find("message"), "One-shot registration not acknowledged");
        return false;
    }
    return true;
}

bool UnixSocketBoardClient::SetBeamDutyPct(int duty_pct, std::string& err_out) {
    if (duty_pct < 2 || duty_pct > 25) {
        err_out = "beam_duty_pct must be within 2..25 (CR-12 operating limit)";
        return false;
    }
    std::string resp;
    const std::string req =
        "{\"op\":\"set_beam_duty\",\"params\":{\"beam_duty_pct\":" + std::to_string(duty_pct) + "}}";
    if (!SendRpc(req, resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || !GetBoolVal(root.Find("ok"), false)) {
        err_out = GetStringVal(root.Find("message"), "set_beam_duty rejected");
        return false;
    }
    return true;
}

bool UnixSocketBoardClient::DisarmLiveForSleep(std::string& err_out) {
    std::string resp;
    if (!SendRpc("{\"op\":\"disarm_live_for_sleep\",\"params\":{}}", resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from disarm_live_for_sleep";
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    if (!GetBoolVal(root.Find("ok"), false) || !GetBoolVal(data->Find("verified"), false)) {
        err_out = GetStringVal(root.Find("message"), "disarm_live_for_sleep verification failed");
        return false;
    }
    return true;
}

bool UnixSocketBoardClient::ArmOneShot(
    bool strobe_live,
    uint32_t& generation_out,
    int64_t& arm_ack_monotonic_ns_out,
    std::string& err_out) {

    std::string resp;
    const std::string req = strobe_live
        ? "{\"op\":\"arm_shot\",\"params\":{\"strobe_live\":true}}"
        : "{\"op\":\"arm_shot\",\"params\":{\"strobe_live\":false,\"enable_beam_for_dry\":true}}";
    if (!SendRpc(req, resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from arm_shot";
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        err_out = GetStringVal(root.Find("error"), "") + ": " + GetStringVal(root.Find("message"), "");
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    generation_out = static_cast<uint32_t>(std::max<int64_t>(0, GetInt64Val(data->Find("generation"), 0)));
    arm_ack_monotonic_ns_out = GetInt64Val(data->Find("arm_ack_monotonic_ns"), 0);
    return generation_out > 0 && arm_ack_monotonic_ns_out > 0;
}

bool UnixSocketBoardClient::ArmOneShotWithBeamDuty(
    bool strobe_live,
    int beam_duty_pct,
    uint32_t& generation_out,
    int64_t& arm_ack_monotonic_ns_out,
    std::string& err_out) {
    if (beam_duty_pct < 2 || beam_duty_pct > 25) {
        err_out = "beam_duty_pct must be within 2..25 (CR-12 operating limit)";
        return false;
    }
    std::string resp;
    const std::string req = strobe_live
        ? "{\"op\":\"arm_shot\",\"params\":{\"strobe_live\":true,\"beam_duty_pct\":" + std::to_string(beam_duty_pct) + "}}"
        : "{\"op\":\"arm_shot\",\"params\":{\"strobe_live\":false,\"enable_beam_for_dry\":true,\"beam_duty_pct\":" + std::to_string(beam_duty_pct) + "}}";
    if (!SendRpc(req, resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from arm_shot";
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        err_out = GetStringVal(root.Find("error"), "") + ": " + GetStringVal(root.Find("message"), "");
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    generation_out = static_cast<uint32_t>(std::max<int64_t>(0, GetInt64Val(data->Find("generation"), 0)));
    arm_ack_monotonic_ns_out = GetInt64Val(data->Find("arm_ack_monotonic_ns"), 0);
    return generation_out > 0 && arm_ack_monotonic_ns_out > 0;
}

bool UnixSocketBoardClient::DisarmAndVerifyIdle(std::string& err_out) {
    std::string resp;
    if (!SendRpc("{\"op\":\"disarm_shot\",\"params\":{}}", resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from disarm_shot";
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    if (!GetBoolVal(root.Find("ok"), false) || !GetBoolVal(data->Find("verified"), false)) {
        err_out = GetStringVal(root.Find("message"), "disarm_shot verification failed");
        return false;
    }
    return true;
}

bool UnixSocketBoardClient::PollFreshStatus(BoardStatusSnapshot& status_out) {
    status_out = BoardStatusSnapshot{};
    std::string resp, err;
    if (!SendRpc("{\"op\":\"get_status\",\"params\":{\"fresh\":true}}", resp, err)) {
        status_out.reachable = false;
        status_out.stale = true;
        status_out.error = err;
        return false;
    }
    return ParseBoardStatusResponseJson(resp, status_out);
}

bool UnixSocketBoardClient::FetchRetainedReport(std::optional<BoardShotReport>& report_out, std::string& err_out) {
    report_out.reset();
    err_out.clear();
    std::string resp;
    if (!SendRpc("{\"op\":\"get_shot_report\",\"params\":{}}", resp, err_out)) {
        return false;
    }
    return ParseShotReportResponseJson(resp, report_out, err_out);
}

}  // namespace golf_sim::v4
