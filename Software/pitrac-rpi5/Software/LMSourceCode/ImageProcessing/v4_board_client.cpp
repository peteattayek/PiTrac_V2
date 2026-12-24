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
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <sstream>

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
        const size_t first_digit = pos_;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
        // strtoll accepts leading zeroes, but 01 and -01 are not JSON integers.
        if (pos_ == first_digit || (s_[first_digit] == '0' && pos_ - first_digit > 1)) return false;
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

struct ParsedPulseMeta {
    double peak_ma = 0.0;
    bool unwatched_flag = false;
    bool has_frame_index = false;
};

bool TryParseFwVersionMajorMinor(const std::string& s, uint32_t& major_out, uint32_t& minor_out) {
    if (s.empty()) return false;
    size_t i = 0;
    auto parse_u32 = [&](uint32_t& dst) -> bool {
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        uint64_t v = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            v = v * 10u + static_cast<uint64_t>(s[i] - '0');
            if (v > std::numeric_limits<uint32_t>::max()) return false;
            ++i;
        }
        dst = static_cast<uint32_t>(v);
        return true;
    };
    uint32_t maj = 0;
    uint32_t min = 0;
    // boardd uses 0.0 before capability discovery. It is not a legacy image.
    if (!parse_u32(maj) || maj == 0 || maj > 0xFFFFu) return false;
    if (i >= s.size() || s[i] != '.') return false;
    ++i;
    if (!parse_u32(min) || min > 0xFFFFu) return false;
    if (i < s.size() && s[i] != '.' && s[i] != '-' && s[i] != ' ') return false;
    major_out = maj;
    minor_out = min;
    return true;
}

// LINK_PING carries a packed major:minor. boardd normally supplies both
// representations under capabilities; report-only fixtures can use either.
std::string ReadFwVersion(const RpcJsonVal& data) {
    const auto* fw = data.Find("fw_version");
    if (fw && fw->is_int && fw->i64 >= 0x10000 && fw->i64 <= std::numeric_limits<uint32_t>::max()) {
        const auto packed = static_cast<uint32_t>(fw->i64);
        return std::to_string(packed >> 16u) + "." + std::to_string(packed & 0xFFFFu);
    }
    return GetStringVal(data.Find("fw_version_str"), GetStringVal(fw));
}

bool ParsePulsesArray(const RpcJsonVal* pulses_val,
                      std::vector<ScheduledPulse>& out,
                      std::vector<ParsedPulseMeta>& meta_out) {
    out.clear();
    meta_out.clear();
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
        ParsedPulseMeta pm{};
        pm.peak_ma = GetDoubleVal(elem.Find("peak_ma"), 0.0);
        pm.unwatched_flag = GetBoolVal(elem.Find("unwatched"), false);
        if (const RpcJsonVal* fi_node = elem.Find("frame_index");
            fi_node && fi_node->type != RpcJsonVal::Type::kNull) {
            int64_t fi_val = -1;
            if (!TryGetInt64Val(fi_node, fi_val) || fi_val < 0 ||
                fi_val >= static_cast<int64_t>(kMaxShotBurstFrames)) {
                return false;
            }
            p.frame_index = static_cast<uint8_t>(fi_val);
            pm.has_frame_index = true;
        }
        p.current_verified = false;
        out.push_back(p);
        meta_out.push_back(pm);
    }
    return true;
}

template <typename UIntT>
bool TryReadReqUInt(
    const RpcJsonVal* obj,
    const char* field_name,
    UIntT& out,
    std::string& err_out,
    const char* prefix = "shot_ext.") {
    const RpcJsonVal* node = obj ? obj->Find(field_name) : nullptr;
    int64_t val = -1;
    if (!TryGetInt64Val(node, val) || val < 0 ||
        val > static_cast<int64_t>(std::numeric_limits<UIntT>::max())) {
        err_out = std::string("Missing or out-of-range ") + prefix + field_name;
        return false;
    }
    out = static_cast<UIntT>(val);
    return true;
}

template <typename UIntT>
bool TryReadOptUIntSentinel(
    const RpcJsonVal* obj,
    const char* field_name,
    UIntT sentinel,
    std::optional<UIntT>& out,
    std::string& err_out,
    const char* prefix = "shot_ext.") {
    out.reset();
    const RpcJsonVal* node = obj ? obj->Find(field_name) : nullptr;
    if (!node || node->type == RpcJsonVal::Type::kNull) return true;
    int64_t val = -1;
    if (!TryGetInt64Val(node, val) || val < 0 ||
        val > static_cast<int64_t>(std::numeric_limits<UIntT>::max())) {
        err_out = std::string("Invalid or out-of-range ") + prefix + field_name;
        return false;
    }
    const auto uval = static_cast<UIntT>(val);
    if (uval != sentinel) {
        out = uval;
    }
    return true;
}

template <typename UIntT>
bool TryReadOptUInt(
    const RpcJsonVal* obj,
    const char* field_name,
    UIntT& out,
    std::string& err_out,
    const char* prefix = "shot_frames.") {
    const RpcJsonVal* node = obj ? obj->Find(field_name) : nullptr;
    if (!node) return true;
    int64_t val = -1;
    if (!node->is_int || !TryGetInt64Val(node, val) || val < 0 ||
        val > static_cast<int64_t>(std::numeric_limits<UIntT>::max())) {
        err_out = std::string("Invalid or out-of-range ") + prefix + field_name;
        return false;
    }
    out = static_cast<UIntT>(val);
    return true;
}

template <typename IntT>
bool TryReadOptInt(
    const RpcJsonVal* obj,
    const char* field_name,
    IntT& out,
    std::string& err_out,
    const char* prefix = "shot_frames.") {
    const RpcJsonVal* node = obj ? obj->Find(field_name) : nullptr;
    if (!node) return true;
    int64_t val = 0;
    if (!node->is_int || !TryGetInt64Val(node, val) ||
        val < static_cast<int64_t>(std::numeric_limits<IntT>::min()) ||
        val > static_cast<int64_t>(std::numeric_limits<IntT>::max())) {
        err_out = std::string("Invalid or out-of-range ") + prefix + field_name;
        return false;
    }
    out = static_cast<IntT>(val);
    return true;
}

bool TryParseShotExtNode(const RpcJsonVal* ext_node, ShotExtTelemetry& out, std::string& err_out) {
    if (!ext_node || ext_node->type != RpcJsonVal::Type::kObject) {
        err_out = "shot_ext must be a JSON object";
        return false;
    }
    if (!TryReadReqUInt<uint8_t>(ext_node, "ext_version", out.ext_version, err_out) ||
        out.ext_version != 1) {
        if (err_out.empty()) err_out = "Unsupported shot_ext.ext_version";
        return false;
    }
    if (!TryReadReqUInt<uint32_t>(ext_node, "boot_session_id", out.boot_session_id, err_out) ||
        !TryReadReqUInt<uint32_t>(ext_node, "sup_session_id", out.sup_session_id, err_out) ||
        !TryReadReqUInt<uint32_t>(ext_node, "attempt_gen", out.attempt_gen, err_out) ||
        !TryReadReqUInt<uint32_t>(ext_node, "shot_seq", out.shot_seq, err_out) ||
        !TryReadReqUInt<uint32_t>(ext_node, "t_ms", out.t_ms, err_out) ||
        !TryReadOptUIntSentinel<uint8_t>(ext_node, "trigger_mode_requested", 0xFFu, out.trigger_mode_requested, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "trigger_source_actual", out.trigger_source_actual, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "mic_decision_reason", out.mic_decision_reason, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "sat_history", out.sat_history, err_out) ||
        !TryReadOptUIntSentinel<uint16_t>(ext_node, "sat_samples_truthful", 0xFFFFu, out.sat_samples_truthful, err_out) ||
        !TryReadOptUIntSentinel<uint8_t>(ext_node, "profile_requested", 0xFFu, out.profile_requested, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "profile_executed", out.profile_executed, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "fallback_reason", out.fallback_reason, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "first_delay_time_ref", out.first_delay_time_ref, err_out) ||
        !TryReadReqUInt<uint16_t>(ext_node, "evidence_flags", out.evidence_flags, err_out) ||
        !TryReadOptUIntSentinel<uint16_t>(ext_node, "arm_beam_cfg_duty_pm", 0xFFFFu, out.arm_beam_cfg_duty_pm, err_out) ||
        !TryReadOptUIntSentinel<uint16_t>(ext_node, "arm_beam_applied_duty_pm", 0xFFFFu, out.arm_beam_applied_duty_pm, err_out) ||
        !TryReadOptUIntSentinel<uint16_t>(ext_node, "trig_beam_applied_duty_pm", 0xFFFFu, out.trig_beam_applied_duty_pm, err_out) ||
        !TryReadOptUIntSentinel<uint16_t>(ext_node, "mic_rise_us", 0xFFFFu, out.mic_rise_us, err_out) ||
        !TryReadOptUIntSentinel<uint32_t>(ext_node, "mic_onset_t_ms", 0xFFFFFFFFu, out.mic_onset_t_ms, err_out) ||
        !TryReadOptUIntSentinel<uint32_t>(ext_node, "warmup_ms", 0xFFFFFFFFu, out.warmup_ms, err_out) ||
        !TryReadOptUIntSentinel<uint32_t>(ext_node, "trigger_latency_us", 0xFFFFFFFFu, out.trigger_latency_us, err_out) ||
        !TryReadOptUIntSentinel<uint32_t>(ext_node, "analysis_us", 0xFFFFFFFFu, out.analysis_us, err_out) ||
        !TryReadOptUIntSentinel<uint32_t>(ext_node, "recovery_ms", 0xFFFFFFFFu, out.recovery_ms, err_out) ||
        !TryReadReqUInt<uint16_t>(ext_node, "watched_pulse_mask", out.watched_pulse_mask, err_out) ||
        !TryReadReqUInt<uint16_t>(ext_node, "unwatched_pulse_mask", out.unwatched_pulse_mask, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "n_pulses_programmed", out.n_pulses_programmed, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "n_pulses_watched", out.n_pulses_watched, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "n_pulses_unwatched", out.n_pulses_unwatched, err_out) ||
        !TryReadReqUInt<uint8_t>(ext_node, "speed_quality_code", out.speed_quality_code, err_out)) {
        return false;
    }
    out.trigger_source_name = GetStringVal(ext_node->Find("trigger_source_name"), "");
    out.sat_history_name = GetStringVal(ext_node->Find("sat_history_name"), "");
    if (const RpcJsonVal* h = ext_node->Find("hand"); h && h->type != RpcJsonVal::Type::kNull) {
        if (h->type != RpcJsonVal::Type::kString) {
            err_out = "Invalid shot_ext.hand";
            return false;
        }
        out.hand = h->str;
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
    status_out.caps_discovered = GetBoolVal(
        caps ? caps->Find("caps_discovered") : data->Find("caps_discovered"), false);
    status_out.ext_contract_version = static_cast<int>(GetInt64Val(
        caps ? caps->Find("ext_contract_version") : data->Find("ext_contract_version"), 0));
    int64_t cflags = 0;
    if (TryGetInt64Val(caps ? caps->Find("cap_flags") : data->Find("cap_flags"), cflags) &&
        cflags >= 0 && cflags <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        status_out.cap_flags = static_cast<uint32_t>(cflags);
    }
    int64_t boot_id = 0;
    if (TryGetInt64Val(caps ? caps->Find("boot_session_id") : data->Find("boot_session_id"), boot_id) &&
        boot_id > 0 && boot_id <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        status_out.boot_session_id = static_cast<uint32_t>(boot_id);
    }
    status_out.sat_history_truthful = GetBoolVal(
        caps ? caps->Find("sat_history_truthful") : data->Find("sat_history_truthful"), false);
    status_out.custom_profile_strict = GetBoolVal(
        caps ? caps->Find("custom_profile_strict") : data->Find("custom_profile_strict"), false);
    status_out.supervised_oneshot_v174 = GetBoolVal(
        caps ? caps->Find("supervised_oneshot_v174") : data->Find("supervised_oneshot_v174"), false);
    status_out.mic_only_beam_off = GetBoolVal(
        caps ? caps->Find("mic_only_beam_off") : data->Find("mic_only_beam_off"), false);
    status_out.shot_ext_evidence = GetBoolVal(
        caps ? caps->Find("shot_ext_evidence") : data->Find("shot_ext_evidence"), false);
    status_out.applied_beam_duty = GetBoolVal(
        caps ? caps->Find("applied_beam_duty") : data->Find("applied_beam_duty"), false);
    status_out.multi_frame_shots = GetBoolVal(
        caps ? caps->Find("multi_frame_shots") : data->Find("multi_frame_shots"), false);
    status_out.supports_outdoor_shutter = GetBoolVal(data->Find("supports_outdoor_shutter"), false);
    status_out.exposure_mode = GetStringVal(data->Find("exposure_mode"), "indoor");
    status_out.live_trigger_mode = GetStringVal(data->Find("live_trigger_mode"), "optical_short");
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
    const RpcJsonVal* sup = data->Find("sup_status");
    const RpcJsonVal* sup_obj = (sup && sup->type == RpcJsonVal::Type::kObject) ? sup : nullptr;
    int64_t live_exit_val = -1;
    if (TryGetInt64Val(sup_obj ? sup_obj->Find("strobe_live_exit") : data->Find("strobe_live_exit"), live_exit_val) &&
        live_exit_val >= 0 && live_exit_val <= 255) {
        status_out.strobe_live_exit = static_cast<uint8_t>(live_exit_val);
    }
    int64_t disarm_reason_val = -1;
    if (TryGetInt64Val(sup_obj ? sup_obj->Find("shot_disarm_reason") : data->Find("shot_disarm_reason"), disarm_reason_val) &&
        disarm_reason_val >= 0 && disarm_reason_val <= 255) {
        status_out.shot_disarm_reason = static_cast<uint8_t>(disarm_reason_val);
    }
    if (caps) status_out.fw_version_str = ReadFwVersion(*caps);
    if (status_out.fw_version_str.empty()) status_out.fw_version_str = ReadFwVersion(*data);
    if (const auto* run = data->Find("live_once"); run && run->type == RpcJsonVal::Type::kObject) {
        status_out.live_once_phase = GetStringVal(run->Find("phase"));
    }

    return status_out.reachable;
}

bool ParseShotReportResponseJson(
    const std::string& resp_json,
    std::optional<BoardShotReport>& report_out,
    std::string& err_out,
    const std::string& fallback_fw_version_str) {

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
    rep.mcu_end_name = end_name;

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
    if (const auto* asym_node = data->Find("adc_asym_q8");
        asym_node && asym_node->type != RpcJsonVal::Type::kNull) {
        // Require an integer token before TryGetInt64Val's tolerant float fallback.
        if (!asym_node->is_int || !TryGetInt64Val(asym_node, opt_val) ||
            opt_val < static_cast<int64_t>(std::numeric_limits<int16_t>::min()) ||
            opt_val > static_cast<int64_t>(std::numeric_limits<int16_t>::max())) {
            err_out = "adc_asym_q8 out of int16 [-32768..32767] range or non-integer";
            return false;
        }
        rep.adc_asym_q8 = static_cast<int16_t>(opt_val);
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
        mt.mic_only = GetBoolVal(mic_node->Find("mic_only"), false);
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
    std::vector<ParsedPulseMeta> pulse_meta;
    if (!ParsePulsesArray(data->Find("pulses"), rep.scheduled_pulses, pulse_meta) ||
        (end_name == "FIRED" && rep.scheduled_pulses.empty())) {
        err_out = "Missing or invalid shot report pulses (expected ordered rises and positive widths in us)";
        return false;
    }

    if (const auto* ext_node = data->Find("shot_ext"); ext_node && ext_node->type != RpcJsonVal::Type::kNull) {
        ShotExtTelemetry ext{};
        if (!TryParseShotExtNode(ext_node, ext, err_out)) {
            return false;
        }
        if (ext.shot_seq != rep.shot_seq ||
            (rep.mcu_timestamp_ms.has_value() && ext.t_ms != *rep.mcu_timestamp_ms) ||
            static_cast<size_t>(ext.n_pulses_programmed) != rep.scheduled_pulses.size()) {
            err_out = "shot_ext correlation mismatch against LINK_SHOT_REPORT";
            return false;
        }
        rep.shot_ext = std::move(ext);
    }

    if (const auto* sf_err = data->Find("shot_frames_join_error");
        sf_err && sf_err->type != RpcJsonVal::Type::kNull) {
        err_out = "shot_frames join error: " + GetStringVal(sf_err, "invalid");
        return false;
    }

    if (const auto* sf_node = data->Find("shot_frames");
        sf_node && sf_node->type != RpcJsonVal::Type::kNull) {
        if (sf_node->type != RpcJsonVal::Type::kObject) {
            err_out = "shot_frames must be a JSON object";
            return false;
        }
        uint8_t frames_ver = 0;
        uint32_t sf_boot_id = 0;
        uint32_t sf_seq = 0;
        uint8_t sf_n_pulses = 0;
        if (!TryReadReqUInt<uint8_t>(sf_node, "frames_version", frames_ver, err_out, "shot_frames.") ||
            frames_ver != 1u ||
            !TryReadReqUInt<uint32_t>(sf_node, "boot_session_id", sf_boot_id, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint32_t>(sf_node, "seq", sf_seq, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint8_t>(sf_node, "frame_count", rep.frame_count, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint8_t>(sf_node, "strobe_frames", rep.strobe_frames, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint8_t>(sf_node, "flags", rep.frame_flags, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint8_t>(sf_node, "n_pulses", sf_n_pulses, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint16_t>(sf_node, "frame_gap_us", rep.frame_gap_us, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint16_t>(sf_node, "frame_period_us", rep.frame_period_us, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint32_t>(sf_node, "hold0_us", rep.hold0_us, err_out, "shot_frames.") ||
            !TryReadReqUInt<uint32_t>(sf_node, "hold_rest_us", rep.hold_rest_us, err_out, "shot_frames.") ||
            !TryReadOptUIntSentinel<uint8_t>(sf_node, "bg_frame_index", 0xFFu, rep.bg_frame_index, err_out, "shot_frames.") ||
            !TryReadOptUInt<uint16_t>(sf_node, "refine_reject_mask", rep.refine_reject_mask, err_out, "shot_frames.") ||
            !TryReadOptUInt<uint16_t>(sf_node, "mic_stalta_q8", rep.mic_stalta_q8, err_out, "shot_frames.") ||
            !TryReadOptUInt<uint16_t>(sf_node, "mic_200ms_peak_dev", rep.mic_200ms_peak_dev, err_out, "shot_frames.") ||
            !TryReadOptInt<int32_t>(sf_node, "mic_200ms_lead_us", rep.mic_200ms_lead_us, err_out, "shot_frames.") ||
            !TryReadOptUInt<uint8_t>(sf_node, "mic_200ms_flags", rep.mic_200ms_flags, err_out, "shot_frames.") ||
            !TryReadOptUInt<uint16_t>(sf_node, "reject_peak_dev", rep.reject_peak_dev, err_out, "shot_frames.")) {
            if (err_out.empty()) err_out = "Unsupported shot_frames.frames_version";
            return false;
        }
        // Firmware uses the CLI ticket session as shot_boot_session(). Before
        // the first ticket boardd can legitimately report mcu_session == 0.
        if (sf_boot_id == 0u || (rep.mcu_session != 0u && sf_boot_id != rep.mcu_session) ||
            sf_seq != rep.shot_seq ||
            static_cast<size_t>(sf_n_pulses) != rep.scheduled_pulses.size() ||
            (rep.shot_ext.has_value() && sf_boot_id != rep.shot_ext->boot_session_id)) {
            err_out = "shot_frames correlation mismatch against LINK_SHOT_REPORT";
            return false;
        }
        const RpcJsonVal* pfi = sf_node->Find("pulse_frame_idx");
        if (!pfi || pfi->type == RpcJsonVal::Type::kNull) {
            pfi = sf_node->Find("pulse_frame_indices");
        }
        if (pfi && pfi->type != RpcJsonVal::Type::kNull) {
            if (pfi->type != RpcJsonVal::Type::kArray ||
                pfi->arr.size() != rep.scheduled_pulses.size()) {
                err_out = "Invalid shot_frames.pulse_frame_indices length";
                return false;
            }
            for (size_t k = 0; k < pfi->arr.size(); ++k) {
                int64_t fi_val = -1;
                if (!TryGetInt64Val(&pfi->arr[k], fi_val) || fi_val < 0 ||
                    fi_val >= static_cast<int64_t>(rep.frame_count)) {
                    err_out = "Invalid shot_frames.pulse_frame_indices element";
                    return false;
                }
                const auto fi_u8 = static_cast<uint8_t>(fi_val);
                if (pulse_meta[k].has_frame_index && rep.scheduled_pulses[k].frame_index != fi_u8) {
                    err_out = "Pulse frame_index mismatch between pulses[] and shot_frames";
                    return false;
                }
                rep.scheduled_pulses[k].frame_index = fi_u8;
            }
        } else if (rep.frame_count > 1u &&
                   std::any_of(pulse_meta.begin(), pulse_meta.end(),
                               [](const ParsedPulseMeta& pm) { return !pm.has_frame_index; })) {
            err_out = "Missing multi-frame pulse assignment";
            return false;
        }
    }

    // Top-level aliases are not independently correlated evidence. They may
    // confirm the joined layout or legacy one-frame defaults, never replace them.
    auto matches_count = [&](const char* key, uint8_t expected) {
        const auto* node = data->Find(key);
        int64_t value = -1;
        return !node || (TryGetInt64Val(node, value) && value == expected);
    };
    std::optional<uint8_t> top_bg;
    if (!matches_count("frame_count", rep.frame_count) ||
        !matches_count("strobe_frames", rep.strobe_frames) ||
        (data->Find("bg_frame_index") &&
         (!TryReadOptUIntSentinel<uint8_t>(data, "bg_frame_index", 0xFFu, top_bg, err_out, "") ||
          top_bg != rep.bg_frame_index)) ||
        !rep.HasConsistentFrameLayout()) {
        err_out = "Inconsistent shot_frames layout or pulse frame_index";
        return false;
    }

    // Resolve truthful ADC0 watched window (28 ms on FW 1.75+, 30 ms on FW <= 1.74).
    uint32_t major = 0, minor = 0;
    const bool have_version = TryParseFwVersionMajorMinor(ReadFwVersion(*data), major, minor) ||
                              TryParseFwVersionMajorMinor(fallback_fw_version_str, major, minor);
    if (have_version && major == 1u && minor < 75u) {
        rep.adc_watch_window_us = kAdcWatchWindowLegacyUs;
    }
    // Live evidence can narrow a known window, never extend it. Archived
    // metadata takes the separate ParseDatasetShotMetaJson path unchanged.
    const double window = GetDoubleVal(data->Find("adc_watch_window_us"), 0.0);
    if (window > 0.0 && window <= kAdcWatchWindowLegacyUs) {
        rep.adc_watch_window_us = have_version ? std::min(window, rep.adc_watch_window_us) : window;
    }

    // Without an explicit watch window or fw_version, if shot_ext itself marks a live
    // pulse starting >= 28 ms (and ending <= 30 ms) as watched with valid peak_ma,
    // infer the legacy 30 ms FW 1.74 watch window so valid 1.74 reports stay truthful.
    if (!have_version && window == 0.0 && live_mode && rep.shot_ext.has_value()) {
        for (size_t i = 0; i < rep.scheduled_pulses.size(); ++i) {
            const auto& p = rep.scheduled_pulses[i];
            const auto& pm = pulse_meta[i];
            const double end_us = p.t_start_us + p.width_us;
            const uint16_t bit = static_cast<uint16_t>(1u << i);
            const bool peak_valid = (pm.peak_ma > 0.0 && pm.peak_ma < 65535.0 &&
                                     std::trunc(pm.peak_ma) == pm.peak_ma);
            const bool ext_watched = ((rep.shot_ext->watched_pulse_mask & bit) != 0u) &&
                                     ((rep.shot_ext->unwatched_pulse_mask & bit) == 0u);
            if (!pm.unwatched_flag && peak_valid && ext_watched &&
                p.t_start_us >= kAdcWatchWindowV175Us && end_us <= kAdcWatchWindowLegacyUs) {
                rep.adc_watch_window_us = kAdcWatchWindowLegacyUs;
                break;
            }
        }
    }

    for (size_t i = 0; i < rep.scheduled_pulses.size(); ++i) {
        auto& p = rep.scheduled_pulses[i];
        const auto& pm = pulse_meta[i];
        const double end_us = p.t_start_us + p.width_us;
        const bool peak_valid = (pm.peak_ma > 0.0 && pm.peak_ma < 65535.0 &&
                                 std::trunc(pm.peak_ma) == pm.peak_ma);
        bool ext_ok = true;
        if (rep.shot_ext.has_value()) {
            const uint16_t bit = static_cast<uint16_t>(1u << i);
            ext_ok = ((rep.shot_ext->watched_pulse_mask & bit) != 0u) &&
                     ((rep.shot_ext->unwatched_pulse_mask & bit) == 0u);
        }
        // Pulses in dry mode, unwatched sentinel (0xFFFF), marked unwatched in shot_ext,
        // or extending past the active ADC0 watched window are never marked current_verified.
        p.current_verified = live_mode && !pm.unwatched_flag && peak_valid &&
                             (end_us <= rep.adc_watch_window_us) && ext_ok;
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
    last_fw_version_str_.clear();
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

bool UnixSocketBoardClient::SendRpc(
    const std::string& request_json,
    std::string& response_json,
    std::string& err_out,
    int timeout_sec) {
#ifdef __linux__
    response_json.clear();
    err_out.clear();
    if (!EnsureConnected(err_out)) return false;

    std::string line = request_json + "\n";
    if (line.size() > kMaxBoardRpcFrameBytes) {
        err_out = "RPC request exceeds maximum frame size";
        return false;
    }

    const int eff_timeout_sec = std::max(1, timeout_sec);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(eff_timeout_sec);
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
    (void)timeout_sec;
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

bool UnixSocketBoardClient::RearmLiveFromSleep(
    double target_amps,
    int beam_duty_pct,
    std::string* err_out) {

    auto set_err = [&](const std::string& msg) {
        if (err_out) *err_out = msg;
    };
    if (err_out) err_out->clear();
    if (!std::isfinite(target_amps) || target_amps < 2.0 || target_amps > 9.0) {
        set_err("target_amps must be finite within [2.0, 9.0] A");
        return false;
    }
    if (beam_duty_pct < 2 || beam_duty_pct > 25) {
        set_err("beam_duty_pct must be within 2..25 (CR-12 operating limit)");
        return false;
    }
    std::ostringstream amps_os;
    amps_os.imbue(std::locale::classic());
    amps_os << std::fixed << std::setprecision(1) << target_amps;
    const std::string req =
        "{\"op\":\"rearm_live_from_sleep\",\"params\":{\"target_amps\":" + amps_os.str() +
        ",\"beam_duty_pct\":" + std::to_string(beam_duty_pct) + "}}";
    std::string resp;
    std::string rpc_err;
    // Allow 25 s for warm re-arm across both FW 1.85 (~2.4 s) and FW 1.84 (~6 s).
    if (!SendRpc(req, resp, rpc_err, 25)) {
        set_err(rpc_err);
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        set_err("Malformed JSON from rearm_live_from_sleep");
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    if (!GetBoolVal(root.Find("ok"), false) || !GetBoolVal(data->Find("rearmed"), false)) {
        const std::string code = GetStringVal(root.Find("error"), "");
        const std::string msg = GetStringVal(root.Find("message"), "rearm_live_from_sleep refused");
        set_err(code.empty() ? msg : (code + ": " + msg));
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
    if (beam_duty_pct != 0 && (beam_duty_pct < 2 || beam_duty_pct > 25)) {
        err_out = "beam_duty_pct must be 0 (mic_putter beam-off) or within 2..25 (CR-12 operating limit)";
        return false;
    }
    std::string resp;
    const std::string dry_beam = (beam_duty_pct == 0) ? "false" : "true";
    const std::string req = strobe_live
        ? "{\"op\":\"arm_shot\",\"params\":{\"strobe_live\":true,\"beam_duty_pct\":" + std::to_string(beam_duty_pct) + "}}"
        : "{\"op\":\"arm_shot\",\"params\":{\"strobe_live\":false,\"enable_beam_for_dry\":" + dry_beam +
          ",\"beam_duty_pct\":" + std::to_string(beam_duty_pct) + "}}";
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
    if (beam_duty_pct == 0 && (!GetBoolVal(data->Find("mic_only_beam_off"), false) ||
                               !GetBoolVal(data->Find("beam_duty_verified"), false) ||
                               GetInt64Val(data->Find("beam_duty_pct"), -1) != 0)) {
        err_out = "arm_shot did not verify beam-off mic_putter";
        return false;
    }
    generation_out = static_cast<uint32_t>(std::max<int64_t>(0, GetInt64Val(data->Find("generation"), 0)));
    arm_ack_monotonic_ns_out = GetInt64Val(data->Find("arm_ack_monotonic_ns"), 0);
    return generation_out > 0 && arm_ack_monotonic_ns_out > 0;
}

bool UnixSocketBoardClient::SetLiveTriggerMode(LiveTriggerMode mode, std::string& err_out) {
    err_out.clear();
    const char* mode_str = (mode == LiveTriggerMode::kMicPutter) ? "mic_putter" : "optical_short";
    std::string resp;
    const std::string req =
        std::string("{\"op\":\"set_live_trigger_mode\",\"params\":{\"mode\":\"") + mode_str + "\"}}";
    if (!SendRpc(req, resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from set_live_trigger_mode";
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        err_out = GetStringVal(root.Find("error"), "") + ": " + GetStringVal(root.Find("message"), "");
        return false;
    }
    return true;
}

bool UnixSocketBoardClient::FireShotProbe(
    uint32_t width_us,
    uint32_t& gen_out,
    int64_t& ack_ns_out,
    uint32_t& wait_ms_out,
    std::string& err_out) {

    gen_out = 0;
    ack_ns_out = 0;
    wait_ms_out = 0;
    err_out.clear();
    if (width_us < 10u || width_us > 15u) {
        err_out = "width_us must be within 10..15";
        return false;
    }
    std::string resp;
    const std::string req =
        "{\"op\":\"fire_shot_probe\",\"params\":{\"width_us\":" + std::to_string(width_us) + "}}";
    if (!SendRpc(req, resp, err_out)) {
        return false;
    }
    RpcJsonVal root;
    RpcJsonParser parser(resp);
    if (!parser.Parse(root) || root.type != RpcJsonVal::Type::kObject) {
        err_out = "Malformed JSON from fire_shot_probe";
        return false;
    }
    if (!GetBoolVal(root.Find("ok"), false)) {
        const std::string code = GetStringVal(root.Find("error"), "");
        if (code == "RATE_LIMITED") {
            int64_t w = 0;
            if (TryGetInt64Val(root.Find("wait_ms"), w) && w > 0 &&
                w <= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
                wait_ms_out = static_cast<uint32_t>(w);
            } else {
                wait_ms_out = 1500u;
            }
        }
        err_out = code + ": " + GetStringVal(root.Find("message"), "");
        return false;
    }
    const RpcJsonVal* data = DataOrRoot(root);
    gen_out = static_cast<uint32_t>(std::max<int64_t>(0, GetInt64Val(data->Find("generation"), 0)));
    ack_ns_out = GetInt64Val(data->Find("arm_ack_monotonic_ns"), 0);
    return gen_out > 0 && ack_ns_out > 0;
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
    // boardd may reopen its UART (new epoch/image) on the same AF_UNIX
    // connection. A failed, stale or versionless poll invalidates the old hint.
    last_fw_version_str_.clear();
    std::string resp, err;
    if (!SendRpc("{\"op\":\"get_status\",\"params\":{\"fresh\":true}}", resp, err)) {
        status_out.reachable = false;
        status_out.stale = true;
        status_out.error = err;
        return false;
    }
    const bool ok = ParseBoardStatusResponseJson(resp, status_out);
    if (ok && !status_out.stale) {
        last_fw_version_str_ = status_out.fw_version_str;
    }
    return ok;
}

bool UnixSocketBoardClient::FetchRetainedReport(std::optional<BoardShotReport>& report_out, std::string& err_out) {
    report_out.reset();
    err_out.clear();
    std::string resp;
    if (!SendRpc("{\"op\":\"get_shot_report\",\"params\":{}}", resp, err_out)) {
        return false;
    }
    return ParseShotReportResponseJson(resp, report_out, err_out, last_fw_version_str_);
}

}  // namespace golf_sim::v4
