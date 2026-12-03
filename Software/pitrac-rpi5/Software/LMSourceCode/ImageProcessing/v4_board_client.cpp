/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 */

#include "v4_board_client.hpp"

#include <chrono>
#include <cstring>

#ifdef __linux__
#include <cerrno>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace golf_sim::v4 {

namespace {

bool JsonContainsTrue(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    return json.compare(pos, 4, "true") == 0;
}

std::string JsonExtractString(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return "";
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return "";
    ++pos;
    auto end = json.find('"', pos);
    if (end == std::string::npos) return "";
    return json.substr(pos, end - pos);
}

int64_t JsonExtractInt64(const std::string& json, const std::string& key, int64_t fallback = 0) {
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

double JsonExtractDouble(const std::string& json, const std::string& key, double fallback = 0.0) {
    const std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return fallback;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    try {
        return std::stod(json.substr(pos));
    } catch (...) {
        return fallback;
    }
}

void ParsePulsesArray(const std::string& json, bool live_mode, std::vector<ScheduledPulse>& out) {
    out.clear();
    const std::string needle = "\"pulses\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return;
    auto arr_start = json.find('[', pos + needle.size());
    if (arr_start == std::string::npos) return;
    auto arr_end = json.find(']', arr_start + 1);
    if (arr_end == std::string::npos) return;

    size_t cur = arr_start + 1;
    uint8_t idx = 0;
    while (cur < arr_end) {
        auto obj_start = json.find('{', cur);
        if (obj_start == std::string::npos || obj_start >= arr_end) break;
        auto obj_end = json.find('}', obj_start + 1);
        if (obj_end == std::string::npos || obj_end > arr_end) break;
        const std::string obj = json.substr(obj_start, obj_end - obj_start + 1);

        ScheduledPulse p{};
        p.slot_index = idx++;
        p.t_start_us = JsonExtractDouble(obj, "t_rise_us", 0.0);
        p.width_us = JsonExtractDouble(obj, "width_us", 0.0);
        const int64_t peak_ma = JsonExtractInt64(obj, "peak_ma", 0);
        // Pulses in dry mode (live_mode == false), unwatched sentinel (0xFFFF), or
        // extending past the 30 ms ADC0 watch window are never marked current_verified.
        p.current_verified = live_mode && peak_ma > 0 && peak_ma != 0xFFFF &&
                             (p.t_start_us + p.width_us) <= 30000.0;
        out.push_back(p);
        cur = obj_end + 1;
    }
}

}  // namespace

UnixSocketBoardClient::UnixSocketBoardClient(std::string socket_path)
    : socket_path_(std::move(socket_path)) {}

UnixSocketBoardClient::~UnixSocketBoardClient() {
    Disconnect();
}

void UnixSocketBoardClient::Disconnect() {
#ifdef __linux__
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

bool UnixSocketBoardClient::EnsureConnected(std::string& err_out) {
#ifdef __linux__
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
    return true;
#else
    err_out = "AF_UNIX pitrac-boardd client requires Linux";
    return false;
#endif
}

bool UnixSocketBoardClient::SendRpc(const std::string& request_json, std::string& response_json, std::string& err_out) {
#ifdef __linux__
    if (!EnsureConnected(err_out)) return false;

    std::string line = request_json + "\n";
    ssize_t wr = ::send(fd_, line.data(), line.size(), MSG_NOSIGNAL);
    if (wr != static_cast<ssize_t>(line.size())) {
        err_out = "Short send to pitrac-boardd";
        Disconnect();
        return false;
    }

    response_json.clear();
    char buf[4096];
    while (true) {
        ssize_t n = ::recv(fd_, buf, sizeof(buf), 0);
        if (n <= 0) {
            Disconnect();
            break;
        }
        response_json.append(buf, static_cast<size_t>(n));
        auto nl = response_json.find('\n');
        if (nl != std::string::npos) {
            response_json.resize(nl);
            break;
        }
    }
    if (response_json.empty()) {
        err_out = "Empty response from pitrac-boardd";
        return false;
    }
    return true;
#else
    (void)request_json;
    response_json.clear();
    err_out = "AF_UNIX pitrac-boardd client requires Linux";
    return false;
#endif
}

bool UnixSocketBoardClient::AcquireShotSessionLease(std::string& lease_id_out, std::string& err_out) {
    std::string resp;
    if (!SendRpc("{\"op\":\"acquire_lease\",\"params\":{\"kind\":\"SHOT_SESSION\"}}", resp, err_out)) {
        return false;
    }
    if (!JsonContainsTrue(resp, "ok")) {
        err_out = JsonExtractString(resp, "message");
        if (err_out.empty()) err_out = "acquire_lease rejected";
        return false;
    }
    lease_id_out = JsonExtractString(resp, "lease_id");
    return !lease_id_out.empty();
}

bool UnixSocketBoardClient::ReleaseShotSessionLease(const std::string& lease_id, std::string& err_out) {
    std::string resp;
    bool ok = SendRpc("{\"op\":\"release_lease\",\"params\":{\"lease_id\":\"" + lease_id + "\"}}", resp, err_out);
    Disconnect();
    if (!ok) return false;
    if (!JsonContainsTrue(resp, "ok")) {
        err_out = JsonExtractString(resp, "message");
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
    if (!JsonContainsTrue(resp, "ok")) {
        err_out = JsonExtractString(resp, "message");
        if (err_out.empty()) err_out = "set_cameras_ready rejected";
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
    if (!JsonContainsTrue(resp, "ok")) {
        detail_out = JsonExtractString(resp, "error") + ": " + JsonExtractString(resp, "message");
        return false;
    }
    attested_out = JsonContainsTrue(resp, "attested");
    if (!attested_out) {
        detail_out = JsonExtractString(resp, "reason");
        if (detail_out.empty()) detail_out = "Board strobe live readiness not attested";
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
    if (!JsonContainsTrue(resp, "ok")) {
        err_out = JsonExtractString(resp, "error") + ": " + JsonExtractString(resp, "message");
        return false;
    }
    generation_out = static_cast<uint32_t>(JsonExtractInt64(resp, "generation", 0));
    arm_ack_monotonic_ns_out = JsonExtractInt64(resp, "arm_ack_monotonic_ns", 0);
    return generation_out > 0;
}

bool UnixSocketBoardClient::DisarmAndVerifyIdle(std::string& err_out) {
    std::string resp;
    if (!SendRpc("{\"op\":\"disarm_shot\",\"params\":{}}", resp, err_out)) {
        return false;
    }
    if (!JsonContainsTrue(resp, "ok") || !JsonContainsTrue(resp, "verified")) {
        err_out = JsonExtractString(resp, "message");
        if (err_out.empty()) err_out = "disarm_shot verification failed";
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
    if (!JsonContainsTrue(resp, "ok")) {
        status_out.reachable = false;
        status_out.stale = true;
        status_out.error = JsonExtractString(resp, "message");
        return false;
    }
    status_out.reachable = JsonContainsTrue(resp, "reachable");
    status_out.stale = JsonContainsTrue(resp, "stale");
    status_out.observed_monotonic_ms = JsonExtractInt64(resp, "observed_monotonic_ms", 0);
    status_out.age_ms = JsonExtractInt64(resp, "age_ms", -1);
    status_out.transport_epoch = static_cast<uint32_t>(JsonExtractInt64(resp, "transport_epoch", 0));
    status_out.fault_code = static_cast<int>(JsonExtractInt64(resp, "fault_code", -1));
    status_out.mcu_armed = JsonContainsTrue(resp, "shot_armed");
    status_out.can_arm_dry = JsonContainsTrue(resp, "can_arm_dry");
    status_out.can_arm_live = JsonContainsTrue(resp, "can_arm_live");
    status_out.reconcile_required = JsonContainsTrue(resp, "reconcile_required");
    status_out.detected_dry_pass_arm = JsonContainsTrue(resp, "detected_dry_pass_arm");
    status_out.live_strobe_attestation = JsonContainsTrue(resp, "live_strobe_attestation");
    status_out.binary_shot_report = JsonContainsTrue(resp, "binary_shot_report");
    status_out.fw_version_str = JsonExtractString(resp, "fw_version_str");
    return status_out.reachable;
}

bool UnixSocketBoardClient::FetchRetainedReport(std::optional<BoardShotReport>& report_out, std::string& err_out) {
    report_out.reset();
    err_out.clear();
    std::string resp;
    if (!SendRpc("{\"op\":\"get_shot_report\",\"params\":{}}", resp, err_out)) {
        return false;
    }
    if (!JsonContainsTrue(resp, "ok")) {
        const std::string code = JsonExtractString(resp, "error");
        if (code == "CAPABILITY_UNAVAILABLE") {
            // Protocol 4 (image 1.23) has no binary shot-report op; degrade cleanly.
            err_out.clear();
            return true;
        }
        err_out = code + ": " + JsonExtractString(resp, "message");
        return false;
    }

    const int64_t seq = JsonExtractInt64(resp, "seq", 0);
    const std::string end_name = JsonExtractString(resp, "end_name");
    if (seq == 0 && (end_name.empty() || end_name == "NONE")) {
        return true;
    }

    BoardShotReport rep{};
    rep.mcu_session = static_cast<uint32_t>(JsonExtractInt64(resp, "mcu_session", 0));
    rep.shot_seq = static_cast<uint32_t>(seq);
    rep.host_generation = static_cast<uint32_t>(JsonExtractInt64(resp, "host_generation", 0));
    rep.trigger_kind = JsonContainsTrue(resp, "test") ? TriggerKind::kTest : TriggerKind::kDetected;
    const bool live_mode = JsonContainsTrue(resp, "live");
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

    rep.t_cam_combined_us = JsonExtractDouble(resp, "t_cam_ns", 0.0) / 1000.0;
    if (JsonContainsTrue(resp, "speed_valid")) {
        rep.v_beam_mps = JsonExtractDouble(resp, "speed_mps", 0.0);
    }
    rep.observed_monotonic_ns = JsonExtractInt64(resp, "observed_monotonic_ns", 0);
    ParsePulsesArray(resp, live_mode, rep.scheduled_pulses);

    // Optional fields (t_cam0_us, t_cam1_us, cam_timeout_mask, board_uid,
    // echoed_host_generation) remain std::nullopt because Protocol 5 does not emit them.
    report_out = std::move(rep);
    return true;
}

}  // namespace golf_sim::v4
